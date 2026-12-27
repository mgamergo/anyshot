// Production Windows native FFI backend for anyshot:
// - Per-Monitor V2 DPI awareness + focused-monitor geometry & DPI scaling
// - Win32 GDI BitBlt screen capture (focused monitor at physical pixels)
// - Native Win32 System Tray (Shell_NotifyIconW) + popup menu + balloon notifications
// - Native Win32 global hotkeys (RegisterHotKey), taken from the user's settings
// - Dedicated Named Pipe single-instance IPC listener + 0%-CPU Event wait
// - Launch-at-login HKCU\...\Run registry integration
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <wincred.h>

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif

#ifndef WM_TRAYICON
#define WM_TRAYICON (WM_APP + 1)
#endif

#define IDM_CAPTURE        1001
#define IDM_CAPTURE_SCREEN 1002
#define IDM_OCR            1003
#define IDM_RECORD_MP4     1004
#define IDM_RECORD_GIF     1005
#define IDM_HISTORY        1006
#define IDM_OPEN_CLIPBOARD 1007
#define IDM_PIN_CLIPBOARD  1008
#define IDM_SETTINGS       1009
#define IDM_QUIT           1010
#define IDM_UPDATES        1012
#define IDM_SCROLL         1011

#define WM_SET_HOTKEYS     (WM_APP + 2)
#define WM_FOCUS_OVERLAY   (WM_APP + 3)

// Hotkey ids are the action index in crates/core/hotkeys.blood plus one.
#define HK_COUNT           10
#define HK_CAPTURE         1
#define HK_CAPTURE_SCREEN  2
#define HK_OCR             3
#define HK_SCROLL          6
#define HK_RECORD_MP4      7
#define HK_RECORD_GIF      8
#define HK_HISTORY         9
#define HK_PIN_CLIPBOARD   10
// While Settings records a shortcut, ids 32..39 catch Print Screen with each Alt/Ctrl/Shift
// combination: Windows never sends that key to a window as a key press.
#define HK_RECORD_BASE     32

typedef BOOL (WINAPI *anyshot_SetProcessDpiAwarenessContext_t)(HANDLE);
typedef HRESULT (WINAPI *anyshot_GetDpiForMonitor_t)(HMONITOR, int, UINT *, UINT *);
typedef UINT (WINAPI *anyshot_GetDpiForSystem_t)(void);

static volatile LONG g_dpi_inited = 0;

static void ensure_dpi_aware(void) {
    if (InterlockedCompareExchange(&g_dpi_inited, 1, 0) != 0) return;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        anyshot_SetProcessDpiAwarenessContext_t fn =
            (anyshot_SetProcessDpiAwarenessContext_t)(void *)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (fn) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4
            if (fn((HANDLE)(intptr_t)-4)) return;
            // Fallback: PER_MONITOR_AWARE == (HANDLE)-3
            if (fn((HANDLE)(intptr_t)-3)) return;
        }
    }
    SetProcessDPIAware();
}

static UINT query_monitor_dpi(HMONITOR hm) {
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        anyshot_GetDpiForMonitor_t fn =
            (anyshot_GetDpiForMonitor_t)(void *)GetProcAddress(shcore, "GetDpiForMonitor");
        if (fn) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(fn(hm, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx >= 48) {
                FreeLibrary(shcore);
                return dx;
            }
        }
        FreeLibrary(shcore);
    }
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        anyshot_GetDpiForSystem_t fn =
            (anyshot_GetDpiForSystem_t)(void *)GetProcAddress(u32, "GetDpiForSystem");
        if (fn) {
            UINT d = fn();
            if (d >= 48) return d;
        }
    }
    HDC dc = GetDC(NULL);
    UINT dpi = 96;
    if (dc) {
        int lx = GetDeviceCaps(dc, LOGPIXELSX);
        if (lx >= 48) dpi = (UINT)lx;
        ReleaseDC(NULL, dc);
    }
    return dpi;
}

static BOOL get_focused_monitor_rect(RECT *out_rc, UINT *out_dpi) {
    ensure_dpi_aware();
    POINT pt = { 0, 0 };
    GetCursorPos(&pt);
    HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (!hm) return FALSE;
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hm, &mi)) return FALSE;
    if (out_rc) *out_rc = mi.rcMonitor;
    if (out_dpi) *out_dpi = query_monitor_dpi(hm);
    return TRUE;
}

int32_t anyshot_os_focused_monitor(
    int32_t *out_x,
    int32_t *out_y,
    uint32_t *out_w,
    uint32_t *out_h,
    uint32_t *out_dpi_x100
) {
    RECT rc;
    UINT dpi = 96;
    if (!get_focused_monitor_rect(&rc, &dpi)) return 0;
    int32_t w = rc.right - rc.left;
    int32_t h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return 0;
    if (out_x) *out_x = (int32_t)rc.left;
    if (out_y) *out_y = (int32_t)rc.top;
    if (out_w) *out_w = (uint32_t)w;
    if (out_h) *out_h = (uint32_t)h;
    if (out_dpi_x100) *out_dpi_x100 = (uint32_t)((dpi * 100u + 48u) / 96u);
    return 1;
}

