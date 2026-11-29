/*
 * The player's touch controls (bottom screen, 320x240): drawn on the CPU into an RGB565
 * picture with anti-aliased shapes (signed distances) and TrueType text.
 *
 *   header      show title, episode, quality / offline badge
 *   seek bar    elapsed / total time, buffered range, tap or drag to jump (preview bubble)
 *   transport   stop, back 10 s, play / pause, forward 10 s, next episode
 *   quick row   subtitles on / off, subtitle size - +, volume - +, top screen 400 / 800
 *   status      buffer, bit rate, frames per second (or the newest player message)
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "ctrl.h"
#include "ft.h"

/* the graphical interface's dark theme */
#define C_BG     0x0b0b10
#define C_PANEL  0x17171f
#define C_PANEL2 0x24242f
#define C_LINE   0x2e2e3c
#define C_TEXT   0xf2f2f7
#define C_SUB    0xadadbd
#define C_DIM    0x70707f
#define C_ACC    0x8b7cf8
#define C_ACCD   0x4a3fa6
#define C_GOLD   0xffc552
#define C_GREEN  0x5bd69a

#define BAR_X0 22
#define BAR_X1 298
#define BAR_Y  90
#define BAR_TOP 62      /* touch zone of the seek bar */
#define BAR_BOT 110

static uint16_t *g_px;
static unsigned char g_cov[CTRL_H * CTRL_W];

typedef struct { short x, y, w, h, act; } hit_t;
static hit_t g_hits[24];
static int g_nhits;
static int g_drag;              /* the seek bar is held */
static double g_drag_t;         /* ... at this position */
static int g_pressed;           /* button under the finger (highlight) */

/* ------------------------------------------------------------ pixels */
static inline void blend(int x, int y, uint32_t rgb, int a)
{
    if ((unsigned)x >= CTRL_W || (unsigned)y >= CTRL_H || a <= 0) return;
    uint16_t *p = &g_px[y * CTRL_W + x];
    int r = rgb >> 16 & 255, g = rgb >> 8 & 255, b = rgb & 255;
    if (a < 255) {
        int d = *p;
        int dr = (d >> 11) << 3 | (d >> 13), dg = (d >> 5 & 63) << 2 | (d >> 9 & 3), db = (d & 31) << 3 | (d >> 2 & 7);
        r = dr + (r - dr) * a / 255;
        g = dg + (g - dg) * a / 255;
        b = db + (b - db) * a / 255;
    }
    *p = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}

static void fill(int x, int y, int w, int h, uint32_t rgb)
{
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++) blend(xx, yy, rgb, 255);
}

static void vgrad(int y, int h, uint32_t top, uint32_t bot)
{
    for (int i = 0; i < h; i++) {
        int t = h > 1 ? i * 255 / (h - 1) : 0;
        uint32_t c = 0;
        for (int s = 0; s < 24; s += 8) c |= (uint32_t)(((top >> s & 255) * (255 - t) + (bot >> s & 255) * t) / 255) << s;
        fill(0, y + i, CTRL_W, 1, c);
    }
}

/* rounded rectangle, anti-aliased; alpha 0-255 */
static void rrect(float x, float y, float w, float h, float r, uint32_t rgb, int alpha)
{
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    float cx = x + w / 2, cy = y + h / 2, hx = w / 2 - r, hy = h / 2 - r;
    for (int py = (int)floorf(y); py < (int)ceilf(y + h); py++)
        for (int px = (int)floorf(x); px < (int)ceilf(x + w); px++) {
            float qx = fabsf(px + 0.5f - cx) - hx, qy = fabsf(py + 0.5f - cy) - hy;
            float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
            float d = sqrtf(ox * ox + oy * oy) + (qx > qy ? (qx < 0 ? qx : 0) : (qy < 0 ? qy : 0)) - r;
            float cov = 0.5f - d;
            if (cov <= 0) continue;
            if (cov > 1) cov = 1;
            blend(px, py, rgb, (int)(cov * alpha));
        }
}

