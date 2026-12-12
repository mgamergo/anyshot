import { type BrowserWindow, type DesktopCapturerSource, type Display, screen } from 'electron';
import type { Rect } from '../../shared/geometry';
import type { CaptureMode, OverlayInit } from '../../shared/ipc';
import { epochMs, type PerfMetrics, roundMs } from '../../shared/perf';
import { appState } from '../app-state';
import { putFrame, releaseFrame } from '../frames';
import { handle } from '../ipc';
import { isGnomeOrPlasma, isPlasma, isWayland } from '../linux-session';
import { logPerf } from '../perf';
import { getSettings } from '../settings-store';
import { SYSTEM_AUDIO_AVAILABLE } from '../system-audio';
import { recordTiming } from '../test-hooks';
import { createWindow, send, windowsOf } from '../windows';
import { GRIM_TIMEOUT_MS, type GrabbedFrame, grabDisplay, grabDisplays } from './grab';
import { sharedDisplay } from './match';
import { focusedDisplay, isNiri, overlayTitle, placeOverlay } from './niri';

interface OverlayState {
  win: BrowserWindow;
  display: Display;
  init: Promise<OverlayInit>;
  frameId: string | null;
  perf: PerfMetrics;
  isWarm: boolean;
  /** Acknowledgment that this capture's frame was painted, including after a warm reset. */
  painted: boolean;
}

interface Session {
  mode: CaptureMode;
  startedAt: number;
  hotkeyAt: number;
  overlays: Map<number, OverlayState>;
  /** The display the user is on; its overlay gets keyboard focus. */
  cursorId: number;
  source?: DesktopCapturerSource;
  chooseScreenOnShow?: boolean;
  shown: boolean;
  /** Overlays are hidden while this attempt encodes the result. */
  finishing?: {
    win: BrowserWindow;
    id: number;
    settled: Promise<void>;
    settle: () => void;
  };
  watchdog?: ReturnType<typeof setTimeout>;
  deadline?: number;
  controller: AbortController;
  ended: Promise<void>;
  end: () => void;
}

let session: Session | null = null;
let delaying = false;
let quitting = false;
let lastArea: { displayId: number; rect: Rect } | null = null;
let lastOverlayClosed = -Infinity;

const isLinux = process.platform === 'linux';
const WINDOW_FADE_MS = 200;
export const CAPTURE_TIMEOUT_MS = 5000;
export const FINISH_TIMEOUT_MS = 120_000;
export const WARM_IDLE_MS = 30_000;

export function isCapturing(): boolean {
  return session !== null;
}

export function whenCaptureEnds(): Promise<void> | undefined {
  return session?.ended;
}