uint64_t anyshot_os_x11_grab(
    int32_t x,
    int32_t y,
    uint32_t req_w,
    uint32_t req_h,
    uint8_t *buf,
    uint64_t buf_len,
    uint32_t *out_w,
    uint32_t *out_h
) {
    ensure_dpi_aware();
    int gx = x;
    int gy = y;
    uint32_t gw = req_w;
    uint32_t gh = req_h;
    if (gw == 0 || gh == 0) {
        RECT rc;
        if (get_focused_monitor_rect(&rc, NULL) && rc.right > rc.left && rc.bottom > rc.top) {
            gx = (int)rc.left;
            gy = (int)rc.top;
            gw = (uint32_t)(rc.right - rc.left);
            gh = (uint32_t)(rc.bottom - rc.top);
        } else {
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
            int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            if (vw <= 0 || vh <= 0) return 0;
            gx = vx;
            gy = vy;
            gw = (uint32_t)vw;
            gh = (uint32_t)vh;
        }
    }
    if (out_w) *out_w = gw;
    if (out_h) *out_h = gh;
    uint64_t needed = (uint64_t)gw * (uint64_t)gh * 4ULL;
    if (!buf || buf_len < needed) return needed;

    HDC screen_dc = GetDC(NULL);
    if (!screen_dc) return 0;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP bmp = CreateCompatibleBitmap(screen_dc, (int)gw, (int)gh);
    HGDIOBJ old = SelectObject(mem_dc, bmp);
    BOOL ok = BitBlt(mem_dc, 0, 0, (int)gw, (int)gh, screen_dc, gx, gy, SRCCOPY | CAPTUREBLT);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)gw;
    bi.bmiHeader.biHeight = -(LONG)gh; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    if (ok) {
        GetDIBits(mem_dc, bmp, 0, (UINT)gh, buf, &bi, DIB_RGB_COLORS);
        uint64_t pixels = (uint64_t)gw * (uint64_t)gh;
        for (uint64_t i = 0; i < pixels; i++) {
            uint64_t o = i * 4ULL;
            uint8_t b = buf[o + 0];
            uint8_t r = buf[o + 2];
            buf[o + 0] = r;
            buf[o + 2] = b;
            buf[o + 3] = 255;
        }
    }
    SelectObject(mem_dc, old);
    DeleteObject(bmp);
    DeleteDC(mem_dc);
    ReleaseDC(NULL, screen_dc);
    return ok ? needed : 0;
}

uint64_t anyshot_os_x11_probe(
    int32_t x,
    int32_t y,
    uint32_t req_w,
    uint32_t req_h,
    uint32_t *out_w,
    uint32_t *out_h
) {
    return anyshot_os_x11_grab(x, y, req_w, req_h, NULL, 0, out_w, out_h);
}

// ---------------------------------------------------------------------------
// Shared Wake Event + Thread-Safe Queues (IPC & System Tray)
// ---------------------------------------------------------------------------
#define Q_CAP 16
#define Q_MSG_MAX 2048

typedef struct {
    char items[Q_CAP][Q_MSG_MAX];
    size_t lens[Q_CAP];
    int head;
    int tail;
    int count;
} MsgQueue;

static CRITICAL_SECTION g_lock;
static volatile LONG g_lock_inited = 0;
static HANDLE g_wake_event = NULL;
static MsgQueue g_ipc_q;
static MsgQueue g_tray_q;

static void ensure_sync(void) {
    if (InterlockedCompareExchange(&g_lock_inited, 1, 0) == 0) {
        InitializeCriticalSection(&g_lock);
        g_wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        memset(&g_ipc_q, 0, sizeof(g_ipc_q));
        memset(&g_tray_q, 0, sizeof(g_tray_q));
        InterlockedExchange(&g_lock_inited, 2);
    } else {
        while (InterlockedCompareExchange(&g_lock_inited, 2, 2) != 2) Sleep(1);
    }
}

static void q_push(MsgQueue *q, const char *data, size_t len) {
    ensure_sync();
    EnterCriticalSection(&g_lock);
    if (q->count < Q_CAP && data && len > 0) {
        size_t n = len < (Q_MSG_MAX - 1) ? len : (Q_MSG_MAX - 1);
        memcpy(q->items[q->tail], data, n);
        q->items[q->tail][n] = '\0';
        q->lens[q->tail] = n;
        q->tail = (q->tail + 1) % Q_CAP;
        q->count++;
    }
    LeaveCriticalSection(&g_lock);
    if (g_wake_event) SetEvent(g_wake_event);
}

static uint64_t q_pop(MsgQueue *q, uint8_t *buf, uint64_t buf_len) {
    ensure_sync();
    uint64_t got = 0;
    EnterCriticalSection(&g_lock);
    if (q->count > 0 && buf && buf_len > 0) {
        size_t n = q->lens[q->head];
        if (n > (size_t)buf_len) n = (size_t)buf_len;
        memcpy(buf, q->items[q->head], n);
        q->head = (q->head + 1) % Q_CAP;
        q->count--;
        got = (uint64_t)n;
    }
    LeaveCriticalSection(&g_lock);
    return got;
}

static int q_nonempty(MsgQueue *q) {
    ensure_sync();
    EnterCriticalSection(&g_lock);
    int c = q->count;
    LeaveCriticalSection(&g_lock);
    return c > 0;
}

