import { spawnSync } from 'node:child_process';
import { setImmediate } from 'node:timers/promises';
import {
  app,
  autoUpdater as electronAutoUpdater,
  type BrowserWindow,
  Notification,
} from 'electron';
import type { AppUpdater } from 'electron-updater';
import type { InstallOptions } from 'electron-updater/out/BaseUpdater';
import {
  canSelfUpdate,
  checkNotice,
  lookForUpdate,
  type UpdateCheckResult,
  type UpdateOffer,
  type UpdateStatus,
} from '../shared/update';
import { handle } from './ipc';
import { isTest } from './paths';
import { getSettings } from './settings-store';
import { findPkexec, readPackageType } from './update-platform';
import { createWindow, send } from './windows';

/** The part of electron-updater the app uses; tests substitute a fake. */
export interface Updater {
  /** The newer release, or null when this is the latest. Rejects when offline. */
  check(): Promise<{ version: string; releaseNotes: string | null } | null>;
  download(onProgress: (percent: number) => void): Promise<void>;
  /** Installs and schedules a restart, or rejects while the app is still running. */
  install(): Promise<void>;
}

/**
 * electron-updater, loaded only in packaged builds. It reads app-update.yml
 * (the GitHub releases of this repo) and the release's latest.yml (Windows) or
 * latest-linux.yml. Nothing downloads until the user chooses Update.
 */
export async function electronUpdater(): Promise<Updater> {
  const module = await import('electron-updater');
  // CommonJS: autoUpdater is a getter on its exports, which ESM named imports don't see.
  const lib = module.default ?? module;
  const packageType = readPackageType();
  // DebUpdater normally tries apt-get after any dpkg error. That can prompt
  // for authorization again and report success even if dpkg never ran.
  const DebianUpdater = class extends lib.DebUpdater {
    protected override doInstall(options: InstallOptions): boolean {
      const installer = this.installerPath;
      if (!installer) throw new Error('The downloaded installer is missing.');
      const pkexec = findPkexec();
      if (!pkexec) throw new Error('pkexec is required to authorize the update.');
      const result = spawnSync(pkexec, ['/usr/bin/dpkg', '-i', installer], {
        encoding: 'utf8',
        shell: false,
      });
      if (result.error) throw result.error;
      if (result.status === 126) throw new Error('Update authorization was cancelled.');
      if (result.status === 127) throw new Error('Could not authorize the update.');
      if (result.status !== 0) {
        const reason = result.signal ? `signal ${result.signal}` : `exit code ${result.status}`;
        throw new Error(result.stderr.trim() || `dpkg failed (${reason}).`);
      }
      if (options.isForceRunAfter) this.app.relaunch();
      return true;
    }
  };
  const autoUpdater = packageType === 'deb' ? new DebianUpdater() : lib.autoUpdater;
  if (!autoUpdater) throw new Error('electron-updater has no autoUpdater');
  autoUpdater.autoDownload = false;
  autoUpdater.autoInstallOnAppQuit = false;
  return {
    async check() {
      const result = await autoUpdater.checkForUpdates();
      if (!result?.isUpdateAvailable) return null;
      const notes = result.updateInfo.releaseNotes;
      return {
        version: result.updateInfo.version,
        releaseNotes:
          typeof notes === 'string' ? notes : (notes?.map((n) => n.note ?? '').join('\n') ?? null),
      };
    },
    async download(onProgress) {
      const listener = (progress: { percent: number }) => onProgress(progress.percent);
      autoUpdater.on('download-progress', listener);
      try {
        await autoUpdater.downloadUpdate();
      } finally {
        autoUpdater.off('download-progress', listener);
      }
    },
    async install() {
      if (packageType === 'rpm') throw new Error('RPM packages require a manual update.');
      await installAndRestart(autoUpdater);
    },
  };
}

async function installAndRestart(updater: AppUpdater): Promise<void> {
  let failure: Error | undefined;
  let quitting = false;
  const onError = (error: Error) => {
    failure = error;
  };
  const onQuit = () => {
    quitting = true;
  };
  updater.once('error', onError);
  electronAutoUpdater.once('before-quit-for-update', onQuit);
  try {
    updater.quitAndInstall(true, true);
    // BaseUpdater emits this event on the next immediate only after a successful install.
    if (!failure) await setImmediate();
    if (failure) throw failure;
    if (!quitting) throw new Error('The update installer did not complete.');
  } finally {
    updater.off('error', onError);
    electronAutoUpdater.off('before-quit-for-update', onQuit);
  }
}

let updater: Updater | null = null;
let offer: UpdateOffer | null = null;
let status: UpdateStatus = { state: 'idle' };
let win: BrowserWindow | null = null;
let checking: Promise<UpdateCheckResult> | null = null;
let installRequested = false;