/** Starts a capture: freezes every display and shows one overlay per display. */
export async function startCapture(
  mode: CaptureMode,
  triggeredAt = performance.now(),
): Promise<void> {
  const hotkeyToStart = roundMs(performance.now() - triggeredAt);
  if (session?.finishing) {
    // A hotkey pressed while the previous capture is still being delivered starts a new one after it.
    await session.finishing.settled;
    // The export may have recovered, or another waiting caller may have started a capture.
    if (session) return;
  }
  if (quitting) return;
  if (session) {
    const visible = [...session.overlays.values()].find(({ win }) => overlayIsVisible(win));
    if (visible) {
      visible.win.focus();
      return;
    }
    if (session.deadline !== undefined && performance.now() < session.deadline) return;
    recoverCapture(session, 'a new capture was requested while all overlays were hidden');
  }
  const delay = appState.delaySeconds;
  if (delaying) return;
  clearWarmIdleTimer();
  if (prewarmTimer) {
    clearTimeout(prewarmTimer);
    prewarmTimer = null;
  }
  if (delay > 0 && mode !== 'last') {
    delaying = true;
    await new Promise((resolve) => setTimeout(resolve, delay * 1000));
    delaying = false;
    if (session || quitting) return;
  }

  const startedAt = performance.now();
  const hotkeyAt = delay > 0 && mode !== 'last' ? startedAt : triggeredAt;
  let end = () => {};
  const ended = new Promise<void>((resolve) => {
    end = resolve;
  });
  // The display under the pointer goes first so its overlay appears soonest.
  const lookupT0 = performance.now();
  let cursor = screen.getDisplayNearestPoint(screen.getCursorScreenPoint());
  const current: Session = {
    mode,
    startedAt,
    hotkeyAt,
    overlays: new Map(),
    cursorId: cursor.id,
    shown: false,
    controller: new AbortController(),
    ended,
    end,
  };
  session = current;
  const watchOpening = () =>
    watchCapture(current, CAPTURE_TIMEOUT_MS, 'overlays did not become visible');
  watchOpening();
  if (isLinux) {
    const previews = windowsOf('floating').filter((win) => win.isVisible());
    for (const preview of previews) {
      // KWin keeps drawing a fading copy of the window long after hide() returns.
      if (isPlasma) preview.setOpacity(0);
      preview.hide();
    }
    // A rapid retry can capture the closing animation even after the overlay
    // has been destroyed. Wait only for the remainder of that transition.
    const remaining =
      isGnomeOrPlasma || isNiri ? lastOverlayClosed + WINDOW_FADE_MS - performance.now() : 0;
    // niri animates a snapshot of the hidden preview, which grim also sees.
    const previewDelay = isNiri ? WINDOW_FADE_MS : 50;
    const settle = Math.max(previews.length ? previewDelay : 0, remaining);
    if (settle > 0) {
      await new Promise((resolve) => setTimeout(resolve, settle));
      if (session !== current) return;
    }
  }
  if (isNiri) {
    cursor = (await focusedDisplay()) ?? cursor;
    if (session !== current) return;
    current.cursorId = cursor.id;
  }

  const displays = [cursor, ...screen.getAllDisplays().filter((d) => d.id !== cursor.id)];
  const displayLookupMs = roundMs(performance.now() - lookupT0);
  const immediateScreen = mode === 'screen' && !getSettings().capture.instantPreview;
  // XWayland's pointer can still be over the last X11 client until our overlays map.
  current.chooseScreenOnShow = immediateScreen && isGnomeOrPlasma && displays.length > 1;
  const screenShare = mode === 'record' || mode === 'gif' || mode === 'scroll';
  const single = screenShare || (immediateScreen && !current.chooseScreenOnShow);
  const targets = single ? [cursor] : displays;
  const instantCapture = getSettings().capture.instantCapture;

  // Kick off all display grabs concurrently BEFORE window lookup/creation so they overlap
  // and no newly shown overlay can ever land in another display's grab.
  const grabPerfs: PerfMetrics[] = targets.map(() => ({}));
  watchCapture(current, GRIM_TIMEOUT_MS + CAPTURE_TIMEOUT_MS, 'display grab did not finish');
  const beforeDesktopCapture = (timeoutMs: number) => {
    if (
      session !== current ||
      current.finishing ||
      (current.deadline !== undefined && performance.now() >= current.deadline)
    )
      return false;
    // Each display gets its own bounded fallback, including time for a Wayland picker.
    watchCapture(current, timeoutMs + CAPTURE_TIMEOUT_MS, 'display grab did not finish');
    return true;
  };
  let grabPromises: Promise<GrabbedFrame>[];
  const grabOptions = { signal: current.controller.signal, screenShare };
  if (targets.length > 1 && typeof grabDisplays === 'function') {
    const allGrabs = grabDisplays(targets, grabPerfs, beforeDesktopCapture, grabOptions);
    grabPromises = targets.map((_, idx) =>
      allGrabs.then((frames) => {
        const frame = frames[idx];
        if (!frame) throw new Error(`Missing grabbed frame for display index ${idx}`);
        return frame;
      }),
    );
  } else {
    grabPromises = targets.map((display, idx) =>
      grabDisplay(display, grabPerfs[idx], beforeDesktopCapture, grabOptions),
    );
  }

  // The user can pick a different screen from the pointer's. Wait for the
  // selection before claiming a warm window, which is tied to its output.
  if (screenShare && isWayland) {
    try {
      const frame = await Promise.race([grabPromises[0], current.ended]);
      if (session !== current || !frame) return;
      if (frame.source) {
        current.source = frame.source;
        cursor = sharedDisplay(displays, frame.source.display_id, frame) ?? cursor;
        current.cursorId = cursor.id;
        targets[0] = cursor;
      }
    } catch (error) {
      recoverCapture(current, 'could not select a screen to share', error);
      return;
    }
  }

  const targetIds = new Set(targets.map((d) => d.id));
  for (let i = 0; i < targets.length; i++) {
    const display = targets[i];
    const grab = grabPromises[i];
    const grabPerf = grabPerfs[i];
    if (!display || !grab || !grabPerf) continue;
    const winT0 = performance.now();
    const reused = takeWarm(display, targetIds);
    const win = reused?.win ?? createOverlayWindow(display);
    const windowReadyMs = roundMs(performance.now() - winT0);
    const isStandby = reused?.phase === 'standby';
    const statePerf: PerfMetrics = {
      hotkey_to_startCapture: hotkeyToStart,
      display_lookup: displayLookupMs,
      window_ready: windowReadyMs,
    };
    const state: OverlayState = {
      win,
      display,
      frameId: null,
      perf: statePerf,
      isWarm: Boolean(reused),
      painted: false,
      init: grab.then((frame) => {
        if (session !== current || win.isDestroyed()) throw new Error('Capture ended');
        const frameT0 = performance.now();
        const frameId = putFrame(frame);
        state.frameId = frameId;
        statePerf.putFrame = roundMs(performance.now() - frameT0);
        const initT0 = performance.now();
        const init = buildInit(
          mode,
          display,
          frameId,
          frame,
          display.id === cursor.id && !current.chooseScreenOnShow,
          instantCapture,
        );
        statePerf.buildInit = roundMs(performance.now() - initT0);
        Object.assign(statePerf, grabPerf);
        statePerf.init_ready = roundMs(performance.now() - startedAt);
        return init;
      }),
    };
    const contentsId = win.webContents.id;
    current.overlays.set(contentsId, state);
    if (isStandby) {
      // Recycled overlay is already booted and listening for `overlay:reset`.
      void state.init
        .then((init) => {
          if (session === current && !win.isDestroyed()) send(win, 'overlay:reset', init);
        })
        .catch((error) => recoverCapture(current, 'could not reset warm overlay', error));
    } else {
      // The renderer may never get far enough to invoke overlay:init.
      void state.init.catch((error) =>
        recoverCapture(current, 'could not initialize overlay', error),
      );
      reused?.claim?.(state.init);
    }
  }

  await Promise.race([Promise.allSettled(grabPromises), current.ended]);
  if (!current.finishing && !allOverlaysVisible(current)) watchOpening();
}

