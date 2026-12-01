/*
 * Miruro3DS - ani-cli for the New 3DS.
 * Same source and flow as ani-cli 5.2.0 (miruro -> provider servers -> HLS),
 * playback through the hardware H.264 decoder, soft subtitles on screen.
 *
 * Graphical interface: gui.c. This file: settings, history, playback glue and the classic
 * text interface (top screen: lists, bottom screen: help, status, log).
 * Files: sdmc:/3ds/Miruro3DS/{history.txt,covers.txt,config.txt,log.txt}
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <malloc.h>
#include <sys/stat.h>
#include "net.h"
#include "scrape.h"
#include "subs.h"
#include "overlay.h"
#include "vp.h"
#include "app.h"
#include "ft.h"
#include "ctrl.h"
#include "dl.h"
#include "upd.h"

/* libctru's default main stack is 32 KB; ffmpeg's stream probing decodes
 * H.264 on this thread and needs much more (crashed in ff_h264 at 0.1) */
u32 __stacksize__ = 2 * 1024 * 1024;

#define DIR "sdmc:/3ds/Miruro3DS"
#define SOC_SIZE 0x200000
#define ROWS 24                 /* list rows on the top screen */

static PrintConsole top, bot;   /* bot: rows 0-17 of the bottom screen (help, log) */
static PrintConsole setc;       /* rows 18-29: touch settings, playback status */
#define SET_Y 18                /* first character row of setc */
static FILE *g_logf;

/* ------------------------------------------------------------ state */
/* key: "al:<anilist>:<miruro id>" (ani-cli keys history on AniList, the miruro id is only a cache),
 * "mi:<miruro id>" for shows without AniList id; anything else is a 0.1.x hianime slug */
hist_t g_hist[HIST_MAX];
int g_nhist;

char g_mode[8] = "sub";
int g_subs_on = 1;
int g_maxq = 480;        /* largest stream height to pick when smaller ones exist */
int g_wide = 1;                 /* 800 px top screen (videos and the graphical interface) */
int g_subsize = 100;     /* subtitle size in percent (D-pad up/down while playing) */
int g_bot_off;                  /* bottom screen backlight off (SELECT) */
int g_ui_text;                  /* classic text interface (config ui=text) */
int g_pics = 1;                 /* cover pictures in the graphical interface */
int g_dlq = 480;                /* height downloads are saved in (at most) */
int g_dlpar = 4;                /* segments downloaded at once */
int g_eco;                      /* eco power mode: downloads use the app core only */
int g_updchk = 1;               /* look for a new version at start */
static const char *g_help = "";  /* help text of the current screen, to redraw it */

static anime_t *g_res;          /* search results */
static int g_nres;
static char g_query[256];
static char g_res_next[512];      /* cursor of the next results page ("" none) */

anime_t g_show;                 /* the show whose episodes are listed */
episode_t *g_eps;
int g_neps;

static subs_t g_subs;           /* current subtitle track */
static char g_subs_url[1024];   /* ... and where it came from */
static source_t *g_src;         /* servers of the current episode */
static int g_nsrc;

/* ------------------------------------------------------------ output */
static void present(void) { gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank(); }

static LightLock g_loglock;

/* log.txt only (any thread) */
/* links in log.txt are cut to host + file name: the log still shows which server and file it was,
 * but a shared log holds no working link (no token, no path). The debug file keeps them whole. */
static void redact(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    while (*in && n + 1 < cap) {
        if (vp_debug || (strncmp(in, "http://", 7) && strncmp(in, "https://", 8))) { out[n++] = *in++; continue; }
        const char *h = strstr(in, "://") + 3, *e = h;
        while (*e && !strchr(" \t\n\r\"'()<>", *e)) e++;          /* end of the link */
        const char *p = h;
        while (p < e && *p != '/' && *p != '?') p++;                 /* end of the host */
        const char *q = p;
        while (q < e && *q != '?' && *q != '#') q++;                 /* end of the path */
        const char *f = q;
        while (f > p && f[-1] != '/') f--;                            /* last path part */
        int multi = f > p + 1;
        n += snprintf(out + n, cap - n, "%.*s%s%.*s%s", (int)(p - in), in, multi ? "/\xe2\x80\xa6/" : (p < q ? "/" : ""),
                      (int)(q - f), f, q < e ? "?(hidden)" : "");
        if (n >= cap) n = cap - 1;
        in = e;
    }
    out[n] = 0;
}

static void log_put(const char *s)   /* to log.txt, under the lock */
{
    char r[700];
    redact(s, r, sizeof r);
    LightLock_Lock(&g_loglock);
    fputs(r, g_logf);
    if (!r[0] || r[strlen(r) - 1] != '\n') fputc('\n', g_logf);
    fflush(g_logf);
    LightLock_Unlock(&g_loglock);
}

void app_log(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (!g_logf) return;
    log_put(b);
}

static void logf_(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (g_logf && b[0] && strcmp(b, "\n")) log_put(b);
    if (g_gui) return;   /* the graphical interface owns the screens (no console framebuffer) */
    consoleSelect(&bot);
    printf("%.118s", b);
    consoleSelect(&top);
}

/* ------------------------------------------------------------ touch settings */
enum { S_MODE, S_SUBS, S_MAXQ, S_WIDE, S_SCREEN, S_SUBSIZE, S_COUNT };
typedef struct { int id, row; } slot_t;   /* row: setc row of the setting's text */
static int g_hit_row[S_COUNT] = { -9, -9, -9, -9, -9, -9 };   /* screen text row (0-29) where each setting was drawn */
/* no bottom screen slot: it goes off only while a video plays, with SELECT */
static const slot_t menu_slots[] = { { S_MODE, 1 }, { S_SUBS, 3 }, { S_MAXQ, 5 }, { S_WIDE, 7 }, { S_SUBSIZE, 9 } };
static const slot_t play_slots[] = { { S_SUBS, 4 }, { S_WIDE, 6 }, { S_SUBSIZE, 8 } };
#define NSLOTS(v) ((int)(sizeof v / sizeof *v))

static int g_switch_ui;   /* SELECT in the classic interface: every screen backs out, home() switches */

void bottom_light(int on)
{
    if (R_FAILED(gspLcdInit())) return;
    if (on) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    else GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
    gspLcdExit();
}

static void apply_setting(int id)
{
    switch (id) {
    case S_MODE: strcpy(g_mode, strcmp(g_mode, "sub") ? "sub" : "dub"); break;
    case S_SUBS: g_subs_on = !g_subs_on; break;
    case S_MAXQ: g_maxq = g_maxq == 480 ? 720 : 480; break;
    case S_WIDE: g_wide = !g_wide; break;
    case S_SCREEN: g_bot_off = !g_bot_off; bottom_light(!g_bot_off); break;
    case S_SUBSIZE: g_subsize = 100; overlay_set_size(100); break;   /* the "reset" button */
    }
    save_config();
}

/* setting under the touched point, or -1: the nearest drawn setting within one text row
 * (8 px) above or below its text, so the tap area is centred on what you see */
static int touched_slot(const slot_t *v, int n)
{
    touchPosition t;
    hidTouchRead(&t);
    int best = -1, bd = 99;
    for (int i = 0; i < n; i++) {
        int cy = g_hit_row[v[i].id] * 8 + 4;     /* centre of the text row in pixels */
        int d = t.py > cy ? t.py - cy : cy - t.py;
        if (d <= 12 && d < bd) { bd = d; best = v[i].id; }
    }
    return best;
}

static void draw_slots(const slot_t *v, int n)
{
    static const char *name[] = { "Audio", "Subtitles", "Max quality", "Top screen", "Bottom screen", "Subtitle size" };
    consoleSelect(&setc);
    for (int i = 0; i < n; i++) {
        const char *a, *b;
        int first;
        if (v[i].id == S_SUBSIZE) {   /* value + reset button; D-pad up/down changes it while playing */
            printf("\x1b[%d;1H\x1b[2K  %-14s%3d%%  \x1b[30;47m reset \x1b[0m \x1b[2m\x18\x19 D-pad\x1b[0m", v[i].row + 1,
                   name[S_SUBSIZE], g_subsize);
            g_hit_row[S_SUBSIZE] = (setc.windowY - 1) + (setc.cursorY - 1);
            continue;
        }
        switch (v[i].id) {
        case S_MODE: a = "sub"; b = "dub"; first = !strcmp(g_mode, "sub"); break;
        case S_SUBS: a = "on"; b = "off"; first = g_subs_on; break;
        case S_MAXQ: a = "480p"; b = "720p"; first = g_maxq == 480; break;
        case S_WIDE: a = "400 px"; b = "800 px"; first = !g_wide; break;
        default: a = "on"; b = "off"; first = !g_bot_off; break;
        }
        printf("\x1b[%d;1H\x1b[2K  %-14s%s %s \x1b[0m %s %s \x1b[0m", v[i].row + 1, name[v[i].id],
               first ? "\x1b[30;47m" : "\x1b[2m", a, first ? "\x1b[2m" : "\x1b[30;47m", b);
        g_hit_row[v[i].id] = (setc.windowY - 1) + (setc.cursorY - 1);   /* 0-based screen row of the text */
    }
    consoleSelect(&top);
}

