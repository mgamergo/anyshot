import { type Message, messageType, Variant } from 'dbus-native';
import { afterEach, describe, expect, it, onTestFinished, vi } from 'vitest';
import { listenForShortcuts, xdgTrigger } from '../../src/main/wayland-shortcuts';
import { DEFAULT_SETTINGS } from '../../src/shared/settings';
import { startTestPortal } from './desktop-portal-fixture';

it('translates settings accelerators to XKB trigger names', () => {
  expect(xdgTrigger('Alt+Shift+X')).toBe('ALT+SHIFT+x');
  expect(xdgTrigger('Ctrl+PageUp')).toBe('CTRL+Page_Up');
  expect(xdgTrigger('CommandOrControl+Super+F12')).toBe('CTRL+LOGO+F12');
  expect(xdgTrigger('Meta+[')).toBe('LOGO+bracketleft');
  expect(xdgTrigger('PrintScreen')).toBe('Print');
});

describe.skipIf(process.platform !== 'linux')('Wayland global shortcuts', () => {
  afterEach(() => vi.unstubAllEnvs());

  async function fixture(saved: string[] = [], disabled?: string, omitTrigger = false) {
    const { desktop, root } = await startTestPortal();
    const session = `${root}/session/test/anyshot`;
    const api = 'org.freedesktop.portal.GlobalShortcuts';
    const area = 'captureArea-ALT+SHIFT+x';
    const full = 'captureScreen-ALT+SHIFT+f';
    const closed = vi.fn();
    const binds = vi.fn();
    let destination: string | undefined;
    const respond = (msg: Message, results: Record<string, Variant>) => {
      destination = msg.sender;
      const path = `${root}/request/test/r${msg.serial}`;
      desktop.connection.message({
        type: messageType.signal,
        serial: desktop.serial++,
        destination,
        path,
        interface: 'org.freedesktop.portal.Request',
        member: 'Response',
        signature: 'ua{sv}',
        body: [0, results],
      });
      return path;
    };
    const rows = (ids: string[], empty?: string) =>
      ids.map((id) => [
        id,
        omitTrigger && id === empty
          ? {}
          : { trigger_description: new Variant('s', id === empty ? '' : id) },
      ]);
    desktop.setMethodCallHandler(root, api, 'CreateSession', [
      (_options: unknown, msg: Message) =>
        respond(msg, { session_handle: new Variant('s', session) }),
      'o',
    ]);
    desktop.setMethodCallHandler(root, api, 'ListShortcuts', [
      (_handle: string, _options: unknown, msg: Message) =>
        respond(msg, { shortcuts: new Variant('a(sa{sv})', rows(saved, disabled)) }),
      'o',
    ]);
    desktop.setMethodCallHandler(root, api, 'BindShortcuts', [
      (handle: string, bindings: unknown, parent: string, _options: unknown, msg: Message) => {
        binds(handle, bindings, parent);
        return respond(msg, { shortcuts: new Variant('a(sa{sv})', rows([area])) });
      },
      'o',
    ]);
    desktop.setMethodCallHandler(session, 'org.freedesktop.portal.Session', 'Close', [closed, '']);
    const emit = (member: string, signature: string, body: unknown[]) =>
      desktop.connection.message({
        type: messageType.signal,
        serial: desktop.serial++,
        destination,
        path: root,
        interface: api,
        member,
        signature,
        body,
      });
    const activate = (id: string, handle = session) =>
      emit('Activated', 'osta{sv}', [handle, id, 0n, {}]);
    const change = (ids: string[]) => emit('ShortcutsChanged', 'oa(sa{sv})', [session, rows(ids)]);
    const run = vi.fn();
    const report = vi.fn();
    const controller = new AbortController();
    const listening = listenForShortcuts(
      DEFAULT_SETTINGS.hotkeys,
      ['captureArea', 'captureScreen'],
      run,
      report,
      controller.signal,
    );
    const stop = async () => {
      controller.abort();
      await listening;
    };
    onTestFinished(stop);
    await vi.waitFor(() => expect(report).toHaveBeenCalledOnce());
    return { area, full, session, closed, run, report, binds, activate, change, stop };
  }

  it('dispatches only bound ids from our open session and follows desktop changes', async () => {
    const { area, full, session, closed, run, report, binds, activate, change, stop } =
      await fixture();
    expect(binds).toHaveBeenCalledWith(
      session,
      [
        [area, { description: 'Capture area', preferred_trigger: 'ALT+SHIFT+x' }],
        [full, { description: 'Capture screen', preferred_trigger: 'ALT+SHIFT+f' }],
      ],
      '',
    );
    expect(report).toHaveBeenCalledWith(['captureArea']);
    activate(area, `${session}_other`);
    activate(full);
    activate(area);
    change([full]);
    activate(area);
    activate(full);
    await vi.waitFor(() => expect(run.mock.calls).toEqual([['captureArea'], ['captureScreen']]));
    expect(report).toHaveBeenLastCalledWith(['captureScreen']);
    await stop();
    await vi.waitFor(() => expect(closed).toHaveBeenCalledOnce());
  });

  it('reuses an existing set without opening a new binding dialog', async () => {
    const { report, binds } = await fixture([
      'captureArea-ALT+SHIFT+x',
      'captureScreen-ALT+SHIFT+f',
    ]);
    expect(binds).not.toHaveBeenCalled();
    expect(report).toHaveBeenCalledWith(['captureArea', 'captureScreen']);
  });

  it.each(['GNOME', 'Plasma'])(
    'respects a disabled %s trigger until the desktop assigns a key',
    async (desktop) => {
      const area = 'captureArea-ALT+SHIFT+x';
      const full = 'captureScreen-ALT+SHIFT+f';
      const { report, binds, change } = await fixture([area, full], area, desktop === 'GNOME');
      expect(binds).not.toHaveBeenCalled();
      expect(report).toHaveBeenCalledWith(['captureScreen']);
      change([area, full]);
      await vi.waitFor(() =>
        expect(report).toHaveBeenLastCalledWith(['captureArea', 'captureScreen']),
      );
    },
  );
});
