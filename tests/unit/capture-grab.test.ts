import type { Display } from 'electron';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

const { execFile, getSources } = vi.hoisted(() => ({
  execFile: vi.fn(),
  getSources: vi.fn(),
}));

vi.mock('node:child_process', () => ({ execFile }));
vi.mock('node:fs', async (importOriginal) => ({
  ...(await importOriginal<typeof import('node:fs')>()),
  accessSync: vi.fn(),
}));
vi.mock('electron', () => ({ desktopCapturer: { getSources } }));

const display = {
  id: 1,
  label: '',
  bounds: { x: 0, y: 0, width: 1, height: 1 },
  scaleFactor: 1,
} as Display;

describe.skipIf(process.platform !== 'linux')('Wayland display grabs', () => {
  beforeEach(() => {
    vi.resetModules();
    vi.useFakeTimers();
    vi.stubEnv('XDG_SESSION_TYPE', 'wayland');
    vi.stubEnv('ANYSHOT_CAPTURE_BACKEND', 'grim');
    vi.spyOn(console, 'warn').mockImplementation(() => {});
    execFile.mockReset().mockImplementation((_file, _args, { timeout }, callback) => {
      setTimeout(
        () => callback(new Error('grim timed out'), Buffer.alloc(0), Buffer.alloc(0)),
        timeout,
      );
    });
    getSources.mockReset();
  });

  afterEach(() => {
    vi.restoreAllMocks();
    vi.unstubAllEnvs();
    vi.useRealTimers();
  });

  it('tries the portal after grim times out', async () => {
    const { GRIM_TIMEOUT_MS, grabDisplay } = await import('../../src/main/capture/grab');
    getSources.mockResolvedValue([
      {
        display_id: String(display.id),
        thumbnail: {
          getSize: () => ({ width: 1, height: 1 }),
          toBitmap: () => Buffer.from([1, 2, 3, 255]),
        },
      },
    ]);
    const grab = grabDisplay(display);
    await vi.advanceTimersByTimeAsync(GRIM_TIMEOUT_MS - 1);
    expect(getSources).not.toHaveBeenCalled();
    await vi.advanceTimersByTimeAsync(1);
    await expect(grab).resolves.toEqual({
      width: 1,
      height: 1,
      rgba: new Uint8Array([3, 2, 1, 255]),
    });
  });

  it('rejects when Electron never returns screen sources', async () => {
    vi.stubEnv('ANYSHOT_CAPTURE_BACKEND', 'desktop-capturer');
    const { grabDisplay } = await import('../../src/main/capture/grab');
    getSources.mockReturnValue(new Promise(() => {}));
    const beforeCapture = vi.fn(() => true);
    const grab = expect(grabDisplay(display, undefined, beforeCapture)).rejects.toThrow(
      'Screen source selection timed out',
    );
    expect(beforeCapture).toHaveBeenCalledExactlyOnceWith(60_000);
    expect(getSources).toHaveBeenCalledOnce();
    await vi.advanceTimersByTimeAsync(60_000);
    await grab;
  });

  it('waits a bounded time for the old request and grabs fresh sources once it settles', async () => {
    vi.stubEnv('ANYSHOT_CAPTURE_BACKEND', 'desktop-capturer');
    const { DESKTOP_CAPTURE_WAIT_MS, grabDisplay } = await import('../../src/main/capture/grab');
    const thumbnail = {
      getSize: () => ({ width: 1, height: 1 }),
      toBitmap: vi.fn(() => Buffer.from([1, 2, 3, 255])),
    };
    const source = { display_id: String(display.id), thumbnail };
    let resolveOld = (_sources: unknown[]) => {};
    getSources
      .mockReturnValueOnce(new Promise((resolve) => (resolveOld = resolve)))
      .mockResolvedValueOnce([source]);

    const first = expect(grabDisplay(display)).rejects.toThrow('Screen source selection timed out');
    await vi.advanceTimersByTimeAsync(60_000);
    await first;

    const second = expect(grabDisplay(display)).rejects.toThrow('previous screen source request');
    await vi.advanceTimersByTimeAsync(DESKTOP_CAPTURE_WAIT_MS);
    await second;
    expect(getSources).toHaveBeenCalledOnce();

    const beforeCapture = vi.fn(() => true);
    const third = grabDisplay(display, undefined, beforeCapture);
    await vi.advanceTimersByTimeAsync(DESKTOP_CAPTURE_WAIT_MS - 1);
    expect(getSources).toHaveBeenCalledOnce();
    const staleBitmap = vi.fn();
    resolveOld([{ ...source, thumbnail: { ...thumbnail, toBitmap: staleBitmap } }]);
    await expect(third).resolves.toEqual({
      width: 1,
      height: 1,
      rgba: new Uint8Array([3, 2, 1, 255]),
    });
    expect(staleBitmap).not.toHaveBeenCalled();
    expect(getSources).toHaveBeenCalledTimes(2);
    expect(beforeCapture.mock.calls).toEqual([[DESKTOP_CAPTURE_WAIT_MS], [60_000]]);
  });
});