// ---------------------------------------------------------------------------
// Single-instance Named Pipe IPC
// ---------------------------------------------------------------------------
static void anyshot_win_pipe_name(const char *sock_path, char *out, size_t cap) {
    uint64_t h = 14695981039346656037ULL;
    if (sock_path) {
        for (const unsigned char *p = (const unsigned char *)sock_path; *p; p++) {
            h ^= (uint64_t)(*p);
            h *= 1099511628211ULL;
        }
    }
    static const char hex[] = "0123456789abcdef";
    const char *pfx = "\\\\.\\pipe\\anyshot-";
    size_t pos = strlen(pfx);
    if (pos + 17 > cap) {
        if (cap > 0) out[0] = '\0';
        return;
    }
    memcpy(out, pfx, pos);
    for (int i = 15; i >= 0; i--) out[pos++] = hex[(h >> (i * 4)) & 15];
    out[pos] = '\0';
}

static char g_ipc_pipe_name[64] = { 0 };
static volatile LONG g_ipc_stop = 0;
static HANDLE g_ipc_thread = NULL;

static DWORD WINAPI ipc_server_thread(LPVOID param) {
    HANDLE h = (HANDLE)param;
    while (!g_ipc_stop) {
        if (!h || h == INVALID_HANDLE_VALUE) {
            h = CreateNamedPipeA(
                g_ipc_pipe_name,
                PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                PIPE_UNLIMITED_INSTANCES,
                4096,
                4096,
                0,
                NULL
            );
            if (h == INVALID_HANDLE_VALUE) {
                Sleep(100);
                continue;
            }
        }
        BOOL connected = ConnectNamedPipe(h, NULL) || (GetLastError() == ERROR_PIPE_CONNECTED);
        if (connected && !g_ipc_stop) {
            char tmp[Q_MSG_MAX];
            DWORD got = 0;
            if (ReadFile(h, tmp, sizeof(tmp) - 1, &got, NULL) && got > 0) {
                tmp[got] = '\0';
                q_push(&g_ipc_q, tmp, (size_t)got);
                uint8_t ack = 1;
                DWORD w = 0;
                WriteFile(h, &ack, 1, &w, NULL);
                FlushFileBuffers(h);
            }
        }
        DisconnectNamedPipe(h);
        CloseHandle(h);
        h = NULL;
    }
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return 0;
}

int32_t anyshot_os_ipc_send(const char *sock_path, const uint8_t *data, uint64_t len) {
    if (!sock_path || !data || len == 0) return 0;
    char pipe_name[64];
    anyshot_win_pipe_name(sock_path, pipe_name, sizeof(pipe_name));
    HANDLE h = CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD written = 0;
    BOOL ok = WriteFile(h, data, (DWORD)len, &written, NULL);
    if (ok && (uint64_t)written == len) {
        FlushFileBuffers(h);
        uint8_t ack = 0;
        DWORD rd = 0;
        ReadFile(h, &ack, 1, &rd, NULL);
    }
    CloseHandle(h);
    return (ok && (uint64_t)written == len) ? 1 : 0;
}

int32_t anyshot_os_ipc_listen(const char *sock_path) {
    if (!sock_path) return -1;
    ensure_sync();
    if (g_ipc_thread) return 1;
    anyshot_win_pipe_name(sock_path, g_ipc_pipe_name, sizeof(g_ipc_pipe_name));
    // Held for as long as the process lives. The pipe is closed for a moment after each message.
    static HANDLE only = NULL;
    if (!only) {
        char name[64];
        snprintf(name, sizeof(name), "Global\\%s", strrchr(g_ipc_pipe_name, '\\') + 1);
        only = CreateMutexA(NULL, FALSE, name);
        if (!only || GetLastError() == ERROR_ALREADY_EXISTS) {
            if (only) CloseHandle(only);
            only = NULL;
            return -2;
        }
    }
    HANDLE first = CreateNamedPipeA(
        g_ipc_pipe_name,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        4096,
        4096,
        0,
        NULL
    );
    if (first == INVALID_HANDLE_VALUE) return -2;
    g_ipc_stop = 0;
    g_ipc_thread = CreateThread(NULL, 0, ipc_server_thread, (LPVOID)first, 0, NULL);
    if (!g_ipc_thread) {
        CloseHandle(first);
        return -1;
    }
    return 1;
}

uint64_t anyshot_os_ipc_poll(int32_t listen_fd, uint8_t *buf, uint64_t buf_len) {
    if (listen_fd < 0) return 0;
    return q_pop(&g_ipc_q, buf, buf_len);
}

