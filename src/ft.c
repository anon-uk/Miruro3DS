/* TrueType text through FreeType: a small glyph cache per size, rendering into coverage buffers */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "ft.h"

static FT_Library g_lib;
static FT_Face g_face;
static unsigned char *g_data;   /* the font file (FreeType reads it in place) */
static int g_px;                /* size currently set on the face */

/* glyph cache: rendered bitmaps for recent (code point, size) pairs */
#define NCACHE 512
typedef struct { unsigned cp; short px, left, top, adv; unsigned short w, h; unsigned char *bm; } glyph_t;
static glyph_t g_cache[NCACHE];

unsigned ft_utf8_next(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    unsigned c = *p++, cp = c;
    int extra = 0;
    if (c >= 0xF0 && c < 0xF8) { cp = c & 7; extra = 3; }
    else if (c >= 0xE0) { cp = c & 15; extra = 2; }
    else if (c >= 0xC0) { cp = c & 31; extra = 1; }
    else if (c >= 0x80) extra = 0;   /* stray continuation byte: as is */
    for (int k = 0; k < extra; k++) {
        if ((*p & 0xC0) != 0x80) { cp = '?'; break; }
        cp = (cp << 6) | (*p++ & 63);
    }
    *pp = (const char *)p;
    return cp;
}

int ft_init(const char *path)
{
    if (g_face) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_data = n > 0 ? malloc(n) : NULL;
    if (!g_data || fread(g_data, 1, n, f) != (size_t)n) { fclose(f); free(g_data); g_data = NULL; return -1; }
    fclose(f);
    if (FT_Init_FreeType(&g_lib)) { free(g_data); g_data = NULL; return -1; }
    if (FT_New_Memory_Face(g_lib, g_data, n, 0, &g_face)) {
        FT_Done_FreeType(g_lib);
        free(g_data);
        g_data = NULL;
        g_face = NULL;
        return -1;
    }
    return 0;
}

void ft_exit(void)
{
    for (int i = 0; i < NCACHE; i++) { free(g_cache[i].bm); g_cache[i].bm = NULL; g_cache[i].px = 0; }
    if (g_face) FT_Done_Face(g_face);
    if (g_lib) FT_Done_FreeType(g_lib);
    free(g_data);
    g_face = NULL; g_lib = NULL; g_data = NULL; g_px = 0;
}

int ft_ok(void) { return g_face != NULL; }

static void set_px(int px)
{
    if (px < 4) px = 4;
    if (px != g_px) { FT_Set_Pixel_Sizes(g_face, 0, px); g_px = px; }
}

int ft_line_h(int px)
{
    if (!g_face) return px;
    set_px(px);
    return (int)((g_face->size->metrics.height + 63) >> 6);
}

int ft_ascent(int px)
{
    if (!g_face) return px;
    set_px(px);
    return (int)((g_face->size->metrics.ascender + 63) >> 6);
}

static const glyph_t *glyph(unsigned cp, int px)
{
    unsigned slot = (cp * 2654435761u ^ (unsigned)px * 40503u) % NCACHE;
    glyph_t *g = &g_cache[slot];
    if (g->px == px && g->cp == cp) return g;
    set_px(px);
    FT_UInt gi = FT_Get_Char_Index(g_face, cp);
    if (!gi && cp != ' ') {   /* not in the font: typographic look-alikes, else a '?' */
        unsigned alt = cp == 0x266A || cp == 0x266B ? '#' : cp >= 0x3000 ? 0 : '?';
        if (!alt) return NULL;
        gi = FT_Get_Char_Index(g_face, alt);
    }
    if (FT_Load_Glyph(g_face, gi, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT)) return NULL;
    if (FT_Render_Glyph(g_face->glyph, FT_RENDER_MODE_NORMAL)) return NULL;
    FT_GlyphSlot s = g_face->glyph;
    free(g->bm);
    g->bm = NULL;
    g->cp = cp;
    g->px = (short)px;
    g->left = (short)s->bitmap_left;
    g->top = (short)s->bitmap_top;
    g->adv = (short)((s->advance.x + 32) >> 6);
    g->w = (unsigned short)s->bitmap.width;
    g->h = (unsigned short)s->bitmap.rows;
    if (g->w && g->h) {
        g->bm = malloc((size_t)g->w * g->h);
        if (!g->bm) { g->w = g->h = 0; return g; }
        for (int y = 0; y < g->h; y++) memcpy(g->bm + y * g->w, s->bitmap.buffer + y * s->bitmap.pitch, g->w);
    }
    return g;
}

int ft_text_w(const char *s, int px)
{
    if (!g_face || !s) return 0;
    int w = 0;
    while (*s && *s != '\n') {
        const glyph_t *g = glyph(ft_utf8_next(&s), px);
        if (g) w += g->adv;
    }
    return w;
}

int ft_draw(unsigned char *buf, int w, int h, int stride, int x, int y, const char *s, int px)
{
    if (!g_face || !s) return 0;
    int x0 = x;
    while (*s && *s != '\n') {
        const glyph_t *g = glyph(ft_utf8_next(&s), px);
        if (!g) continue;
        int gx = x + g->left, gy = y - g->top;
        for (int r = 0; r < g->h; r++) {
            int yy = gy + r;
            if (yy < 0 || yy >= h) continue;
            unsigned char *d = buf + (size_t)yy * stride;
            const unsigned char *src = g->bm + r * g->w;
            for (int c = 0; c < g->w; c++) {
                int xx = gx + c;
                if (xx >= 0 && xx < w && src[c] > d[xx]) d[xx] = src[c];
            }
        }
        x += g->adv;
    }
    return x - x0;
}