function buildInit(
  mode: CaptureMode,
  display: Display,
  frameId: string,
  frame: { width: number; height: number },
  underCursor: boolean,
  warm: boolean,
): OverlayInit {
  const settings = getSettings();
  const last = lastArea && lastArea.displayId === display.id ? lastArea.rect : null;
  return {
    mode,
    frameId,
    frame: { width: frame.width, height: frame.height },
    scaleFactor: frame.width / display.bounds.width,
    bounds: display.bounds,
    lastSelection: last,
    // Without instant preview the full screen is captured at once: only the display under the pointer.
    selectAll: mode === 'screen' && (settings.capture.instantPreview || underCursor),
    settings,
    systemAudio: SYSTEM_AUDIO_AVAILABLE,
    warm,
  };
}

function boundsEqual(a: Rect, b: Rect): boolean {
  return a.x === b.x && a.y === b.y && a.width === b.width && a.height === b.height;
}

function createOverlayWindow(display: Display): BrowserWindow {
  const { x, y, width, height } = display.bounds;
  const win = createWindow('overlay', {
    x,
    y,
    width,
    height,
    frame: false,
    transparent: false,
    backgroundColor: '#000000',
    // Mutter refuses fullscreen for a fixed-size opaque window with Chromium's resize insets.
    resizable: isLinux,
    movable: false,
    minimizable: false,
    maximizable: false,
    fullscreenable: true,
    skipTaskbar: true,
    hasShadow: false,
    enableLargerThanScreen: true,
    alwaysOnTop: true,
    // Keep warm/hidden overlays unthrottled so `overlay:reset` paints and signals immediately.
    webPreferences: { backgroundThrottling: false },
  });
  win.setAlwaysOnTop(true, 'screen-saver');
  win.setVisibleOnAllWorkspaces(true, { visibleOnFullScreen: true });
  win.setBounds(display.bounds);
  // Keep the per-display title set before each show; niri placement finds the window by it.
  if (isNiri) win.on?.('page-title-updated', (event) => event.preventDefault());
  attachOverlayLifecycle(win);
  return win;
}