void anyshot_os_ipc_close(int32_t listen_fd, const char *sock_path) {
    (void)listen_fd;
    (void)sock_path;
    if (!g_ipc_thread) return;
    g_ipc_stop = 1;
    // Poke our own pipe so ConnectNamedPipe unblocks cleanly.
    HANDLE h = CreateFileA(g_ipc_pipe_name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    WaitForSingleObject(g_ipc_thread, 1500);
    CloseHandle(g_ipc_thread);
    g_ipc_thread = NULL;
}

// ---------------------------------------------------------------------------
// Native Win32 System Tray (Shell_NotifyIconW) + Global Hotkeys + Balloon Toasts
// ---------------------------------------------------------------------------
static HANDLE g_tray_thread = NULL;
static HANDLE g_tray_ready = NULL;
static HWND g_tray_hwnd = NULL;
static HICON g_tray_icon = NULL;
static NOTIFYICONDATAW g_nid;
static volatile LONG g_tray_ok = 0;
static char g_tray_icon_dir[512] = { 0 };

static void push_tray_cmd(const char *cmd) {
    if (cmd && cmd[0]) q_push(&g_tray_q, cmd, strlen(cmd));
}

static const char *const kHotkeyCmds[HK_COUNT + 1] = {
    NULL, "--capture", "--capture-screen", "--capture-ocr", "--quick-capture", "--capture-last",
    "--scroll-capture", "--record", "--record-gif", "--history", "--pin-clipboard",
};
// Text of each registered shortcut, empty when the action has none. Tray thread only.
static wchar_t g_hotkey_text[HK_COUNT + 1][64];

static void update_tray_tip(BOOL notify) {
    if (g_hotkey_text[HK_CAPTURE][0]) {
        _snwprintf(g_nid.szTip, 128, L"anyshot \x2014 %s to capture", g_hotkey_text[HK_CAPTURE]);
    } else {
        wcsncpy(g_nid.szTip, L"anyshot", 127);
    }
    g_nid.szTip[127] = L'\0';
    if (notify) {
        g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

static void unregister_hotkeys(HWND hwnd) {
    for (int id = 1; id <= HK_COUNT; id++) {
        UnregisterHotKey(hwnd, id);
        g_hotkey_text[id][0] = L'\0';
    }
    for (int m = 0; m < 8; m++) UnregisterHotKey(hwnd, HK_RECORD_BASE + m);
}

// Replaces every registered hotkey. `table` has one "id modifiers virtual-key text" line per
// shortcut, or is "record" while Settings waits for a key press. Returns a bit per action index
// that Windows refused, normally because another app holds that shortcut.
static uint32_t apply_hotkeys(HWND hwnd, const char *table) {
    unregister_hotkeys(hwnd);
    if (strcmp(table, "record") == 0) {
        for (int m = 0; m < 8; m++) RegisterHotKey(hwnd, HK_RECORD_BASE + m, (UINT)m | MOD_NOREPEAT, VK_SNAPSHOT);
        update_tray_tip(TRUE);
        return 0;
    }
    uint32_t refused = 0;
    for (const char *line = table; *line;) {
        int id = 0;
        unsigned mods = 0, vk = 0;
        char text[64] = { 0 };
        if (sscanf(line, "%d %u %u %63[^\n]", &id, &mods, &vk, text) == 4 && id >= 1 && id <= HK_COUNT) {
            if (RegisterHotKey(hwnd, id, mods | MOD_NOREPEAT, vk)) {
                MultiByteToWideChar(CP_UTF8, 0, text, -1, g_hotkey_text[id], 64);
                g_hotkey_text[id][63] = L'\0';
            } else {
                refused |= 1u << (id - 1);
            }
        }
        const char *next = strchr(line, '\n');
        if (!next) break;
        line = next + 1;
    }
    update_tray_tip(TRUE);
    return refused;
}

static HICON load_anyshot_icon(HINSTANCE hInst) {
    // 1. Embedded EXE icon resource (ID 1)
    HICON ic = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    if (ic) return ic;

    // 2. Sidecar anyshot.ico next to the EXE
    wchar_t exe_path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t *slash = wcsrchr(exe_path, L'\\');
        if (slash) {
            wcscpy(slash + 1, L"anyshot.ico");
            ic = (HICON)LoadImageW(NULL, exe_path, IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                LR_LOADFROMFILE | LR_DEFAULTCOLOR);
            if (ic) return ic;
        }
    }

    // 3. Fallback icon_dir\anyshot.ico
    if (g_tray_icon_dir[0]) {
        wchar_t dir_w[512];
        if (MultiByteToWideChar(CP_UTF8, 0, g_tray_icon_dir, -1, dir_w, 512) > 0) {
            wchar_t full[600];
            _snwprintf(full, 600, L"%s\\anyshot.ico", dir_w);
            full[599] = L'\0';
            ic = (HICON)LoadImageW(NULL, full, IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                LR_LOADFROMFILE | LR_DEFAULTCOLOR);
            if (ic) return ic;
        }
    }
    return LoadIconW(NULL, IDI_APPLICATION);
}

static void append_action(HMENU menu, UINT cmd, const wchar_t *label, int hotkey) {
    wchar_t text[160];
    if (hotkey && g_hotkey_text[hotkey][0]) {
        _snwprintf(text, 160, L"%s\t%s", label, g_hotkey_text[hotkey]);
    } else {
        _snwprintf(text, 160, L"%s", label);
    }
    text[159] = L'\0';
    AppendMenuW(menu, MF_STRING, cmd, text);
}

static void show_tray_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    append_action(menu, IDM_CAPTURE,        L"Capture Area",        HK_CAPTURE);
    append_action(menu, IDM_CAPTURE_SCREEN, L"Capture Full Screen", HK_CAPTURE_SCREEN);
    append_action(menu, IDM_OCR,            L"Extract Text (OCR)",  HK_OCR);
    append_action(menu, IDM_RECORD_MP4,     L"Record Area (MP4)",   HK_RECORD_MP4);
    append_action(menu, IDM_RECORD_GIF,     L"Record GIF",          HK_RECORD_GIF);
    append_action(menu, IDM_SCROLL,         L"Scroll Capture",      HK_SCROLL);
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    append_action(menu, IDM_HISTORY,        L"History",             HK_HISTORY);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_CLIPBOARD, L"Open Clipboard in Editor");
    append_action(menu, IDM_PIN_CLIPBOARD,  L"Pin Clipboard",       HK_PIN_CLIPBOARD);
    AppendMenuW(menu, MF_STRING, IDM_SETTINGS,       L"Settings...");
    AppendMenuW(menu, MF_STRING, IDM_UPDATES,        L"Check for Updates...");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_QUIT,           L"Quit anyshot");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenuEx(menu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_NONOTIFY,
                                      pt.x, pt.y, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
        case IDM_CAPTURE:        push_tray_cmd("--capture"); break;
        case IDM_CAPTURE_SCREEN: push_tray_cmd("--capture-screen"); break;
        case IDM_OCR:            push_tray_cmd("--ocr"); break;
        case IDM_RECORD_MP4:     push_tray_cmd("--record"); break;
        case IDM_RECORD_GIF:     push_tray_cmd("--record-gif"); break;
        case IDM_SCROLL:         push_tray_cmd("--scroll-capture"); break;
        case IDM_HISTORY:        push_tray_cmd("--history"); break;
        case IDM_OPEN_CLIPBOARD: push_tray_cmd("--open-clipboard"); break;
        case IDM_PIN_CLIPBOARD:  push_tray_cmd("--pin-clipboard"); break;
        case IDM_SETTINGS:       push_tray_cmd("--settings"); break;
        case IDM_UPDATES:        push_tray_cmd("--check-updates"); break;
        case IDM_QUIT:           push_tray_cmd("--quit"); break;
        default: break;
    }
}