/** The updater: a test's fake, or electron-updater in packaged builds; null in development. */
async function loadUpdater(): Promise<Updater | null> {
  if (!updater && app.isPackaged) updater = await electronUpdater();
  return updater;
}

/** Tests drive the update window with a fake updater. */
export function useUpdater(next: Updater): void {
  updater = next;
}

/**
 * Looks for a newer release once, a little after startup. Only packaged builds
 * check (not `electron .` in development or the e2e suite), and only when the
 * user allows it; offline or failed checks are logged and otherwise ignored.
 */
export async function checkAtStartup(): Promise<void> {
  if (!app.isPackaged || isTest || !getSettings().general.checkForUpdates) return;
  const result = await checkNow();
  if (
    result.state === 'available' &&
    process.platform === 'linux' &&
    process.env.XDG_SESSION_TYPE === 'wayland' &&
    Notification.isSupported()
  ) {
    // Wayland compositors can deny activation when the app starts in the tray.
    const notification = new Notification({
      title: `anyshot ${result.offer.version} is available`,
      body: 'Click to view the update.',
    });
    notification.on('click', () => {
      if (offer) showUpdate(offer);
    });
    notification.show();
  }
}

/**
 * Checks once (at startup, or when the user asks from the tray or Settings ▸
 * About). A newer release opens the update window; checks started while one
 * runs share its result, so the window opens once.
 */
export function checkNow(): Promise<UpdateCheckResult> {
  checking ??= runCheck().finally(() => {
    checking = null;
  });
  return checking;
}

async function runCheck(): Promise<UpdateCheckResult> {
  // Asking again mid-download would replace electron-updater's release info under it.
  if (offer && (status.state === 'downloading' || status.state === 'installing')) {
    showUpdate(offer);
    return { state: 'available', offer };
  }
  let current: Updater | null;
  try {
    current = await loadUpdater();
  } catch (error) {
    console.warn('[update] updater unavailable', error);
    return { state: 'error', message: 'The updater could not be loaded.' };
  }
  if (!current) {
    return {
      state: 'unavailable',
      message: 'This is a development build. Installed builds can check for updates.',
    };
  }
  const packageType = readPackageType();
  const result = await lookForUpdate({
    current: app.getVersion(),
    canInstall: canSelfUpdate(
      process.platform,
      process.env,
      packageType,
      packageType === 'deb' && Boolean(findPkexec()),
    ),
    check: () => current.check(),
  });
  if (result.state === 'available') showUpdate(result.offer);
  if (result.state === 'error') console.warn(`[update] update check failed: ${result.message}`);
  return result;
}

/** The tray has no page to show the result on: anything but a new release is a notification. */
export async function checkFromTray(): Promise<void> {
  const notice = checkNotice(await checkNow());
  if (notice) new Notification(notice).show();
}

/** Shows the small update window for an offer (or brings it forward). */
export function showUpdate(next: UpdateOffer): void {
  // A download under way keeps going, even if its window was closed: the window
  // comes back showing it, so Update can't start a second one.
  const busy = status.state === 'downloading' || status.state === 'installing';
  if (!busy) {
    offer = next;
    status = { state: 'idle' };
  }
  if (win && !win.isDestroyed()) {
    // Reloading picks up a newer offer and clears an earlier error.
    if (!busy) win.webContents.reload();
    win.show();
    win.focus();
    return;
  }
  const created = createWindow('update', {
    width: 440,
    height: 320,
    resizable: false,
    minimizable: false,
    maximizable: false,
    fullscreenable: false,
    center: true,
    title: 'anyshot update',
    backgroundColor: '#18181b',
  });
  win = created;
  created.once('ready-to-show', () => created.show());
  created.once('closed', () => {
    if (win === created) win = null;
  });
}

function setStatus(next: UpdateStatus): void {
  status = next;
  send(win, 'update:status', next);
}

handle('update:init', () => {
  if (!offer) throw new Error('No update to show');
  return { offer, status };
});

handle('update:install', async () => {
  if (installRequested || status.state === 'downloading' || status.state === 'installing') return;
  installRequested = true;
  try {
    const accepted = offer?.version;
    // A running check can leave another release in the updater. Let it finish; if it
    // found another version, the window now shows that one and waits for a new click.
    await checking;
    if (!offer?.canInstall || !updater || offer.version !== accepted) return;
    const current = updater;
    setStatus({ state: 'downloading', percent: 0 });
    await current.download((percent) =>
      setStatus({ state: 'downloading', percent: Math.max(0, Math.min(100, percent)) }),
    );
    setStatus({ state: 'installing' });
    await current.install();
  } catch (error) {
    setStatus({
      state: 'error',
      message: error instanceof Error ? error.message : String(error),
    });
  } finally {
    installRequested = false;
  }
});
