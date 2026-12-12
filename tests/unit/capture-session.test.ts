import { EventEmitter } from 'node:events';
import type { DesktopCapturerSource } from 'electron';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { appState } from '../../src/main/app-state';
import {
  CAPTURE_TIMEOUT_MS,
  dropWarm,
  endCapture,
  FINISH_TIMEOUT_MS,
  isCapturing,
  prewarm,
  startCapture,
  WARM_IDLE_MS,
} from '../../src/main/capture/session';
import { type Frame, frameCount } from '../../src/main/frames';
import { registerIpc } from '../../src/main/ipc-handlers';
import type { OverlayInit } from '../../src/shared/ipc';

const { createWindow, send, grabDisplay, state, handlers, GRIM_TIMEOUT_MS } = vi.hoisted(() => ({
  createWindow: vi.fn(),
  send: vi.fn(),
  grabDisplay: vi.fn<typeof import('../../src/main/capture/grab').grabDisplay>(),
  state: {
    instantCapture: false,
    nextId: 1,
    displayCount: 1,
    xwayland: false,
    cursorX: 0,
    niri: false,
  },
  handlers: new Map<string, (req: unknown, ctx: { win: Overlay; kind?: 'overlay' }) => unknown>(),
  GRIM_TIMEOUT_MS: 10_000,
}));

const { startRecording, startScrollCapture } = vi.hoisted(() => ({
  startRecording: vi.fn(),
  startScrollCapture: vi.fn(),
}));
vi.mock('../../src/main/recording', () => ({ startRecording }));
vi.mock('../../src/main/scroll', () => ({ startScrollCapture }));

vi.mock('electron', () => {
  const display = { id: 1, scaleFactor: 1, bounds: { x: 0, y: 0, width: 1, height: 1 } };
  const second = { id: 2, scaleFactor: 1.1, bounds: { ...display.bounds, x: 1 } };
  return {
    app: { isPackaged: false, getAppPath: () => '.' },
    screen: {
      getCursorScreenPoint: () => ({ x: state.cursorX, y: 0 }),
      getDisplayNearestPoint: ({ x }: { x: number }) => (x === 1 ? second : display),
      getAllDisplays: () => (state.displayCount === 1 ? [display] : [display, second]),
    },
  };
});
vi.mock('../../src/main/linux-session', () => ({
  isPlasma: false,
  get isGnomeOrPlasma() {
    return state.xwayland;
  },
  get isWayland() {
    return state.xwayland || state.niri;
  },
}));
vi.mock('../../src/main/capture/grab', () => ({
  grabDisplay,
  grabDisplays: undefined,
  GRIM_TIMEOUT_MS,
}));
vi.mock('../../src/main/capture/niri', () => ({
  get isNiri() {
    return state.niri;
  },
  focusedDisplay: async () => undefined,
}));
const windowsOf = vi.hoisted(() => vi.fn<() => Overlay[]>(() => []));
vi.mock('../../src/main/windows', () => ({ createWindow, send, windowsOf }));
vi.mock('../../src/main/ipc', () => ({
  handle: (channel: string, fn: (req: unknown, ctx: { win: Overlay }) => unknown) => {
    handlers.set(channel, fn);
  },
}));
vi.mock('../../src/main/settings-store', () => ({
  getSettings: () => ({ capture: { instantCapture: state.instantCapture, instantPreview: false } }),
  onSettingsChanged: () => {},
}));
vi.mock('../../src/main/test-hooks', () => ({ recordTiming: () => {} }));

class Overlay extends EventEmitter {
  webContents = Object.assign(new EventEmitter(), { id: state.nextId++ });
  isDestroyed = () => this.closed;
  setAlwaysOnTop = vi.fn();
  setVisibleOnAllWorkspaces = vi.fn();
  setBounds = vi.fn();
  setFullScreen = vi.fn();
  isFullScreen = () => false;
  visible = false;
  isVisible = () => this.visible;
  show = vi.fn(() => {
    this.visible = true;
  });
  hide = vi.fn(() => {
    this.visible = false;
  });
  focus = vi.fn();
  closed = false;

  destroy(): void {
    if (this.closed) return;
    this.closed = true;
    this.emit('closed');
  }
}

const frame: Frame = { width: 1, height: 1, rgba: new Uint8Array(4) };

