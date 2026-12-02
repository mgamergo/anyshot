import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { setAppState } from '../../src/main/app-state';
import { DEFAULT_SETTINGS } from '../../src/shared/settings';

const { execFile, trays } = vi.hoisted(() => ({
  execFile: vi.fn(),
  trays: [] as { destroy: ReturnType<typeof vi.fn>; setToolTip: ReturnType<typeof vi.fn> }[],
}));

vi.mock('node:child_process', () => ({ execFile }));
vi.mock('electron', () => ({
  Menu: { buildFromTemplate: (template: unknown) => template },
  Tray: class {
    destroy = vi.fn();
    setContextMenu = vi.fn();
    setImage = vi.fn();
    setToolTip = vi.fn();

    constructor() {
      trays.push(this);
    }
  },
  nativeImage: { createFromPath: (path: string) => path },
}));
vi.mock('../../src/main/paths', () => ({ paths: { resources: '/resources' } }));

const { startTray, trayTemplate, updateTray } = await import('../../src/main/tray');

describe('tray menu', () => {
  it('has no Quick capture: capturing an area is already quick without instant preview', () => {
    const labels = trayTemplate(
      DEFAULT_SETTINGS,
      () => {},
      () => {},
    ).map((i) => i.label);
    expect(labels).not.toContain('Quick capture');
    expect(labels).toEqual(
      expect.arrayContaining([
        'Capture area',
        'Capture screen',
        'Capture last area',
        'Scroll capture',
      ]),
    );
  });
});

describe('tray menu while recording', () => {
  const labels = () =>
    trayTemplate(
      DEFAULT_SETTINGS,
      () => {},
      () => {},
    ).map((i) => i.label);

  it('offers Stop and Pause, then Resume once paused', () => {
    expect(labels()).not.toContain('Stop recording');
    setAppState({ recording: true });
    expect(labels().slice(0, 2)).toEqual(['Stop recording', 'Pause recording']);
    setAppState({ recordingPaused: true });
    expect(labels().slice(0, 2)).toEqual(['Stop recording', 'Resume recording']);
    setAppState({ recording: false, recordingPaused: false });
    expect(labels()).not.toContain('Resume recording');
  });
});

describe.skipIf(process.platform !== 'linux')('Linux tray watcher', () => {
  let owner: string | null;
  let stop: (() => void) | undefined;

  beforeEach(() => {
    vi.useFakeTimers();
    trays.length = 0;
    owner = null;
    execFile.mockReset().mockImplementation((_file, _args, _options, callback) => {
      if (owner) callback(null, `('${owner}',)\n`, '');
      else callback(new Error('no owner'), '', 'org.freedesktop.DBus.Error.NameHasNoOwner');
    });
  });

  afterEach(() => {
    stop?.();
    stop = undefined;
    setAppState({ recording: false, recordingPaused: false });
    vi.useRealTimers();
  });

  it('waits for a watcher and refreshes the current menu and icon when the owner changes', async () => {
    const refresh = vi.fn(() => updateTray([]));
    stop = startTray(refresh);
    await vi.advanceTimersByTimeAsync(1000);
    expect(trays).toHaveLength(0);
    expect(refresh).not.toHaveBeenCalled();

    owner = ':1.10';
    await vi.advanceTimersByTimeAsync(500);
    expect(trays).toHaveLength(1);
    expect(refresh).toHaveBeenCalledTimes(1);
    expect(trays[0]?.setToolTip).toHaveBeenLastCalledWith('anyshot');

    await vi.advanceTimersByTimeAsync(30_000);
    expect(refresh).toHaveBeenCalledTimes(1);
    owner = ':1.11'; // The watcher can restart between two polls.
    setAppState({ recording: true, recordingPaused: true });
    await vi.advanceTimersByTimeAsync(30_000);
    expect(trays).toHaveLength(2);
    expect(refresh).toHaveBeenCalledTimes(2);
    expect(trays[0]?.destroy).toHaveBeenCalledOnce();
    expect(trays[1]?.setToolTip).toHaveBeenLastCalledWith('anyshot — recording paused');
  });

  it('falls back after 60 seconds and rebuilds when a watcher starts later', async () => {
    stop = startTray(() => {});
    await vi.advanceTimersByTimeAsync(59_999);
    expect(trays).toHaveLength(0);
    await vi.advanceTimersByTimeAsync(1);
    expect(trays).toHaveLength(1);
    owner = ':1.10';
    await vi.advanceTimersByTimeAsync(30_000);
    expect(trays).toHaveLength(2);
    expect(trays[0]?.destroy).toHaveBeenCalledOnce();
  });

  it('tracks a late watcher through dbus-send when gdbus is missing', async () => {
    execFile.mockImplementation((file, _args, _options, callback) => {
      if (file === 'gdbus') {
        callback(Object.assign(new Error('gdbus not found'), { code: 'ENOENT' }), '', '');
      } else if (owner) {
        callback(null, `method return time=1.0\n   string "${owner}"\n`, '');
      } else {
        callback(new Error('no owner'), '', 'Error org.freedesktop.DBus.Error.NameHasNoOwner');
      }
    });
    stop = startTray(() => {});
    await vi.advanceTimersByTimeAsync(59_999);
    expect(trays).toHaveLength(0);
    await vi.advanceTimersByTimeAsync(1);
    expect(trays).toHaveLength(1);
    expect(execFile).toHaveBeenCalledWith(
      'dbus-send',
      expect.arrayContaining(['--session', 'string:org.kde.StatusNotifierWatcher']),
      expect.anything(),
      expect.any(Function),
    );

    owner = ':1.10';
    await vi.advanceTimersByTimeAsync(30_000);
    expect(trays).toHaveLength(2);
    expect(trays[0]?.destroy).toHaveBeenCalledOnce();
  });

  it('ignores ownership checks that complete after shutdown', async () => {
    execFile.mockReset();
    stop = startTray(() => {});
    const callback = execFile.mock.calls[0]?.[3];
    stop();
    stop = undefined;
    callback(null, "(':1.10',)", '');
    await vi.advanceTimersByTimeAsync(60_000);
    expect(trays).toHaveLength(0);
    expect(execFile).toHaveBeenCalledOnce();
  });
});