static void menu_settings(void)
{
    for (int i = 0; i < S_COUNT; i++) g_hit_row[i] = -9;
    consoleSelect(&setc);
    consoleClear();
    draw_slots(menu_slots, NSLOTS(menu_slots));
}

static void bottom_help(const char *lines)
{
    g_help = lines;
    consoleSelect(&setc);
    consoleClear();
    if (*lines) menu_settings();   /* empty help = playback / message screens */
    consoleSelect(&bot);
    consoleClear();
    printf("\x1b[36;1mMiruro3DS " VERSION "\x1b[0m  \x1b[33m%s\x1b[0m  subs \x1b[33m%s\x1b[0m  max \x1b[33m%dp\x1b[0m\n", g_mode, g_subs_on ? "on" : "off", g_maxq);
    printf("\x1b[2m---------------------------------------\x1b[0m\n");
    if (*lines) {   /* no second rule when there is no help text (playback screen) */
        printf("%s", lines);
        printf("\x1b[2m---------------------------------------\x1b[0m\n");
    }
    consoleSelect(&top);
}

static void busy(const char *what)
{
    if (g_gui) { gui_busy(what); return; }
    consoleSelect(&bot);
    printf("\x1b[33m%s...\x1b[0m\n", what);
    consoleSelect(&top);
    present();
}

/* titles are UTF-8, the console font is CP437: a converted copy (4 rotating buffers) */
static const char *con(const char *s)
{
    static char b[4][256];
    static int k;
    char *o = b[k++ & 3];
    snprintf(o, 256, "%s", s ? s : "");
    text_437(o);
    return o;
}

/* history titles written by 0.2.x are CP437: back to UTF-8 (valid UTF-8 is left alone) */
static int utf8_ok(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        int n;
        if (*p < 0x80) n = 0;
        else if (*p >= 0xC2 && *p <= 0xDF) n = 1;
        else if (*p >= 0xE0 && *p <= 0xEF) n = 2;
        else if (*p >= 0xF0 && *p <= 0xF4) n = 3;
        else return 0;
        p++;
        while (n--) { if ((*p & 0xC0) != 0x80) return 0; p++; }
    }
    return 1;
}

static void utf8_fix(char *s, size_t cap)
{
    static const unsigned short cp437[128] = {
        0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
        0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
        0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
        0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
        0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
        0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
        0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
        0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
    };
    if (utf8_ok(s)) return;
    char o[600];
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && n + 4 < sizeof o && n + 4 < cap; p++) {
        unsigned c = *p < 0x80 ? *p : cp437[*p - 0x80];
        if (c < 0x80) o[n++] = c;
        else if (c < 0x800) { o[n++] = 0xC0 | c >> 6; o[n++] = 0x80 | (c & 63); }
        else { o[n++] = 0xE0 | c >> 12; o[n++] = 0x80 | ((c >> 6) & 63); o[n++] = 0x80 | (c & 63); }
    }
    o[n] = 0;
    memcpy(s, o, n + 1);
}

/* fit a string into n columns */
static void fit(char *out, const char *in, int n)
{
    int L = strlen(in);
    if (L <= n) { strcpy(out, in); return; }
    memcpy(out, in, n - 2);
    strcpy(out + n - 2, "..");
}

/* ------------------------------------------------------------ files */
void save_config(void)
{
    FILE *f = fopen(DIR "/config.txt", "w");
    if (!f) return;
    fprintf(f, "mode=%s\nsubs=%d\nmaxq=%d\nwide=%d\nsubsize=%d\nui=%s\npics=%d\nvol=%d\ndlq=%d\ndlpar=%d\npower=%s\nupdates=%d\n", g_mode, g_subs_on, g_maxq, g_wide, g_subsize,
            g_ui_text ? "text" : "gui", g_pics, vp_gain, g_dlq, g_dlpar, g_eco ? "eco" : "normal", g_updchk);
    fclose(f);
}

static void load_config(void)
{
    FILE *f = fopen(DIR "/config.txt", "r");
    if (!f) return;
    char l[128];
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "mode=dub", 8)) strcpy(g_mode, "dub");
        if (!strncmp(l, "mode=sub", 8)) strcpy(g_mode, "sub");
        if (!strncmp(l, "subs=", 5)) g_subs_on = atoi(l + 5) != 0;
        if (!strncmp(l, "maxq=", 5)) g_maxq = atoi(l + 5) >= 720 ? 720 : 480;
        if (!strncmp(l, "wide=", 5)) g_wide = atoi(l + 5) != 0;
        if (!strncmp(l, "subsize=", 8)) { overlay_set_size(atoi(l + 8)); g_subsize = overlay_size(); }
        if (!strncmp(l, "ui=text", 7)) g_ui_text = 1;
        if (!strncmp(l, "ui=gui", 6)) g_ui_text = 0;
        if (!strncmp(l, "pics=", 5)) g_pics = atoi(l + 5) != 0;
        if (!strncmp(l, "dlpar=", 6)) { int n = atoi(l + 6); g_dlpar = n < 1 ? 1 : n > 9 ? 9 : n; }
        if (!strncmp(l, "updates=", 8)) g_updchk = atoi(l + 8) != 0;
        if (!strncmp(l, "power=", 6)) g_eco = !strncmp(l + 6, "eco", 3);
        if (!strncmp(l, "dlq=", 4)) { int q = atoi(l + 4); g_dlq = q >= 720 ? 720 : q > 360 ? 480 : 360; }
        if (!strncmp(l, "vol=", 4)) { int v = atoi(l + 4); vp_gain = v < 25 ? 25 : v > 400 ? 400 : v; }
    }
    fclose(f);
}

void load_history(void)
{
    g_nhist = 0;
    FILE *f = fopen(DIR "/history.txt", "r");
    if (!f) return;
    char l[512];
    while (g_nhist < HIST_MAX && fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char *t1 = strchr(l, '\t');
        if (!t1) continue;
        *t1++ = 0;
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = 0;
        hist_t *h = &g_hist[g_nhist++];
        snprintf(h->key, sizeof h->key, "%s", l);
        snprintf(h->ep, sizeof h->ep, "%s", t1);
        snprintf(h->title, sizeof h->title, "%s", t2);
        h->cover[0] = 0;
        utf8_fix(h->title, sizeof h->title);
    }
    fclose(f);
    /* the covers the graphical interface shows: an own file, so history.txt keeps its format */
    f = fopen(DIR "/covers.txt", "r");
    if (!f) return;
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char *t = strchr(l, '\t');
        if (!t) continue;
        *t++ = 0;
        for (int i = 0; i < g_nhist; i++)
            if (!strcmp(g_hist[i].key, l)) snprintf(g_hist[i].cover, sizeof g_hist[i].cover, "%s", t);
    }
    fclose(f);
}

void save_history(void)
{
    FILE *f = fopen(DIR "/history.txt", "w");
    if (!f) return;
    for (int i = 0; i < g_nhist; i++) fprintf(f, "%s\t%s\t%s\n", g_hist[i].key, g_hist[i].ep, g_hist[i].title);
    fclose(f);
    f = fopen(DIR "/covers.txt", "w");
    if (!f) return;
    for (int i = 0; i < g_nhist; i++) if (g_hist[i].cover[0]) fprintf(f, "%s\t%s\n", g_hist[i].key, g_hist[i].cover);
    fclose(f);
}

void make_key(const anime_t *a, char *out, size_t cap)
{
    if (a->al[0]) snprintf(out, cap, "al:%s:%s", a->al, a->id);
    else snprintf(out, cap, "mi:%s", a->id);
}

/* 1 = current format (al / id filled), 0 = a 0.1.x hianime entry */
int parse_key(const char *key, anime_t *a)
{
    a->al[0] = a->id[0] = 0;
    if (!strncmp(key, "al:", 3)) {
        const char *c = strchr(key + 3, ':');
        int n = c ? (int)(c - key - 3) : (int)strlen(key + 3);
        snprintf(a->al, sizeof a->al, "%.*s", n, key + 3);
        if (c) snprintf(a->id, sizeof a->id, "%s", c + 1);
        return 1;
    }
    if (!strncmp(key, "mi:", 3)) { snprintf(a->id, sizeof a->id, "%s", key + 3); return 1; }
    return 0;
}

int hist_find(const anime_t *a)
{
    for (int i = 0; i < g_nhist; i++) {
        anime_t h;
        if (!parse_key(g_hist[i].key, &h)) continue;
        if (a->al[0] && h.al[0] ? !strcmp(a->al, h.al) : (h.id[0] && !strcmp(a->id, h.id))) return i;
    }
    return -1;
}