static void circle(float cx, float cy, float r, uint32_t rgb, int alpha) { rrect(cx - r, cy - r, 2 * r, 2 * r, r, rgb, alpha); }

/* triangle, anti-aliased (any winding) */
static void tri(float x1, float y1, float x2, float y2, float x3, float y3, uint32_t rgb)
{
    float area = (x2 - x1) * (y3 - y1) - (y2 - y1) * (x3 - x1);
    if (area < 0) { float t = x2; x2 = x3; x3 = t; t = y2; y2 = y3; y3 = t; }
    float ex[3][3];   /* normalised edge equations a x + b y + c (inside > 0) */
    float vx[4] = { x1, x2, x3, x1 }, vy[4] = { y1, y2, y3, y1 };
    for (int i = 0; i < 3; i++) {
        float a = vy[i] - vy[i + 1], b = vx[i + 1] - vx[i], l = sqrtf(a * a + b * b);
        if (l == 0) return;
        ex[i][0] = a / l; ex[i][1] = b / l; ex[i][2] = -(ex[i][0] * vx[i] + ex[i][1] * vy[i]);
    }
    float mnx = fminf(x1, fminf(x2, x3)), mxx = fmaxf(x1, fmaxf(x2, x3));
    float mny = fminf(y1, fminf(y2, y3)), mxy = fmaxf(y1, fmaxf(y2, y3));
    for (int py = (int)floorf(mny); py <= (int)ceilf(mxy); py++)
        for (int px = (int)floorf(mnx); px <= (int)ceilf(mxx); px++) {
            float d = 1e9f;
            for (int i = 0; i < 3; i++) {
                float e = ex[i][0] * (px + 0.5f) + ex[i][1] * (py + 0.5f) + ex[i][2];
                if (e < d) d = e;
            }
            float cov = d + 0.5f;
            if (cov <= 0) continue;
            blend(px, py, rgb, cov >= 1 ? 255 : (int)(cov * 255));
        }
}

/* ------------------------------------------------------------ text */
/* baseline at y; align 0 left, 1 centre, 2 right; cut with an ellipsis to maxw (0 = no limit) */
static int text(int x, int y, int px, uint32_t rgb, const char *s, int align, int maxw)
{
    if (!s || !*s || !ft_ok()) return 0;
    char buf[300];
    snprintf(buf, sizeof buf, "%s", s);
    int w = ft_text_w(buf, px);
    if (maxw > 0 && w > maxw) {   /* drop characters until "text…" fits */
        size_t n = strlen(buf);
        while (n > 0) {
            do n--; while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80);
            while (n > 0 && buf[n - 1] == ' ') n--;
            memcpy(buf + n, "\xe2\x80\xa6", 4);
            w = ft_text_w(buf, px);
            if (w <= maxw) break;
        }
    }
    if (align == 1) x -= w / 2;
    if (align == 2) x -= w;
    int asc = ft_ascent(px), y0 = y - asc - 2, y1 = y + px / 2 + 3;
    if (y0 < 0) y0 = 0;
    if (y1 > CTRL_H) y1 = CTRL_H;
    if (y1 <= y0) return w;
    memset(g_cov + y0 * CTRL_W, 0, (size_t)(y1 - y0) * CTRL_W);
    ft_draw(g_cov, CTRL_W, CTRL_H, CTRL_W, x, y, buf, px);
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x < 0 ? 0 : x; xx < x + w + 2 && xx < CTRL_W; xx++) {
            int c = g_cov[yy * CTRL_W + xx];
            if (c) blend(xx, yy, rgb, c);
        }
    return w;
}

