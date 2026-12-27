// Text drawing for annotations: fontconfig picks the fonts, HarfBuzz shapes, FreeType rasterises.
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H
#include FT_STROKER_H
#include <hb.h>
#include <hb-ft.h>

#define MAX_FACES 24

typedef struct {
    FT_Face face;
    hb_font_t *hb;
    FcPattern *pattern;
    int failed;
    int synth_italic, synth_bold;
} Face;

typedef struct {
    int used;
    uint32_t font, flags;
    FcFontSet *set;
    Face faces[MAX_FACES];
} FontList;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static FT_Library g_ft;
static FontList g_lists[32];

static const char *const FAMILIES[4][5] = {
    { "Segoe UI", "system-ui", "Noto Sans", "sans-serif", NULL },
    { "Georgia", "Noto Serif", "DejaVu Serif", "serif", NULL },
    { "Cascadia Mono", "DejaVu Sans Mono", "Noto Sans Mono", "monospace", NULL },
    { "Comic Neue", "Comic Sans MS", "cursive", "sans-serif", NULL },
};

static FontList *fonts_for(uint32_t font, uint32_t flags) {
    if (font > 3) font = 0;
    for (int i = 0; i < 32; i++)
        if (g_lists[i].used && g_lists[i].font == font && g_lists[i].flags == flags) return &g_lists[i];
    for (int i = 0; i < 32; i++) {
        FontList *l = &g_lists[i];
        if (l->used) continue;
        FcPattern *p = FcPatternCreate();
        if (!p) return NULL;
        for (int f = 0; FAMILIES[font][f]; f++) FcPatternAddString(p, FC_FAMILY, (const FcChar8 *)FAMILIES[font][f]);
        FcPatternAddInteger(p, FC_WEIGHT, (flags & 1) ? FC_WEIGHT_DEMIBOLD : (flags & 4) ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
        FcPatternAddInteger(p, FC_SLANT, (flags & 2) ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
        FcConfigSubstitute(NULL, p, FcMatchPattern);
        FcDefaultSubstitute(p);
        FcResult r;
        l->set = FcFontSort(NULL, p, FcTrue, NULL, &r);
        FcPatternDestroy(p);
        if (!l->set) return NULL;
        l->used = 1;
        l->font = font;
        l->flags = flags;
        return l;
    }
    return NULL;
}

static Face *open_face(FontList *l, int ix) {
    if (ix >= MAX_FACES || ix >= l->set->nfont) return NULL;
    Face *f = &l->faces[ix];
    if (f->face) return f;
    if (f->failed) return NULL;
    FcPattern *p = l->set->fonts[ix];
    FcChar8 *file = NULL;
    int index = 0, weight = FC_WEIGHT_REGULAR, slant = FC_SLANT_ROMAN;
    if (FcPatternGetString(p, FC_FILE, 0, &file) != FcResultMatch) { f->failed = 1; return NULL; }
    FcPatternGetInteger(p, FC_INDEX, 0, &index);
    FcPatternGetInteger(p, FC_WEIGHT, 0, &weight);
    FcPatternGetInteger(p, FC_SLANT, 0, &slant);
    if (FT_New_Face(g_ft, (const char *)file, index, &f->face)) { f->face = NULL; f->failed = 1; return NULL; }
    f->synth_italic = (l->flags & 2) && slant == FC_SLANT_ROMAN;
    f->synth_bold = (l->flags & 5) && weight < FC_WEIGHT_MEDIUM;
    return f;
}

static int covering_face(FontList *l, uint32_t cp) {
    for (int i = 0; i < l->set->nfont && i < MAX_FACES; i++) {
        FcCharSet *cs = NULL;
        if (FcPatternGetCharSet(l->set->fonts[i], FC_CHARSET, 0, &cs) == FcResultMatch && FcCharSetHasChar(cs, cp)
            && open_face(l, i)) return i;
    }
    // Rarer scripts and emoji sit further down the list than the faces kept open.
    for (int i = MAX_FACES; i < l->set->nfont; i++) {
        FcCharSet *cs = NULL;
        if (FcPatternGetCharSet(l->set->fonts[i], FC_CHARSET, 0, &cs) != FcResultMatch || !FcCharSetHasChar(cs, cp)) continue;
        for (int s = MAX_FACES - 1; s > 0; s--) {
            if (l->faces[s].face) continue;
            FcPattern *t = l->set->fonts[s];
            l->set->fonts[s] = l->set->fonts[i];
            l->set->fonts[i] = t;
            l->faces[s].failed = 0;
            return open_face(l, s) ? s : 0;
        }
        break;
    }
    return 0;
}

static uint32_t next_cp(const uint8_t *s, size_t len, size_t *at) {
    uint8_t c = s[(*at)++];
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    uint32_t cp = extra == 3 ? c & 7 : extra == 2 ? c & 15 : extra == 1 ? c & 31 : c;
    while (extra-- && *at < len) cp = (cp << 6) | (s[(*at)++] & 63);
    return cp;
}

typedef struct { uint8_t *px; int w, h; } Canvas;

static void put(Canvas *cv, int x, int y, uint32_t rgba, uint32_t cov) {
    if (x < 0 || y < 0 || x >= cv->w || y >= cv->h || !cov) return;
    uint32_t a = (rgba & 255) * cov / 255;
    if (!a) return;
    uint8_t *d = cv->px + ((size_t)y * cv->w + x) * 4;
    uint32_t c[3] = { rgba >> 24, (rgba >> 16) & 255, (rgba >> 8) & 255 };
    uint32_t da = d[3], oa = a + da * (255 - a) / 255;
    if (!oa) return;
    for (int i = 0; i < 3; i++) d[i] = (uint8_t)((c[i] * a + d[i] * (da * (255 - a) / 255)) / oa);
    d[3] = (uint8_t)oa;
}

static void put_gray(Canvas *cv, FT_BitmapGlyph g, uint32_t rgba) {
    for (unsigned y = 0; y < g->bitmap.rows; y++)
        for (unsigned x = 0; x < g->bitmap.width; x++)
            put(cv, g->left + (int)x, (int)y - g->top, rgba, g->bitmap.buffer[y * g->bitmap.pitch + x]);
}

// Colour emoji come as fixed-size pictures, which are averaged down to the wanted size.
static void put_color(Canvas *cv, const FT_Bitmap *b, double x0, double y0, double k) {
    int w = (int)ceil(b->width * k), h = (int)ceil(b->rows * k);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int sx0 = (int)(x / k), sx1 = (int)((x + 1) / k), sy0 = (int)(y / k), sy1 = (int)((y + 1) / k);
            uint32_t n = 0, s[4] = { 0 };
            for (int sy = sy0; sy <= sy1 && sy < (int)b->rows; sy++)
                for (int sx = sx0; sx <= sx1 && sx < (int)b->width; sx++) {
                    const uint8_t *p = b->buffer + sy * b->pitch + sx * 4;
                    for (int c = 0; c < 4; c++) s[c] += p[c];
                    n++;
                }
            if (!n || !s[3]) continue;
            uint32_t a = s[3] / n, c[3];
            for (int i = 0; i < 3; i++) { c[i] = (uint32_t)((uint64_t)s[2 - i] * 255 / s[3]); if (c[i] > 255) c[i] = 255; }
            put(cv, (int)floor(x0) + x, (int)floor(y0) + y, (c[0] << 24) | (c[1] << 16) | (c[2] << 8) | 255, a);
        }
}

// Draws (or with cv NULL only measures) one run in one face. Returns the pen position after it.
static double run(Canvas *cv, FontList *l, int ix, const uint8_t *s, size_t from, size_t to, size_t len,
                  double size, double x, double base, uint32_t fill, double outline_w, uint32_t outline, int pass) {
    Face *f = open_face(l, ix);
    if (!f) return x;
    double k = 1.0;
    if (FT_IS_SCALABLE(f->face)) {
        FT_Set_Char_Size(f->face, 0, (FT_F26Dot6)lround(size * 64), 72, 72);
    } else {
        int best = 0;
        for (int i = 1; i < f->face->num_fixed_sizes; i++)
            if (f->face->available_sizes[i].y_ppem > f->face->available_sizes[best].y_ppem) best = i;
        if (!f->face->num_fixed_sizes || FT_Select_Size(f->face, best)) return x;
        k = size / (f->face->available_sizes[best].y_ppem / 64.0);
    }
    if (!f->hb) {
        f->hb = hb_ft_font_create_referenced(f->face);
        hb_ft_font_set_load_flags(f->hb, FT_LOAD_NO_HINTING | FT_LOAD_COLOR);
    }
    hb_ft_font_changed(f->hb);
    hb_buffer_t *buf = hb_buffer_create();
    hb_buffer_add_utf8(buf, (const char *)s, (int)len, (unsigned)from, (int)(to - from));
    hb_buffer_guess_segment_properties(buf);
    hb_shape(f->hb, buf, NULL, 0);
    unsigned n = 0;
    hb_glyph_info_t *info = hb_buffer_get_glyph_infos(buf, &n);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(buf, &n);
    for (unsigned i = 0; i < n; i++) {
        double gx = x + pos[i].x_offset / 64.0 * k, gy = base - pos[i].y_offset / 64.0 * k;
        x += pos[i].x_advance / 64.0 * k;
        if (!cv || FT_Load_Glyph(f->face, info[i].codepoint, FT_LOAD_NO_HINTING | FT_LOAD_COLOR)) continue;
        FT_GlyphSlot slot = f->face->glyph;
        if (slot->format == FT_GLYPH_FORMAT_BITMAP) {
            if (pass == 1 && slot->bitmap.pixel_mode == FT_PIXEL_MODE_BGRA)
                put_color(cv, &slot->bitmap, gx + slot->bitmap_left * k, gy - slot->bitmap_top * k, k);
            continue;
        }
        if (slot->format != FT_GLYPH_FORMAT_OUTLINE) continue;
        if (f->synth_bold) FT_Outline_Embolden(&slot->outline, (FT_Pos)(size * 64 / 28));
        if (f->synth_italic) {
            FT_Matrix m = { 0x10000, 0x3333, 0, 0x10000 };
            FT_Outline_Transform(&slot->outline, &m);
        }
        FT_Outline_Translate(&slot->outline, (FT_Pos)lround(gx * 64), (FT_Pos)-lround(gy * 64));
        FT_Glyph g;
        if (FT_Get_Glyph(slot, &g)) continue;
        if (pass == 0) {
            FT_Stroker st;
            if (!FT_Stroker_New(g_ft, &st)) {
                FT_Stroker_Set(st, (FT_Fixed)lround(outline_w * 32), FT_STROKER_LINECAP_ROUND, FT_STROKER_LINEJOIN_ROUND, 0);
                FT_Glyph_Stroke(&g, st, 1);
                FT_Stroker_Done(st);
            }
        }
        if (!FT_Glyph_To_Bitmap(&g, FT_RENDER_MODE_NORMAL, NULL, 1)) put_gray(cv, (FT_BitmapGlyph)g, pass == 0 ? outline : fill);
        FT_Done_Glyph(g);
    }
    hb_buffer_destroy(buf);
    return x;
}

static double line(Canvas *cv, FontList *l, const uint8_t *s, size_t len, double size, double x, double base,
                   uint32_t fill, double outline_w, uint32_t outline, int pass) {
    size_t at = 0, from = 0;
    int cur = -1;
    while (at < len) {
        size_t here = at;
        uint32_t cp = next_cp(s, len, &at);
        int joins = cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0x1F3FB && cp <= 0x1F3FF) || cp == ' ';
        int ix = joins && cur >= 0 ? cur : covering_face(l, cp);
        if (cur >= 0 && ix != cur) {
            x = run(cv, l, cur, s, from, here, len, size, x, base, fill, outline_w, outline, pass);
            from = here;
        }
        cur = ix;
    }
    if (cur >= 0) x = run(cv, l, cur, s, from, len, len, size, x, base, fill, outline_w, outline, pass);
    return x;
}

