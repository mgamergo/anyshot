import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

const { write, writeText, getSwitchValue } = vi.hoisted(() => ({
  write: vi.fn(),
  writeText: vi.fn(),
  getSwitchValue: vi.fn(() => 'wayland'),
}));
vi.mock('electron', () => ({
  app: { commandLine: { getSwitchValue } },
  ClipboardItem: class {
    constructor(readonly data: Record<string, Blob>) {}
  },
  clipboard: { write, writeText, read: () => [] },
}));

describe.skipIf(process.platform !== 'linux')('Linux clipboard', () => {
  let dir: string;

  beforeEach(async () => {
    vi.resetModules();
    vi.clearAllMocks();
    dir = await mkdtemp(join(tmpdir(), 'anyshot-copy-'));
    vi.stubEnv('PATH', dir);
    vi.stubEnv('XDG_SESSION_TYPE', 'wayland');
    vi.stubEnv('XDG_CURRENT_DESKTOP', 'GNOME');
    vi.stubEnv('NIRI_SOCKET', undefined);
    getSwitchValue.mockReturnValue('wayland');
  });

  afterEach(async () => {
    vi.unstubAllEnvs();
    await rm(dir, { recursive: true, force: true });
  });

  it('passes exact PNG and text bytes over stdin and reads the clipboard without focus', async () => {
    await writeFile(
      join(dir, 'wl-copy'),
      '#!/bin/sh\necho "$@" >> "$PATH/args"\n/bin/cat > "$PATH/data"\n',
      { mode: 0o700 },
    );
    await writeFile(join(dir, 'wl-paste'), '#!/bin/sh\n/bin/cat "$PATH/data"\n', { mode: 0o700 });
    const { copyPng, copyText, readPng } = await import('../../src/main/clipboard');
    const png = await readFile('resources/icon-256.png');
    await copyPng(png);
    await expect(readPng()).resolves.toEqual(png);
    const text = "A 'path' with spaces & newlines\n";
    await copyText(text);
    expect(await readFile(join(dir, 'data'), 'utf8')).toBe(text);
    expect(await readFile(join(dir, 'args'), 'utf8')).toBe(
      '--type image/png\n--type text/plain;charset=utf-8\n',
    );
    expect(write).not.toHaveBeenCalled();
    expect(writeText).not.toHaveBeenCalled();
  });

  it('falls back to Electron if a helper is missing or exits while receiving data', async () => {
    const { copyPng, copyText } = await import('../../src/main/clipboard');
    await copyText('fallback');
    expect(writeText).toHaveBeenCalledExactlyOnceWith('fallback');
    await writeFile(join(dir, 'wl-copy'), '#!/bin/sh\nexit 1\n', { mode: 0o700 });
    await copyPng(new Uint8Array(2 * 1024 * 1024));
    expect(write).toHaveBeenCalledOnce();
  });

  it('uses the Wayland clipboard on Plasma even with X11 windows', async () => {
    vi.stubEnv('XDG_CURRENT_DESKTOP', 'KDE');
    getSwitchValue.mockReturnValue('x11');
    await writeFile(join(dir, 'wl-copy'), '#!/bin/sh\n/bin/cat > "$PATH/data"\n', { mode: 0o700 });
    const { copyPng } = await import('../../src/main/clipboard');
    const png = await readFile('resources/icon-256.png');
    await copyPng(png);
    expect(await readFile(join(dir, 'data'))).toEqual(png);
    expect(write).not.toHaveBeenCalled();
  });

  it('keeps using Electron on GNOME with XWayland', async () => {
    getSwitchValue.mockReturnValue('x11');
    await writeFile(join(dir, 'wl-copy'), '#!/bin/sh\n/bin/cat >/dev/null\n', { mode: 0o700 });
    const { copyText } = await import('../../src/main/clipboard');
    await copyText('test');
    expect(writeText).toHaveBeenCalledExactlyOnceWith('test');
  });
});
