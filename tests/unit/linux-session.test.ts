import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

describe.skipIf(process.platform !== 'linux')('Linux window backend', () => {
  beforeEach(() => {
    vi.resetModules();
    vi.stubEnv('XDG_SESSION_TYPE', 'wayland');
    vi.stubEnv('XDG_CURRENT_DESKTOP', 'ubuntu:GNOME');
    vi.stubEnv('NIRI_SOCKET', undefined);
    vi.stubEnv('WAYLAND_DISPLAY', 'wayland-0');
    vi.stubEnv('DISPLAY', ':2');
  });

  afterEach(() => vi.unstubAllEnvs());

  it('requests XWayland for GNOME windows and respects explicit launch choices', async () => {
    const { needsXwayland, isWayland } = await import('../../src/main/linux-session');
    expect(isWayland).toBe(true);
    expect(needsXwayland(['--capture'])).toBe(true);
    expect(needsXwayland(['--ozone-platform=x11'])).toBe(false);
    expect(needsXwayland(['--ozone-platform=wayland'])).toBe(false);
    vi.stubEnv('DISPLAY', undefined);
    expect(needsXwayland([])).toBe(false);
  });

  it('keeps native niri placement even with an inherited desktop variable', async () => {
    vi.stubEnv('NIRI_SOCKET', '/test/niri.sock');
    vi.stubEnv('XDG_SESSION_TYPE', undefined);
    const { needsXwayland, isWayland } = await import('../../src/main/linux-session');
    expect(isWayland).toBe(true);
    expect(needsXwayland([])).toBe(false);
  });

  it.each(['KDE', 'Plasma'])('uses XWayland and detects preview fades on %s', async (desktop) => {
    vi.stubEnv('XDG_CURRENT_DESKTOP', desktop);
    const { isGnome, isPlasma, needsXwayland } = await import('../../src/main/linux-session');
    expect(isGnome).toBe(false);
    expect(isPlasma).toBe(true);
    expect(needsXwayland([])).toBe(true);
  });

  it('respects explicit X11 sessions even when WAYLAND_DISPLAY is inherited', async () => {
    vi.stubEnv('XDG_SESSION_TYPE', 'x11');
    const { needsXwayland, isWayland } = await import('../../src/main/linux-session');
    expect(isWayland).toBe(false);
    expect(needsXwayland([])).toBe(false);
  });
});