// The first window a background process shows does not always get the keyboard, which leaves the
// capture overlay deaf to Esc. Wait for it to appear, then bring it to the foreground.
static int g_focus_tries = 0;

static BOOL CALLBACK focus_overlay_window(HWND hwnd, LPARAM done) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd)) return TRUE;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(ex & WS_EX_TOPMOST) || (ex & WS_EX_NOACTIVATE)) return TRUE;
    if (GetForegroundWindow() != hwnd) SetForegroundWindow(hwnd);
    *(BOOL *)done = GetForegroundWindow() == hwnd;
    return FALSE;
}

static void CALLBACK focus_overlay_tick(HWND hwnd, UINT msg, UINT_PTR id, DWORD now) {
    (void)msg; (void)now;
    BOOL done = FALSE;
    EnumWindows(focus_overlay_window, (LPARAM)&done);
    if (done || --g_focus_tries <= 0) KillTimer(hwnd, id);
}

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TRAYICON) {
        UINT ev = LOWORD(lParam);
        if (ev == WM_LBUTTONUP) {
            push_tray_cmd("--capture");
            return 0;
        }
        if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            show_tray_menu(hwnd);
            return 0;
        }
        return 0;
    }
    if (msg == WM_HOTKEY) {
        if (wParam >= 1 && wParam <= HK_COUNT) {
            push_tray_cmd(kHotkeyCmds[wParam]);
        } else if (wParam >= HK_RECORD_BASE && wParam < HK_RECORD_BASE + 8) {
            unsigned m = (unsigned)(wParam - HK_RECORD_BASE);
            char cmd[64];
            snprintf(cmd, sizeof(cmd), "recorded:%s%s%sPrintScreen",
                (m & MOD_CONTROL) ? "Ctrl+" : "", (m & MOD_ALT) ? "Alt+" : "", (m & MOD_SHIFT) ? "Shift+" : "");
            push_tray_cmd(cmd);
        }
        return 0;
    }
    if (msg == WM_FOCUS_OVERLAY) {
        g_focus_tries = 100;
        SetTimer(hwnd, 1, 30, focus_overlay_tick);
        return 0;
    }
    if (msg == WM_SET_HOTKEYS) return (LRESULT)apply_hotkeys(hwnd, (const char *)lParam);
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static DWORD WINAPI tray_thread_main(LPVOID param) {
    (void)param;
    ensure_dpi_aware();
    HINSTANCE hInst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"AnyshotTrayWindowClass";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"anyshot", 0,
        0, 0, 0, 0, NULL, NULL, hInst, NULL
    );
    if (!hwnd) {
        if (g_tray_ready) SetEvent(g_tray_ready);
        return 1;
    }
    g_tray_hwnd = hwnd;
    g_tray_icon = load_anyshot_icon(hInst);

    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = g_tray_icon;
    update_tray_tip(FALSE);

    BOOL added = Shell_NotifyIconW(NIM_ADD, &g_nid);

    InterlockedExchange(&g_tray_ok, added ? 1 : 1);
    if (g_tray_ready) SetEvent(g_tray_ready);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    unregister_hotkeys(hwnd);
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    if (g_tray_icon) {
        DestroyIcon(g_tray_icon);
        g_tray_icon = NULL;
    }
    g_tray_hwnd = NULL;
    return 0;
}

