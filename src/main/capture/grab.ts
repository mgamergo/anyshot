import { execFile } from 'node:child_process';
import { accessSync, constants } from 'node:fs';
import { createRequire } from 'node:module';
import { delimiter, join } from 'node:path';
import { type DesktopCapturerSource, type Display, desktopCapturer } from 'electron';
import { type PerfMetrics, roundMs } from '../../shared/perf';
import type { Frame } from '../frames';
import { isGnomeOrPlasma, isWayland } from '../linux-session';
import { bgraToRgba, matchMonitor, ppmToRgba, waylandOutputName } from './match';

type NodeScreenshots = typeof import('node-screenshots');

const forced = process.env.ANYSHOT_CAPTURE_BACKEND;
export const GRIM_TIMEOUT_MS = 10_000;
const DESKTOP_CAPTURE_TIMEOUT_MS = isWayland ? 60_000 : 5000;
export const DESKTOP_CAPTURE_WAIT_MS = 5000;

type BeforeDesktopCapture = (timeoutMs: number) => boolean;

interface GrabOptions {
  signal?: AbortSignal;
  screenShare?: boolean;
}

export interface GrabbedFrame extends Frame {
  /** The source already approved for this Wayland recording or scrolling selection. */
  source?: DesktopCapturerSource;
}

let native: NodeScreenshots | null | undefined;

/** Loads node-screenshots on first use; null when unavailable (Wayland, missing binary). */
function nativeBackend(): NodeScreenshots | null {
  if (native !== undefined) return native;
  if (isWayland || forced === 'desktop-capturer') {
    native = null;
    return native;
  }
  try {
    native = createRequire(import.meta.url)('node-screenshots') as NodeScreenshots;
  } catch (error) {
    console.warn('[capture] node-screenshots unavailable, using desktopCapturer', error);
    native = null;
  }
  return native;
}

let grim: string | null | undefined;

/**
 * Path to `grim` on Wayland, or null. grim uses the wlr-screencopy protocol
 * (niri, Sway, Hyprland, river, labwc, ...), which grabs every output silently.
 * GNOME and Plasma expose the screenshot portal instead.
 */
function grimBackend(): string | null {
  if (grim !== undefined) return grim;
  grim = null;
  if (!isWayland || (forced ? forced !== 'grim' : isGnomeOrPlasma)) return grim;
  for (const dir of (process.env.PATH ?? '').split(delimiter)) {
    if (!dir) continue;
    const candidate = join(dir, 'grim');
    try {
      accessSync(candidate, constants.X_OK);
      grim = candidate;
      break;
    } catch {}
  }
  return grim;
}

export function captureBackend(): 'grim' | 'portal' | 'node-screenshots' | 'desktop-capturer' {
  if (grimBackend()) return 'grim';
  if (isWayland && forced !== 'desktop-capturer') return 'portal';
  return nativeBackend() ? 'node-screenshots' : 'desktop-capturer';
}

/** Pre-loads the native capture addon so the first hotkey pays 0ms `native_load`. */
export function prewarmGrab(): void {
  grimBackend();
  nativeBackend();
}

/** Grabs one display through grim at the output's native resolution. */
function grabWithGrim(bin: string, display: Display, perf?: PerfMetrics): Promise<Frame> {
  const output = waylandOutputName(display.label);
  const { x, y, width, height } = display.bounds;
  const target = output
    ? ['-o', output]
    : ['-s', String(display.scaleFactor), '-g', `${x},${y} ${width}x${height}`];
  const t0 = performance.now();
  return new Promise((resolve, reject) => {
    execFile(
      bin,
      ['-t', 'ppm', ...target, '-'],
      { encoding: 'buffer', maxBuffer: 512 * 1024 * 1024, timeout: GRIM_TIMEOUT_MS },
      (error, stdout, stderr) => {
        if (error) {
          reject(new Error(`grim failed: ${stderr.toString().trim() || error.message}`));
          return;
        }
        try {
          const frame = ppmToRgba(stdout);
          if (perf) perf.grim = roundMs(performance.now() - t0);
          resolve(frame);
        } catch (decodeError) {
          reject(decodeError);
        }
      },
    );
  });
}

