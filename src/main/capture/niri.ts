import { createConnection } from 'node:net';
import { type BrowserWindow, type Display, screen } from 'electron';
import { placeBeside, type Rect } from '../../shared/geometry';
import { isWayland } from '../linux-session';
import { waylandOutputName } from './match';

/**
 * Wayland clients can't pick the output a window opens on, so on niri every
 * overlay would open (and go fullscreen) on the focused monitor. niri's IPC
 * socket lets us move each overlay to its own output after it maps.
 */
const socketPath = isWayland ? process.env.NIRI_SOCKET : undefined;

export const isNiri = Boolean(socketPath);

interface NiriWindow {
  id: number;
  title: string | null;
  pid: number | null;
  is_focused: boolean;
  layout: {
    tile_size: [number, number];
    tile_pos_in_workspace_view: [number, number] | null;
  };
}

function request<T>(body: unknown): Promise<T> {
  return new Promise((resolve, reject) => {
    if (!socketPath) {
      reject(new Error('niri IPC unavailable'));
      return;
    }
    const socket = createConnection(socketPath);
    let data = '';
    const timer = setTimeout(() => {
      socket.destroy();
      reject(new Error('niri IPC timed out'));
    }, 1000);
    socket.setEncoding('utf8');
    socket.on('connect', () => socket.write(`${JSON.stringify(body)}\n`));
    socket.on('data', (chunk) => {
      data += chunk;
      const newline = data.indexOf('\n');
      if (newline === -1) return;
      clearTimeout(timer);
      socket.end();
      try {
        const reply = JSON.parse(data.slice(0, newline)) as { Ok?: T; Err?: string };
        if ('Err' in reply) reject(new Error(String(reply.Err)));
        else resolve(reply.Ok as T);
      } catch (error) {
        reject(error);
      }
    });
    socket.on('error', (error) => {
      clearTimeout(timer);
      reject(error);
    });
  });
}

const action = (body: Record<string, unknown>) => request<unknown>({ Action: body });

/**
 * The display of niri's focused output. Electron can't read the global
 * pointer on Wayland, so "the display under the cursor" is always the
 * primary one; niri's focused output follows the monitor the user is on.
 */
export async function focusedDisplay(): Promise<Display | undefined> {
  if (!isNiri) return undefined;
  try {
    const output = await request<{ FocusedOutput: { name: string } | null }>('FocusedOutput');
    const name = output.FocusedOutput?.name;
    return name
      ? screen.getAllDisplays().find((d) => waylandOutputName(d.label) === name)
      : undefined;
  } catch {
    return undefined;
  }
}

/** A title unique to this overlay so the niri window can be found by it. */
export function overlayTitle(display: Display): string {
  return `anyshot overlay ${display.id}`;
}

const windows = async () => (await request<{ Windows: NiriWindow[] }>('Windows')).Windows;

async function findWindow(title: string): Promise<NiriWindow | undefined> {
  // The window appears in niri's list a moment after `show()`.
  for (let attempt = 0; attempt < 20; attempt++) {
    const found = (await windows()).find((w) => w.pid === process.pid && w.title === title);
    if (found) return found;
    await new Promise((resolve) => setTimeout(resolve, 15));
  }
  return undefined;
}

/** The focused window, so it can get focus back after one of ours maps. */
export async function focusedWindowId(): Promise<number | undefined> {
  if (!isNiri) return undefined;
  try {
    return (await windows()).find((w) => w.is_focused)?.id;
  } catch {
    return undefined;
  }
}

type Fixed = { SetFixed: number };
type Proportion = { SetProportion: number };

async function moveFloating(id: number, x: Fixed | Proportion, y: Fixed | Proportion) {
  await action({ MoveFloatingWindow: { id, x, y } });
  const moved = (await windows()).find((w) => w.id === id);
  const pos = moved?.layout.tile_pos_in_workspace_view;
  if (!moved || !pos) throw new Error('floating window vanished');
  return { pos, size: moved.layout.tile_size };
}

/**
 * The output's working area size (the screen minus bars), given the window's
 * position at a fixed 0,0, which is the working area's origin. niri 26.04+
 * places at 50% of the working area, which gives its centre; older niri only
 * takes fixed positions, so fall back to the output's logical size, which
 * still accounts for bars on the top or left edge.
 */