/* move/insert the show to the top with its last watched episode */
static void history_update(const anime_t *a, const char *ep)
{
    hist_t h;
    int i = hist_find(a);
    make_key(a, h.key, sizeof h.key);
    snprintf(h.title, sizeof h.title, "%s", a->title);
    snprintf(h.ep, sizeof h.ep, "%s", ep);
    snprintf(h.cover, sizeof h.cover, "%s", a->cover[0] ? a->cover : i >= 0 ? g_hist[i].cover : "");
    if (i < 0) { if (g_nhist < HIST_MAX) g_nhist++; i = g_nhist - 1; }
    memmove(&g_hist[1], &g_hist[0], i * sizeof h);
    g_hist[0] = h;
    save_history();
}

const char *history_ep(const anime_t *a)
{
    int i = hist_find(a);
    return i >= 0 ? g_hist[i].ep : NULL;
}

/* ------------------------------------------------------------ generic list */
typedef void (*row_fn)(int i, char *out, int width);

/* draws `n` rows with selection `sel`, scrolled so sel is visible */
static void draw_list(const char *title, int n, int sel, row_fn row, const char *footer)
{
    consoleSelect(&top);
    consoleClear();
    char t[51];
    fit(t, con(title), 50);
    printf("\x1b[1;1H\x1b[36;1m%s\x1b[0m\n", t);
    printf("\x1b[2m-------------------------------------------------\x1b[0m");
    int first = sel - ROWS / 2;
    if (first > n - ROWS) first = n - ROWS;
    if (first < 0) first = 0;
    for (int r = 0; r < ROWS && first + r < n; r++) {
        int i = first + r;
        char line[64];
        row(i, line, 47);
        if (i == sel) { int L = strlen(line); while (L < 48) line[L++] = ' '; line[L] = 0; }
        printf("\x1b[%d;1H%s%s\x1b[0m", 3 + r, i == sel ? "\x1b[30;47m>" : " ", line);
    }
    if (n > ROWS) printf("\x1b[28;1H\x1b[2m%d/%d\x1b[0m", sel + 1, n);
    if (footer) printf("\x1b[29;1H%s", footer);
    present();
}

/* standard list navigation; returns key that ended it (A/B/X/Y/START/SELECT) */
static u32 list_nav(int *sel, int n, u32 k)
{
    if (!n) return 0;
    if (k & KEY_DOWN) *sel = (*sel + 1) % n;
    if (k & KEY_UP) *sel = (*sel - 1 + n) % n;
    if (k & KEY_RIGHT) { *sel += ROWS; if (*sel >= n) *sel = n - 1; }
    if (k & KEY_LEFT) { *sel -= ROWS; if (*sel < 0) *sel = 0; }
    if (k & KEY_R) { *sel += 100; if (*sel >= n) *sel = n - 1; }
    if (k & KEY_L) { *sel -= 100; if (*sel < 0) *sel = 0; }
    return k & (KEY_A | KEY_B | KEY_X | KEY_Y | KEY_START | KEY_SELECT);
}

static u32 wait_keys(void)
{
    while (aptMainLoop()) {
        if (g_switch_ui) return KEY_B | KEY_START;
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & KEY_SELECT) { g_switch_ui = 1; return KEY_B | KEY_START; }   /* graphical interface */
        if ((k & KEY_TOUCH) && *g_help) {
            int id = touched_slot(menu_slots, NSLOTS(menu_slots));
            if (id >= 0) { apply_setting(id); bottom_help(g_help); return KEY_TOUCH; }   /* callers redraw */
            k &= ~KEY_TOUCH;
        }
        if (k) return k;
        u32 h = hidKeysHeld();
        static int rep;
        if (h & (KEY_UP | KEY_DOWN)) { if (++rep > 18 && rep % 3 == 0) return h & (KEY_UP | KEY_DOWN); }
        else rep = 0;
        gspWaitForVBlank();
    }
    return KEY_START;
}

/* ------------------------------------------------------------ subtitles in the background */
/* Loaded while the video opens (one HTTPS request less before the picture); the main thread
 * swaps them in (subs_take) from the player's callbacks, where sub_text reads g_subs. */
typedef struct { char url[1024]; char ref[8][256]; char org[8][128]; int nref; } subjob_t;
static subjob_t g_sj;
static subs_t g_subs_new;
static atomic_int g_subs_ready;
static atomic_int g_subs_abort;
static Thread g_subs_th;

static void subs_worker(void *arg)
{
    long st = 0;
    char err[200] = "";
    char *v = NULL;
    for (int i = 0; i < g_sj.nref && !atomic_load(&g_subs_abort) && !(v && st == 200); i++) {
        free(v);
        v = net_get_cancel(g_sj.url, g_sj.ref[i], g_sj.org[i], &g_subs_abort, &st, NULL, err, sizeof err);
    }
    if (atomic_load(&g_subs_abort)) { free(v); return; }
    memset(&g_subs_new, 0, sizeof g_subs_new);
    if (v && st == 200) app_log("subtitles: %d lines", subs_parse(&g_subs_new, v));
    else app_log("subtitles failed (%ld %s)", st, v ? "" : err);
    free(v);
    g_subs_ready = 1;
}

static void subs_join(void)
{
    if (g_subs_th) { threadJoin(g_subs_th, U64_MAX); threadFree(g_subs_th); g_subs_th = NULL; }
}

/* a new episode: subtitles still loading for the last one are thrown away */
static void subs_cancel(void)
{
    atomic_store(&g_subs_abort, 1);
    subs_join();
    if (g_subs_ready) { subs_free(&g_subs_new); g_subs_ready = 0; }
}

/* main thread: the loaded subtitles become the current ones */
static void subs_take(void)
{
    if (!g_subs_ready) return;
    subs_join();
    g_subs_ready = 0;
    subs_free(&g_subs);
    g_subs = g_subs_new;
    memset(&g_subs_new, 0, sizeof g_subs_new);
    overlay_reset();
}

/* start loading s's subtitles; the referers to try: s's, then other servers' of the provider
 * (the subtitle host may only accept another server's, e.g. bee: megaplay works, vidtube 403) */
static void subs_start(const source_t *s)
{
    subs_cancel();
    atomic_store(&g_subs_abort, 0);
    memset(&g_sj, 0, sizeof g_sj);
    snprintf(g_sj.url, sizeof g_sj.url, "%s", s->subs);
    for (int i = -1; i < g_nsrc && g_sj.nref < 8; i++) {
        const source_t *h = i < 0 ? s : &g_src[i];
        if (i >= 0 && (strcmp(h->provider, s->provider) || strcmp(h->subs, s->subs) || !strcmp(h->referer, s->referer))) continue;
        snprintf(g_sj.ref[g_sj.nref], sizeof g_sj.ref[0], "%s", h->referer);
        snprintf(g_sj.org[g_sj.nref], sizeof g_sj.org[0], "%s", h->origin);
        g_sj.nref++;
    }
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_subs_th = threadCreate(subs_worker, NULL, 96 * 1024, prio + 1, -2, false);
    if (!g_subs_th) { subs_worker(NULL); subs_take(); }
}

/* ------------------------------------------------------------ battery */
static int g_mcu_ok;

/* percent from the MCU (mcu::HWC); without it the 0-5 level of ptm:u. Read every 10 s at most */
int battery(int *charging)
{
    static int pct = -1, chg;
    static u64 last;
    u64 now = osGetTime();
    if (pct < 0 || now - last >= 10000) {
        last = now;
        u8 v = 0;
        if (g_mcu_ok && R_SUCCEEDED(MCUHWC_GetBatteryLevel(&v))) pct = v > 100 ? 100 : v;
        else if (R_SUCCEEDED(PTMU_GetBatteryLevel(&v))) pct = v * 20;
        u8 c = 0;
        if (R_SUCCEEDED(PTMU_GetBatteryChargeState(&c))) chg = c != 0;
    }
    if (charging) *charging = chg;
    return pct;
}

/* ------------------------------------------------------------ playback positions */
/* positions.txt: "<history key>|<episode>|<seconds>" per line, newest first, at most POS_MAX.
 * An episode watched to the end (or nearly) is removed, so it starts from the beginning again. */
#define POS_MAX 200
typedef struct { char key[160]; char ep[16]; int sec; } pos_t;
static pos_t *g_posv;
static int g_npos, g_pos_loaded;