static void fmt_time(char *o, size_t cap, double t, int hours)
{
    if (t < 0) t = 0;
    int s = (int)t;
    if (hours) snprintf(o, cap, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else snprintf(o, cap, "%d:%02d", s / 60, s % 60);
}

static void hit(int x, int y, int w, int h, int act)
{
    if (g_nhits < (int)(sizeof g_hits / sizeof *g_hits)) g_hits[g_nhits++] = (hit_t){ x, y, w, h, act };
}

/* ------------------------------------------------------------ input */
void ctrl_reset(void) { g_drag = 0; g_pressed = 0; g_nhits = 0; }
int ctrl_dragging(void) { return g_drag; }

static double bar_time(int x, double dur)
{
    double f = (double)(x - BAR_X0) / (BAR_X1 - BAR_X0);
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    return f * dur;
}

int ctrl_touch(int down, int held, int up, int x, int y, double dur, double *seek)
{
    if (down) {
        if (y >= BAR_TOP && y < BAR_BOT && dur > 0) {
            g_drag = 1;
            g_drag_t = bar_time(x, dur);
            return CT_NONE;
        }
        for (int i = g_nhits - 1; i >= 0; i--) {
            const hit_t *h = &g_hits[i];
            if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) { g_pressed = h->act; return h->act; }
        }
        return CT_NONE;
    }
    if (held && g_drag) { g_drag_t = bar_time(x, dur); return CT_NONE; }
    if (up) {
        g_pressed = 0;
        if (g_drag) {
            g_drag = 0;
            if (seek) *seek = g_drag_t;
            return CT_SEEK;
        }
    }
    return CT_NONE;
}

/* ------------------------------------------------------------ drawing */
static void round_button(int cx, int cy, int r, int act, uint32_t bg)
{
    circle(cx, cy, r, g_pressed == act ? C_ACCD : bg, 255);
    hit(cx - r - 4, cy - r - 4, 2 * r + 8, 2 * r + 8, act);
}

static void icon_play(float cx, float cy, float s, uint32_t c) { tri(cx - s * 0.38f, cy - s * 0.5f, cx - s * 0.38f, cy + s * 0.5f, cx + s * 0.5f, cy, c); }
static void icon_pause(float cx, float cy, float s, uint32_t c)
{
    rrect(cx - s * 0.4f, cy - s * 0.48f, s * 0.28f, s * 0.96f, 1.5f, c, 255);
    rrect(cx + s * 0.12f, cy - s * 0.48f, s * 0.28f, s * 0.96f, 1.5f, c, 255);
}

/* the jump buttons: a curved arrow made of an arc and a tip, "10" inside */
static void icon_jump(float cx, float cy, float r, int fwd, uint32_t c)
{
    for (int i = 0; i <= 48; i++) {   /* three quarters of a circle, open towards the arrow */
        float t = i / 48.0f, deg = fwd ? -360 + 270 * t : -90 + 270 * t, ang = deg * 3.14159f / 180;
        circle(cx + cosf(ang) * r, cy + sinf(ang) * r, 1.3f, c, 255);
    }
    float tx = cx, ty = cy - r;   /* arrow tip at the arc's start, pointing along it */
    if (fwd) tri(tx + 5, ty, tx - 1, ty - 4.5f, tx - 1, ty + 4.5f, c);
    else tri(tx - 5, ty, tx + 1, ty - 4.5f, tx + 1, ty + 4.5f, c);
    text((int)cx, (int)cy + 4, 11, c, "10", 1, 0);
}

static void icon_stop(float cx, float cy, float s, uint32_t c) { rrect(cx - s / 2, cy - s / 2, s, s, 2, c, 255); }
static void icon_next(float cx, float cy, float s, uint32_t c)
{
    tri(cx - s * 0.5f, cy - s * 0.45f, cx - s * 0.5f, cy + s * 0.45f, cx + s * 0.22f, cy, c);
    rrect(cx + s * 0.24f, cy - s * 0.45f, s * 0.2f, s * 0.9f, 1, c, 255);
}