async function workingArea(id: number, origin: [number, number], output?: string) {
  try {
    const centre = await moveFloating(id, { SetProportion: 50 }, { SetProportion: 50 });
    return { width: (centre.pos[0] - origin[0]) * 2, height: (centre.pos[1] - origin[1]) * 2 };
  } catch {
    type Logical = { logical: { width: number; height: number } | null };
    const outputs = await request<{ Outputs: Record<string, Logical> }>('Outputs');
    const focused = await request<{ FocusedOutput: { name: string } | null }>('FocusedOutput');
    const name = output ?? focused.FocusedOutput?.name;
    const logical = name ? outputs.Outputs[name]?.logical : null;
    if (!logical) throw new Error('unknown output size');
    return { width: logical.width - origin[0], height: logical.height - origin[1] };
  }
}

/** Placements of the same window run one at a time: each one probes by moving it. */
const placements = new Map<string, Promise<void>>();

/**
 * Pins a small floating window (the capture preview) to a corner of its
 * output. niri positions floating windows relative to the output's working
 * area, which Electron doesn't know, so it's measured first.
 */
export function placeInCorner(
  title: string,
  display: Display,
  corner: string,
  restoreFocusTo?: number,
): Promise<void> {
  if (!isNiri) return Promise.resolve();
  const previous = placements.get(title) ?? Promise.resolve();
  const run = previous
    .then(() => placeNow(title, display, corner, restoreFocusTo))
    .catch((error) => console.warn('[floating] could not place preview on niri', error));
  placements.set(title, run);
  void run.finally(() => {
    if (placements.get(title) === run) placements.delete(title);
  });
  return run;
}

/** Finish mapping and moving the controls before the first frame is sampled.
 * A newly mapped Wayland window starts in the middle of the output. */
export async function showNiriControls(
  win: BrowserWindow,
  display: Display,
  area: Rect,
  gap: number,
): Promise<void> {
  const previous = await focusedWindowId();
  if (win.isDestroyed()) return;
  win.showInactive();
  await placeNow(win.getTitle(), display, { area, gap }, previous);
}

async function placeNow(
  title: string,
  display: Display,
  target: string | { area: Rect; gap: number },
  restoreFocusTo?: number,
): Promise<void> {
  let found: NiriWindow | undefined;
  try {
    found = await findWindow(title);
    if (!found) throw new Error('floating window did not appear');
    const output = waylandOutputName(display.label);
    if (output) await action({ MoveWindowToMonitor: { id: found.id, output } });
    await action({ MoveWindowToFloating: { id: found.id } });
    const origin = await moveFloating(found.id, { SetFixed: 0 }, { SetFixed: 0 });
    const work = await workingArea(found.id, origin.pos, output);
    const [width, height] = origin.size;
    const position =
      typeof target === 'string'
        ? {
            x: target.endsWith('left') ? 0 : Math.max(0, work.width - width),
            y: target.startsWith('top') ? 0 : Math.max(0, work.height - height),
          }
        : placeBeside(
            {
              ...target.area,
              x: target.area.x - display.bounds.x - origin.pos[0],
              y: target.area.y - display.bounds.y - origin.pos[1],
            },
            { width, height },
            target.gap,
            { x: 0, y: 0, ...work },
          );
    if (!position) throw new Error('Select a smaller area to leave room for the controls.');
    await moveFloating(found.id, { SetFixed: position.x }, { SetFixed: position.y });
  } finally {
    // Only return focus if our window still holds it. The user may have switched apps.
    if (found && restoreFocusTo !== undefined && restoreFocusTo !== found.id) {
      try {
        if ((await focusedWindowId()) === found.id) {
          await action({ FocusWindow: { id: restoreFocusTo } });
        }
      } catch {}
    }
  }
}

/** Moves a shown overlay to its display's output, focusing it if asked. */
export async function placeOverlay(
  win: BrowserWindow,
  display: Display,
  focus: boolean,
): Promise<void> {
  if (!isNiri || win.isDestroyed()) return;
  const output = waylandOutputName(display.label);
  if (!output) return;
  try {
    const found = await findWindow(overlayTitle(display));
    if (!found || win.isDestroyed()) return;
    await action({ MoveWindowToMonitor: { id: found.id, output } });
    if (focus) await action({ FocusWindow: { id: found.id } });
  } catch (error) {
    console.warn('[capture] could not place overlay on its niri output', error);
  }
}
