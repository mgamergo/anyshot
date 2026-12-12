import { execFile, spawn } from 'node:child_process';
import { promisify } from 'node:util';
import { app, ClipboardItem, clipboard } from 'electron';
import { type PerfMetrics, roundMs } from '../shared/perf';
import { isWayland } from './linux-session';
import { serialQueue } from './serial';

const write = serialQueue();
const CLIPBOARD_TIMEOUT_MS = 3000;

function nativeWayland(): boolean {
  return isWayland && app.commandLine.getSwitchValue('ozone-platform') !== 'x11';
}

/** Wayland can silently ignore Chromium's clipboard writes once the overlay loses focus. */
function waylandCopy(type: string, data: Uint8Array | string): Promise<boolean> {
  return new Promise((resolve) => {
    // wl-copy forks a clipboard owner. Don't wait for that process to close inherited pipes.
    const child = spawn('wl-copy', ['--type', type], {
      stdio: ['pipe', 'ignore', 'ignore'],
      timeout: CLIPBOARD_TIMEOUT_MS,
    });
    child.once('error', () => resolve(false));
    child.once('exit', (code) => resolve(code === 0));
    child.stdin.on('error', () => resolve(false));
    child.stdin.end(data);
  });
}

export async function copyPng(png: Uint8Array, perf?: PerfMetrics): Promise<void> {
  const t0 = performance.now();
  try {
    await write(async () => {
      if (nativeWayland() && (await waylandCopy('image/png', png))) return;
      const blob = new Blob([png as Uint8Array<ArrayBuffer>], { type: 'image/png' });
      await clipboard.write([new ClipboardItem({ 'image/png': blob })]);
    });
  } finally {
    if (perf) perf.clipboard_copy = roundMs(performance.now() - t0);
  }
}

export function copyText(text: string): Promise<void> {
  return write(async () => {
    if (nativeWayland() && (await waylandCopy('text/plain;charset=utf-8', text))) return;
    await clipboard.writeText(text);
  });
}

/** The clipboard's image as PNG bytes, or null if it holds no image. */
export async function readPng(): Promise<Uint8Array | null> {
  if (nativeWayland()) {
    const result = await promisify(execFile)('wl-paste', ['--no-newline', '--type', 'image/png'], {
      encoding: 'buffer',
      maxBuffer: 128 * 1024 * 1024,
      timeout: CLIPBOARD_TIMEOUT_MS,
    }).catch(() => null);
    if (result?.stdout.length) return result.stdout;
  }
  for (const item of await clipboard.read()) {
    if (item.types.includes('image/png')) {
      const blob = await item.getType('image/png');
      if (blob instanceof Blob) return new Uint8Array(await blob.arrayBuffer());
    }
  }
  return null;
}

export async function readText(): Promise<string> {
  return clipboard.readText();
}