int32_t anyshot_os_tray_start(const char *icon_dir) {
    ensure_dpi_aware();
    ensure_sync();
    if (g_tray_thread) return 1;
    if (icon_dir && icon_dir[0]) {
        strncpy(g_tray_icon_dir, icon_dir, sizeof(g_tray_icon_dir) - 1);
        g_tray_icon_dir[sizeof(g_tray_icon_dir) - 1] = '\0';
    }
    g_tray_ok = 0;
    g_tray_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_tray_thread = CreateThread(NULL, 0, tray_thread_main, NULL, 0, NULL);
    if (!g_tray_thread) {
        if (g_tray_ready) { CloseHandle(g_tray_ready); g_tray_ready = NULL; }
        return -1;
    }
    WaitForSingleObject(g_tray_ready, 2000);
    CloseHandle(g_tray_ready);
    g_tray_ready = NULL;
    return g_tray_ok ? 1 : -1;
}

// Hotkeys belong to the thread that registers them, so the tray thread does the work.
int32_t anyshot_os_hotkeys_managed(void) { return 1; }

uint32_t anyshot_os_set_hotkeys(const char *table) {
    if (!g_tray_hwnd || !table) return 0;
    return (uint32_t)SendMessageW(g_tray_hwnd, WM_SET_HOTKEYS, 0, (LPARAM)table);
}

// Gives the capture overlay the keyboard as soon as it is on screen.
void anyshot_os_focus_overlay(void) {
    if (g_tray_hwnd) PostMessageW(g_tray_hwnd, WM_FOCUS_OVERLAY, 0, 0);
}

// 1 when the pointer is over a window of this process, 0 when it is not.
int32_t anyshot_os_pointer_over_app(void) {
    POINT pt;
    if (!GetCursorPos(&pt)) return 0;
    HWND under = WindowFromPoint(pt);
    DWORD pid = 0;
    if (under) GetWindowThreadProcessId(under, &pid);
    return pid == GetCurrentProcessId() ? 1 : 0;
}

uint64_t anyshot_os_tray_poll(uint8_t *buf, uint64_t buf_len) {
    return q_pop(&g_tray_q, buf, buf_len);
}

void anyshot_os_tray_stop(void) {
    if (!g_tray_thread) return;
    if (g_tray_hwnd) PostMessageW(g_tray_hwnd, WM_CLOSE, 0, 0);
    WaitForSingleObject(g_tray_thread, 2000);
    CloseHandle(g_tray_thread);
    g_tray_thread = NULL;
    g_tray_ok = 0;
}

int32_t anyshot_os_notify(const char *title, const char *body) {
    if (!g_tray_hwnd || !title || !body) return 0;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_tray_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    MultiByteToWideChar(CP_UTF8, 0, title, -1, nid.szInfoTitle, 64);
    nid.szInfoTitle[63] = L'\0';
    MultiByteToWideChar(CP_UTF8, 0, body, -1, nid.szInfo, 256);
    nid.szInfo[255] = L'\0';
    return Shell_NotifyIconW(NIM_MODIFY, &nid) ? 1 : 0;
}

int32_t anyshot_os_wait_fds(int32_t fd1, int32_t fd2, int32_t timeout_ms) {
    (void)fd1;
    (void)fd2;
    ensure_sync();
    int mask = (q_nonempty(&g_ipc_q) ? 1 : 0) | (q_nonempty(&g_tray_q) ? 2 : 0);
    if (mask != 0) return mask;
    DWORD wait_ms = timeout_ms > 0 ? (DWORD)timeout_ms : 50;
    if (g_wake_event) {
        WaitForSingleObject(g_wake_event, wait_ms);
    } else {
        Sleep(wait_ms);
    }
    return (q_nonempty(&g_ipc_q) ? 1 : 0) | (q_nonempty(&g_tray_q) ? 2 : 0);
}

int32_t anyshot_os_set_autostart(int32_t enabled) {
    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0, NULL, 0, KEY_SET_VALUE, NULL, &hKey, NULL) != ERROR_SUCCESS) {
        return 0;
    }
    int32_t ok = 0;
    if (enabled) {
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            wchar_t val[MAX_PATH + 32];
            _snwprintf(val, MAX_PATH + 32, L"\"%s\" --tray", exe);
            val[MAX_PATH + 31] = L'\0';
            DWORD bytes = (DWORD)((wcslen(val) + 1) * sizeof(wchar_t));
            if (RegSetValueExW(hKey, L"anyshot", 0, REG_SZ, (const BYTE *)val, bytes) == ERROR_SUCCESS) {
                ok = 1;
                // Task Manager's "disabled" mark would keep the entry from working.
                RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run", L"anyshot");
            }
        }
    } else {
        LONG r = RegDeleteValueW(hKey, L"anyshot");
        ok = (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND) ? 1 : 0;
    }
    RegCloseKey(hKey);
    return ok;
}

