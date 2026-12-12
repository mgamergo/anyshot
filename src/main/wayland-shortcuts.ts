import { on } from 'node:events';
import { type Message, messageType, Variant } from 'dbus-native';
import { HOTKEY_LABELS, type HotkeyAction, type Settings } from '../shared/settings';
import {
  connectPortal,
  DESKTOP,
  PORTAL_PATH,
  portalRequest,
  registerDesktop,
  unavailable,
} from './desktop-portal';

const SHORTCUTS = 'org.freedesktop.portal.GlobalShortcuts';
const SESSION = 'org.freedesktop.portal.Session';
const xdgNames: Record<string, string> = {
  CommandOrControl: 'CTRL',
  CmdOrCtrl: 'CTRL',
  Control: 'CTRL',
  Ctrl: 'CTRL',
  Alt: 'ALT',
  Shift: 'SHIFT',
  Super: 'LOGO',
  Meta: 'LOGO',
  Space: 'space',
  Backspace: 'BackSpace',
  Enter: 'Return',
  PageUp: 'Page_Up',
  PageDown: 'Page_Down',
  PrintScreen: 'Print',
  Plus: 'plus',
  Minus: 'minus',
  '=': 'equal',
  ',': 'comma',
  '.': 'period',
  '/': 'slash',
  ';': 'semicolon',
  "'": 'apostrophe',
  '[': 'bracketleft',
  ']': 'bracketright',
  '\\': 'backslash',
  '`': 'grave',
};

/** XDG triggers use XKB key names. A capital letter would imply an extra Shift. */
export function xdgTrigger(accelerator: string): string {
  return accelerator
    .split('+')
    .map((part) => xdgNames[part] ?? (part.length === 1 ? part.toLowerCase() : part))
    .join('+');
}

function shortcutState(shortcuts: unknown): Map<string, boolean> {
  if (!Array.isArray(shortcuts)) throw new Error('Invalid shortcut list');
  const state = new Map<string, boolean>();
  for (const entry of shortcuts) {
    if (!Array.isArray(entry) || typeof entry[0] !== 'string') continue;
    // Plasma returns an empty trigger and GNOME omits it for disabled actions.
    // Keep the ID so a disabled shortcut doesn't reopen the binding dialog.
    const details: { trigger_description?: string } | undefined = entry[1];
    state.set(entry[0], Boolean(details?.trigger_description));
  }
  return state;
}

/** Chromium's X11 listener only sees X11 keys. The compositor owns global keys
 * even when we use XWayland to position windows. Keep its session open until
 * settings change or the app quits. */
export async function listenForShortcuts(
  hotkeys: Settings['hotkeys'],
  actions: HotkeyAction[],
  run: (action: HotkeyAction) => void,
  report: (bound: HotkeyAction[] | undefined) => void,
  signal: AbortSignal,
): Promise<void> {
  signal.throwIfAborted();
  const bus = connectPortal();
  let session: string | undefined;
  try {
    await registerDesktop(bus, signal);
    const { session_handle: handle } = await portalRequest(bus, signal, {
      interface: SHORTCUTS,
      member: 'CreateSession',
      signature: 'a{sv}',
      options: { session_handle_token: new Variant('s', 'anyshot_global_shortcuts') },
    });
    if (typeof handle !== 'string' || !handle.startsWith(`${PORTAL_PATH}/session/`)) {
      throw new Error('Invalid global shortcut session');
    }
    session = handle;
    const owner = await bus.getNameOwner(DESKTOP);
    const bindings = new Map(
      actions.map((action) => [`${action}-${xdgTrigger(hotkeys[action])}`, action]),
    );
    const listed = await portalRequest(bus, signal, {
      interface: SHORTCUTS,
      member: 'ListShortcuts',
      signature: 'oa{sv}',
      args: [session],
    });
    let state = shortcutState(listed.shortcuts);
    if (state.size !== bindings.size || [...bindings.keys()].some((id) => !state.has(id))) {
      const shortcuts = [...bindings].map(([id, action]) => [
        id,
        {
          description: new Variant('s', HOTKEY_LABELS[action]),
          preferred_trigger: new Variant('s', xdgTrigger(hotkeys[action])),
        },
      ]);
      const result = await portalRequest(bus, signal, {
        interface: SHORTCUTS,
        member: 'BindShortcuts',
        signature: 'oa(sa{sv})sa{sv}',
        args: [session, shortcuts, ''],
      });
      state = shortcutState(result.shortcuts);
    }
    const publish = () =>
      report([...bindings].flatMap(([id, action]) => (state.get(id) ? [action] : [])));
    publish();
    // The portal sends these signals directly to the calling connection.
    for await (const [raw] of on(bus.connection, 'message', { signal, close: ['close'] })) {
      const message: Message = raw;
      if (message.type !== messageType.signal || message.sender !== owner) continue;
      if (message.path === session && message.interface === SESSION && message.member === 'Closed')
        break;
      if (
        message.path !== PORTAL_PATH ||
        message.interface !== SHORTCUTS ||
        message.body?.[0] !== session
      )
        continue;
      const value = message.body[1];
      if (message.member === 'ShortcutsChanged') {
        state = shortcutState(value);
        publish();
      } else if (message.member === 'Activated' && typeof value === 'string' && state.get(value)) {
        const action = bindings.get(value);
        if (action) run(action);
      }
    }
    report([]);
  } catch (error) {
    if (signal.aborted) return;
    if (unavailable(error)) report(undefined);
    else throw error;
  } finally {
    if (session) {
      void bus
        .invoke({ destination: DESKTOP, path: session, interface: SESSION, member: 'Close' })
        .catch(() => {});
    }
    await bus.close();
  }
}