/** Attaches a single lifecycle handler per overlay window so reused windows never leak listeners. */
function attachOverlayLifecycle(win: BrowserWindow): void {
  const contentsId = win.webContents.id;
  win.once('closed', () => {
    for (const [displayId, entry] of warmPool) {
      if (entry.win === win) {
        warmPool.delete(displayId);
        if (warmPool.size === 0) clearWarmIdleTimer();
        break;
      }
    }
    if (session) {
      const state = session.overlays.get(contentsId);
      if (state) {
        if (state.frameId) releaseFrame(state.frameId);
        session.overlays.delete(contentsId);
        if (session.overlays.size === 0) endCapture();
        else if (session.finishing?.win === win)
          restoreOverlays(session, 'The export window closed.');
        else if (!session.finishing) overlaysReady(session);
      }
    }
  });
  win.webContents.on?.('render-process-gone', () => {
    for (const [displayId, entry] of warmPool) {
      if (entry.win === win) {
        warmPool.delete(displayId);
        if (warmPool.size === 0) clearWarmIdleTimer();
        break;
      }
    }
    if (!win.isDestroyed()) win.destroy();
  });
}

function stateOf(win: BrowserWindow): OverlayState {
  const state = session?.overlays.get(win.webContents.id);
  if (!state) throw new Error('No capture session for this overlay');
  return state;
}

/**
 * niri opens every overlay on the focused monitor; move this one to its own
 * output, then hand focus back to the overlay under the pointer.
 */
async function placeOnNiri(
  current: Session,
  display: Display,
  win: BrowserWindow,
  cursorId: number,
): Promise<void> {
  const underCursor = display.id === cursorId;
  await placeOverlay(win, display, underCursor);
  if (underCursor || session !== current) return;
  const cursorState = [...current.overlays.values()].find(
    (s) => s.display.id === cursorId && s.win.isVisible(),
  );
  if (cursorState) await placeOverlay(cursorState.win, cursorState.display, true);
}

function overlayIsVisible(win: BrowserWindow): boolean {
  return !win.isDestroyed() && win.isVisible();
}

function allOverlaysVisible(current: Session): boolean {
  return (
    current.overlays.size > 0 &&
    [...current.overlays.values()].every(({ painted, win }) => painted && overlayIsVisible(win))
  );
}

function overlaysReady(current: Session): void {
  if (!allOverlaysVisible(current)) return;
  clearWatchdog(current);
  if (!isGnomeOrPlasma || (current.overlays.size < 2 && !current.chooseScreenOnShow)) return;
  // Mutter sends the real pointer position after its window opening animation.
  // Earlier mouse events can be synthetic moves at the stale X11 coordinates.
  setTimeout(() => {
    if (session !== current || current.finishing) return;
    const display = screen.getDisplayNearestPoint(screen.getCursorScreenPoint());
    const states = [...current.overlays.values()];
    const target = states.find((s) => s.display.id === display.id) ?? states[0];
    if (!target || !overlayIsVisible(target.win)) return;
    current.cursorId = target.display.id;
    target.win.focus();
    if (current.chooseScreenOnShow && target.frameId) {
      current.chooseScreenOnShow = false;
      send(target.win, 'overlay:capture-screen', target.frameId);
    }
  }, 250);
}

function watchCapture(current: Session, timeout: number, reason: string): void {
  if (session !== current) return;
  clearTimeout(current.watchdog);
  current.deadline = performance.now() + timeout;
  current.watchdog = setTimeout(() => {
    if (!allOverlaysVisible(current)) recoverCapture(current, reason);
  }, timeout);
}

function clearWatchdog(current: Session): void {
  clearTimeout(current.watchdog);
  current.watchdog = undefined;
  current.deadline = undefined;
}

