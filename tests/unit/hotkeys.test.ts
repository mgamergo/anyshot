import { beforeEach, describe, expect, it, vi } from 'vitest';
import { DEFAULT_SETTINGS } from '../../src/shared/settings';

const registerMock = vi.fn<(accel: string, cb: () => void) => boolean>();
const unregisterAllMock = vi.fn();
const listen = vi.fn<typeof import('../../src/main/wayland-shortcuts').listenForShortcuts>();
vi.mock('../../src/main/wayland-shortcuts', () => ({ listenForShortcuts: listen }));
vi.mock('../../src/main/linux-session', () => ({ isGnome: true, isWayland: false }));
const notificationShowMock = vi.fn();
const notificationCtorMock = vi.fn(function (
  this: { show: typeof notificationShowMock },
  _opts: { title: string; body: string },
) {
  this.show = notificationShowMock;
});

vi.mock('electron', () => ({
  globalShortcut: {
    register: registerMock,
    unregisterAll: unregisterAllMock,
  },
  Notification: notificationCtorMock,
}));

const {
  formatHotkeyFailureNotification,
  getHotkeyReport,
  notifyHotkeyFailures,
  registerHotkeys,
  unregisterHotkeys,
} = await import('../../src/main/hotkeys');

describe('hotkeys', () => {
  beforeEach(() => {
    vi.clearAllMocks();
    registerMock.mockReturnValue(true);
    unregisterHotkeys();
  });

  it('registers configured accelerators and updates getHotkeyReport', () => {
    const report = registerHotkeys(DEFAULT_SETTINGS.hotkeys, () => {}, { portal: false });
    expect(report.failed).toEqual([]);
    expect(report.unconfirmed).toEqual([]);
    expect(report.registered).toEqual([
      'captureArea',
      'captureScreen',
      'captureOcr',
      'recordArea',
      'history',
    ]);
    expect(getHotkeyReport()).toEqual(report);
  });

  it('marks Wayland portal submissions as unconfirmed while still detecting conflicts', () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    try {
      const hotkeys = {
        ...DEFAULT_SETTINGS.hotkeys,
        captureArea: 'Ctrl+Shift+X',
        captureScreen: 'Shift+CommandOrControl+x',
      };
      const report = registerHotkeys(hotkeys, () => {}, { portal: true });
      expect(report.registered).toEqual([]);
      expect(report.unconfirmed).toEqual(['captureArea', 'captureOcr', 'recordArea', 'history']);
      expect(report.failed).toEqual([
        {
          action: 'captureScreen',
          accelerator: 'Shift+CommandOrControl+x',
          conflictWith: 'captureArea',
        },
      ]);
      expect(getHotkeyReport()).toEqual(report);
    } finally {
      warn.mockRestore();
    }
  });

  it('records globalShortcut.register failures and thrown errors', () => {
    registerMock.mockImplementation((accel) => {
      if (accel === 'Alt+Shift+X') return false;
      if (accel === 'Alt+Shift+F') throw new Error('boom');
      return true;
    });
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    try {
      const report = registerHotkeys(DEFAULT_SETTINGS.hotkeys, () => {}, { portal: false });
      expect(report.failed).toEqual([
        { action: 'captureArea', accelerator: 'Alt+Shift+X' },
        { action: 'captureScreen', accelerator: 'Alt+Shift+F' },
      ]);
      expect(report.registered).toEqual(['captureOcr', 'recordArea', 'history']);
      expect(getHotkeyReport()).toEqual(report);
      expect(warn).toHaveBeenCalledOnce();
    } finally {
      warn.mockRestore();
    }
  });

  it('records duplicate accelerators as conflicts without re-registering', () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    try {
      const hotkeys = {
        ...DEFAULT_SETTINGS.hotkeys,
        captureArea: 'Ctrl+Shift+X',
        captureScreen: 'Shift+CommandOrControl+x',
      };
      const report = registerHotkeys(hotkeys, () => {}, { portal: false });
      expect(report.registered).toContain('captureArea');
      expect(report.registered).not.toContain('captureScreen');
      expect(report.failed).toEqual([
        {
          action: 'captureScreen',
          accelerator: 'Shift+CommandOrControl+x',
          conflictWith: 'captureArea',
        },
      ]);
      expect(registerMock).toHaveBeenCalledTimes(4);
    } finally {
      warn.mockRestore();
    }
  });

  it('clears the latest report on unregisterHotkeys', () => {
    registerMock.mockReturnValue(false);
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    try {
      registerHotkeys(DEFAULT_SETTINGS.hotkeys, () => {});
      expect(getHotkeyReport().failed.length).toBeGreaterThan(0);
      unregisterHotkeys();
      expect(getHotkeyReport()).toEqual({ registered: [], unconfirmed: [], failed: [] });
    } finally {
      warn.mockRestore();
    }
  });

  it('updates the current XWayland report and drops late replies from older sessions', async () => {
    const publish = vi.fn();
    const run = vi.fn();
    const options = { xwayland: publish };
    const pending = registerHotkeys(DEFAULT_SETTINGS.hotkeys, run, options);
    expect(pending.unconfirmed).toContain('captureArea');
    await vi.waitFor(() => expect(listen).toHaveBeenCalledOnce());
    const first = listen.mock.calls[0];
    if (!first) throw new Error('missing first binding');
    const hotkeys = { ...DEFAULT_SETTINGS.hotkeys, captureArea: '' };
    registerHotkeys(hotkeys, run, options);
    expect(first[4].aborted).toBe(true);
    first[3](['captureArea']);
    expect(publish).not.toHaveBeenCalled();
    await vi.waitFor(() => expect(listen).toHaveBeenCalledTimes(2));
    const second = listen.mock.calls[1];
    if (!second) throw new Error('missing second binding');
    second[3](['history']);
    expect(getHotkeyReport().registered).toEqual(['history']);
    expect(getHotkeyReport().failed.map(({ action }) => action)).toEqual([
      'captureScreen',
      'captureOcr',
      'recordArea',
    ]);
    expect(registerMock).not.toHaveBeenCalled();
    unregisterHotkeys();
    expect(second[4].aborted).toBe(true);
  });

  it('falls back to unconfirmed X11 keys only if the portal is missing', async () => {
    listen.mockImplementationOnce(async (_hotkeys, _actions, _run, report) => report(undefined));
    const publish = vi.fn();
    registerHotkeys(DEFAULT_SETTINGS.hotkeys, () => {}, { xwayland: publish });
    await vi.waitFor(() => expect(publish).toHaveBeenCalledOnce());
    expect(registerMock).toHaveBeenCalledTimes(5);
    expect(getHotkeyReport().unconfirmed).toContain('captureScreen');
  });

  it('restores only approved, unchanged GNOME shortcuts after a cancelled edit', async () => {
    const opts = { xwayland: vi.fn() };
    const run = vi.fn();
    listen.mockImplementationOnce(async (_keys, _actions, _run, report) => {
      report(['captureArea', 'captureScreen', 'history']);
    });
    registerHotkeys(DEFAULT_SETTINGS.hotkeys, run, opts);
    await vi.waitFor(() => expect(opts.xwayland).toHaveBeenCalledOnce());
    listen.mockRejectedValueOnce(new Error('BindShortcuts denied access or failed'));
    listen.mockImplementationOnce(async (_keys, _actions, _run, report) => {
      report(['captureArea', 'captureScreen', 'history']);
    });
    registerHotkeys({ ...DEFAULT_SETTINGS.hotkeys, captureArea: 'Ctrl+N', history: '' }, run, opts);
    await vi.waitFor(() => expect(opts.xwayland).toHaveBeenCalledTimes(2));
    const previous = listen.mock.calls[0];
    const restored = listen.mock.calls[2];
    expect(restored?.slice(0, 2)).toEqual(previous?.slice(0, 2));
    expect(restored?.[1]).toContain('captureOcr');
    restored?.[2]('captureArea');
    restored?.[2]('captureScreen');
    restored?.[2]('history');
    expect(run).toHaveBeenCalledExactlyOnceWith('captureScreen');
    expect(getHotkeyReport().registered).toEqual(['captureScreen']);
    expect(getHotkeyReport().failed.map((failure) => failure.action)).toEqual([
      'captureArea',
      'captureOcr',
      'recordArea',
    ]);
  });

  it('formats and shows notifications for failed or conflicting shortcuts', () => {
    expect(formatHotkeyFailureNotification([])).toBeNull();
    notifyHotkeyFailures([]);
    expect(notificationCtorMock).not.toHaveBeenCalled();

    const singleFailure = formatHotkeyFailureNotification([
      { action: 'captureArea', accelerator: 'Alt+Shift+X' },
    ]);
    expect(singleFailure).toEqual({
      title: 'Shortcut unavailable',
      body: 'Capture area (Alt+Shift+X) could not be registered.',
    });

    const singleConflict = formatHotkeyFailureNotification([
      { action: 'captureScreen', accelerator: 'Alt+Shift+X', conflictWith: 'captureArea' },
    ]);
    expect(singleConflict).toEqual({
      title: 'Shortcut unavailable',
      body: 'Capture screen (Alt+Shift+X) conflicts with Capture area.',
    });

    const multiple = formatHotkeyFailureNotification([
      { action: 'captureArea', accelerator: 'Alt+Shift+X' },
      { action: 'captureScreen', accelerator: 'Alt+Shift+X', conflictWith: 'captureArea' },
    ]);
    expect(multiple).toEqual({
      title: 'Shortcuts unavailable',
      body: '2 shortcuts could not be registered: Capture area (Alt+Shift+X), Capture screen (Alt+Shift+X).',
    });

    notifyHotkeyFailures([{ action: 'captureArea', accelerator: 'Alt+Shift+X' }]);
    expect(notificationCtorMock).toHaveBeenCalledWith(singleFailure);
    expect(notificationShowMock).toHaveBeenCalledOnce();
  });
});