static void pos_load(void)
{
    if (g_pos_loaded) return;
    g_pos_loaded = 1;
    g_posv = calloc(POS_MAX, sizeof *g_posv);
    if (!g_posv) return;
    FILE *f = fopen(DIR "/positions.txt", "r");
    if (!f) return;
    char l[256];
    while (g_npos < POS_MAX && fgets(l, sizeof l, f)) {
        char *a = strchr(l, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (!b) continue;
        *a = *b = 0;
        pos_t *p = &g_posv[g_npos++];
        snprintf(p->key, sizeof p->key, "%s", l);
        snprintf(p->ep, sizeof p->ep, "%s", a + 1);
        p->sec = atoi(b + 1);
    }
    fclose(f);
}

static void pos_save(void)
{
    FILE *f = fopen(DIR "/positions.tmp", "w");
    if (!f) return;
    for (int i = 0; i < g_npos; i++) fprintf(f, "%s|%s|%d\n", g_posv[i].key, g_posv[i].ep, g_posv[i].sec);
    if (fclose(f) == 0) { remove(DIR "/positions.txt"); rename(DIR "/positions.tmp", DIR "/positions.txt"); }
}

static int pos_find(const char *key, const char *ep)
{
    for (int i = 0; i < g_npos; i++) if (!strcmp(g_posv[i].key, key) && !strcmp(g_posv[i].ep, ep)) return i;
    return -1;
}

double pos_get(const anime_t *a, const char *ep)
{
    pos_load();
    if (!g_posv) return 0;
    char key[160];
    make_key(a, key, sizeof key);
    int i = pos_find(key, ep);
    return i >= 0 ? g_posv[i].sec : 0;
}

/* remember where episode ep of a stopped (pos, dur); finished or barely started: forget it */
static void pos_put(const anime_t *a, const char *ep, double pos, double dur)
{
    pos_load();
    if (!g_posv) return;
    char key[160];
    make_key(a, key, sizeof key);
    int i = pos_find(key, ep);
    if (i >= 0) { memmove(&g_posv[i], &g_posv[i + 1], (g_npos - i - 1) * sizeof *g_posv); g_npos--; }
    int done = dur > 0 && (pos >= dur - 90 || pos >= dur * 0.95);   /* the end credits count as watched */
    if (pos >= 20 && !done) {
        if (g_npos == POS_MAX) g_npos--;   /* the oldest goes */
        memmove(&g_posv[1], &g_posv[0], g_npos * sizeof *g_posv);
        snprintf(g_posv[0].key, sizeof g_posv[0].key, "%s", key);
        snprintf(g_posv[0].ep, sizeof g_posv[0].ep, "%s", ep);
        g_posv[0].sec = (int)pos;
        g_npos++;
    } else if (i < 0) return;   /* nothing changed */
    pos_save();
}

/* ------------------------------------------------------------ player glue */
static double g_dur, g_pos;
static int g_next_req;
static const char *g_play_mode;
static volatile int g_playing, g_woke;   /* resume after sleep or HOME */
static volatile int g_asleep;            /* lid closed while playing: the position is frozen */
static double g_sleep_pos;               /* where the picture was when the lid closed */
static volatile int g_reopen;            /* screen width changed during playback */

/* newest player log line; written by any thread, shown by the main thread */
static char g_lastlog[160];
static volatile int g_lastlog_new;
static volatile u64 g_lastlog_t;

/* 804 MHz always; the New 3DS L2 cache unless sdmc:/3ds/Miruro3DS/nol2 exists (turning it off did
 * not change the repeated pictures). Re-applied after HOME, where libctru resets it. */
static int g_l2;
static void cpu_config(void)
{
    FILE *f = fopen(DIR "/nol2", "r");
    g_l2 = f == NULL;
    if (f) fclose(f);
    Result r = -1;
    if (R_SUCCEEDED(ptmSysmInit())) { r = PTMSYSM_ConfigureNew3DSCPU(g_l2 ? 3 : 1); ptmSysmExit(); }
    if (g_logf) { fprintf(g_logf, "cpu: 804MHz, L2 %s (r=%08lx)\n", g_l2 ? "on" : "off", r); fflush(g_logf); }
}
static void cpu_hook(APT_HookType t, void *p)
{
    (void)p;
    if (t == APTHOOK_ONRESTORE || t == APTHOOK_ONWAKEUP) cpu_config();
    /* the console slept with the lid closed (the app is not runnable in sleep): Wi-Fi was off,
     * so the open connections are dead. Stop the player; play_episode reopens at the same spot. */
    /* lid closed: note where the picture is right now and stop the player, so nothing after this
     * point (late audio buffers, a clock jump at wake-up) can move the position forward */
    if (t == APTHOOK_ONSLEEP && g_playing && !g_asleep) {
        g_sleep_pos = g_pos;
        g_asleep = 1;
        vp_quit_req = 1;
        vp_net_abort = 1;
    }
    if (t == APTHOOK_ONWAKEUP && g_playing) {
        g_woke = 1;
        vp_quit_req = 1;
        vp_net_abort = 1;
    }
    if (t == APTHOOK_ONWAKEUP && g_bot_off) bottom_light(0);
}

/* after sleep the console needs a few seconds to rejoin the access point */
static int wait_wifi(int secs)
{
    for (int i = 0; i < secs * 10; i++) {
        u32 st = 0;
        if (R_SUCCEEDED(ACU_GetWifiStatus(&st)) && st) return 1;
        svcSleepThread(100000000LL);
    }
    return 0;
}

/* the touch controls on the bottom screen while a video plays (ctrl.c) */
static ctrl_view_t g_cv;
static char g_cv_title[200], g_cv_sub[200];
static u16 g_cpx[CTRL_W * CTRL_H];
static u64 g_cv_drawn;

static void ctrl_present(void)
{
    if (g_bot_off || !ft_ok()) return;
    g_cv.title = g_cv_title;
    g_cv.sub = g_cv_sub;
    g_cv.subs_on = g_subs_on;
    g_cv.has_subs = g_subs.n > 0;
    g_cv.subsize = g_subsize;
    g_cv.vol = vp_gain;
    g_cv.wide = g_wide;
    g_cv.batt = battery(&g_cv.charging);
    ctrl_render(&g_cv, g_cpx);
    u16 *fb = (u16 *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);   /* 240x320, rotated */
    for (int x = 0; x < CTRL_W; x++) {
        u16 *col = fb + x * CTRL_H + CTRL_H - 1;
        const u16 *src = g_cpx + x;
        for (int y = 0; y < CTRL_H; y++, src += CTRL_W) *col-- = *src;
    }
    GSPGPU_FlushDataCache(fb, CTRL_W * CTRL_H * 2);
    g_cv_drawn = osGetTime();
}

/* the controls for the next video: title and episode line, offline or not, next available */
static void ctrl_setup(const char *show, const episode_t *e, int local, int has_next)
{
    memset(&g_cv, 0, sizeof g_cv);
    snprintf(g_cv_title, sizeof g_cv_title, "%s", show);
    if (e->title[0]) snprintf(g_cv_sub, sizeof g_cv_sub, "Episode %s \xc2\xb7 %s", e->num, e->title);
    else snprintf(g_cv_sub, sizeof g_cv_sub, "Episode %s", e->num);
    g_cv.local = local;
    g_cv.has_next = has_next;
    g_cv.seek_to = -1;
    ctrl_reset();
}

static const episode_t *g_play_ep;   /* the episode playing (for the saved position) */
static const char *g_play_prov, *g_play_srv;
static u64 g_t_req;                  /* when the episode was chosen (timing in log.txt) */
static int g_t_shown;

/* background prefetch of the next episode's server list & master playlist near the end of an episode */
typedef struct { char id[96], ep[16], mode[8]; int maxq; } next_pref_t;
static next_pref_t g_np;
static Thread g_np_th;
static volatile int g_np_done;
static int g_np_started;

static void next_pref_worker(void *arg)
{
    (void)arg;
    ani_prefetch(g_np.id, g_np.ep, g_np.mode, g_np.maxq);
    g_np_done = 1;
}

static void next_pref_reap(int wait)
{
    if (!g_np_th) return;
    if (!wait && !g_np_done) return;
    threadJoin(g_np_th, U64_MAX);
    threadFree(g_np_th);
    g_np_th = NULL;
    g_np_done = 0;
}

static int next_pref_stop(void)
{
    if (!g_np_th) return 0;
    if (R_SUCCEEDED(threadJoin(g_np_th, 3000000000ULL))) {
        threadFree(g_np_th);
        g_np_th = NULL;
        g_np_done = 0;
        return 0;
    }
    return 1;
}

static void next_pref_start(const char *id, const char *ep, const char *mode, int maxq)
{
    next_pref_reap(0);
    if (g_np_th || !id || !id[0] || !ep || !ep[0]) return;
    if (ani_sources_cached(id, ep, mode)) return;
    snprintf(g_np.id, sizeof g_np.id, "%s", id);
    snprintf(g_np.ep, sizeof g_np.ep, "%s", ep);
    snprintf(g_np.mode, sizeof g_np.mode, "%s", mode);
    g_np.maxq = maxq;
    g_np_done = 0;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_np_th = threadCreate(next_pref_worker, NULL, 96 * 1024, prio + 2, -2, false);
}

static void vp_status_cb(const char *title, const vp_state *st)
{
    subs_take();
    next_pref_reap(0);
    if (!g_t_shown && !st->buffering && st->pos > 0) {
        g_t_shown = 1;
        if (g_play_prov && g_play_prov[0]) ani_prefer(g_play_prov, g_play_srv);
        app_log("timing: picture %llu ms after choosing the episode", osGetTime() - g_t_req);
    }
    g_dur = st->dur;
    if ((!st->buffering || st->pos > 0) && !g_asleep) g_pos = st->pos;
    if (g_play_ep && !g_np_started && !g_asleep && g_dur > 60 && g_pos > g_dur - 150) {
        int next_i = (int)(g_play_ep - g_eps) + 1;
        if (next_i > 0 && next_i < g_neps) {
            int li = dl_find(&g_show, g_eps[next_i].num, g_play_mode);
            dl_t dd;
            if (li < 0 || !dl_get(li, &dd) || dd.state != DL_DONE) {
                g_np_started = 1;
                next_pref_start(g_show.id, g_eps[next_i].num, g_play_mode, g_maxq);
            }
        }
    }
    static u64 last_save;
    if (g_play_ep && g_pos > 20 && osGetTime() - last_save > 30000) {
        last_save = osGetTime();
        pos_put(&g_show, g_play_ep->num, g_pos, g_dur);
    }
    g_cv.pos = st->pos;
    g_cv.dur = st->dur;
    g_cv.buffered = st->buffered;
    g_cv.seek_to = st->seek_to;
    g_cv.paused = st->paused;
    g_cv.buffering = st->buffering;
    g_cv.height = st->height;
    g_cv.kbps = st->net_kbps;
    g_cv.fps = st->fps_drawn;
    g_cv.note = st->buffering && g_lastlog[0] && osGetTime() - g_lastlog_t < 4000 ? g_lastlog : NULL;
    if (!ft_ok()) {   /* no font: the classic status lines */
        consoleSelect(&setc);
        int p = (int)st->pos, d = (int)st->dur;
        printf("\x1b[1;1H\x1b[2K\x1b[36m%s %d:%02d/%d:%02d %dp\x1b[0m", st->paused ? "PAUSED " : st->buffering ? "loading" : "playing",
               p / 60, p % 60, d / 60, d % 60, st->height);
        consoleSelect(&top);
        gfxFlushBuffers();
        return;
    }
    ctrl_present();
}

/* may run on the player's network/decoder threads: file + buffer only, no console */
static void vp_log_cb(const char *l)
{
    if (g_logf) log_put(l);
    snprintf(g_lastlog, sizeof g_lastlog, "%.118s", l);
    g_lastlog_new = 1;
    g_lastlog_t = osGetTime();
}

/* ZL / ZR: "Volume 150%" in place of the subtitles for a moment */
static const char *g_vol_txt;
static u64 g_vol_until;
static const char *sub_text(double pts)
{
    if (g_vol_txt && osGetTime() < g_vol_until) return g_vol_txt;
    return g_subs_on ? subs_at(&g_subs, pts) : NULL;
}

static void vp_overlay_cb(u16 *fb, double pts)
{
    overlay_draw(fb, sub_text(pts));
}

static void sub_size_step(int d)   /* subtitle size in 25 % steps */
{
    overlay_set_size(g_subsize + d * 25);
    g_subsize = overlay_size();
    save_config();
}

static void vol_step(int d)   /* volume in 25 % steps, up to 4x for quiet videos */
{
    int v = vp_gain + d * 25;
    vp_gain = v < 25 ? 25 : v > 400 ? 400 : v;
    save_config();
    static char vt[2][24];   /* a new pointer each time, so the overlay redraws it */
    static int vi;
    vi ^= 1;
    snprintf(vt[vi], sizeof vt[vi], "Volume %d%%", vp_gain);
    g_vol_txt = vt[vi];
    g_vol_until = osGetTime() + 1500;
}

static void vp_tick_cb(u32 k, double pts)
{
    int redraw = 0;
    if (k & KEY_Y) { g_subs_on = !g_subs_on; save_config(); redraw = 1; }
    if (k & (KEY_DUP | KEY_DDOWN)) { sub_size_step(k & KEY_DUP ? 1 : -1); redraw = 1; }
    if (k & (KEY_ZL | KEY_ZR)) { vol_step(k & KEY_ZR ? 1 : -1); redraw = 1; }
    if ((k & KEY_X) && g_cv.has_next) { g_next_req = 1; vp_quit_req = 1; }
    if (k & KEY_SELECT) { apply_setting(S_SCREEN); redraw = 1; }

    /* the touch controls */
    u32 kh = hidKeysHeld(), ku = hidKeysUp();
    if ((k & KEY_TOUCH) && g_bot_off) { apply_setting(S_SCREEN); k &= ~KEY_TOUCH; kh = 0; redraw = 1; }   /* a tap wakes the screen */
    if (k & KEY_TOUCH || ((kh | ku) & KEY_TOUCH)) {
        touchPosition tp;
        hidTouchRead(&tp);
        double to = -1;
        int act = ft_ok() ? ctrl_touch(!!(k & KEY_TOUCH), !!(kh & KEY_TOUCH), !!(ku & KEY_TOUCH), tp.px, tp.py, g_dur, &to) : CT_NONE;
        if (!ft_ok() && (k & KEY_TOUCH)) {   /* no font: the classic touch settings */
            int id = touched_slot(play_slots, NSLOTS(play_slots));
            if (id >= 0) apply_setting(id);
            if (id == S_WIDE) { g_reopen = 1; vp_quit_req = 1; }
        }
        switch (act) {
        case CT_PAUSE: vp_inject_keys |= KEY_A; break;
        case CT_BACK: vp_inject_keys |= KEY_LEFT; break;
        case CT_FWD: vp_inject_keys |= KEY_RIGHT; break;
        case CT_STOP: vp_inject_keys |= KEY_B; break;
        case CT_NEXT: if (g_cv.has_next) { g_next_req = 1; vp_quit_req = 1; } break;
        case CT_SEEK: if (to >= 0) { vp_seek_req = to; g_cv.pos = to; } break;
        case CT_SUBS: g_subs_on = !g_subs_on; save_config(); break;
        case CT_SUB_MINUS: case CT_SUB_PLUS: sub_size_step(act == CT_SUB_PLUS ? 1 : -1); break;
        case CT_VOL_MINUS: case CT_VOL_PLUS: vol_step(act == CT_VOL_PLUS ? 1 : -1); break;
        case CT_WIDE: apply_setting(S_WIDE); g_reopen = 1; vp_quit_req = 1; break;
        }
        if (act != CT_NONE || ctrl_dragging() || (ku & KEY_TOUCH)) redraw = 1;
    }
    if (redraw && osGetTime() - g_cv_drawn >= 40) ctrl_present();
}

static const u8 *vp_submask_cb(double pts, int *rows, int *changed)
{
    return overlay_mask(sub_text(pts), rows, changed);
}

static const vp_ui g_ui = { vp_log_cb, vp_status_cb, vp_overlay_cb, vp_tick_cb, vp_submask_cb };

static void consoles_init(void)
{
    gfxSetWide(false);   /* the 8x8 console is 400 px wide (the graphical interface may have used 800) */
    gfxSet3D(false);
    consoleInit(GFX_TOP, &top);
    consoleInit(GFX_BOTTOM, &bot);
    consoleInit(GFX_BOTTOM, &setc);
    consoleSetWindow(&bot, 1, 1, 40, SET_Y);                  /* (1-based) */
    consoleSetWindow(&setc, 1, SET_Y + 1, 40, 30 - SET_Y);
    consoleSelect(&bot);
    app_log("consoles: wide %d, top fmt %d", gfxIsWide(), gfxGetScreenFormat(GFX_TOP));
}

/* the bottom screen's head while playing */
static void play_header(const episode_t *e)
{
    consoleSelect(&bot);
    printf("\x1b[36m%.40s\x1b[0m\nEpisode %s %.30s\n", con(g_show.title), e->num, con(e->title));
    consoleSelect(&top);
}

/* graphical interface -> player: the classic status console on the bottom screen */
static void video_screens(const episode_t *e, const char *mode)
{
    gui_suspend();
    consoleInit(GFX_BOTTOM, &bot);
    consoleInit(GFX_BOTTOM, &setc);
    consoleSetWindow(&bot, 1, 1, 40, SET_Y);
    consoleSetWindow(&setc, 1, SET_Y + 1, 40, 30 - SET_Y);
    for (int i = 0; i < S_COUNT; i++) g_hit_row[i] = -9;
    consoleSelect(&bot);
    printf("\x1b[36;1mMiruro3DS " VERSION "\x1b[0m  \x1b[33m%s\x1b[0m  subs \x1b[33m%s\x1b[0m  max \x1b[33m%dp\x1b[0m\n", mode, g_subs_on ? "on" : "off", g_maxq);
    printf("\x1b[2m---------------------------------------\x1b[0m\n");
    play_header(e);
}

/* one vp_play run with the screens, the touch controls and the player's settings set up */
static int run_player(const char *url, const char *referer, const char *origin, const char *title,
                      const episode_t *e, double resume, int local, const char *mode, char *perr, size_t cap)
{
    g_dur = 0;
    g_pos = resume;
    g_next_req = 0;
    g_woke = 0;
    g_asleep = 0;
    g_reopen = 0;
    vp_wide = g_wide;
    vp_set_ui(&g_ui);
    vp_max_h = g_maxq;
    snprintf(vp_origin, sizeof vp_origin, "%s", origin ? origin : "");
    vp_start_at = resume;
    overlay_set_width(g_wide ? 800 : 400);   /* subtitles at the top screen's real width */
    vp_sub_w = overlay_width();
    if (g_gui) video_screens(e, mode);
    ctrl_setup(g_show.title, e, local, (int)(e - g_eps) + 1 < g_neps);
    ctrl_present();
    g_play_ep = e;
    g_play_mode = mode;
    g_playing = 1;
    int r = vp_play(url, referer, title, !strcmp(mode, "dub"), perr, cap);
    g_playing = 0;
    g_play_ep = NULL;
    g_play_mode = NULL;
    {   /* where it stopped, for the next time (after sleep: where the lid closed) */
        double at = g_asleep ? g_sleep_pos : g_pos;
        if (at > 0 || g_dur > 0) pos_put(&g_show, e->num, at, g_dur);
    }
    vp_start_at = 0;
    if (r == VP_PLAY_HOME) {
        subs_cancel();
        g_subs_url[0] = 0;
        if (!aptShouldClose()) {
            app_log("playback released for HOME at %.1fs", g_pos);
            aptJumpToHomeMenu();
            if (!aptShouldClose()) {
                app_log("returned from HOME; reopening playback");
                g_woke = 1;
                if (g_bot_off) bottom_light(0);
            }
        }
        r = 0;
    }
    return r;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = n >= 0 && n < 8 * 1024 * 1024 ? malloc(n + 1) : NULL;
    if (b && fread(b, 1, n, f) == (size_t)n) b[n] = 0;
    else { free(b); b = NULL; }
    fclose(f);
    return b;
}

/* a downloaded episode, from the SD card (no Wi-Fi needed) */
static int play_local(int li, episode_t *e, const char *title, const char *mode, char *msg, size_t msglen)
{
    char url[320], sp[320], perr[160];
    if (dl_paths(li, url, sizeof url, sp, sizeof sp)) { snprintf(msg, msglen, "Episode %s: the download is incomplete", e->num); return -1; }
    subs_cancel();
    subs_free(&g_subs);
    overlay_reset();
    g_subs_url[0] = 0;
    if (sp[0]) {
        char *v = read_file(sp);
        if (v) { logf_("subtitles: %d lines\n", subs_parse(&g_subs, v)); free(v); }
    }
    history_update(&g_show, e->num);
    logf_("playing the download of episode %s\n", e->num);
    double resume = pos_get(&g_show, e->num);   /* left unfinished last time: continue there */
    if (resume > 3) resume -= 3;
    for (;;) {
        busy(resume > 0 ? "reopening the download" : "opening the download");
        int r = run_player(url, "", "", title, e, resume, 1, mode, perr, sizeof perr);
        if (aptShouldClose()) return 0;
        if (g_asleep) { g_woke = 0; g_asleep = 0; resume = g_sleep_pos > 3 ? g_sleep_pos - 2 : 0; continue; }
        if (g_woke) { g_woke = 0; resume = g_pos > 3 ? g_pos - 2 : 0; continue; }
        if (g_reopen) { resume = g_pos > 1 ? g_pos - 1 : 0; continue; }
        if (r < 0 && g_dur > 0 && g_pos > g_dur - 15) r = 0;
        if (r < 0) { snprintf(msg, msglen, "Playback failed: %s", perr); return -1; }
        snprintf(msg, msglen, "Played episode %s (offline)", e->num);
        return g_next_req ? 1 : 0;
    }
}

/* resolve + play episode index ei; returns 0 played, 1 next requested/finished, <0 error */
static int play_episode_(int ei, const char *mode, char *msg, size_t msglen);

/* downloads wait from the first request for the episode until the player is done (they took
 * the Wi-Fi and the CPU while the servers were checked and the video opened) */
int play_episode(int ei, const char *mode, char *msg, size_t msglen)
{
    dl_pause(1);
    g_t_req = osGetTime();
    g_t_shown = 0;
    int r = play_episode_(ei, mode, msg, msglen);
    subs_cancel();
    if (!aptShouldClose()) {
        if (g_gui) gui_resume();
        else consoles_init();
    }
    dl_pause(0);
    return r;
}

static int play_episode_(int ei, const char *mode, char *msg, size_t msglen)
{
    episode_t *e = &g_eps[ei];
    char title[260], err[200];
    snprintf(title, sizeof title, "%s - Episode %s", g_show.title, e->num);
    {   /* downloaded: play it from the SD card */
        int li = dl_find(&g_show, e->num, mode);
        dl_t d;
        if (li >= 0 && dl_get(li, &d) && d.state == DL_DONE) return play_local(li, e, title, mode, msg, msglen);
    }
    if (!g_gui) {
        bottom_help("");
        play_header(e);
        consoleClear();
        printf("\x1b[12;1H   Fetching episode %s (%s)...\n   B is ignored until the stream opens.", e->num, mode);
        present();
    }

    g_subs_url[0] = 0;
    subs_cancel();
    subs_free(&g_subs);
    overlay_reset();
    /* > 0: continue there (left unfinished last time, after sleep, or on the next server after a failure) */
    double resume = pos_get(&g_show, e->num);
    if (resume > 3) resume -= 3;
    if (resume > 0) logf_("continuing at %d:%02d\n", (int)resume / 60, (int)resume % 60);
    int fails = 0, drops = 0;
    for (;;) {
        busy("finding servers");
        if (g_np_th && !strcmp(g_np.id, g_show.id) && !strcmp(g_np.ep, e->num) && !strcmp(g_np.mode, mode))
            next_pref_reap(1);
        else next_pref_reap(0);
        free(g_src);
        g_src = NULL;
        u64 t0 = osGetTime();
        g_nsrc = ani_sources(g_show.id, e->num, mode, &g_src, err, sizeof err);
        app_log("timing: servers %llu ms", osGetTime() - t0);
        if (g_nsrc <= 0) { snprintf(msg, msglen, "Episode %s: %s", e->num, err); return -1; }
        logf_("%d servers\n", g_nsrc);
        for (;;) {
            busy("checking streams");
            u64 t1 = osGetTime();
            int k = ani_pick(g_src, g_nsrc, g_maxq, err, sizeof err);
            app_log("timing: stream check %llu ms", osGetTime() - t1);
            if (k < 0) { snprintf(msg, msglen, "Episode %s: %s", e->num, err); return -1; }
            source_t *s = &g_src[k];
            if (g_logf) {
                app_log("server %s %s/%s %dp", s->track, s->provider, s->server, s->height);
                app_log("stream %s", s->url);
                app_log("referer %s origin %s", s->referer, s->origin);
                app_log("subs %s", s->subs);
            }
            logf_("server %s/%s %dp (%s)\n", s->provider, s->server, s->height,
                  !strcmp(s->track, "ssub") ? (s->subs[0] ? "soft subs" : "no subs") : !strcmp(s->track, "sub") ? "hard subs" : "dub");
            if (strcmp(g_subs_url, s->subs)) {   /* subtitles belong to the provider */
                subs_cancel();
                subs_free(&g_subs);
                overlay_reset();
                snprintf(g_subs_url, sizeof g_subs_url, "%s", s->subs);
                if (s->subs[0]) subs_start(s);   /* while the video opens */
            }
            history_update(&g_show, e->num);
            busy(resume > 0 ? "reopening video" : "opening video");

            char perr[160];
            char *mt = ani_master_text(s->url);   /* fetched by ani_pick: not again */
            vp_master_url = s->url;
            vp_master_text = mt;
            g_play_prov = s->provider;
            g_play_srv = s->server;
            g_np_started = 0;
            int r = run_player(s->url, s->referer, s->origin, title, e, resume, 0, mode, perr, sizeof perr);
            g_play_prov = g_play_srv = NULL;
            vp_master_url = vp_master_text = NULL;
            free(mt);
            if (aptShouldClose()) return 0;
            subs_take();
            if (g_asleep) { g_woke = 1; g_pos = g_sleep_pos; }   /* stopped for sleep: continue where the lid closed */
            if (g_reopen && !g_woke) {
                resume = g_pos > 1 ? g_pos - 1 : 0;
                logf_("screen %d px, continuing at %d:%02d\n", g_wide ? 800 : 400, (int)resume / 60, (int)resume % 60);
                continue;
            }
            if (g_woke) {
                g_woke = 0;
                g_asleep = 0;
                resume = g_pos > 3 ? g_pos - 2 : 0;
                if (g_gui) {
                    static char wb[80];
                    snprintf(wb, sizeof wb, "Welcome back - continuing at %d:%02d (waiting for Wi-Fi)", (int)resume / 60, (int)resume % 60);
                    busy(wb);
                } else {
                    consoleClear();
                    printf("\x1b[12;1H   Welcome back - continuing at %d:%02d\n   (waiting for Wi-Fi)", (int)resume / 60, (int)resume % 60);
                    present();
                }
                logf_("woke up, continuing at %d:%02d\n", (int)resume / 60, (int)resume % 60);
                if (!wait_wifi(30)) { snprintf(msg, msglen, "No Wi-Fi after sleep (stopped at %d:%02d)", (int)resume / 60, (int)resume % 60); return -1; }
                ani_sources_drop(g_show.id, e->num);
                break;   /* fresh server links: the old ones may have expired while asleep */
            }
            if (r < 0 && g_dur > 0 && g_pos > g_dur - 15) r = 0;   /* broke off in the end credits: count as played */
            if (r < 0 && !strncmp(perr, "stream ended early", 18) && ++drops <= 3) {
                /* the connection broke off for longer than the player waits: same server again,
                 * at the same spot, once Wi-Fi is there */
                resume = g_pos > 3 ? g_pos - 2 : 0;
                logf_("%s - reconnecting at %d:%02d\n", perr, (int)resume / 60, (int)resume % 60);
                busy("connection lost - waiting for Wi-Fi");
                if (!wait_wifi(60)) { snprintf(msg, msglen, "No Wi-Fi (stopped at %d:%02d)", (int)resume / 60, (int)resume % 60); return -1; }
                continue;
            }
            if (r < 0) {
                logf_("\x1b[31m%s\x1b[0m\n", perr);
                if (g_pos > 10) resume = g_pos - 2;   /* it played for a while: continue on another server */
                s->height = -3;
                if (++fails < 4) continue;
                snprintf(msg, msglen, "Playback failed: %s", perr);
                return -1;
            }
            snprintf(msg, msglen, "Played episode %s", e->num);
            return g_next_req ? 1 : 0;
        }
    }
}

/* back in a menu after playing: the bottom screen is only off while a video plays */
static void bottom_on(void)
{
    if (g_bot_off) { g_bot_off = 0; bottom_light(1); }
}

/* ani-cli's post-episode menu */
static void episode_session(int ei)
{
    char msg[256];
    for (;;) {
        int r = play_episode(ei, g_mode, msg, sizeof msg);
        if (r == 1 && ei + 1 < g_neps) { ei++; continue; }   /* X during playback: straight to next */
        bottom_on();
        static const char *opts[] = { "next", "replay", "previous", "select episode", "back to search" };
        int sel = (r < 0 || ei + 1 >= g_neps) ? 1 : 0;
        for (;;) {
            consoleSelect(&top);
            consoleClear();
            char t[51];
            fit(t, con(g_show.title), 50);
            printf("\x1b[1;1H\x1b[36;1m%s\x1b[0m\n", t);
            printf("Episode %s of %d  (%s)\n\n", g_eps[ei].num, g_neps, g_mode);
            printf("%s%s\x1b[0m\n\n", r < 0 ? "\x1b[31m" : "\x1b[32m", msg);
            for (int i = 0; i < 5; i++) {
                int dis = (i == 0 && ei + 1 >= g_neps) || (i == 2 && ei == 0);
                printf("  %s%s %s\x1b[0m\n", i == sel ? "\x1b[30;47m>" : " ", dis ? "\x1b[2m" : "", opts[i]);
            }
            present();
            bottom_help("Up/Down choose, A ok, B episode list\n");
            u32 k = wait_keys();
            if (k & KEY_DOWN) sel = (sel + 1) % 5;
            if (k & KEY_UP) sel = (sel + 4) % 5;
            if (k & (KEY_B | KEY_START)) return;
            if (k & KEY_A) {
                if (sel == 0 && ei + 1 < g_neps) { ei++; break; }
                if (sel == 1) break;
                if (sel == 2 && ei > 0) { ei--; break; }
                if (sel == 3) return;
                if (sel == 4) { g_neps = -1; return; }   /* signals "leave the show" */
            }
        }
    }
}

/* ------------------------------------------------------------ screens */
static void ep_row(int i, char *out, int w)
{
    char t[64];
    fit(t, con(g_eps[i].title), w - 8);
    snprintf(out, w + 1, "%5s  %s", g_eps[i].num, t);
}

/* like ani-cli's history: find the show's current miruro id by searching its title for the AniList id */
static int resolve_anilist(anime_t *a, char *err, size_t errlen)
{
    anime_t *r;
    busy("finding the show again");
    int n = ani_search(a->title, &r, err, errlen);
    for (int i = 0; i < n; i++)
        if (!strcmp(r[i].al, a->al)) { *a = r[i]; free(r); return 0; }
    if (n > 0) { free(r); snprintf(err, errlen, "not found again by its title"); }
    return -1;
}

static void show_screen(const anime_t *a)
{
    g_show = *a;
    char err[200];
    busy("loading episodes");
    free(g_eps); g_eps = NULL;
    g_neps = g_show.id[0] ? ani_episodes(g_show.id, &g_eps, err, sizeof err) : -1;
    if (g_neps <= 0 && g_show.al[0] && !resolve_anilist(&g_show, err, sizeof err)) {
        busy("loading episodes");
        g_neps = ani_episodes(g_show.id, &g_eps, err, sizeof err);
    }
    if (g_neps <= 0) {
        bottom_help("");
        logf_("\x1b[31m%s: %s\x1b[0m\n", con(g_show.title), err);
        present();
        return;
    }
    /* start on the episode after the last one watched */
    int sel = 0;
    const char *last = history_ep(&g_show);
    if (last) for (int i = 0; i < g_neps; i++) if (!strcmp(g_eps[i].num, last)) { sel = i + 1 < g_neps ? i + 1 : i; break; }
    for (;;) {
        char title[260];
        snprintf(title, sizeof title, "%s  (%d eps)", g_show.title, g_neps);
        draw_list(title, g_neps, sel, ep_row, last ? "\x1b[2mcursor starts after your last watched episode\x1b[0m" : NULL);
        bottom_help("A play   B back\nUp/Down move, Left/Right page\nL/R jump 100 episodes\n");
        u32 k = list_nav(&sel, g_neps, wait_keys());
        if (k & (KEY_B | KEY_START)) return;
        if (k & KEY_A) {
            episode_session(sel);
            if (g_neps < 0) return;
            last = history_ep(&g_show);
            if (last) for (int i = 0; i < g_neps; i++) if (!strcmp(g_eps[i].num, last)) { sel = i; break; }
        }
    }
}

static void res_row(int i, char *out, int w)
{
    if (i >= g_nres) { snprintf(out, w + 1, "%-*s", w, "   ... more results"); return; }   /* the "load more" row */
    char t[64], info[24];
    if (g_res[i].dub) snprintf(info, sizeof info, "%d/%d", g_res[i].sub, g_res[i].dub);
    else snprintf(info, sizeof info, "%d", g_res[i].sub);
    char ty[8];
    snprintf(ty, sizeof ty, "%.5s", g_res[i].type);
    char *sp = strchr(ty, ' ');
    if (sp) *sp = 0;
    int tw = w - 15;
    fit(t, con(g_res[i].title), tw);
    snprintf(out, w + 1, "%-*s %-5s %8s", tw, t, ty, info);
}

static int ask_query(void)
{
    SwkbdState kb;
    char buf[256];
    swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, sizeof buf - 1);
    swkbdSetHintText(&kb, "Search anime");
    swkbdSetInitialText(&kb, g_query);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (swkbdInputText(&kb, buf, sizeof buf) != SWKBD_BUTTON_CONFIRM || !buf[0]) return 0;
    snprintf(g_query, sizeof g_query, "%s", buf);
    return 1;
}

