// Text drawing for annotations with GDI: glyph outlines are filled at four times the size and
// averaged down, which gives smooth edges at any position. GDI picks fallback fonts by itself.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define SS 4

static HFONT make_font(HDC dc, uint32_t size, uint32_t font, uint32_t flags, TEXTMETRICW *tm) {
    static const wchar_t *const NAMES[4] = { L"Segoe UI", L"Georgia", L"Consolas", L"Segoe Print" };
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = -(LONG)((size * SS + 32) / 64);
    lf.lfWeight = (flags & 4) ? FW_BOLD : (flags & 1) ? FW_SEMIBOLD : FW_NORMAL;
    lf.lfItalic = (flags & 2) ? TRUE : FALSE;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfOutPrecision = OUT_TT_PRECIS;
    lstrcpynW(lf.lfFaceName, (font == 0 && (flags & 5) == 1) ? L"Segoe UI Semibold" : NAMES[font > 3 ? 0 : font], LF_FACESIZE);
    HFONT f = CreateFontIndirectW(&lf);
    if (f) { SelectObject(dc, f); GetTextMetricsW(dc, tm); }
    return f;
}

static void blend(uint8_t *px, uint32_t w, uint32_t h, int x0, int y0, const uint8_t *big, int bw, int bh, int stride, uint32_t rgba) {
    uint32_t c[3] = { rgba >> 24, (rgba >> 16) & 255, (rgba >> 8) & 255 };
    for (int y = 0; y < bh / SS; y++) {
        int dy = y0 + y;
        if (dy < 0 || dy >= (int)h) continue;
        for (int x = 0; x < bw / SS; x++) {
            int dx = x0 + x;
            if (dx < 0 || dx >= (int)w) continue;
            uint32_t sum = 0;
            for (int sy = 0; sy < SS; sy++)
                for (int sx = 0; sx < SS; sx++) sum += big[(size_t)(y * SS + sy) * stride + x * SS + sx] ? 1 : 0;
            uint32_t a = (rgba & 255) * sum / (SS * SS);
            if (!a) continue;
            uint8_t *d = px + ((size_t)dy * w + dx) * 4;
            uint32_t da = d[3], oa = a + da * (255 - a) / 255;
            if (!oa) continue;
            for (int i = 0; i < 3; i++) d[i] = (uint8_t)((c[i] * a + d[i] * (da * (255 - a) / 255)) / oa);
            d[3] = (uint8_t)oa;
        }
    }
}

// Same contract as text_linux.c.
int32_t anyshot_text_line(uint8_t *px, uint32_t w, uint32_t h, const uint8_t *utf8, uint32_t len, int32_t x, int32_t y,
                          uint32_t size, uint32_t font, uint32_t flags, uint32_t fill, uint32_t outline_w, uint32_t outline) {
    if (!len || !size) return 0;
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)len, NULL, 0);
    wchar_t *text = n > 0 ? (wchar_t *)malloc((size_t)n * sizeof(wchar_t)) : NULL;
    HDC dc = CreateCompatibleDC(NULL);
    if (!text || !dc) { free(text); if (dc) DeleteDC(dc); return 0; }
    MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)len, text, n);
    TEXTMETRICW tm;
    HGDIOBJ old_font = GetCurrentObject(dc, OBJ_FONT);
    HFONT f = make_font(dc, size, font, flags, &tm);
    SIZE ext = { 0, 0 };
    if (f) GetTextExtentPoint32W(dc, text, n, &ext);
    int32_t width = (int32_t)(ext.cx * 64 / SS);
    if (f && w && ext.cx > 0) {
        // Room for the outline and for italics and flourishes that leave the text box.
        int em = (int)(size * SS / 64), pad = ((int)(outline_w * SS / 64) + em / 2) / SS * SS + SS;
        int bw = ((ext.cx + pad * 2) + SS - 1) / SS * SS, bh = ((tm.tmHeight + pad * 2) + SS - 1) / SS * SS;
        int stride = (bw + 3) & ~3;
        struct { BITMAPINFOHEADER h; RGBQUAD pal[256]; } bi;
        memset(&bi, 0, sizeof bi);
        bi.h.biSize = sizeof bi.h;
        bi.h.biWidth = bw;
        bi.h.biHeight = -bh;
        bi.h.biPlanes = 1;
        bi.h.biBitCount = 8;
        bi.h.biClrUsed = 256;
        for (int i = 0; i < 256; i++) bi.pal[i] = (RGBQUAD){ (BYTE)i, (BYTE)i, (BYTE)i, 0 };
        void *bits = NULL;
        HBITMAP bmp = CreateDIBSection(dc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (bmp) {
            HGDIOBJ old = SelectObject(dc, bmp);
            int base = (int)((double)em * tm.tmAscent / (tm.tmAscent + tm.tmDescent));
            int ox = (int)((int64_t)x * SS / 64), oy = (int)((int64_t)y * SS / 64) + base - tm.tmAscent;
            int fx = ((ox % SS) + SS) % SS, fy = ((oy % SS) + SS) % SS;
            SetBkMode(dc, TRANSPARENT);
            SetPolyFillMode(dc, WINDING);
            SelectObject(dc, GetStockObject(WHITE_BRUSH));
            for (int pass = outline_w ? 0 : 1; pass < 2; pass++) {
                memset(bits, 0, (size_t)stride * bh);
                BeginPath(dc);
                TextOutW(dc, pad + fx, pad + fy, text, n);
                EndPath(dc);
                if (pass == 0) {
                    LOGBRUSH lb = { BS_SOLID, RGB(255, 255, 255), 0 };
                    HPEN pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, outline_w * SS / 64, &lb, 0, NULL);
                    HGDIOBJ old_pen = SelectObject(dc, pen);
                    StrokePath(dc);
                    SelectObject(dc, old_pen);
                    DeleteObject(pen);
                } else {
                    FillPath(dc);
                }
                GdiFlush();
                blend(px, w, h, (ox - fx - pad) / SS, (oy - fy - pad) / SS, (const uint8_t *)bits, bw, bh, stride, pass == 0 ? outline : fill);
            }
            SelectObject(dc, old);
            DeleteObject(bmp);
        }
    }
    if (f) { SelectObject(dc, old_font); DeleteObject(f); }
    DeleteDC(dc);
    free(text);
    return width;
}
