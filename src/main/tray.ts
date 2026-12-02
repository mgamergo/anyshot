import { execFile } from 'node:child_process';
import { join } from 'node:path';
import { Menu, type MenuItemConstructorOptions, nativeImage, Tray } from 'electron';
import type { HotkeyAction, Settings } from '../shared/settings';
import { appState } from './app-state';
import type { AppAction } from './cli';
import { paths } from './paths';

let tray: Tray | null = null;
const WATCHER = 'org.kde.StatusNotifierWatcher';
const WATCHER_STARTUP_MS = 60_000;
const WATCHER_RETRY_MS = 500;
const WATCHER_IDLE_MS = 30_000;
const HELPER_UNAVAILABLE = Symbol('D-Bus helper unavailable');

function queryWatcherOwner(
  helper: string,
  args: string[],
): Promise<string | null | undefined | typeof HELPER_UNAVAILABLE> {
  return new Promise((resolve) => {
    execFile(
      helper,
      args,
      { timeout: 2000, env: { ...process.env, LC_ALL: 'C' } },
      (error, stdout, stderr) => {
        if (error?.code === 'ENOENT' || error?.code === 'EACCES') {
          resolve(HELPER_UNAVAILABLE);
        } else if (error) {
          resolve(stderr.includes('org.freedesktop.DBus.Error.NameHasNoOwner') ? null : undefined);
        } else {
          resolve(stdout.match(/['"](:[^'"]+)['"]/)?.[1]);
        }
      },
    );
  });
}

/** Returns the unique owner, null if there is no watcher, or undefined if the query failed. */
async function watcherOwner(): Promise<string | null | undefined> {
  const owner = await queryWatcherOwner('gdbus', [
    'call',
    '--session',
    '--dest',
    'org.freedesktop.DBus',
    '--object-path',
    '/org/freedesktop/DBus',
    '--method',
    'org.freedesktop.DBus.GetNameOwner',
    WATCHER,
  ]);
  if (owner !== HELPER_UNAVAILABLE) return owner;
  const fallback = await queryWatcherOwner('dbus-send', [
    '--session',
    '--print-reply',
    '--dest=org.freedesktop.DBus',
    '/org/freedesktop/DBus',
    'org.freedesktop.DBus.GetNameOwner',
    `string:${WATCHER}`,
  ]);
  return fallback === HELPER_UNAVAILABLE ? undefined : fallback;
}

/** Starts the tray without delaying hotkeys or CLI dispatch. */
export function startTray(refresh: () => void): () => void {
  let stopped = false;
  let timer: ReturnType<typeof setTimeout> | undefined;
  let owner: string | null = null;
  const startupDeadline = Date.now() + WATCHER_STARTUP_MS;

  const create = () => {
    tray?.destroy();
    tray = new Tray(icon(appState.recording));
    refresh();
  };

  const check = async () => {
    const next = await watcherOwner();
    if (stopped) return;
    const waiting = !tray && next === null && Date.now() < startupDeadline;
    // Chromium chooses its Linux tray backend at construction. A new owner can
    // also replace the watcher between checks without an observable gap.
    if ((!tray && !waiting) || (next && next !== owner)) create();
    if (next !== undefined) owner = next;
    timer = setTimeout(check, waiting ? WATCHER_RETRY_MS : WATCHER_IDLE_MS);
    timer.unref();
  };

  if (process.platform === 'linux') void check();
  else create();

  return () => {
    stopped = true;
    clearTimeout(timer);
    tray?.destroy();
    tray = null;
  };
}

function icon(recording: boolean) {
  return nativeImage.createFromPath(
    join(paths.resources, recording ? 'tray-recording.png' : 'tray.png'),
  );
}

/** Builds the tray menu template. Rebuilt only when settings or recording state change. */
export function trayTemplate(
  settings: Settings,
  run: (action: AppAction) => void,
  setDelay: (seconds: number) => void,
): MenuItemConstructorOptions[] {
  const item = (label: string, action: AppAction): MenuItemConstructorOptions => {
    const accelerator = settings.hotkeys[action as HotkeyAction];
    return {
      label,
      click: () => run(action),
      ...(accelerator ? { accelerator, registerAccelerator: false } : {}),
    };
  };
  const delays = [0, 3, 5, 10, 30];
  return [
    ...(appState.recording
      ? [
          item('Stop recording', 'stopRecording'),
          item(
            appState.recordingPaused ? 'Resume recording' : 'Pause recording',
            'togglePauseRecording',
          ),
          { type: 'separator' } as const,
        ]
      : []),
    item('Capture area', 'captureArea'),
    item('Capture screen', 'captureScreen'),
    item('Capture text (OCR)', 'captureOcr'),
    item('Capture last area', 'captureLastArea'),
    item('Scroll capture', 'scrollCapture'),
    {
      label: 'Capture delay',
      submenu: delays.map((seconds) => ({
        label: seconds === 0 ? 'None' : `${seconds} seconds`,
        type: 'radio' as const,
        checked: appState.delaySeconds === seconds,
        click: () => setDelay(seconds),
      })),
    },
    { type: 'separator' },
    item('Record area', 'recordArea'),
    item('Record GIF', 'recordGif'),
    { type: 'separator' },
    item('History', 'history'),
    item('Open image…', 'openImage'),
    item('Open from clipboard', 'openClipboard'),
    item('Pin from clipboard', 'pinClipboard'),
    { type: 'separator' },
    item('Settings…', 'settings'),
    item('Check for updates…', 'checkForUpdates'),
    item('Quit anyshot', 'quit'),
  ];
}

export function updateTray(template: MenuItemConstructorOptions[]): Menu {
  const menu = Menu.buildFromTemplate(template);
  if (tray) {
    tray.setContextMenu(menu);
    tray.setImage(icon(appState.recording));
    tray.setToolTip(
      appState.recordingPaused
        ? 'anyshot — recording paused'
        : appState.recording
          ? 'anyshot — recording'
          : 'anyshot',
    );
  }
  return menu;
}