function recoverCapture(current: Session, reason: string, error?: unknown): void {
  if (session !== current) return;
  const message = `[capture] recovering ${current.mode} session: ${reason}`;
  if (error === undefined) console.warn(message);
  else console.warn(message, error);
  closeSession(current, false);
}

/**
 * Ends the active capture session. When `instantCapture` is enabled, booted
 * overlays are hidden, put into standby (`overlay:standby`), and returned to
 * the warm pool for instant reuse instead of being destroyed.
 */
export function endCapture(owner?: BrowserWindow): void {
  const current = session;
  if (!current || (owner && ![...current.overlays.values()].some(({ win }) => win === owner))) {
    return;
  }
  closeSession(current, true);
}

function closeSession(current: Session, recycle: boolean): void {
  session = null;
  clearWatchdog(current);
  current.finishing?.settle();
  current.controller.abort();
  current.end();
  if ((isGnomeOrPlasma || isNiri) && current.shown) lastOverlayClosed = performance.now();
  const keepWarm = getSettings().capture.instantCapture && !quitting;
  for (const state of current.overlays.values()) {
    const { win, display, frameId } = state;
    if (frameId) releaseFrame(frameId);
    if (win.isDestroyed()) continue;
    if (keepWarm && recycle && state.painted) {
      // Leaving fullscreen while hidden can strand a reused XWayland overlay
      // behind the native application even when Electron reports it visible.
      if (isLinux && !isGnomeOrPlasma && win.isFullScreen?.()) win.setFullScreen(false);
      win.hide();
      send(win, 'overlay:standby', undefined);
      const prev = warmPool.get(display.id);
      if (prev && prev.win !== win && !prev.win.isDestroyed()) prev.win.destroy();
      warmPool.set(display.id, {
        win,
        displayId: display.id,
        bounds: { ...display.bounds },
        phase: 'standby',
      });
    } else {
      win.destroy();
    }
  }
  current.overlays.clear();
  if (!quitting && isLinux && windowsOf('floating').length) {
    void import('../floating').then(({ revealFloating }) => revealFloating());
  }
  if (keepWarm) {
    if (warmPool.size > 0) resetWarmIdleTimer();
    schedulePrewarm();
  }
}

// ---------------------------------------------------------------- instant capture

interface WarmEntry {
  win: BrowserWindow;
  displayId: number;
  bounds: Rect;
  /**
   * 'fresh': freshly spawned by prewarm(); waiting for its initial `overlay:init`.
   * 'standby': already booted in a prior capture and reset via `overlay:standby`;
   *            listening for `overlay:reset`.
   */
  phase: 'fresh' | 'standby';
  pendingInit?: Promise<OverlayInit>;
  claim?: (init: Promise<OverlayInit>) => void;
}

const warmPool = new Map<number, WarmEntry>();
let prewarmTimer: ReturnType<typeof setTimeout> | null = null;
let warmIdleTimer: ReturnType<typeof setTimeout> | null = null;

function clearWarmIdleTimer(): void {
  if (warmIdleTimer) {
    clearTimeout(warmIdleTimer);
    warmIdleTimer = null;
  }
}

function resetWarmIdleTimer(): void {
  clearWarmIdleTimer();
  if (warmPool.size === 0 || session || quitting || !getSettings().capture.instantCapture) return;
  warmIdleTimer = setTimeout(() => {
    warmIdleTimer = null;
    dropWarm();
  }, WARM_IDLE_MS);
}

/**
 * Instant capture keeps one hidden overlay per active display ready in a pool.
 * Fresh windows wait on `overlay:init`; recycled windows wait in standby for
 * `overlay:reset`. Costs one hidden renderer per display while warm, and auto-unloads
 * after {@link WARM_IDLE_MS} of inactivity to return idle RAM to baseline.
 */