/* the site's next page of results (24 each), added to the list; 0 = nothing new */
static int search_more(void)
{
    char err[200], next[512];
    anime_t *r;
    busy("loading more results");
    int n = ani_search_page(g_query, g_res_next, &r, next, sizeof next, err, sizeof err);
    if (n <= 0) { logf_("\x1b[31mmore results: %s\x1b[0m\n", err); return 0; }
    anime_t *nv = realloc(g_res, (g_nres + n) * sizeof *g_res);
    if (!nv) { free(r); g_res_next[0] = 0; return 0; }
    g_res = nv;
    int add = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int k = 0; k < g_nres + add && !dup; k++) dup = !strcmp(g_res[k].id, r[i].id);
        if (!dup) g_res[g_nres + add++] = r[i];
    }
    free(r);
    g_nres += add;
    snprintf(g_res_next, sizeof g_res_next, "%s", add ? next : "");
    return add;
}

static void search_screen(void)
{
    if (!ask_query()) return;
    char err[200];
    busy("searching");
    free(g_res); g_res = NULL;
    g_nres = ani_search_page(g_query, NULL, &g_res, g_res_next, sizeof g_res_next, err, sizeof err);
    if (g_nres <= 0) { bottom_help(""); logf_("\x1b[31m'%s': %s\x1b[0m\n", con(g_query), err); return; }
    int sel = 0;
    for (;;) {
        char title[300];
        int rows = g_nres + (g_res_next[0] ? 1 : 0);   /* last row: more results, like the site's endless list */
        snprintf(title, sizeof title, "Results for \"%s\"", g_query);
        draw_list(title, rows, sel, res_row, "\x1b[2mnumbers: episodes sub/dub\x1b[0m");
        bottom_help("A open   B back   X new search\n");
        u32 raw = wait_keys();
        u32 k = list_nav(&sel, rows, raw);
        if (sel == g_nres && g_res_next[0] && ((raw & (KEY_DOWN | KEY_RIGHT | KEY_R)) || (k & KEY_A))) {
            search_more();   /* moved down onto the last row, or A on it: load the next page */
            if (sel >= g_nres) sel = g_nres - 1;
            continue;
        }
        if (sel >= g_nres && (k & KEY_A)) continue;
        if (k & (KEY_B | KEY_START)) return;
        if (k & KEY_X) { search_screen(); return; }
        if (k & KEY_A) {
            show_screen(&g_res[sel]);
            if (g_neps < 0) return;
        }
    }
}