/** Grabs one display at full physical resolution as raw RGBA. */
export async function grabDisplay(
  display: Display,
  perf?: PerfMetrics,
  beforeDesktopCapture?: BeforeDesktopCapture,
  options?: GrabOptions,
): Promise<GrabbedFrame> {
  const [frame] = await grabDisplays(
    [display],
    perf ? [perf] : undefined,
    beforeDesktopCapture,
    options,
  );
  if (!frame) throw new Error('Missing display frame');
  return frame;
}

/** Freeze all requested outputs together, including on a multi-monitor Wayland desktop. */
export async function grabDisplays(
  displays: Display[],
  perfs?: PerfMetrics[],
  beforeDesktopCapture?: BeforeDesktopCapture,
  { signal, screenShare }: GrabOptions = {},
): Promise<GrabbedFrame[]> {
  if (displays.length === 0) return [];
  const grabT0 = performance.now();
  // Explicit undefineds: `every` skips array holes, so a failed grim slot must not be one.
  const frames: (GrabbedFrame | undefined)[] = new Array(displays.length).fill(undefined);
  // grim can freeze a still but cannot authorize a stream. Select the live
  // source up front so choosing another output cannot change the crop later.
  const grimBin = screenShare ? null : grimBackend();
  if (grimBin) {
    await Promise.all(
      displays.map(async (display, idx) => {
        const perf = perfs?.[idx];
        try {
          frames[idx] = await grabWithGrim(grimBin, display, perf);
          if (perf) perf.grab_total = roundMs(performance.now() - grabT0);
        } catch (error) {
          console.warn('[capture] grim grab failed for display, falling back', error);
        }
      }),
    );
    if (frames.every((frame) => frame !== undefined)) return frames;
  }
  // A screen-sharing selection must still work when still-image access is denied.
  if (isWayland && !screenShare && forced !== 'desktop-capturer') {
    const { grabPortal } = await import('./portal');
    if (beforeDesktopCapture?.(DESKTOP_CAPTURE_TIMEOUT_MS) === false)
      throw new Error('Capture ended');
    const timeout = AbortSignal.timeout(DESKTOP_CAPTURE_TIMEOUT_MS);
    const start = performance.now();
    const desktop = await grabPortal(
      displays,
      signal ? AbortSignal.any([signal, timeout]) : timeout,
    );
    if (desktop) {
      if (perfs) {
        for (const perf of perfs) {
          perf.screenshot_portal = roundMs(performance.now() - start);
          perf.grab_total = roundMs(performance.now() - grabT0);
        }
      }
      return desktop;
    }
  }
  const nsT0 = performance.now();
  const ns = nativeBackend();
  const nativeLoadMs = roundMs(performance.now() - nsT0);
  if (perfs) {
    for (const p of perfs) p.native_load = nativeLoadMs;
  }
  let monitors:
    | {
        id: number;
        x: number;
        y: number;
        width: number;
        height: number;
        m: ReturnType<NodeScreenshots['Monitor']['all']>[number];
      }[]
    | null = null;
  if (ns) {
    try {
      const monT0 = performance.now();
      monitors = ns.Monitor.all().map((m) => ({
        id: m.id(),
        x: m.x(),
        y: m.y(),
        width: m.width(),
        height: m.height(),
        m,
      }));
      const monAllMs = roundMs(performance.now() - monT0);
      if (perfs) {
        for (const p of perfs) p.Monitor_all = monAllMs;
      }
    } catch (error) {
      console.warn('[capture] native Monitor.all failed, falling back', error);
    }
  }
  if (monitors) {
    const resolvedMonitors = monitors;
    await Promise.all(
      displays.map(async (display, idx) => {
        const perf = perfs?.[idx];
        if (frames[idx]) return;
        const monitor = matchMonitor(resolvedMonitors, display);
        if (!monitor) return;
        try {
          const capT0 = performance.now();
          const image = await monitor.m.captureImage();
          if (perf) perf.captureImage = roundMs(performance.now() - capT0);
          const rawT0 = performance.now();
          const rgba = await image.toRaw();
          if (perf) {
            perf.toRaw = roundMs(performance.now() - rawT0);
            perf.grab_total = roundMs(performance.now() - grabT0);
          }
          frames[idx] = { rgba, width: image.width, height: image.height };
        } catch (error) {
          console.warn('[capture] native grab failed for display, falling back', error);
        }
      }),
    );
  }
  // Run desktopCapturer sequentially so Wayland/PipeWire does not coalesce
  // concurrent getSources() calls for same-resolution monitors into one screen.
  for (let idx = 0; idx < displays.length; idx++) {
    if (frames[idx]) continue;
    const display = displays[idx];
    if (!display) continue;
    const perf = perfs?.[idx];
    const frame = await grabWithDesktopCapturer(display, perf, beforeDesktopCapture, screenShare);
    if (perf) perf.grab_total = roundMs(performance.now() - grabT0);
    frames[idx] = frame;
  }
  return frames as GrabbedFrame[];
}

