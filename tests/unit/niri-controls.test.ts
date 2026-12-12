import { once } from 'node:events';
import { mkdtemp, rm } from 'node:fs/promises';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import type { BrowserWindow, Display } from 'electron';
import { expect, it, vi } from 'vitest';

vi.mock('electron', () => ({ screen: {} }));

it.skipIf(process.platform !== 'linux')(
  'places niri controls beside the crop on a second output and restores focus',
  async () => {
    const dir = await mkdtemp(join(tmpdir(), 'anyshot-niri-'));
    const path = join(dir, 'ipc.sock');
    const title = 'anyshot recorder';
    let focus = 1;
    const positions: unknown[] = [];
    // The working area starts below a 40px panel on a 1280 × 800 display.
    const server = createServer((socket) => {
      socket.once('data', (bytes) => {
        const message = JSON.parse(bytes.toString()) as
          | 'Windows'
          | { Action: { MoveFloatingWindow?: unknown; FocusWindow?: { id: number } } };
        if (message === 'Windows') {
          const layout = {
            tile_size: [216, 44],
            tile_pos_in_workspace_view: positions.length === 2 ? [640, 420] : [0, 40],
          };
          const Windows = [
            { id: 1, is_focused: focus === 1 },
            { id: 2, is_focused: focus === 2, title, pid: process.pid, layout },
          ];
          socket.end(`${JSON.stringify({ Ok: { Windows } })}\n`);
          return;
        }
        const { MoveFloatingWindow, FocusWindow } = message.Action;
        if (MoveFloatingWindow) positions.push(MoveFloatingWindow);
        if (FocusWindow) focus = FocusWindow.id;
        socket.end('{"Ok":"Handled"}\n');
      });
    });
    try {
      vi.stubEnv('XDG_SESSION_TYPE', 'wayland');
      vi.stubEnv('NIRI_SOCKET', path);
      server.listen(path);
      await once(server, 'listening');
      const { showNiriControls } = await import('../../src/main/capture/niri');
      const win = {
        getTitle: () => title,
        isDestroyed: () => false,
        showInactive: () => {
          focus = 2;
        },
      } as BrowserWindow;
      const display = { label: 'DP-1', bounds: { x: -1280, y: 0 } } as Display;
      const area = { x: -1150, y: 160, width: 600, height: 280 };
      await showNiriControls(win, display, area, 10);
      expect(positions.at(-1)).toEqual({ id: 2, x: { SetFixed: 322 }, y: { SetFixed: 410 } });
      expect(focus).toBe(1);
    } finally {
      server.close();
      vi.unstubAllEnvs();
      await rm(dir, { recursive: true, force: true });
    }
  },
);
