#pragma once
#include <stddef.h>
#include <stdint.h>

#define HK_COUNT 10
extern const char *const anyshot_hotkey_cmds[HK_COUNT + 1];
void anyshot_emit_cmd(const char *cmd);

// The Wayland socket name, also after anyshot_os_prepare_display moved the app to XWayland.
const char *anyshot_wayland_display(void);
int anyshot_uses_portal(void);
// Keeps `data` (malloc'ed) for the next anyshot_os_take_bytes and returns its length.
uint64_t anyshot_hold_bytes(uint8_t *data, uint64_t len);

uint32_t anyshot_portal_set_hotkeys(const char *table, int *managed);
uint32_t anyshot_x11_set_hotkeys(const char *table, int *managed);

// The AppImage this process runs from, or NULL.
const char *anyshot_own_appimage(void);