// Draws one line whose em box starts at (x, y), in 1/64 pixels, over `px`; returns its width in
// 1/64 pixels. A zero `w` only measures. Colours are 0xRRGGBBAA. Flags: 1 semibold, 2 italic, 4 bold.
int32_t anyshot_text_line(uint8_t *px, uint32_t w, uint32_t h, const uint8_t *utf8, uint32_t len, int32_t x, int32_t y,
                          uint32_t size, uint32_t font, uint32_t flags, uint32_t fill, uint32_t outline_w, uint32_t outline) {
    if (!len || !size) return 0;
    int32_t width = 0;
    pthread_mutex_lock(&g_lock);
    if (g_ft || !FT_Init_FreeType(&g_ft)) {
        FontList *l = fonts_for(font, flags);
        Face *f = l ? open_face(l, 0) : NULL;
        if (f) {
            double em = size / 64.0, asc = f->face->ascender, desc = -f->face->descender;
            double base = y / 64.0 + (asc + desc > 0 ? em * asc / (asc + desc) : em * 0.8);
            Canvas cv = { px, (int)w, (int)h };
            if (w && outline_w) line(&cv, l, utf8, len, em, x / 64.0, base, fill, outline_w / 64.0, outline, 0);
            width = (int32_t)lround((line(w ? &cv : NULL, l, utf8, len, em, x / 64.0, base, fill, 0, 0, 1) - x / 64.0) * 64);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return width;
}