async function paint(win: Overlay, frameId?: string): Promise<string> {
  const initialize = handlers.get('overlay:init');
  if (!initialize) throw new Error('Expected overlay init handler');
  const id = frameId ?? ((await initialize(undefined, { win })) as OverlayInit).frameId;
  handlers.get('overlay:painted')?.({ frameId: id, metrics: {}, sentEpochMs: 0 }, { win });
  return id;
}

beforeEach(() => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout', 'performance'] });
  state.instantCapture = false;
  state.nextId = 1;
  state.displayCount = 1;
  state.xwayland = false;
  state.niri = false;
  state.cursorX = 0;
  createWindow.mockReset().mockImplementation(() => new Overlay());
  send.mockReset();
  grabDisplay.mockReset().mockResolvedValue(frame);
});

afterEach(() => {
  endCapture();
  dropWarm();
  appState.delaySeconds = 0;
  vi.restoreAllMocks();
  vi.useRealTimers();
});

describe('capture sessions', () => {
  it.skipIf(process.platform !== 'linux')(
    'waits for a hidden niri preview to fade before calling grim',
    async () => {
      state.niri = true;
      const preview = new Overlay();
      preview.show();
      windowsOf.mockReturnValueOnce([preview]);
      const capture = startCapture('screen');
      expect(preview.hide).toHaveBeenCalledOnce();
      await vi.advanceTimersByTimeAsync(150);
      expect(grabDisplay).not.toHaveBeenCalled();
      await vi.advanceTimersByTimeAsync(50);
      await capture;
      expect(grabDisplay).toHaveBeenCalledOnce();
    },
  );

  it('only grabs the monitor under the pointer for an immediate full-screen capture', async () => {
    state.displayCount = 2;
    state.cursorX = 1;
    await startCapture('screen');
    expect(grabDisplay).toHaveBeenCalledOnce();
    expect(grabDisplay.mock.calls[0]?.[0].id).toBe(2);
    expect(createWindow).toHaveBeenCalledOnce();
  });

  it.each(['record', 'gif', 'scroll'] as const)(
    'uses the same Wayland display for the %s selector and the stream',
    async (mode) => {
      state.displayCount = 2;
      state.xwayland = true;
      const source = { display_id: '2' } as DesktopCapturerSource;
      grabDisplay.mockResolvedValueOnce({ ...frame, source });
      await startCapture(mode);
      expect(grabDisplay).toHaveBeenCalledOnce();
      expect(grabDisplay.mock.calls[0]?.[3]?.screenShare).toBe(true);
      const win = createWindow.mock.results[0]?.value as Overlay;
      expect(win.setBounds).toHaveBeenCalledWith(expect.objectContaining({ x: 1 }));
      const rect = { x: 0, y: 0, width: 1, height: 1 };
      const gif = mode === 'gif';
      const display = expect.objectContaining({ id: 2 });
      if (mode === 'scroll') {
        await handlers.get('capture:scroll')?.({ rect, gif }, { win });
        expect(startScrollCapture).toHaveBeenCalledWith(display, rect, source);
      } else {
        await handlers.get('capture:record')?.({ rect, gif }, { win });
        expect(startRecording).toHaveBeenCalledWith(display, rect, gif, undefined, source);
      }
      expect(isCapturing()).toBe(false);
    },
  );

  it('waits for XWayland to update a stale pointer before committing a single screen', async () => {
    state.displayCount = 2;
    state.xwayland = true;
    await startCapture('screen');
    const [first, second] = createWindow.mock.results.map(({ value }) => value as Overlay);
    if (!first || !second) throw new Error('Expected one overlay per display');
    for (const win of [first, second]) {
      const init = await handlers.get('overlay:init')?.(undefined, { win });
      expect(init).toMatchObject({ selectAll: false });
    }
    await paint(first);
    await vi.advanceTimersByTimeAsync(500);
    expect(send).not.toHaveBeenCalled();
    const frameId = await paint(second);
    state.cursorX = 1;
    await vi.advanceTimersByTimeAsync(500);
    expect(send).toHaveBeenCalledExactlyOnceWith(second, 'overlay:capture-screen', frameId);
    expect(second.focus).toHaveBeenCalled();
  });

  it('starts one session for overlapping delayed requests', async () => {
    appState.delaySeconds = 1;
    const requests = Promise.all([startCapture('area'), startCapture('area')]);
    await vi.advanceTimersByTimeAsync(1000);
    await requests;
    expect(createWindow).toHaveBeenCalledTimes(1);
    endCapture();
    expect(isCapturing()).toBe(false);
    expect(frameCount()).toBe(0);
  });

  it('discards a display grab that resolves after cancellation', async () => {
    let resolveGrab: (frame: Frame) => void = () => {};
    const grab = new Promise<Frame>((resolve) => {
      resolveGrab = resolve;
    });
    grabDisplay.mockReturnValue(grab);
    const started = startCapture('area');
    expect(isCapturing()).toBe(true);
    const signal = grabDisplay.mock.calls[0]?.[3]?.signal;
    expect(signal?.aborted).toBe(false);
    endCapture();
    expect(signal?.aborted).toBe(true);
    resolveGrab(frame);
    await started;
    expect(isCapturing()).toBe(false);
    expect(frameCount()).toBe(0);
  });

  it('destroys the overlay on endCapture and skips warm pool when instantCapture is false', async () => {
    state.instantCapture = false;
    prewarm();
    expect(createWindow).not.toHaveBeenCalled();

    await startCapture('area');
    expect(createWindow).toHaveBeenCalledTimes(1);
    const firstWin = createWindow.mock.results[0]?.value as Overlay;
    await paint(firstWin);

    endCapture();
    expect(firstWin.isDestroyed()).toBe(true);
    expect(send).not.toHaveBeenCalledWith(firstWin, 'overlay:standby', undefined);

    await vi.advanceTimersByTimeAsync(1000);
    expect(createWindow).toHaveBeenCalledTimes(1);

    await startCapture('area');
    expect(createWindow).toHaveBeenCalledTimes(2);
  });

  it('reuses warm overlays on instantCapture and auto-unloads after 30s idle', async () => {
    state.instantCapture = true;
    await startCapture('area');
    expect(createWindow).toHaveBeenCalledTimes(1);
    const win = createWindow.mock.results[0]?.value as Overlay;

    await paint(win);
    endCapture();
    expect(win.isDestroyed()).toBe(false);
    expect(win.hide).toHaveBeenCalledTimes(1);
    expect(send).toHaveBeenCalledWith(win, 'overlay:standby', undefined);

    // Immediate repeat capture reuses the standby overlay instead of creating a new window.
    await startCapture('area');
    expect(createWindow).toHaveBeenCalledTimes(1);
    expect(send).toHaveBeenCalledWith(
      win,
      'overlay:reset',
      expect.objectContaining({ warm: true }),
    );

    // Returning to standby starts the 30s idle auto-unload timer.
    await paint(win);
    endCapture();
    await vi.advanceTimersByTimeAsync(WARM_IDLE_MS - 1);
    expect(win.isDestroyed()).toBe(false);

    await vi.advanceTimersByTimeAsync(1);
    expect(win.isDestroyed()).toBe(true);

    // Next capture after idle unload creates a fresh overlay.
    await startCapture('area');
    expect(createWindow).toHaveBeenCalledTimes(2);
  });

  it('unloads prewarmed overlays after 30s idle and cancels the timer on startCapture', async () => {
    state.instantCapture = true;
    prewarm();
    expect(createWindow).toHaveBeenCalledTimes(1);
    const prewarmed = createWindow.mock.results[0]?.value as Overlay;

    // A visible capture can outlive the warm idle timer and the opening watchdog.
    await vi.advanceTimersByTimeAsync(20_000);
    await startCapture('area');
    expect(createWindow).toHaveBeenCalledTimes(1);
    await paint(prewarmed);
    await vi.advanceTimersByTimeAsync(15_000);
    expect(prewarmed.isDestroyed()).toBe(false);

    // Ending the capture restarts the 30s idle window from scratch.
    endCapture();
    await vi.advanceTimersByTimeAsync(WARM_IDLE_MS - 1);
    expect(prewarmed.isDestroyed()).toBe(false);
    await vi.advanceTimersByTimeAsync(1);
    expect(prewarmed.isDestroyed()).toBe(true);
  });

  it('ends the session when a standby capture fails to grab', async () => {
    state.instantCapture = true;
    await startCapture('area');
    const win = createWindow.mock.results[0]?.value as Overlay;
    await paint(win);
    endCapture();

    grabDisplay.mockRejectedValueOnce(new Error('grab failed'));
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    await startCapture('area');
    expect(isCapturing()).toBe(false);
    expect(win.isDestroyed()).toBe(true);
    expect(warn).toHaveBeenCalledWith(
      expect.stringContaining('could not reset'),
      expect.any(Error),
    );
    expect(send).not.toHaveBeenCalledWith(win, 'overlay:reset', expect.anything());
  });

  it('destroys an active overlay and ends the session on render-process-gone', async () => {
    state.instantCapture = true;
    await startCapture('area');
    const win = createWindow.mock.results[0]?.value as Overlay;
    expect(isCapturing()).toBe(true);

    win.webContents.emit('render-process-gone');
    expect(win.isDestroyed()).toBe(true);
    expect(isCapturing()).toBe(false);
  });

  it('recycles overlays even when overlay:painted arrives after overlay:hide', async () => {
    state.instantCapture = true;
    await startCapture('screen');
    const win = createWindow.mock.results[0]?.value as Overlay;

    handlers.get('overlay:hide')?.({ id: 1 }, { win });
    await paint(win);
    expect(win.show).not.toHaveBeenCalled();

    endCapture();
    expect(win.isDestroyed()).toBe(false);
    expect(send).toHaveBeenCalledWith(win, 'overlay:standby', undefined);
  });

  it('destroys the whole session when only one display becomes visible', async () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    state.instantCapture = true;
    state.displayCount = 2;
    await startCapture('area');
    const [first, second] = createWindow.mock.results.map(({ value }) => value as Overlay);
    if (!first || !second) throw new Error('Expected one overlay per display');
    await paint(second);
    await startCapture('area');
    expect(first.focus).not.toHaveBeenCalled();
    expect(second.focus).toHaveBeenCalled();

    await vi.advanceTimersByTimeAsync(CAPTURE_TIMEOUT_MS);
    expect(isCapturing()).toBe(false);
    expect(first.isDestroyed()).toBe(true);
    expect(second.isDestroyed()).toBe(true);
    expect(frameCount()).toBe(0);
    expect(send).not.toHaveBeenCalledWith(second, 'overlay:standby', undefined);
    expect(warn).toHaveBeenCalledWith(expect.stringContaining('overlays did not become visible'));
  });

  it('recovers a warm reset that misses its paint deadline and allows a new capture', async () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    state.instantCapture = true;
    await startCapture('area');
    const old = createWindow.mock.results[0]?.value as Overlay;
    await paint(old);
    endCapture();
    await startCapture('area');
    expect(createWindow).toHaveBeenCalledTimes(1);
    send.mockClear();

    await startCapture('area');
    expect(old.isDestroyed()).toBe(false);
    expect(createWindow).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(CAPTURE_TIMEOUT_MS);
    await startCapture('area');
    expect(old.isDestroyed()).toBe(true);
    expect(send).not.toHaveBeenCalledWith(old, 'overlay:standby', undefined);
    expect(createWindow).toHaveBeenCalledTimes(2);
    handlers.get('overlay:cancel')?.(undefined, { win: old });
    expect(isCapturing()).toBe(true);
    expect(frameCount()).toBe(1);
    expect(warn).toHaveBeenCalledWith(expect.stringContaining('overlays did not become visible'));
  });

  it('ignores a late paint acknowledgment from a previous capture on the same warm overlay', async () => {
    state.instantCapture = true;
    await startCapture('area');
    const win = createWindow.mock.results[0]?.value as Overlay;
    const oldFrame = await paint(win);
    endCapture();
    await startCapture('area');

    expect(createWindow).toHaveBeenCalledTimes(1);
    await paint(win, oldFrame);
    expect(win.isVisible()).toBe(false);
    expect(await paint(win)).not.toBe(oldFrame);
    expect(win.isVisible()).toBe(true);
  });

  it('keeps a slow export active past the opening deadline and restores it on timeout', async () => {
    registerIpc();
    state.instantCapture = true;
    await startCapture('area');
    const win = createWindow.mock.results[0]?.value as Overlay;
    const frameId = await paint(win);
    const hide = handlers.get('overlay:hide');
    expect(hide?.({ id: 1 }, { win })).toBe(true);
    const nextCaptures = Promise.all([startCapture('area'), startCapture('area')]);
    await vi.advanceTimersByTimeAsync(CAPTURE_TIMEOUT_MS);
    expect(win.isVisible()).toBe(false);
    expect(win.isDestroyed()).toBe(false);
    expect(frameCount()).toBe(1);
    expect(hide?.({ id: 9 }, { win })).toBe(false);
    expect(createWindow).toHaveBeenCalledTimes(1);

    await vi.advanceTimersByTimeAsync(FINISH_TIMEOUT_MS - CAPTURE_TIMEOUT_MS);
    await nextCaptures;
    expect(isCapturing()).toBe(true);
    expect(win.isVisible()).toBe(true);
    expect(frameCount()).toBe(1);
    expect(win.focus).toHaveBeenCalledTimes(2);
    expect(send).toHaveBeenCalledExactlyOnceWith(win, 'overlay:finish-failed', {
      id: 1,
      message: 'Image export timed out. Try again.',
    });
    expect(createWindow).toHaveBeenCalledTimes(1);

    expect(hide?.({ id: 2 }, { win })).toBe(true);
    // An old response still in transit must not deliver or close the new attempt.
    const deliver = handlers.get('capture:deliver');
    expect(await deliver?.({ finishId: 1 }, { win, kind: 'overlay' })).toEqual({ ok: false });
    const raw = handlers.get('capture:deliver-raw');
    expect(await raw?.({ frameId, finishId: 1 }, { win })).toEqual({ ok: false });
    expect(win.isVisible()).toBe(false);
    expect(frameCount()).toBe(1);
    handlers.get('overlay:finish-failed')?.({ id: 2 }, { win });
    expect(win.isVisible()).toBe(true);
    expect(send).toHaveBeenLastCalledWith(win, 'overlay:finish-failed', {
      id: 2,
      message: 'Could not export the image. Try again.',
    });
  });

  it('recovers even when the display grab never settles', async () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    grabDisplay.mockReturnValue(new Promise(() => {}));
    const started = startCapture('area');

    await vi.advanceTimersByTimeAsync(GRIM_TIMEOUT_MS + CAPTURE_TIMEOUT_MS);
    await started;
    expect(isCapturing()).toBe(false);
    expect(warn).toHaveBeenCalledWith(expect.stringContaining('display grab did not finish'));
  });

  it('keeps the capture active through a grim timeout and the fallback picker', async () => {
    let resolveGrab = (_frame: Frame) => {};
    const fallbackStarted = vi.fn();
    grabDisplay.mockImplementation(async (_display, _perf, beforeCapture) => {
      await new Promise((resolve) => setTimeout(resolve, GRIM_TIMEOUT_MS));
      const allowed = beforeCapture?.(60_000);
      fallbackStarted(allowed);
      if (!allowed) throw new Error('Capture ended');
      return new Promise((resolve) => {
        resolveGrab = resolve;
      });
    });
    const started = startCapture('area');
    await vi.advanceTimersByTimeAsync(CAPTURE_TIMEOUT_MS + 1);
    await startCapture('area');
    expect(grabDisplay).toHaveBeenCalledOnce();

    await vi.advanceTimersByTimeAsync(30_000);
    expect(fallbackStarted).toHaveBeenCalledExactlyOnceWith(true);
    await startCapture('area');
    expect(createWindow).toHaveBeenCalledOnce();
    expect(isCapturing()).toBe(true);

    resolveGrab(frame);
    await started;
    await vi.advanceTimersByTimeAsync(CAPTURE_TIMEOUT_MS - 1);
    const win = createWindow.mock.results[0]?.value as Overlay;
    await paint(win);
    expect(win.isVisible()).toBe(true);
  });

  it('ends the session immediately when raw delivery fails during crop', async () => {
    registerIpc();
    grabDisplay.mockResolvedValueOnce({ ...frame, rgba: new Uint8Array(0) });
    await startCapture('area');
    const win = createWindow.mock.results[0]?.value as Overlay;
    const init = (await handlers.get('overlay:init')?.(undefined, { win })) as OverlayInit;
    handlers.get('overlay:hide')?.({ id: 1 }, { win });

    const deliver = handlers.get('capture:deliver-raw');
    if (!deliver) throw new Error('Expected raw delivery handler');
    await expect(
      deliver({ action: 'quick', finishId: 1, frameId: init.frameId, crop: init.bounds }, { win }),
    ).rejects.toThrow('RGBA buffer too small');
    expect(isCapturing()).toBe(false);
    expect(win.isDestroyed()).toBe(true);
    expect(frameCount()).toBe(0);
  });
});