export function prewarm(): void {
  if (prewarmTimer) {
    clearTimeout(prewarmTimer);
    prewarmTimer = null;
  }
  if (!getSettings().capture.instantCapture || session || quitting) return;
  const activeDisplays = screen.getAllDisplays();
  const activeIds = new Set(activeDisplays.map((d) => d.id));
  // Evict destroyed or unplugged-display entries.
  for (const [displayId, entry] of warmPool) {
    if (entry.win.isDestroyed() || !activeIds.has(displayId)) {
      warmPool.delete(displayId);
      if (!entry.win.isDestroyed()) entry.win.destroy();
    }
  }
  let createdAny = false;
  for (const display of activeDisplays) {
    const existing = warmPool.get(display.id);
    if (existing && !existing.win.isDestroyed()) {
      if (!boundsEqual(existing.bounds, display.bounds)) {
        existing.win.setBounds(display.bounds);
        existing.bounds = { ...display.bounds };
      }
      continue;
    }
    const win = createOverlayWindow(display);
    createdAny = true;
    let claim: (init: Promise<OverlayInit>) => void = () => {};
    const pendingInit = new Promise<OverlayInit>((resolve, reject) => {
      claim = (p) => p.then(resolve, reject);
    });
    void pendingInit.catch(() => undefined);
    warmPool.set(display.id, {
      win,
      displayId: display.id,
      bounds: { ...display.bounds },
      phase: 'fresh',
      pendingInit,
      claim,
    });
  }
  if (warmPool.size > 0 && (createdAny || !warmIdleTimer)) {
    resetWarmIdleTimer();
  }
}

function takeWarm(display: Display, reservedIds: Set<number>): WarmEntry | null {
  const exact = warmPool.get(display.id);
  if (exact) {
    warmPool.delete(display.id);
    if (!exact.win.isDestroyed()) {
      if (!boundsEqual(exact.bounds, display.bounds)) {
        exact.win.setBounds(display.bounds);
        exact.bounds = { ...display.bounds };
      }
      return exact;
    }
  }
  // Fallback: reuse an unreserved warm window if display IDs changed.
  for (const [id, entry] of warmPool) {
    if (reservedIds.has(id)) continue;
    warmPool.delete(id);
    if (!entry.win.isDestroyed()) {
      entry.displayId = display.id;
      if (!boundsEqual(entry.bounds, display.bounds)) {
        entry.win.setBounds(display.bounds);
        entry.bounds = { ...display.bounds };
      }
      return entry;
    }
  }
  return null;
}

export function dropWarm(): void {
  clearWarmIdleTimer();
  if (prewarmTimer) {
    clearTimeout(prewarmTimer);
    prewarmTimer = null;
  }
  for (const entry of warmPool.values()) {
    if (!entry.win.isDestroyed()) entry.win.destroy();
  }
  warmPool.clear();
}

export function disposeOverlaysForQuit(): void {
  quitting = true;
  endCapture();
  dropWarm();
}

function schedulePrewarm(): void {
  if (!getSettings().capture.instantCapture || quitting) return;
  if (prewarmTimer) clearTimeout(prewarmTimer);
  // Top up any missing displays (no-op if all active displays were returned to the pool).
  prewarmTimer = setTimeout(() => {
    prewarmTimer = null;
    prewarm();
  }, 300);
}

/** Rejects a result from an export attempt that expired or lost its session. */
export function isFinishingCapture(win: BrowserWindow, id: number | undefined): boolean {
  return session?.finishing?.win === win && session.finishing.id === id;
}

function restoreOverlays(current: Session, message: string): void {
  const finishing = current.finishing;
  if (session !== current || !finishing) return;
  clearWatchdog(current);
  current.finishing = undefined;
  finishing.settle();
  const ready = [...current.overlays.values()].filter(
    ({ win, painted }) => painted && !win.isDestroyed(),
  );
  const focus =
    ready.find(({ win }) => win === finishing.win) ??
    ready.find(({ display }) => display.id === current.cursorId) ??
    ready[0];
  for (const { win, display } of ready) {
    if (isNiri) win.setTitle?.(overlayTitle(display));
    if (isLinux && !win.isFullScreen()) win.setFullScreen(true);
    win.show();
    if (isNiri && focus) void placeOnNiri(current, display, win, focus.display.id);
  }
  if (focus) focus.win.focus();
  else watchCapture(current, CAPTURE_TIMEOUT_MS, 'overlays did not become visible');
  send(finishing.win, 'overlay:finish-failed', { id: finishing.id, message });
}

export function overlayDisplay(win: BrowserWindow): Display | undefined {
  return session?.overlays.get(win.webContents.id)?.display;
}

