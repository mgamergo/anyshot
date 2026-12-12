import { randomUUID } from 'node:crypto';
import { type BrowserWindow, type Display, type Rectangle, screen } from 'electron';
import type { FloatingItem, HistoryEntry } from '../shared/ipc';
import { getLoadedCaptureSession } from './actions';
import { focusedDisplay, focusedWindowId, isNiri, placeInCorner } from './capture/niri';
import { release, retain } from './history';
import { handle } from './ipc';
import './item-actions';
import { isPlasma } from './linux-session';
import { getSettings } from './settings-store';
import { createWindow, send } from './windows';

// One small window in a screen corner shows every recent capture preview,
// instead of one renderer per preview.
const CARD_WIDTH = 240;
const CARD_HEIGHT = 150;
const GAP = 10;
const MARGIN = 16;
const MAX_VISIBLE = 4;
const TITLE = 'anyshot preview';

let items: FloatingItem[] = [];
let win: BrowserWindow | null = null;
let ready = false;
/** The display the latest capture came from; previews appear there. */
let anchor: Display | null = null;

export async function showFloating(entry: HistoryEntry, screenRect?: Rectangle): Promise<void> {
  retain(entry.id);
  anchor = screenRect
    ? screen.getDisplayMatching(screenRect)
    : ((isNiri ? await focusedDisplay() : undefined) ?? null);
  if (getSettings().capture.thumbnailStacking === 'replace') {
    for (const item of items) release(item.historyId);
    items = [];
  }
  items = [
    {
      id: randomUUID(),
      historyId: entry.id,
      width: entry.width,
      height: entry.height,
      createdAt: entry.createdAt,
    },
    ...items,
  ];
  // Previews pushed off the stack give up their hold like dismissed ones.
  for (const evicted of items.splice(MAX_VISIBLE)) release(evicted.historyId);
  sync();
}

function targetDisplay(): Display {
  const current = anchor && screen.getAllDisplays().find((d) => d.id === anchor?.id);
  return current ?? screen.getDisplayNearestPoint(screen.getCursorScreenPoint());
}

/** niri can give the preview focus as soon as it maps. Read the current
 * window first, then return focus after positioning the preview. */
async function showOnNiri(target: BrowserWindow): Promise<void> {
  const previousFocus = await focusedWindowId();
  if (target.isDestroyed() || target !== win || getLoadedCaptureSession()?.isCapturing()) return;
  target.showInactive();
  await placeInCorner(TITLE, targetDisplay(), getSettings().capture.thumbnailCorner, previousFocus);
}

function bounds(display = targetDisplay()) {
  const { workArea } = display;
  const width = CARD_WIDTH + MARGIN * 2;
  const height = items.length * CARD_HEIGHT + (items.length - 1) * GAP + MARGIN * 2;
  const corner = getSettings().capture.thumbnailCorner;
  const x = corner.endsWith('left') ? workArea.x : workArea.x + workArea.width - width;
  const y = corner.startsWith('top') ? workArea.y : workArea.y + workArea.height - height;
  return { x, y, width, height };
}

export function revealFloating(): void {
  if (!win || win.isDestroyed() || !ready) return;
  // A capture can begin before the previous clipboard write or preview load completes.
  if (process.platform === 'linux' && getLoadedCaptureSession()?.isCapturing()) return;
  if (isNiri) {
    void showOnNiri(win);
    return;
  }
  if (isPlasma) win.setOpacity(1);
  win.showInactive();
}

function sync(): void {
  if (items.length === 0) {
    win?.destroy();
    win = null;
    return;
  }
  const display = targetDisplay();
  if (!win || win.isDestroyed()) {
    ready = false;
    win = createWindow('floating', {
      ...bounds(display),
      title: TITLE,
      frame: false,
      transparent: true,
      resizable: false,
      movable: false,
      minimizable: false,
      maximizable: false,
      skipTaskbar: true,
      hasShadow: false,
      alwaysOnTop: true,
      // A preview must never take focus from the app the user is working in.
      focusable: false,
    });
    const current = win;
    current.setAlwaysOnTop(true, 'floating');
    // niri finds the window by its title, so the page must not rename it.
    if (isNiri) current.on?.('page-title-updated', (event) => event.preventDefault());
    current.once('ready-to-show', () => {
      if (win !== current) return;
      ready = true;
      revealFloating();
    });
    current.once('closed', () => {
      if (win === current) {
        for (const item of items) release(item.historyId);
        items = [];
        win = null;
      }
    });
    return;
  }
  win.setBounds(bounds(display));
  send(win, 'floating:items', items);
  // The stack grew or shrank; keep it anchored to its corner.
  if (isNiri && win.isVisible()) {
    setTimeout(
      () => void placeInCorner(TITLE, targetDisplay(), getSettings().capture.thumbnailCorner),
      50,
    );
  }
}

export function dismissFloating(id: string): void {
  const item = items.find((i) => i.id === id);
  if (!item) return;
  items = items.filter((i) => i.id !== id);
  release(item.historyId);
  sync();
}

/** Drops previews of a history entry (after it was deleted or opened elsewhere). */
export function dismissEntry(historyId: string): void {
  for (const item of items.filter((i) => i.historyId === historyId)) dismissFloating(item.id);
}

handle('floating:ready', () => ({
  items,
  dismissSeconds: getSettings().capture.thumbnailDismissSeconds,
}));
handle('floating:dismiss', (id) => dismissFloating(id));