static void hist_row(int i, char *out, int w)
{
    char t[64];
    fit(t, con(g_hist[i].title), w - 10);
    snprintf(out, w + 1, "%-*s  ep %s", w - 10, t, g_hist[i].ep);
}

/* a 0.1.x entry keeps a hianime slug: find the show on miruro by its title (asking when it is
 * not an exact match), then rewrite the entry with the new key and keep the episode */
static void legacy_open(int hi)
{
    hist_t old = g_hist[hi];
    char err[200];
    busy("finding the show on the new site");
    free(g_res); g_res = NULL;
    g_nres = ani_search(old.title, &g_res, err, sizeof err);
    if (g_nres <= 0) { bottom_help(""); logf_("\x1b[31m'%s': %s\x1b[0m\nY removes the entry\n", con(old.title), err); return; }
    int pick = -1;
    for (int i = 0; i < g_nres && pick < 0; i++) if (!strcasecmp(g_res[i].title, old.title)) pick = i;
    if (pick < 0) {
        int sel = 0;
        for (;;) {
            char title[300];
            snprintf(title, sizeof title, "Which one is \"%s\"?", old.title);
            draw_list(title, g_nres, sel, res_row, "\x1b[2mold history entry: pick the show once\x1b[0m");
            bottom_help("A this one   B back\n");
            u32 k = list_nav(&sel, g_nres, wait_keys());
            if (k & (KEY_B | KEY_START)) return;
            if (k & KEY_A) { pick = sel; break; }
        }
    }
    anime_t a = g_res[pick];
    int dup = hist_find(&a);
    if (dup >= 0 && dup != hi) {   /* already watched with 0.2: drop the old entry */
        memmove(&g_hist[hi], &g_hist[hi + 1], (g_nhist - hi - 1) * sizeof g_hist[0]);
        g_nhist--;
    } else {
        make_key(&a, g_hist[hi].key, sizeof g_hist[hi].key);
        snprintf(g_hist[hi].title, sizeof g_hist[hi].title, "%s", a.title);
    }
    save_history();
    show_screen(&a);
}