handle('overlay:init', (_req, { win }) => {
  for (const entry of warmPool.values()) {
    if (entry.win === win && entry.phase === 'fresh' && entry.pendingInit) {
      return entry.pendingInit;
    }
  }
  const state = stateOf(win);
  if (session) {
    state.perf.overlay_init_requested = roundMs(performance.now() - session.startedAt);
  }
  return state.init;
});

handle('overlay:painted', ({ frameId, sentEpochMs, metrics: paintedMetrics }, { win }) => {
  const current = session;
  if (!current) return;
  const state = current.overlays.get(win.webContents.id);
  if (!state || state.win !== win || state.frameId !== frameId || state.painted) return;
  state.painted = true;
  if (current.finishing) return;
  const ipcLatency = Math.max(0, roundMs(epochMs() - sentEpochMs));
  // X11 window managers keep panels above plain always-on-top windows.
  if (isNiri) win.setTitle?.(overlayTitle(state.display));
  if (isLinux) win.setFullScreen(true);
  const showT0 = performance.now();
  win.show();
  overlaysReady(current);
  if (state.display.id === current.cursorId) win.focus();
  if (isNiri) void placeOnNiri(current, state.display, win, current.cursorId);
  const winShowMs = roundMs(performance.now() - showT0);
  if (!current.shown) {
    current.shown = true;
    const overlayShown = roundMs(performance.now() - current.hotkeyAt);
    recordTiming('hotkeyToOverlay', performance.now() - current.startedAt);
    const metrics: PerfMetrics = {
      ...state.perf,
      ...paintedMetrics,
      overlay_painted_ipc: ipcLatency,
      win_show: winShowMs,
      startCapture_to_overlay_shown: roundMs(performance.now() - current.startedAt),
      overlay_shown: overlayShown,
    };
    logPerf({
      phase: 'open-overlay',
      ts: new Date().toISOString(),
      meta: {
        mode: current.mode,
        warm: state.isWarm,
        width: state.display.bounds.width,
        height: state.display.bounds.height,
        scaleFactor: state.display.scaleFactor,
      },
      metrics,
    });
  }
});

handle('overlay:selection-start', (_req, { win }) => {
  for (const { win: other } of session?.overlays.values() ?? []) {
    if (other !== win) send(other, 'overlay:clear-selection', undefined);
  }
});

handle('overlay:cancel', (_req, { win }) => endCapture(win));
handle('overlay:hide', ({ id }, { win }) => {
  const current = session;
  if (!current?.overlays.has(win.webContents.id) || current.finishing) return false;
  clearWatchdog(current);
  let settle = () => {};
  const settled = new Promise<void>((resolve) => {
    settle = resolve;
  });
  current.finishing = { win, id, settled, settle };
  // Worker replay and encoding at full resolution can take much longer than opening an overlay.
  current.watchdog = setTimeout(
    () => restoreOverlays(current, 'Image export timed out. Try again.'),
    FINISH_TIMEOUT_MS,
  );
  for (const { win: overlay } of current.overlays.values()) {
    if (!overlay.isDestroyed()) overlay.hide();
  }
  return true;
});

handle('overlay:finish-failed', ({ id }, { win }) => {
  if (session && isFinishingCapture(win, id)) {
    restoreOverlays(session, 'Could not export the image. Try again.');
  }
});

handle('capture:remember-area', ({ rect }, { win }) => {
  const display = overlayDisplay(win);
  if (display) lastArea = { displayId: display.id, rect };
});

handle('capture:to-editor', async ({ image, doc }) => {
  endCapture();
  const { openEditorWithImage } = await import('../editor');
  await openEditorWithImage(
    { rgba: new Uint8Array(image.rgba), width: image.width, height: image.height },
    doc,
  );
});

handle('capture:record', async (request, { win }) => {
  const display = overlayDisplay(win);
  const source = session?.source;
  endCapture();
  if (!display) return;
  const { startRecording } = await import('../recording');
  await startRecording(display, request.rect, request.gif, request.audio, source);
});

handle('capture:scroll', async (request, { win }) => {
  const display = overlayDisplay(win);
  const source = session?.source;
  endCapture();
  if (!display) return;
  const { startScrollCapture } = await import('../scroll');
  await startScrollCapture(display, request.rect, source);
});
