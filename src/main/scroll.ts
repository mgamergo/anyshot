import {
  type BrowserWindow,
  type DesktopCapturerSource,
  type Display,
  Notification,
  screen,
} from 'electron';
import { evenRect, placeBeside, pointerInCrop, type Rect, scaleRect } from '../shared/geometry';
import type { ScrollInit } from '../shared/ipc';
import { isNiri, showNiriControls } from './capture/niri';
import { setCaptureDisplay } from './display-media';
import { handle } from './ipc';
import { isGnome } from './linux-session';
import { getSettings } from './settings-store';
import { createWindow } from './windows';

const HUD = { width: 360, height: 56, gap: 10 };

let active: { win: BrowserWindow; init: ScrollInit; display: Display; area: Rect } | null = null;

/**
 * Scroll capture: a small control window sits just outside the region (so it
 * is never in the frames) while the user scrolls; frames are stitched in a worker.
 */
export async function startScrollCapture(
  display: Display,
  rect: Rect,
  source?: DesktopCapturerSource,
): Promise<void> {
  if (active) return;
  const { bounds, scaleFactor, workArea } = display;
  const settings = getSettings();
  const init: ScrollInit = {
    displayId: display.id,
    displaySize: {
      width: Math.round(bounds.width * scaleFactor),
      height: Math.round(bounds.height * scaleFactor),
    },
    crop: evenRect(scaleRect(rect, scaleFactor)),
    scaleFactor,
    maxHeight: settings.scroll.maxHeight,
    beautify: settings.capture.beautify,
  };
  const area = {
    x: bounds.x + rect.x,
    y: bounds.y + rect.y,
    width: rect.width,
    height: rect.height,
  };
  const position = placeBeside(area, HUD, HUD.gap, workArea);
  if (!position) {
    new Notification({
      title: 'Could not start scroll capture',
      body: 'Select a smaller area to leave room for the scroll controls.',
    }).show();
    return;
  }
  const win = createWindow('scroll', {
    x: position.x,
    y: position.y,
    width: HUD.width,
    height: HUD.height,
    frame: false,
    resizable: false,
    // Mutter can put a “window is ready” notification over the first captured
    // rows when an inactive, focusable control window opens.
    focusable: !isGnome,
    skipTaskbar: true,
    alwaysOnTop: true,
    transparent: true,
    // Frames must keep flowing while the user works in another window.
    webPreferences: { backgroundThrottling: false },
  });
  setCaptureDisplay(win.webContents, display.id, source);
  win.setAlwaysOnTop(true, 'screen-saver');
  // Show without focus so the page being scrolled keeps keyboard and wheel focus.
  win.once('ready-to-show', () => {
    if (isNiri) return;
    win.showInactive();
    if (isGnome) win.setFocusable(true);
  });
  active = { win, init, display, area };
  win.once('closed', () => {
    if (active?.win === win) active = null;
  });
}

handle('scroll:init', async (_req, { win }) => {
  if (!active || active.win !== win) throw new Error('No scroll capture');
  const { area, display, init } = active;
  if (isNiri) await showNiriControls(win, display, area, HUD.gap);
  return init;
});

handle('scroll:pointer', (_req, { win }) => {
  if (!active || active.win !== win) return null;
  const { display, init } = active;
  const dip = screen.getCursorScreenPoint();
  // Windows: displays with different scaling don't share one DIP grid, so go through
  // physical screen pixels. Elsewhere DIPs scale linearly from the display's origin.
  const physical =
    process.platform === 'win32'
      ? {
          point: screen.dipToScreenPoint(dip),
          origin: screen.dipToScreenRect(null, display.bounds),
        }
      : null;
  return pointerInCrop(dip, display.bounds, init, physical);
});

handle('scroll:finish', async ({ image, thumb, edit }, { win }) => {
  win.destroy();
  if (!image) return;
  const { deliver } = await import('./deliver');
  await deliver({ action: 'quick', image, ...(thumb ? { thumb } : {}), ...(edit ? { edit } : {}) });
});