/* 0 = leave the app, 1 = switch to the graphical interface */
static int home(void)
{
    int sel = 0;
    for (;;) {
        if (g_switch_ui) { g_switch_ui = 0; g_ui_text = 0; save_config(); return 1; }
        load_history();
        if (sel >= g_nhist) sel = g_nhist ? g_nhist - 1 : 0;
        if (g_nhist) draw_list("Miruro3DS - continue watching", g_nhist, sel, hist_row, NULL);
        else {
            consoleSelect(&top);
            consoleClear();
            printf("\x1b[1;1H\x1b[36;1mMiruro3DS " VERSION "\x1b[0m  - ani-cli for the New 3DS\n\n");
            printf("Nothing watched yet.\n\nPress \x1b[33mX\x1b[0m to search for an anime.\n");
            present();
        }
        bottom_help(g_nhist ? "A continue   X search\nY remove from history\nSTART exit\nSELECT graphical interface\nSettings: tap below\n"
                            : "X search\nSTART exit\nSELECT graphical interface\nSettings: tap below\n");
        u32 raw = wait_keys();
        if (g_switch_ui) continue;
        u32 k = list_nav(&sel, g_nhist, raw & ~(KEY_L | KEY_R));
        if (!g_nhist) k = raw;
        if (k & KEY_START) return 0;
        if (k & KEY_X) search_screen();
        if ((k & KEY_Y) && g_nhist) {
            memmove(&g_hist[sel], &g_hist[sel + 1], (g_nhist - sel - 1) * sizeof g_hist[0]);
            g_nhist--;
            save_history();
        }
        if ((k & KEY_A) && g_nhist) {
            anime_t a;
            memset(&a, 0, sizeof a);
            snprintf(a.title, sizeof a.title, "%s", g_hist[sel].title);
            if (parse_key(g_hist[sel].key, &a)) show_screen(&a);
            else legacy_open(sel);
            sel = 0;
        }
    }
}

