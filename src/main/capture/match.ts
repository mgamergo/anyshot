/** Geometry of a node-screenshots monitor (physical pixels). */
export interface MonitorInfo {
  id: number;
  x: number;
  y: number;
  width: number;
  height: number;
}

/** The parts of an Electron Display used for matching. */
export interface DisplayInfo {
  id: number;
  bounds: { x: number; y: number; width: number; height: number };
  scaleFactor: number;
  nativeOrigin?: { x: number; y: number };
}

/**
 * Finds the monitor that corresponds to an Electron display. Ids match on X11;
 * on Windows they don't, so fall back to the closest physical geometry.
 */
export function matchMonitor<M extends MonitorInfo>(
  monitors: M[],
  display: DisplayInfo,
): M | undefined {
  const byId = monitors.find((m) => m.id === display.id);
  if (byId) return byId;
  const s = display.scaleFactor;
  const origin = display.nativeOrigin ?? { x: display.bounds.x * s, y: display.bounds.y * s };
  const w = Math.round(display.bounds.width * s);
  const h = Math.round(display.bounds.height * s);
  let best: M | undefined;
  let bestScore = Number.POSITIVE_INFINITY;
  for (const m of monitors) {
    const score =
      Math.min(
        Math.abs(m.x - origin.x) + Math.abs(m.y - origin.y),
        Math.abs(m.x - display.bounds.x) + Math.abs(m.y - display.bounds.y),
      ) +
      Math.abs(m.width - w) +
      Math.abs(m.height - h);
    if (score < bestScore) {
      bestScore = score;
      best = m;
    }
  }
  return best;
}

/** PipeWire can omit display_id and fit the thumbnail into the requested size.
 * Only infer a monitor from its aspect ratio when the match is unambiguous. */
export function sharedDisplay<T extends DisplayInfo>(
  displays: readonly T[],
  displayId: string,
  thumbnail: { width: number; height: number },
): T | undefined {
  if (displayId) return displays.find((display) => String(display.id) === displayId);
  const matches = displays.filter(
    ({ bounds }) =>
      Math.abs(thumbnail.width * bounds.height - thumbnail.height * bounds.width) <=
      Math.max(bounds.width, bounds.height),
  );
  return matches.length === 1 ? matches[0] : undefined;
}

/** Chromium bitmaps are premultiplied BGRA. PNG and ImageData use straight RGBA. */
export function bgraToRgba(pixels: Uint8Array): Uint8Array {
  const words = new Uint32Array(pixels.buffer, pixels.byteOffset, pixels.byteLength >>> 2);
  for (let i = 0; i < words.length; i++) {
    const v = words[i] as number;
    const alpha = v >>> 24;
    if (alpha === 255 || !alpha) {
      words[i] = (v & 0xff00ff00) | ((v & 0xff) << 16) | ((v >>> 16) & 0xff);
    } else {
      const scale = 255 / alpha;
      const r = Math.round(((v >>> 16) & 0xff) * scale);
      const g = Math.round(((v >>> 8) & 0xff) * scale);
      const b = Math.round((v & 0xff) * scale);
      words[i] = (alpha << 24) | (b << 16) | (g << 8) | r;
    }
  }
  return pixels;
}

/**
 * The Wayland output (connector) name of an Electron display, e.g. `HDMI-A-1`.
 * Electron on Wayland labels displays "<make> - <model> - <connector>".
 */
export function waylandOutputName(label: string | undefined): string | undefined {
  const last = label?.split(' - ').pop()?.trim();
  return last && /^[A-Za-z]+(-[A-Za-z0-9]+)*-\d+$/.test(last) ? last : undefined;
}

/** Decodes a binary PPM (P6, 8-bit) such as `grim -t ppm` writes into raw RGBA. */
export function ppmToRgba(data: Uint8Array): { rgba: Uint8Array; width: number; height: number } {
  let pos = 0;
  const token = (): string => {
    for (;;) {
      while (pos < data.length && /\s/.test(String.fromCharCode(data[pos] as number))) pos++;
      if (data[pos] !== 0x23) break; // '#' starts a comment that runs to end of line
      while (pos < data.length && data[pos] !== 0x0a) pos++;
    }
    const start = pos;
    while (pos < data.length && !/\s/.test(String.fromCharCode(data[pos] as number))) pos++;
    return String.fromCharCode(...data.subarray(start, pos));
  };
  if (token() !== 'P6') throw new Error('Not a binary PPM image');
  const width = Number(token());
  const height = Number(token());
  const max = Number(token());
  pos++; // single whitespace byte before the raster
  if (!(width > 0 && height > 0) || max !== 255) throw new Error('Unsupported PPM header');
  const pixels = width * height;
  if (data.length - pos < pixels * 3) throw new Error('Truncated PPM image');
  const rgba = new Uint8Array(pixels * 4);
  for (let i = 0, s = pos, d = 0; i < pixels; i++, s += 3, d += 4) {
    rgba[d] = data[s] as number;
    rgba[d + 1] = data[s + 1] as number;
    rgba[d + 2] = data[s + 2] as number;
    rgba[d + 3] = 255;
  }
  return { rgba, width, height };
}