int32_t anyshot_os_clip_copy_rgba(const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!rgba || w == 0 || h == 0) return 0;
    size_t px_bytes = (size_t)w * (size_t)h * 4;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + px_bytes);
    if (!hMem) return 0;
    uint8_t *dst = (uint8_t *)GlobalLock(hMem);
    if (!dst) { GlobalFree(hMem); return 0; }
    BITMAPINFOHEADER *bih = (BITMAPINFOHEADER *)dst;
    memset(bih, 0, sizeof(BITMAPINFOHEADER));
    bih->biSize = sizeof(BITMAPINFOHEADER);
    bih->biWidth = (LONG)w;
    bih->biHeight = (LONG)h; // bottom-up DIB for universal Windows app compatibility
    bih->biPlanes = 1;
    bih->biBitCount = 32;
    bih->biCompression = BI_RGB;
    bih->biSizeImage = (DWORD)px_bytes;
    uint8_t *bits = dst + sizeof(BITMAPINFOHEADER);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src_row = rgba + (size_t)(h - 1 - y) * (size_t)w * 4;
        uint8_t *dst_row = bits + (size_t)y * (size_t)w * 4;
        for (uint32_t x = 0; x < w; x++) {
            size_t o = (size_t)x * 4;
            dst_row[o + 0] = src_row[o + 2]; // B
            dst_row[o + 1] = src_row[o + 1]; // G
            dst_row[o + 2] = src_row[o + 0]; // R
            dst_row[o + 3] = src_row[o + 3]; // A
        }
    }
    GlobalUnlock(hMem);
    if (!OpenClipboard(NULL)) { GlobalFree(hMem); return 0; }
    EmptyClipboard();
    HANDLE res = SetClipboardData(CF_DIB, hMem);
    CloseClipboard();
    if (!res) { GlobalFree(hMem); return 0; }
    return 1;
}

int32_t anyshot_os_clip_copy_text(const char *utf8) {
    if (!utf8) return 0;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (wlen <= 0) return 0;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (size_t)wlen * sizeof(wchar_t));
    if (!hMem) return 0;
    wchar_t *dst = (wchar_t *)GlobalLock(hMem);
    if (!dst) { GlobalFree(hMem); return 0; }
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, dst, wlen);
    GlobalUnlock(hMem);
    if (!OpenClipboard(NULL)) { GlobalFree(hMem); return 0; }
    EmptyClipboard();
    HANDLE res = SetClipboardData(CF_UNICODETEXT, hMem);
    CloseClipboard();
    if (!res) { GlobalFree(hMem); return 0; }
    return 1;
}

// Linux only; see crates/platform/linux.
void anyshot_os_prepare_display(void) {}
int32_t anyshot_os_desktop_layout(int32_t *x, int32_t *y, uint32_t *w, uint32_t *h, uint32_t *dw, uint32_t *dh) {
    (void)x; (void)y; (void)w; (void)h; (void)dw; (void)dh;
    return 0;
}
int32_t anyshot_os_cover_monitor(const char *title, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    (void)title; (void)x; (void)y; (void)w; (void)h;
    return 0;
}
int32_t anyshot_os_bare_panel(const char *title) { (void)title; return 0; }
uint64_t anyshot_os_portal_shot(void) { return 0; }
int32_t anyshot_os_portal_status(void) { return 0; }
int32_t anyshot_os_clip_own(int32_t png, const uint8_t *data, uint64_t len) { (void)png; (void)data; (void)len; return 0; }
uint64_t anyshot_os_clip_read_png(void) { return 0; }
int32_t anyshot_os_cast_open(int32_t x, int32_t y) { (void)x; (void)y; return 0; }
void anyshot_os_cast_close(void) {}
uint64_t anyshot_os_cast_frame(double x, double y, double w, double h, uint32_t *ow, uint32_t *oh) {
    (void)x; (void)y; (void)w; (void)h; (void)ow; (void)oh;
    return 0;
}
int32_t anyshot_os_cast_record(const char *path, double x, double y, double w, double h, uint32_t fps, uint32_t crf, uint32_t audio) {
    (void)path; (void)x; (void)y; (void)w; (void)h; (void)fps; (void)crf; (void)audio;
    return -1;
}
int32_t anyshot_os_cast_record_stop(void) { return 0; }

// Opens a file, folder or address with its app, or shows the file selected in Explorer.
int32_t anyshot_os_open_path(const char *utf8, int32_t reveal) {
    wchar_t path[4096], args[4200];
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, path, 4096)) return 0;
    if (!reveal) return (INT_PTR)ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL) > 32;
    for (wchar_t *p = path; *p; p++) if (*p == L'/') *p = L'\\';
    swprintf(args, 4200, L"/select,\"%ls\"", path);
    return (INT_PTR)ShellExecuteW(NULL, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL) > 32;
}

