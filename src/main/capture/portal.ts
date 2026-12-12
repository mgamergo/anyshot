import { randomUUID } from 'node:crypto';
import { on, once } from 'node:events';
import { constants } from 'node:fs';
import { lstat, open, unlink } from 'node:fs/promises';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import {
  DBusError,
  type Message,
  type MessageBus,
  messageType,
  sessionBus,
  Variant,
} from 'dbus-native';
import { app, BrowserWindow, type Display, Notification, nativeImage, screen } from 'electron';
import type { Frame } from '../frames';
import { isGnome } from '../linux-session';
import { cropRgba } from './fast-encode';
import { bgraToRgba } from './match';

const DESKTOP = 'org.freedesktop.portal.Desktop';
const PATH = '/org/freedesktop/portal/desktop';
const REQUEST = 'org.freedesktop.portal.Request';
const PERMISSIONS = 'org.freedesktop.impl.portal.PermissionStore';
const PORTAL_UNAVAILABLE = new Set([
  'org.freedesktop.DBus.Error.ServiceUnknown',
  'org.freedesktop.DBus.Error.UnknownInterface',
  'org.freedesktop.DBus.Error.UnknownMethod',
]);

async function screenshotPermission(bus: MessageBus, id: string, signal: AbortSignal) {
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
  return permissions?.[0][id]?.[0];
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

async function registerDesktop(bus: MessageBus, signal: AbortSignal): Promise<string> {
  try {
    await bus.invoke<void>(
      {
        destination: DESKTOP,
        path: PATH,
        interface: 'org.freedesktop.host.portal.Registry',
        member: 'Register',
        signature: 'sa{sv}',
        body: ['anyshot', {}],
      },
      { signal },
    );
    return 'anyshot';
  } catch (error) {
    // Older portals and AppImages without a .desktop file use the host identity.
    if (
      error instanceof DBusError &&
      error.dbusName &&
      (PORTAL_UNAVAILABLE.has(error.dbusName) ||
        error.dbusName === 'org.freedesktop.portal.Error.Failed')
    )
      return '';
    throw error;
  }
}

export async function requestScreenshot(signal: AbortSignal): Promise<string> {
  signal.throwIfAborted();
  const bus = sessionBus({ timeout: 5000 });
  // Socket errors can arrive while registering, before the Response listener exists.
  // The bus rejects outstanding calls on disconnect.
  bus.connection.on('error', () => {});
  let parent: BrowserWindow | undefined;
  try {
    const id = await registerDesktop(bus, signal);
    const choice = isGnome ? await screenshotPermission(bus, id, signal) : undefined;
    const mayPrompt = isGnome && choice !== 'yes' && choice !== 'no';
    if (mayPrompt && id && !BrowserWindow.getFocusedWindow()) {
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
  // A fast portal can send the unicast Response in the same read as the method reply.
  const messages = on(bus.connection, 'message', { signal, close: ['close'] });
  let handle: string | undefined;
  try {
    const token = `anyshot_${randomUUID().replaceAll('-', '')}`;
    const path = await bus.invoke<unknown>(
      {
        destination: DESKTOP,
        path: PATH,
        interface: 'org.freedesktop.portal.Screenshot',
        member: 'Screenshot',
        signature: 'sa{sv}',
        body: [
          windowId,
          { handle_token: new Variant('s', token), interactive: new Variant('b', false) },
        ],
      },
      { signal },
    );
    if (typeof path !== 'string' || !path.startsWith(`${PATH}/request/`)) {
      throw new Error('Invalid screenshot request handle');
    }
    handle = path;
    // The screenshot call may have activated the service. Only accept that owner's signal.
    const owner = await bus.getNameOwner(DESKTOP);
    for await (const [raw] of messages) {
      const message: Message = raw;
      if (
        message.type !== messageType.signal ||
        message.sender !== owner ||
        message.path !== handle ||
        message.interface !== REQUEST ||
        message.member !== 'Response'
      )
        continue;
      const [code, results] = message.body ?? [];
      if (code === 1) throw new DOMException('Screenshot cancelled', 'AbortError');
      if (
        code !== 0 ||
        !results ||
        typeof results !== 'object' ||
        !('uri' in results) ||
        typeof results.uri !== 'string'
      ) {
        throw new Error('Screenshot portal denied access or failed to take a screenshot');
      }
      return fileURLToPath(results.uri);
    }
    throw new Error('Screenshot portal disconnected');
  } finally {
    if (signal.aborted && handle) {
      // close() flushes pending writes before disconnecting.
      void bus
        .invoke({ destination: DESKTOP, path: handle, interface: REQUEST, member: 'Close' })
        .catch(() => {});
    }
    await messages.return?.();
  }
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
    if (error instanceof DBusError && error.dbusName && PORTAL_UNAVAILABLE.has(error.dbusName)) {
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