/* a quick-settings tile; minus / plus halves when act_minus is set */
static void tile(int x, int y, int w, int h, const char *label, const char *value, int on, int act, int act_minus, int act_plus)
{
    rrect(x, y, w, h, 9, on ? 0x2a2550 : C_PANEL, 255);
    if (on) rrect(x + 0.5f, y + 0.5f, w - 1, h - 1, 9, C_ACC, 50);
    text(x + w / 2, y + 16, 11, C_DIM, label, 1, w - 6);
    if (act_minus) {
        int pm = g_pressed == act_minus, pp = g_pressed == act_plus;
        circle(x + 11, y + h - 15, 8, pm ? C_ACCD : C_PANEL2, 255);
        circle(x + w - 11, y + h - 15, 8, pp ? C_ACCD : C_PANEL2, 255);
        fill(x + 8, y + h - 16, 7, 2, C_TEXT);
        fill(x + w - 15, y + h - 16, 7, 2, C_TEXT);
        fill(x + w - 12, y + h - 19, 2, 7, C_TEXT);
        text(x + w / 2, y + h - 10, 13, C_TEXT, value, 1, w - 38);
        hit(x, y, w / 2, h, act_minus);
        hit(x + w / 2, y, w - w / 2, h, act_plus);
    } else {
        text(x + w / 2, y + h - 10, 14, on ? C_TEXT : C_SUB, value, 1, w - 8);
        hit(x, y, w, h, act);
    }
}

