import type { Display } from 'electron';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

const { execFile, getSources, grabPortal } = vi.hoisted(() => ({
  execFile: vi.fn(),
  getSources: vi.fn(),
  grabPortal: vi.fn<typeof import('../../src/main/capture/portal').grabPortal>(),
}));

vi.mock('node:child_process', () => ({ execFile }));
vi.mock('node:fs', async (importOriginal) => ({
  ...(await importOriginal<typeof import('node:fs')>()),
  accessSync: vi.fn(),
}));
vi.mock('electron', () => ({ desktopCapturer: { getSources } }));
vi.mock('../../src/main/capture/portal', () => ({ grabPortal }));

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
    vi.stubEnv('NIRI_SOCKET', undefined);
    vi.stubEnv('ANYSHOT_CAPTURE_BACKEND', 'grim');
    vi.spyOn(console, 'warn').mockImplementation(() => {});
    execFile.mockReset().mockImplementation((_file, _args, { timeout }, callback) => {
      setTimeout(
        () => callback(new Error('grim timed out'), Buffer.alloc(0), Buffer.alloc(0)),
        timeout,
      );
    });
    getSources.mockReset();
    grabPortal.mockReset();
  });

  afterEach(() => {
    vi.restoreAllMocks();
    vi.unstubAllEnvs();
    vi.useRealTimers();
  });

  it('allows the old fallback when grim times out and the screenshot portal is missing', async () => {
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
    await vi.dynamicImportSettled();
    expect(grabPortal).toHaveBeenCalledOnce();
    await expect(grab).resolves.toEqual({
      width: 1,
      height: 1,
      rgba: new Uint8Array([3, 2, 1, 255]),
    });
  });

  it.each(['ubuntu:GNOME', 'KDE'])(
    'takes one still across all %s outputs without a picker',
    async (desktop) => {
      vi.stubEnv('XDG_CURRENT_DESKTOP', desktop);
      vi.stubEnv('ANYSHOT_CAPTURE_BACKEND', undefined);
      const { captureBackend, grabDisplays } = await import('../../src/main/capture/grab');
      const displays = [display, { ...display, id: 2, bounds: { ...display.bounds, x: 1 } }];
      const frames = displays.map(({ id }) => ({
        width: 1,
        height: 1,
        rgba: new Uint8Array([id, 0, 0, 255]),
      }));
      grabPortal.mockResolvedValue(frames);
      const beforeCapture = vi.fn(() => true);
      expect(captureBackend()).toBe('portal');
      await expect(grabDisplays(displays, undefined, beforeCapture)).resolves.toEqual(frames);
      expect(beforeCapture).toHaveBeenCalledExactlyOnceWith(60_000);
      expect(grabPortal).toHaveBeenCalledExactlyOnceWith(displays, expect.any(AbortSignal));
      expect(execFile).not.toHaveBeenCalled();
      expect(getSources).not.toHaveBeenCalled();
    },
  );

  it('does not open a screen-share picker after access was denied or cancelled', async () => {
    vi.stubEnv('ANYSHOT_CAPTURE_BACKEND', 'portal');
    const { grabDisplay } = await import('../../src/main/capture/grab');
    grabPortal.mockRejectedValue(new Error('Permission denied'));
    await expect(grabDisplay(display)).rejects.toThrow('Permission denied');
    expect(getSources).not.toHaveBeenCalled();
  });

  it.each(['ubuntu:GNOME', 'niri'])(
    'selects the stream before cropping on %s even if stills are denied',
    async (desktop) => {
      vi.stubEnv('XDG_CURRENT_DESKTOP', desktop);
      vi.stubEnv('ANYSHOT_CAPTURE_BACKEND', undefined);
      const { grabDisplay } = await import('../../src/main/capture/grab');
      grabPortal.mockRejectedValue(new Error('Permission denied'));
      getSources.mockResolvedValue([
        {
          display_id: '1',
          thumbnail: {
            getSize: () => ({ width: 1, height: 1 }),
            toBitmap: () => Buffer.from([1, 2, 3, 255]),
          },
        },
      ]);
      const result = await grabDisplay(display, undefined, undefined, { screenShare: true });
      expect([...result.rgba]).toEqual([3, 2, 1, 255]);
      expect(result.source?.display_id).toBe('1');
      expect(getSources).toHaveBeenCalledOnce();
      expect(grabPortal).not.toHaveBeenCalled();
      expect(execFile).not.toHaveBeenCalled();
    },
  );

  it('keeps working grim captures off both portals', async () => {
    const { grabDisplay } = await import('../../src/main/capture/grab');
    execFile.mockImplementationOnce((_file, _args, _opts, cb) =>
      cb(null, Buffer.from('P6\n1 1\n255\nabc'), Buffer.alloc(0)),
    );
    const frame = await grabDisplay(display);
    expect([...frame.rgba]).toEqual([97, 98, 99, 255]);
    expect(grabPortal).not.toHaveBeenCalled();
    expect(getSources).not.toHaveBeenCalled();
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