// How this copy was installed: 1 the installer, 0 by hand. The Linux file has the others.
int32_t anyshot_os_install_kind(void) {
    wchar_t path[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash) return 0;
    wcscpy(slash + 1, L"Uninstall anyshot.exe");
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static int32_t start_detached(wchar_t *line) {
    STARTUPINFOW si = { .cb = sizeof(si) };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

int32_t anyshot_os_start_self(const char *arg) {
    wchar_t exe[MAX_PATH], line[MAX_PATH + 128];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    _snwprintf(line, MAX_PATH + 128, L"\"%ls\" %hs", exe, arg);
    return start_detached(line);
}

// Runs the downloaded installer, which closes this app, replaces it and starts it in the tray.
int32_t anyshot_os_finish_update(const char *file) {
    wchar_t path[MAX_PATH], line[MAX_PATH + 64];
    if (!MultiByteToWideChar(CP_UTF8, 0, file, -1, path, MAX_PATH)) return 0;
    for (wchar_t *p = path; *p; p++) if (*p == L'/') *p = L'\\';
    _snwprintf(line, MAX_PATH + 64, L"\"%ls\" --updated /S --force-run", path);
    return start_detached(line);
}

static uint8_t *g_held = NULL;
static uint64_t g_held_len = 0;

static uint64_t hold_bytes(const void *data, uint64_t len) {
    free(g_held);
    g_held_len = 0;
    g_held = malloc((size_t)len);
    if (!g_held) return 0;
    memcpy(g_held, data, (size_t)len);
    return g_held_len = len;
}

uint64_t anyshot_os_take_bytes(uint8_t *buf, uint64_t len) {
    uint64_t n = g_held && len >= g_held_len ? g_held_len : 0;
    if (n) memcpy(buf, g_held, (size_t)n);
    free(g_held);
    g_held = NULL;
    g_held_len = 0;
    return n;
}

// Upload keys live in the Windows Credential Manager, which encrypts them for this user.
static void credential_name(const char *key, wchar_t *out, size_t cap) {
    _snwprintf(out, cap, L"anyshot/%hs", key);
    out[cap - 1] = 0;
}

int32_t anyshot_os_secret_state(const char *key, const char *weak_dir) {
    (void)weak_dir;
    wchar_t name[128];
    PCREDENTIALW c = NULL;
    credential_name(key, name, 128);
    if (!CredReadW(name, CRED_TYPE_GENERIC, 0, &c)) return 0;
    CredFree(c);
    return 1;
}

int32_t anyshot_os_secret_set(const char *key, const char *value, const char *weak_dir) {
    (void)weak_dir;
    wchar_t name[128];
    credential_name(key, name, 128);
    if (!value[0]) return CredDeleteW(name, CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND;
    CREDENTIALW c = {
        .Type = CRED_TYPE_GENERIC, .TargetName = name, .UserName = L"anyshot", .Persist = CRED_PERSIST_LOCAL_MACHINE,
        .CredentialBlobSize = (DWORD)strlen(value), .CredentialBlob = (LPBYTE)value,
    };
    return CredWriteW(&c, 0) ? 1 : 0;
}

uint64_t anyshot_os_secret_get(const char *key, const char *weak_dir) {
    (void)weak_dir;
    wchar_t name[128];
    PCREDENTIALW c = NULL;
    credential_name(key, name, 128);
    if (!CredReadW(name, CRED_TYPE_GENERIC, 0, &c)) return 0;
    uint64_t n = c->CredentialBlobSize ? hold_bytes(c->CredentialBlob, c->CredentialBlobSize) : 0;
    SecureZeroMemory(c->CredentialBlob, c->CredentialBlobSize);
    CredFree(c);
    return n;
}

// Asks where to save. Returns the length of the path held for anyshot_os_take_bytes, 0 when the
// user cancelled, or all ones when the dialog failed.
uint64_t anyshot_os_ask_save(const char *folder, const char *name) {
    wchar_t dir[MAX_PATH], file[4096], filter[96];
    char utf8[8192];
    if (!MultiByteToWideChar(CP_UTF8, 0, folder, -1, dir, MAX_PATH) || !MultiByteToWideChar(CP_UTF8, 0, name, -1, file, 4096)) return UINT64_MAX;
    for (wchar_t *p = dir; *p; p++) if (*p == L'/') *p = L'\\';
    const wchar_t *dot = wcsrchr(file, L'.');
    dot = dot ? dot + 1 : L"png";
    int n = _snwprintf(filter, 94, L"Image (*.%ls)|*.%ls|", dot, dot);
    if (n < 0) return UINT64_MAX;
    filter[n + 1] = 0;
    for (int i = 0; i < n; i++) if (filter[i] == L'|') filter[i] = 0;
    wchar_t ext[16];
    _snwprintf(ext, 16, L"%ls", dot);
    ext[15] = 0;
    // The dialog belongs to a program without a window, so without this it can open behind others.
    HWND owner = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"anyshot", WS_POPUP, GetSystemMetrics(SM_CXSCREEN) / 2 - 320, GetSystemMetrics(SM_CYSCREEN) / 2 - 240, 0, 0, NULL, NULL, NULL, NULL);
    if (owner) { ShowWindow(owner, SW_SHOWNORMAL); SetForegroundWindow(owner); }
    OPENFILENAMEW o = {
        .lStructSize = sizeof(o), .hwndOwner = owner, .lpstrFilter = filter, .lpstrFile = file, .nMaxFile = 4096, .lpstrInitialDir = dir,
        .lpstrTitle = L"Save screenshot", .lpstrDefExt = ext, .Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER,
    };
    BOOL ok = GetSaveFileNameW(&o);
    DWORD err = ok ? 0 : CommDlgExtendedError();
    if (owner) DestroyWindow(owner);
    if (!ok) return err ? UINT64_MAX : 0;
    int len = WideCharToMultiByte(CP_UTF8, 0, file, -1, utf8, sizeof(utf8), NULL, NULL);
    return len > 1 ? hold_bytes(utf8, (uint64_t)len - 1) : UINT64_MAX;
}

// Whether Windows is set to light apps: 1 yes, 0 no.
int32_t anyshot_os_prefers_light(void) {
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &size);
    return light != 0;
}
