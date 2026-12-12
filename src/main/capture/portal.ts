import { once } from 'node:events';
import { constants } from 'node:fs';
import { lstat, open, unlink } from 'node:fs/promises';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { type MessageBus, Variant } from 'dbus-native';
import { app, BrowserWindow, type Display, Notification, nativeImage, screen } from 'electron';
import { connectPortal, portalRequest, registerDesktop, unavailable } from '../desktop-portal';
import type { Frame } from '../frames';
import { isGnome } from '../linux-session';
import { cropRgba } from './fast-encode';
import { bgraToRgba } from './match';

const PERMISSIONS = 'org.freedesktop.impl.portal.PermissionStore';

async function screenshotPermission(bus: MessageBus, id: string | undefined, signal: AbortSignal) {
  const permissions = await bus
    .invoke<[Record<string, string[]>, unknown]>(
      {
        destination: PERMISSIONS,
        path: '/org/freedesktop/impl/portal/PermissionStore',
        interface: PERMISSIONS,
        member: 'Lookup',
        signature: 'ss',
        body: ['screenshot', 'screenshot'],
      },
      { signal },
    )
    .catch(() => undefined);
  const grants = permissions?.[0];
  if (id === undefined) return grants?.anyshot?.[0] ?? grants?.['']?.[0];
  return grants?.[id]?.[0];
}

/** GNOME Shell only shows app-specific permission prompts for the focused app.
 * A tray capture has no visible window yet. Give the system dialog a transparent
 * parent only when it needs one, so later captures leave the focused app alone. */
async function permissionParent(signal: AbortSignal): Promise<BrowserWindow> {
  signal.throwIfAborted();
  const parent = new BrowserWindow({
    show: false,
    width: 2,
    height: 2,
    frame: false,
    transparent: true,
    hasShadow: false,
    skipTaskbar: true,
    resizable: false,
    title: 'anyshot',
  });
  try {
    const focused = once(parent, 'focus', {
      signal: AbortSignal.any([signal, AbortSignal.timeout(2000)]),
    });
    parent.show();
    await focused;
    return parent;
  } catch (error) {
    parent.destroy();
    signal.throwIfAborted();
    throw new Error('Could not focus the screenshot permission dialog', { cause: error });
  }
}

export async function requestScreenshot(signal: AbortSignal): Promise<string> {
  signal.throwIfAborted();
  const bus = connectPortal();
  let parent: BrowserWindow | undefined;
  try {
    const id = await registerDesktop(bus, signal);
    const choice = isGnome ? await screenshotPermission(bus, id, signal) : undefined;
    const mayPrompt = isGnome && choice !== 'yes' && choice !== 'no';
    if (mayPrompt && id !== '' && !BrowserWindow.getFocusedWindow()) {
      parent = await permissionParent(signal);
    }
    const windowId =
      parent && app.commandLine.getSwitchValue('ozone-platform') === 'x11'
        ? `x11:${parent.getNativeWindowHandle().readUInt32LE().toString(16)}`
        : '';
    const started = Date.now();
    const path = await takeScreenshot(bus, windowId, signal);
    if (!mayPrompt || (await screenshotPermission(bus, id, signal)) !== 'yes') return path;

    // GNOME can capture the permission dialog's closing animation. Only take
    // a fresh frame once the desktop confirms that permission was persisted.
    parent?.destroy();
    parent = undefined;
    await readPortalFile(path, started);
    await delay(350, undefined, { signal });
    return await takeScreenshot(bus, '', signal);
  } finally {
    parent?.destroy();
    await bus.close();
  }
}

async function takeScreenshot(
  bus: MessageBus,
  windowId: string,
  signal: AbortSignal,
): Promise<string> {
  const { uri } = await portalRequest(bus, signal, {
    interface: 'org.freedesktop.portal.Screenshot',
    member: 'Screenshot',
    signature: 'sa{sv}',
    args: [windowId],
    options: { interactive: new Variant('b', false) },
  });
  if (typeof uri !== 'string') throw new Error('Screenshot portal returned no image');
  return fileURLToPath(uri);
}

/** GNOME writes the entire desktop to Pictures, even for a cancelled area selection. */
export async function readPortalFile(path: string, started: number): Promise<Buffer> {
  const file = await open(path, constants.O_RDONLY | constants.O_NOFOLLOW | constants.O_NONBLOCK);
  try {
    const stat = await file.stat();
    if (!stat.isFile() || stat.size > 512 * 1024 * 1024) {
      throw new Error('Invalid portal screenshot file');
    }
    const bytes = await file.readFile();
    // Only remove a new screenshot the portal just created. Never remove a pre-existing
    // file, a hard link or a replacement that arrived while the image was being read.
    if (
      stat.birthtimeMs >= started &&
      stat.uid === process.getuid?.() &&
      stat.nlink === 1 &&
      bytes.subarray(0, 8).equals(Buffer.from('89504e470d0a1a0a', 'hex'))
    ) {
      try {
        const current = await lstat(path);
        if (
          current.dev === stat.dev &&
          current.ino === stat.ino &&
          current.ctimeMs === stat.ctimeMs
        ) {
          await unlink(path);
        }
      } catch (error) {
        if ((error as NodeJS.ErrnoException).code !== 'ENOENT') {
          console.warn('[capture] Could not remove the temporary screenshot');
        }
      }
    }
    return bytes;
  } finally {
    await file.close();
  }
}

/** Map the virtual desktop's logical edges into the portal image, including negative origins. */
export function splitDesktop(
  frame: Frame,
  layout: readonly Pick<Display, 'bounds'>[],
  targets: readonly Pick<Display, 'bounds'>[],
): Frame[] {
  const left = Math.min(...layout.map(({ bounds }) => bounds.x));
  const top = Math.min(...layout.map(({ bounds }) => bounds.y));
  const width = Math.max(...layout.map(({ bounds }) => bounds.x + bounds.width)) - left;
  const height = Math.max(...layout.map(({ bounds }) => bounds.y + bounds.height)) - top;
  const x = (edge: number) => Math.round(((edge - left) * frame.width) / width);
  const y = (edge: number) => Math.round(((edge - top) * frame.height) / height);
  return targets.map(({ bounds }) => {
    const rect = {
      x: x(bounds.x),
      y: y(bounds.y),
      width: x(bounds.x + bounds.width) - x(bounds.x),
      height: y(bounds.y + bounds.height) - y(bounds.y),
    };
    return cropRgba(frame.rgba, frame.width, frame.height, rect);
  });
}

/** One non-interactive still for the entire session. Only a missing portal permits fallback. */
export async function grabPortal(
  targets: Display[],
  signal: AbortSignal,
): Promise<Frame[] | undefined> {
  const layout = screen.getAllDisplays();
  const started = Date.now();
  try {
    const path = await requestScreenshot(signal);
    const image = nativeImage.createFromBuffer(await readPortalFile(path, started));
    if (image.isEmpty()) throw new Error('Screenshot portal returned an empty image');
    return splitDesktop(
      { ...image.getSize(), rgba: bgraToRgba(image.toBitmap()) },
      layout,
      targets,
    );
  } catch (error) {
    if (unavailable(error)) {
      return undefined;
    }
    const timeout = signal.aborted && signal.reason?.name === 'TimeoutError';
    if (timeout || (!signal.aborted && error instanceof Error && error.name !== 'AbortError')) {
      new Notification({
        title: 'Could not take a screenshot',
        body: timeout
          ? 'The desktop screenshot request timed out. Try again.'
          : 'Check screenshot access in your desktop privacy settings and try again.',
      }).show();
    }
    throw error;
  }
}