let pendingDesktopCapture: Promise<void> | undefined;

function withTimeout<T>(request: Promise<T>, ms: number, message: string): Promise<T> {
  let timeout: ReturnType<typeof setTimeout> | undefined;
  return Promise.race([
    request,
    new Promise<never>((_, reject) => {
      timeout = setTimeout(() => reject(new Error(message)), ms);
    }),
  ]).finally(() => clearTimeout(timeout));
}

/**
 * Electron's own capturer. On Wayland this goes through the desktop's
 * screen-share portal and may show a system picker.
 */
async function grabWithDesktopCapturer(
  display: Display,
  perf?: PerfMetrics,
  beforeDesktopCapture?: BeforeDesktopCapture,
  screenShare?: boolean,
): Promise<GrabbedFrame> {
  const width = Math.round(display.bounds.width * display.scaleFactor);
  const height = Math.round(display.bounds.height * display.scaleFactor);
  // Electron cannot cancel getSources(). Hold the slot until it settles, even
  // after its original caller timed out. Its results belong to that caller.
  if (pendingDesktopCapture) {
    if (beforeDesktopCapture?.(DESKTOP_CAPTURE_WAIT_MS) === false) throw new Error('Capture ended');
    const deadline = performance.now() + DESKTOP_CAPTURE_WAIT_MS;
    const message = 'A previous screen source request is still pending';
    while (pendingDesktopCapture) {
      const remaining = deadline - performance.now();
      if (remaining <= 0) throw new Error(message);
      await withTimeout(pendingDesktopCapture, remaining, message);
    }
  }
  // A closed session can decline a fallback before Electron opens a picker.
  if (beforeDesktopCapture?.(DESKTOP_CAPTURE_TIMEOUT_MS) === false) {
    throw new Error('Capture ended');
  }
  const srcT0 = performance.now();
  const request = desktopCapturer.getSources({
    types: ['screen'],
    thumbnailSize: { width, height },
  });
  const clearPending = () => {
    pendingDesktopCapture = undefined;
  };
  pendingDesktopCapture = request.then(clearPending, clearPending);
  const sources = await withTimeout(
    request,
    DESKTOP_CAPTURE_TIMEOUT_MS,
    'Screen source selection timed out',
  );
  if (perf) perf.desktopCapturer_getSources = roundMs(performance.now() - srcT0);
  const source = sources.find((s) => s.display_id === String(display.id)) ?? sources[0];
  if (!source) throw new Error('No screen source available');
  const image = source.thumbnail;
  const size = image.getSize();
  if (size.width === 0 || size.height === 0)
    throw new Error('Screen capture returned an empty image');
  const bmpT0 = performance.now();
  const bitmap = image.toBitmap();
  if (perf) perf.desktopCapturer_toBitmap = roundMs(performance.now() - bmpT0);
  const convT0 = performance.now();
  const rgba = bgraToRgba(new Uint8Array(bitmap));
  if (perf) perf.desktopCapturer_bgraToRgba = roundMs(performance.now() - convT0);
  return {
    rgba,
    width: size.width,
    height: size.height,
    ...(screenShare && isWayland ? { source } : {}),
  };
}