/* 0.3.x kept its files in sdmc:/3ds/ani3ds: take over the history and settings once */
static void migrate_old_dir(void)
{
    static const char *const files[] = { "history.txt", "covers.txt", "config.txt" };
    FILE *t = fopen(DIR "/history.txt", "r");
    if (t) { fclose(t); return; }
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        char src[96], dst[96];
        snprintf(src, sizeof src, "sdmc:/3ds/ani3ds/%s", files[i]);
        snprintf(dst, sizeof dst, DIR "/%s", files[i]);
        char *v = read_file(src);
        if (!v) continue;
        FILE *f = fopen(dst, "w");
        if (f) { fputs(v, f); fclose(f); }
        free(v);
    }
}

int main(int argc, char **argv)
{
    gfxInitDefault();
    LightLock_Init(&g_loglock);
    consoles_init();
    mkdir("sdmc:/3ds", 0777);
    mkdir(DIR, 0777);
    romfsInit();
    migrate_old_dir();
    g_logf = fopen(DIR "/log.txt", "w");
    {   /* sdmc:/3ds/Miruro3DS/debug present -> verbose player log with full links in log.txt */
        FILE *f = fopen(DIR "/debug", "r");
        if (f) { vp_debug = 1; fclose(f); }
    }
    static aptHookCookie cpu_cookie;
    cpu_config();
    aptHook(&cpu_cookie, cpu_hook, NULL);
    net_log = logf_;

    consoleSelect(&bot);
    printf("Miruro3DS starting...\n");
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (!n3ds) printf("\x1b[31mThis is not a New 3DS: video needs the\nNew 3DS hardware decoder.\x1b[0m\n");
    u32 *socbuf = memalign(0x1000, SOC_SIZE);
    Result rc = socbuf ? socInit(socbuf, SOC_SIZE) : -1;
    if (R_FAILED(rc)) printf("\x1b[31msocInit failed: %08lx\x1b[0m\n", (unsigned long)rc);
    {   /* TLS randomness: the portlib's mbedtls_hardware_poll takes it from ssl:C (and does not
         * check errors), so that service must be open before the first https request */
        Result sr = sslcInit(0);
        u8 rb[16] = { 0 };
        Result gr = R_SUCCEEDED(sr) ? sslcGenerateRandomData(rb, sizeof rb) : -1;
        int nz = 0;
        for (int i = 0; i < 16; i++) nz |= rb[i];
        app_log("ssl:C %08lx, random %08lx %s", (unsigned long)sr, (unsigned long)gr, nz ? "ok" : "EMPTY");
        if (R_FAILED(sr) || R_FAILED(gr) || !nz) printf("\x1b[31mno secure random numbers (ssl:C)\x1b[0m\n");
    }
    acInit();                    /* Wi-Fi status, to wait for the access point after sleep */
    ptmuInit();                  /* lid state: the player pauses while it is closed */
    g_mcu_ok = R_SUCCEEDED(mcuHwcInit());   /* battery percentage */
    aptSetSleepAllowed(true);    /* closing the lid sleeps; playback continues when it opens */
    u64 t0 = osGetTime();
    if (net_init("romfs:/ca-bundle")) printf("\x1b[31mnetwork init failed\x1b[0m\n");
    printf("ready (%.1fs)\n", (osGetTime() - t0) / 1000.0);
    load_config();
    if (ft_init("romfs:/NotoSans-SemiBold.ttf")) app_log("font: romfs:/NotoSans-SemiBold.ttf missing, classic subtitles");
    dl_config(g_eco, g_dlpar);
    dl_init();

    for (;;) {   /* the graphical or the classic interface, switchable in either */
        int sw;
        if (g_ui_text) { consoles_init(); sw = home(); }
        else sw = gui_run();
        if (!sw) break;
    }
    if (!g_gui && !aptShouldClose()) consoles_init();
    logf_("exit: interface left\n");
    int busy_threads = gui_stop();
    dl_exit();
    upd_exit();
    busy_threads += next_pref_stop();

    subs_cancel();
    subs_free(&g_subs);
    free(g_res); free(g_eps); free(g_src);
    logf_("exit: net\n");
    if (!busy_threads) net_exit();   /* a worker still in a download would use curl after cleanup */
    logf_("exit: ac\n");
    acExit();
    ptmuExit();
    if (g_mcu_ok) mcuHwcExit();
    sslcExit();
    if (g_bot_off) bottom_light(1);
    logf_("exit: soc, gfx\n");
    if (g_logf) fclose(g_logf);
    socExit();
    free(socbuf);
    romfsExit();
    gfxExit();
    return 0;
}
