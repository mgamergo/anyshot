const { XDG_SESSION_TYPE, WAYLAND_DISPLAY, XDG_CURRENT_DESKTOP, NIRI_SOCKET } = process.env;

// The desktop still owns capture and clipboard access when Electron uses XWayland.
export const isWayland =
  process.platform === 'linux' &&
  (XDG_SESSION_TYPE === 'wayland' || (!XDG_SESSION_TYPE && Boolean(WAYLAND_DISPLAY)));

const desktops = XDG_CURRENT_DESKTOP?.toLowerCase().split(':') ?? [];
export const isGnome = isWayland && !NIRI_SOCKET && desktops.includes('gnome');
export const isPlasma =
  isWayland && !NIRI_SOCKET && (desktops.includes('kde') || desktops.includes('plasma'));
export const isGnomeOrPlasma = isGnome || isPlasma;

/** Native Wayland cannot position an unfocused preview, pins or recording controls. */
export function needsXwayland(args: readonly string[]): boolean {
  return (
    isGnomeOrPlasma &&
    Boolean(process.env.DISPLAY) &&
    !args.some((arg) => arg.startsWith('--ozone-platform='))
  );
}