void ctrl_render(const ctrl_view_t *v, uint16_t *px)
{
    g_px = px;
    g_nhits = 0;
    vgrad(0, CTRL_H, 0x141327, C_BG);

    /* header */
    fill(0, 0, CTRL_W, 46, C_PANEL);
    fill(0, 46, CTRL_W, 1, C_LINE);
    char badge[24] = "";
    if (v->local) snprintf(badge, sizeof badge, "OFFLINE");
    else if (v->height > 0) snprintf(badge, sizeof badge, "%dp", v->height);
    int bw = 0;
    if (badge[0]) {
        bw = ft_text_w(badge, 11) + 14;
        rrect(CTRL_W - 10 - bw, 9, bw, 18, 9, v->local ? 0x1f4a37 : C_PANEL2, 255);
        text(CTRL_W - 10 - bw / 2, 22, 11, v->local ? C_GREEN : C_SUB, badge, 1, 0);
    }
    text(12, 22, 15, C_TEXT, v->title, 0, CTRL_W - 30 - bw);
    int bx = CTRL_W - 10;   /* battery, right of the episode line: icon and percent */
    if (v->batt >= 0) {
        char bp[16];
        snprintf(bp, sizeof bp, "%d%%", v->batt);
        uint32_t bc = v->charging ? C_GREEN : v->batt <= 15 ? 0xf0627a : C_SUB;
        int tw = ft_text_w(bp, 11);
        text(bx, 40, 11, bc, bp, 2, 0);
        bx -= tw + 4;
        rrect(bx - 20, 31, 18, 10, 2, bc, 255);              /* body */
        rrect(bx - 19, 32, 16, 8, 1.5f, C_PANEL, 255);
        rrect(bx - 2, 34, 2, 4, 1, bc, 255);                 /* tip */
        float fw = 14.0f * (v->batt > 100 ? 100 : v->batt) / 100;
        if (fw > 0) rrect(bx - 18, 33, fw < 1.5f ? 1.5f : fw, 6, 1, bc, 255);
        bx -= 26;
    }
    text(12, 39, 12, C_ACC, v->sub, 0, bx - 12);

    /* seek bar */
    int hours = v->dur >= 3600;
    double pos = g_drag ? g_drag_t : v->seek_to >= 0 ? v->seek_to : v->pos;
    char a[16], b[16];
    fmt_time(a, sizeof a, pos, hours);
    fmt_time(b, sizeof b, v->dur, hours);
    text(BAR_X0, 74, 13, g_drag || v->seek_to >= 0 ? C_GOLD : C_TEXT, a, 0, 0);
    text(BAR_X1, 74, 13, C_SUB, v->dur > 0 ? b : "--:--", 2, 0);
    if ((v->buffering || v->paused) && !g_drag) {
        const char *st = v->buffering ? "Loading\xe2\x80\xa6" : "Paused";
        text(CTRL_W / 2, 74, 12, v->buffering ? C_GOLD : C_SUB, st, 1, 0);
    }
    float L = BAR_X1 - BAR_X0;
    rrect(BAR_X0, BAR_Y - 3, L, 6, 3, C_PANEL2, 255);
    if (v->dur > 0) {
        double fb = (v->pos + v->buffered) / v->dur, fp = pos / v->dur;
        if (fb > 1) fb = 1;
        if (fp > 1) fp = 1;
        if (fp < 0) fp = 0;
        if (fb > fp) rrect(BAR_X0, BAR_Y - 3, L * fb, 6, 3, 0x45455a, 255);
        if (fp > 0) rrect(BAR_X0, BAR_Y - 3, L * fp > 6 ? L * fp : 6, 6, 3, C_ACC, 255);
        float kx = BAR_X0 + L * fp;
        if (g_drag) circle(kx, BAR_Y, 13, C_ACC, 60);
        circle(kx, BAR_Y, g_drag ? 8 : 6.5f, C_TEXT, 255);
        if (g_drag) {   /* bubble with the target time */
            int w = ft_text_w(a, 14) + 16, bx = (int)kx - w / 2;
            if (bx < 4) bx = 4;
            if (bx + w > CTRL_W - 4) bx = CTRL_W - 4 - w;
            rrect(bx, 50, w, 22, 11, C_ACC, 255);
            text(bx + w / 2, 66, 14, C_TEXT, a, 1, 0);
        }
    }

    /* transport */
    int ty = 140;
    round_button(36, ty, 19, CT_STOP, C_PANEL);
    icon_stop(36, ty, 12, C_SUB);
    round_button(96, ty, 22, CT_BACK, C_PANEL);
    icon_jump(96, ty, 11, 0, C_TEXT);
    round_button(160, ty, 28, CT_PAUSE, C_ACC);
    if (v->paused) icon_play(163, ty, 22, C_TEXT);
    else icon_pause(160, ty, 22, C_TEXT);
    round_button(224, ty, 22, CT_FWD, C_PANEL);
    icon_jump(224, ty, 11, 1, C_TEXT);
    round_button(284, ty, 19, CT_NEXT, C_PANEL);
    icon_next(285, ty, 15, v->has_next ? C_TEXT : C_DIM);

    /* quick settings */
    int qy = 178, qh = 44;
    char s1[16], s2[16];
    snprintf(s1, sizeof s1, "%d%%", v->subsize);
    snprintf(s2, sizeof s2, "%d%%", v->vol);
    tile(6, qy, 68, qh, "Subtitles", !v->has_subs ? "none" : v->subs_on ? "On" : "Off", v->has_subs && v->subs_on, CT_SUBS, 0, 0);
    tile(78, qy, 80, qh, "Text size", s1, 0, 0, CT_SUB_MINUS, CT_SUB_PLUS);
    tile(162, qy, 80, qh, "Volume", s2, 0, 0, CT_VOL_MINUS, CT_VOL_PLUS);
    tile(246, qy, 68, qh, "Top screen", v->wide ? "800 px" : "400 px", v->wide, CT_WIDE, 0, 0);

    /* status line */
    char st[160];
    if (v->note && v->note[0]) snprintf(st, sizeof st, "%s", v->note);
    else if (v->local) snprintf(st, sizeof st, "From the SD card \xc2\xb7 %d fps \xc2\xb7 SELECT screen off", v->fps);
    else snprintf(st, sizeof st, "Buffer %d s \xc2\xb7 %.0f kbit/s \xc2\xb7 %d fps \xc2\xb7 SELECT screen off", (int)v->buffered, v->kbps, v->fps);
    text(CTRL_W / 2, 236, 10, C_DIM, st, 1, CTRL_W - 16);
}
