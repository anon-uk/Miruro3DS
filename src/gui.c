/*
 * Miruro3DS graphical interface: browse like on miruro.cx - the home page's sections, search,
 * history and a page per anime with its episodes - with covers and backdrops on both screens.
 *   top screen:    the focused show (backdrop, cover, details, synopsis / the selected episode)
 *   bottom screen: tabs, cover shelves and grids, the episode grid; touch or buttons
 * Page loads run on worker threads (the screens stay live), pictures come from img.c.
 * Playback is the player's (vp.c) with the touch controls on the bottom (main3ds.c, ctrl.c).
 * Downloads (dl.c): X on an anime's page queues episodes, the Downloads tab lists and plays them.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <stdarg.h>
#include <time.h>
#include "app.h"
#include "gx.h"
#include "img.h"
#include "net.h"
#include "overlay.h"
#include "dl.h"
#include "upd.h"

int g_gui;

/* ------------------------------------------------------------ look (miruro's dark theme, "iris" accent) */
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
#define C_ORANGE 0xf59e5b
#define C_RED    0xf0627a

#define S_TITLE 0.62f
#define S_H     0.50f
#define S_BODY  0.47f
#define S_SMALL 0.42f
#define S_TINY  0.37f

#define TAB_H 28
#define CARD_W 64
#define CARD_H 90
#define CARD_GAP 8
#define SHELF_H 122
#define GRID_W 68
#define GRID_H 96
#define HROW_H 60
#define EP_W 46
#define EP_H 26
#define EP_COLS 6
#define EP_RANGE 100

static u64 now_ms(void) { return osGetTime(); }

static int g_dirty = 1, g_anim, g_quit_gui, g_switch;
static u64 g_last_draw;

/* ------------------------------------------------------------ smooth scrolling */
typedef struct { float v, t, vel; } scr_t;

/* one animation step towards the target (with fling); 1 while moving */
static int scr_step(scr_t *s, float max)
{
    if (max < 0) max = 0;
    if (s->vel != 0) {
        s->t += s->vel;
        s->vel *= 0.92f;
        if (fabsf(s->vel) < 0.4f) s->vel = 0;
    }
    if (s->t < 0) { s->t = 0; s->vel = 0; }
    if (s->t > max) { s->t = max; s->vel = 0; }
    float d = s->t - s->v;
    if (fabsf(d) < 0.5f) { s->v = s->t; return s->vel != 0; }
    s->v += d * 0.35f;
    return 1;
}

/* make content [a, b) visible in a view of height `view` */
static void scr_show(scr_t *s, float a, float b, float view)
{
    if (a < s->t) s->t = a;
    else if (b > s->t + view) s->t = b - view;
    s->vel = 0;
}

/* ------------------------------------------------------------ touch targets of the last frame */
enum { H_NONE, H_TAB, H_CARD, H_RETRY, H_SBAR, H_RES, H_HIST, H_HDEL, H_SET, H_BACK, H_PLAY, H_MODE, H_EP,
       H_RANGE, H_YES, H_NO, H_PANEL, H_DL, H_DLALL, H_DROW, H_DDEL };
typedef struct { short x, y, w, h, id; int a; } hit_t;
static hit_t g_hits[220];
static int g_nhits;

static void hit(float x, float y, float w, float h, int id, int a)
{
    if (g_nhits < 220 && w > 0 && h > 0)
        g_hits[g_nhits++] = (hit_t){ (short)x, (short)y, (short)w, (short)h, (short)id, a };
}

static const hit_t *hit_at(int x, int y)
{
    for (int i = g_nhits - 1; i >= 0; i--) {
        const hit_t *h = &g_hits[i];
        if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) return h;
    }
    return NULL;
}

/* ------------------------------------------------------------ messages */
static char g_toast[220];
static u64 g_toast_end;
static int g_toast_bad;

static void toast(const char *m, int bad)
{
    snprintf(g_toast, sizeof g_toast, "%s", m);
    g_toast_end = now_ms() + 4000;
    g_toast_bad = bad;
    g_dirty = 1;
}

enum { M_NONE, M_EXIT, M_HDEL, M_DL, M_DDEL };
static int g_modal, g_modal_arg;
static char g_modal_text[200];

static void modal(int kind, int arg, const char *text)
{
    g_modal = kind;
    g_modal_arg = arg;
    snprintf(g_modal_text, sizeof g_modal_text, "%s", text);
    g_dirty = 1;
}

/* ------------------------------------------------------------ page loads on worker threads */
enum { J_HOME, J_SEARCH, J_SHOW, J_COVERS, J_INFO, J_PREFETCH };
typedef struct {
    int type;
    volatile int done;
    int rc;
    char err[200];
    char q[256];
    char cur[512], next[512];   /* J_SEARCH: this page's cursor ("" first page), the following one */
    anime_t a;              /* J_SHOW: the entry in, with details out */
    char ep[16], mode[8];   /* J_PREFETCH */
    int maxq;
    episode_t *eps;
    int neps;
    anime_t *res;
    int nres;
    home_t home;
    struct cv { char al[16]; char title[200]; char cover[160]; } *cv;   /* J_COVERS */
    int ncv;
    Thread th;
} job_t;
#define NJOBS 6
static job_t *g_jobs[NJOBS];
static job_t *g_jhome, *g_jsearch, *g_jshow, *g_jcovers, *g_jinfo, *g_jpref;   /* the ones whose result is still wanted */

static void job_main(void *arg)
{
    job_t *j = arg;
    u64 t0 = osGetTime();
    switch (j->type) {
    case J_HOME:
        j->rc = ani_home(&j->home, j->err, sizeof j->err);
        break;
    case J_SEARCH:
        j->nres = ani_search_page(j->q, j->cur, &j->res, j->next, sizeof j->next, j->err, sizeof j->err);
        j->rc = j->nres > 0 ? 0 : -1;
        break;
    case J_SHOW:
    case J_INFO:
        j->neps = j->a.id[0] ? ani_show(j->a.id, &j->a, &j->eps, j->err, sizeof j->err) : -1;
        if (j->neps <= 0 && j->a.al[0]) {
            /* like ani-cli's history: the miruro id may have changed, the AniList id has not */
            anime_t *r;
            char e2[200];
            int n = ani_search(j->a.title, &r, e2, sizeof e2);
            for (int i = 0; i < n; i++)
                if (!strcmp(r[i].al, j->a.al)) {
                    j->a = r[i];
                    free(j->eps);
                    j->eps = NULL;
                    j->neps = ani_show(j->a.id, &j->a, &j->eps, j->err, sizeof j->err);
                    break;
                }
            if (n > 0) free(r);
        }
        j->rc = j->neps > 0 ? 0 : -1;
        if (j->rc && !j->err[0]) snprintf(j->err, sizeof j->err, "no episodes found");
        break;
    case J_COVERS:   /* history entries from before 0.3: find their covers by title + AniList id */
        for (int i = 0; i < j->ncv; i++) {
            anime_t *r;
            char e2[200];
            int n = ani_search(j->cv[i].title, &r, e2, sizeof e2);
            for (int k = 0; k < n; k++)
                if (!strcmp(r[k].al, j->cv[i].al)) { snprintf(j->cv[i].cover, sizeof j->cv[i].cover, "%s", r[k].cover); break; }
            if (n > 0) free(r);
        }
        j->rc = 0;
        break;
    case J_PREFETCH:
        ani_prefetch(j->a.id, j->ep, j->mode, j->maxq);
        j->rc = 0;
        break;
    }
    app_log("timing: page load %d took %llu ms", j->type, osGetTime() - t0);
    j->done = 1;
}

static job_t *job_new(int type)
{
    for (int i = 0; i < NJOBS; i++)
        if (!g_jobs[i]) {
            job_t *j = calloc(1, sizeof *j);
            if (!j) return NULL;
            j->type = type;
            g_jobs[i] = j;
            return j;
        }
    return NULL;
}

static void job_go(job_t *j)
{
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    j->th = threadCreate(job_main, j, 96 * 1024, prio + 1, n3ds ? 2 : -2, false);
    if (!j->th) j->th = threadCreate(job_main, j, 96 * 1024, prio + 1, -2, false);
    if (!j->th) { j->rc = -1; snprintf(j->err, sizeof j->err, "cannot start a thread"); j->done = 1; }
}

static void job_free(job_t *j)
{
    free(j->eps);
    free(j->res);
    free(j->cv);
    ani_home_free(&j->home);
    free(j);
}

/* ------------------------------------------------------------ state */
enum { TAB_HOME, TAB_SEARCH, TAB_HISTORY, TAB_DOWNLOADS, TAB_SETTINGS, TAB_N };
static int g_tab;

/* home: "continue watching" (history) + the site's sections */
enum { SH_CONT, SH_SPOT, SH_SUB, SH_DUB, SH_AIR, SH_UP, SH_N };
static const char *const k_shelf[SH_N] = {
    "Continue watching", "Spotlight", "New episodes \xc2\xb7 Sub", "New episodes \xc2\xb7 Dub", "Airing now", "Upcoming",
};
typedef struct { int kind; anime_t *v; int n, sel; scr_t sx; } shelf_t;
static shelf_t g_sh[SH_N];
static int g_nsh, g_row;
static scr_t g_home_sy;
static home_t g_home;
static int g_home_st;              /* 0 not loaded, 1 loading, 2 loaded, -1 failed */
static char g_home_err[200];
static anime_t g_cont[HIST_MAX];   /* the history as entries (same order as g_hist) */

/* search */
static anime_t *g_res;
static int g_nres, g_rsel = -1, g_res_st;   /* rsel -1: the search bar */
static char g_q[256], g_res_err[200];
static scr_t g_res_sy;
static char g_res_next[512];       /* cursor of the next page ("" none) */
static int g_res_more;             /* the next page is loading */
static u64 g_res_retry;            /* after a failed page: not before this */
static int g_legacy = -1;          /* a 0.1.x history entry waiting for its show to be picked */

/* history tab */
static int g_hsel;
static scr_t g_hist_sy;

/* settings tab */
enum { ST_MODE, ST_SUBS, ST_MAXQ, ST_DLQ, ST_DLPAR, ST_POWER, ST_WIDE, ST_SUBSIZE, ST_PICS, ST_UI, ST_UPD, ST_N };
static int g_ssel;
static scr_t g_set_sy;
#define SET_RH 27

/* downloads tab */
static int g_dsel;
static scr_t g_dl_sy;
static unsigned g_dl_ver;
/* the anime page's episodes that are downloaded (state + 1, 0 none), rebuilt when the list changes */
static unsigned char *g_epdl;
static int g_epdl_n;
static unsigned g_epdl_ver = ~0u;
static char g_epdl_key[128];

/* the anime page */
static int g_in_show, g_show_st;   /* 1 loading, 2 loaded, -1 failed */
static char g_show_err[200];
static int g_esel, g_erange, g_panel, g_open_ep, g_last_idx = -1;
static scr_t g_ep_sy;

static const char *g_busy;         /* gui_busy: status while play_episode works */

/* Only the site's spotlight entries come with everything; history, new episodes, airing,
 * upcoming and search results lack some (genres, studio, synopsis, backdrop). Once an entry
 * has been focused for a moment its page is fetched in the background; the episodes are kept
 * as well, so opening that show afterwards needs no loading. */
#define NINFO 6
typedef struct { anime_t a; episode_t *eps; int neps, ok; u64 t; u32 used; } info_t;
static info_t g_info[NINFO];
static u32 g_info_clock;
static anime_t g_focus;
static int g_focus_on;
static u64 g_focus_t;

static int same_show(const anime_t *a, const anime_t *b)
{
    if (a->al[0] && b->al[0]) return !strcmp(a->al, b->al);
    return a->id[0] && !strcmp(a->id, b->id);
}

static info_t *info_find(const anime_t *a)
{
    for (int i = 0; i < NINFO; i++) if (g_info[i].used && same_show(&g_info[i].a, a)) return &g_info[i];
    return NULL;
}

/* what the top screen shows for an entry: with its details once they are there */
static const anime_t *details(const anime_t *a)
{
    const info_t *in = a ? info_find(a) : NULL;
    return in && in->ok ? &in->a : a;
}

static void info_put(const anime_t *a, episode_t *eps, int neps, int ok)
{
    info_t *in = info_find(a);
    if (!in) {
        in = &g_info[0];
        for (int i = 0; i < NINFO; i++) {
            if (!g_info[i].used) { in = &g_info[i]; break; }
            if (g_info[i].used < in->used) in = &g_info[i];
        }
    }
    free(in->eps);
    in->a = *a;
    in->eps = eps;
    in->neps = eps ? neps : 0;
    in->ok = ok;
    in->t = now_ms();
    in->used = ++g_info_clock;
}

static int info_loading(const anime_t *a) { return g_jinfo && a && same_show(&g_jinfo->a, a); }

static void info_drop_eps(void)   /* the player wants the memory */
{
    for (int i = 0; i < NINFO; i++) { free(g_info[i].eps); g_info[i].eps = NULL; g_info[i].neps = 0; }
}
static void show_close(void);

/* ------------------------------------------------------------ history covers */
static void cover_set(const char *al, const char *cover)
{
    int changed = 0;
    if (!al || !al[0] || !cover || !cover[0]) return;
    for (int i = 0; i < g_nhist; i++) {
        anime_t h;
        memset(&h, 0, sizeof h);
        if (g_hist[i].cover[0] || !parse_key(g_hist[i].key, &h) || strcmp(h.al, al)) continue;
        snprintf(g_hist[i].cover, sizeof g_hist[i].cover, "%s", cover);
        changed = 1;
    }
    if (changed) save_history();
}

static int learn_covers(const anime_t *v, int n)
{
    int before = 0, after = 0;
    for (int i = 0; i < g_nhist; i++) before += !g_hist[i].cover[0];
    if (!before) return 0;
    for (int k = 0; k < n; k++) cover_set(v[k].al, v[k].cover);
    for (int i = 0; i < g_nhist; i++) after += !g_hist[i].cover[0];
    return after != before;
}

static void covers_fetch(void)
{
    static int done;
    if (done || g_jcovers) return;
    job_t *j = job_new(J_COVERS);
    if (!j) return;
    j->cv = calloc(HIST_MAX, sizeof *j->cv);
    for (int i = 0; j->cv && i < g_nhist; i++) {
        anime_t h;
        memset(&h, 0, sizeof h);
        if (g_hist[i].cover[0] || !parse_key(g_hist[i].key, &h) || !h.al[0]) continue;
        snprintf(j->cv[j->ncv].al, sizeof j->cv[0].al, "%s", h.al);
        snprintf(j->cv[j->ncv].title, sizeof j->cv[0].title, "%s", g_hist[i].title);
        j->ncv++;
    }
    done = 1;
    if (!j->ncv) { j->done = 1; return; }   /* nothing missing: freed by job_poll */
    g_jcovers = j;
    job_go(j);
}

/* ------------------------------------------------------------ home */
static void build_shelves(void)
{
    int fk = g_nsh && g_row < g_nsh ? g_sh[g_row].kind : -1;
    shelf_t old[SH_N];
    int nold = g_nsh;
    memcpy(old, g_sh, sizeof old);
    int nc = 0;
    for (int i = 0; i < g_nhist && nc < HIST_MAX; i++, nc++) {
        anime_t *a = &g_cont[nc];
        memset(a, 0, sizeof *a);
        parse_key(g_hist[i].key, a);
        snprintf(a->title, sizeof a->title, "%s", g_hist[i].title);
        snprintf(a->cover, sizeof a->cover, "%s", g_hist[i].cover);
    }
    struct { int kind; anime_t *v; int n; } src[SH_N] = {
        { SH_CONT, g_cont, nc },
        { SH_SPOT, g_home.v[HOME_SPOT], g_home.n[HOME_SPOT] },
        { SH_SUB, g_home.v[HOME_SUB], g_home.n[HOME_SUB] },
        { SH_DUB, g_home.v[HOME_DUB], g_home.n[HOME_DUB] },
        { SH_AIR, g_home.v[HOME_AIRING], g_home.n[HOME_AIRING] },
        { SH_UP, g_home.v[HOME_UPCOMING], g_home.n[HOME_UPCOMING] },
    };
    g_nsh = 0;
    for (int i = 0; i < SH_N; i++) {
        if (src[i].n <= 0) continue;
        shelf_t *s = &g_sh[g_nsh++];
        memset(s, 0, sizeof *s);
        s->kind = src[i].kind;
        s->v = src[i].v;
        s->n = src[i].n;
        for (int k = 0; k < nold; k++)
            if (old[k].kind == s->kind) { s->sel = old[k].sel < s->n ? old[k].sel : s->n - 1; s->sx = old[k].sx; }
    }
    g_row = 0;
    for (int i = 0; i < g_nsh; i++) if (g_sh[i].kind == fk) g_row = i;
    g_dirty = 1;
}

static void home_load(void)
{
    if (g_jhome) return;
    job_t *j = job_new(J_HOME);
    if (!j) return;
    g_jhome = j;
    if (g_home_st != 2) g_home_st = 1;
    job_go(j);
}

static void home_done(job_t *j)
{
    if (!j->rc) {
        ani_home_free(&g_home);
        g_home = j->home;
        memset(&j->home, 0, sizeof j->home);
        g_home_st = 2;
        for (int i = 0; i < HOME_N; i++) learn_covers(g_home.v[i], g_home.n[i]);
        covers_fetch();
    } else if (g_home_st != 2) {
        g_home_st = -1;
        snprintf(g_home_err, sizeof g_home_err, "%s", j->err);
    } else {
        char m[260];
        snprintf(m, sizeof m, "Refresh failed: %s", j->err);
        toast(m, 1);
    }
    build_shelves();
}

/* ------------------------------------------------------------ search */
static void search_start(const char *q)
{
    snprintf(g_q, sizeof g_q, "%s", q);
    job_t *j = job_new(J_SEARCH);
    if (!j) { toast("Busy, try again in a moment", 1); return; }
    snprintf(j->q, sizeof j->q, "%s", q);
    g_jsearch = j;
    g_res_st = 1;
    g_res_next[0] = 0;
    g_res_more = 0;
    g_tab = TAB_SEARCH;
    if (g_in_show) show_close();
    job_go(j);
}

static void search_done(job_t *j)
{
    if (j->cur[0]) {   /* a further page: add what is new */
        g_res_more = 0;
        if (j->rc) { g_res_retry = now_ms() + 5000; return; }
        anime_t *nv = realloc(g_res, (g_nres + j->nres) * sizeof *g_res);
        if (!nv) { g_res_next[0] = 0; return; }
        g_res = nv;
        int add = 0;
        for (int i = 0; i < j->nres; i++) {
            int dup = 0;
            for (int k = 0; k < g_nres + add && !dup; k++) dup = !strcmp(g_res[k].id, j->res[i].id);
            if (!dup) g_res[g_nres + add++] = j->res[i];
        }
        if (learn_covers(&g_res[g_nres], add)) build_shelves();
        g_nres += add;
        snprintf(g_res_next, sizeof g_res_next, "%s", add ? j->next : "");
        return;
    }
    snprintf(g_res_next, sizeof g_res_next, "%s", j->rc ? "" : j->next);
    free(g_res);
    g_res = NULL;
    g_nres = 0;
    if (!j->rc) {
        g_res = j->res;
        j->res = NULL;
        g_nres = j->nres;
        g_rsel = 0;
        g_res_st = 2;
        if (learn_covers(g_res, g_nres)) build_shelves();
    } else {
        g_rsel = -1;
        g_res_st = -1;
        snprintf(g_res_err, sizeof g_res_err, "%s", j->err);
    }
    g_res_sy.t = g_res_sy.v = 0;
}

/* like the site's endless list: the next page once the selection or the view nears the end */
static float res_max(void);
static void res_more_tick(void)
{
    if (g_res_st != 2 || !g_res_next[0] || g_jsearch || g_res_more || now_ms() < g_res_retry) return;
    if (g_tab != TAB_SEARCH || g_in_show) return;
    if (g_rsel < g_nres - 8 && g_res_sy.v < res_max() - 2 * (GRID_H + 8)) return;
    job_t *j = job_new(J_SEARCH);
    if (!j) return;
    snprintf(j->q, sizeof j->q, "%s", g_q);
    snprintf(j->cur, sizeof j->cur, "%s", g_res_next);
    g_jsearch = j;
    g_res_more = 1;
    g_dirty = 1;
    job_go(j);
}

static void ask_search(void)
{
    SwkbdState kb;
    char buf[256];
    swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, sizeof buf - 1);
    swkbdSetHintText(&kb, "Search anime");
    swkbdSetInitialText(&kb, g_q);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (swkbdInputText(&kb, buf, sizeof buf) == SWKBD_BUTTON_CONFIRM && buf[0]) {
        g_legacy = -1;
        search_start(buf);
    }
    g_dirty = 1;
}

/* ------------------------------------------------------------ the anime page */
static void find_last(void)
{
    g_last_idx = -1;
    const char *last = history_ep(&g_show);
    if (last) for (int i = 0; i < g_neps; i++) if (!strcmp(g_eps[i].num, last)) { g_last_idx = i; break; }
}

static float ep_row_y(int i) { return 0 + ((i - g_erange) / EP_COLS) * (EP_H + 5); }
#define EP_VIEW (SCR_H - 68)

static void ep_select(int i, int by_user)
{
    if (g_neps <= 0) return;
    if (i < 0) i = 0;
    if (i >= g_neps) i = g_neps - 1;
    g_esel = i;
    int r = i / EP_RANGE * EP_RANGE;
    if (r != g_erange) { g_erange = r; g_ep_sy.t = g_ep_sy.v = 0; }
    scr_show(&g_ep_sy, ep_row_y(i) - 4, ep_row_y(i) + EP_H + 9, EP_VIEW);
    if (by_user) g_panel = 1;
    g_dirty = 1;
}

static void show_loaded(const anime_t *a, episode_t *eps, int n);

static void show_open(const anime_t *a)
{
    info_t *in = info_find(a);
    g_show = in && in->ok ? in->a : *a;   /* the details while the episodes load */
    g_show.latest = a->latest;
    free(g_eps);
    g_eps = NULL;
    g_neps = 0;
    g_in_show = 1;
    g_show_st = 1;
    g_esel = g_erange = g_panel = 0;
    g_last_idx = -1;
    g_open_ep = a->latest;
    memset(&g_ep_sy, 0, sizeof g_ep_sy);
    g_dirty = 1;
    if (in && in->ok && in->eps && now_ms() - in->t < 15 * 60 * 1000) {   /* fetched while it was focused */
        episode_t *e = in->eps;
        int n = in->neps;
        in->eps = NULL;
        in->neps = 0;
        show_loaded(&g_show, e, n);
        return;
    }
    job_t *j = job_new(J_SHOW);
    if (!j) { g_show_st = -1; snprintf(g_show_err, sizeof g_show_err, "busy, try again"); return; }
    j->a = *a;
    g_jshow = j;
    job_go(j);
    g_dirty = 1;
}

static void show_loaded(const anime_t *a, episode_t *eps, int n)
{
    g_show = *a;
    free(g_eps);
    g_eps = eps;
    g_neps = n;
    g_show_st = 2;
    if (learn_covers(&g_show, 1)) build_shelves();
    find_last();
    int sel = 0;
    if (g_open_ep > 0) {   /* opened from a "new episodes" list: that episode */
        for (int i = 0; i < g_neps; i++) if (atoi(g_eps[i].num) == g_open_ep) sel = i;
    } else if (g_last_idx >= 0) sel = g_last_idx + 1 < g_neps ? g_last_idx + 1 : g_last_idx;
    ep_select(sel, 0);
}

static void show_done(job_t *j)
{
    if (!j->rc) info_put(&j->a, NULL, 0, 1);   /* for the previews */
    if (!g_in_show) return;
    if (j->rc) {
        g_show_st = -1;
        snprintf(g_show_err, sizeof g_show_err, "%s", j->err);
        return;
    }
    show_loaded(&j->a, j->eps, j->neps);
    j->eps = NULL;
}

static void show_close(void)
{
    g_in_show = 0;
    g_jshow = NULL;   /* a load still running is thrown away */
    g_dirty = 1;
}

static void open_entry(const anime_t *a, int hist_idx)
{
    if (hist_idx >= 0) {
        anime_t t;
        memset(&t, 0, sizeof t);
        if (!parse_key(g_hist[hist_idx].key, &t)) {   /* 0.1.x entry: find the show on the new site once */
            g_legacy = hist_idx;
            search_start(g_hist[hist_idx].title);
            g_legacy = hist_idx;
            toast("Old history entry: pick the show once", 0);
            return;
        }
    }
    if (!a->id[0] && !a->al[0]) return;
    show_open(a);
}

/* a search result was opened while an old entry waits: it becomes that show (keeps the episode) */
static void legacy_fix(const anime_t *a)
{
    if (g_legacy < 0 || g_legacy >= g_nhist) { g_legacy = -1; return; }
    int dup = hist_find(a);
    if (dup >= 0 && dup != g_legacy) {
        memmove(&g_hist[g_legacy], &g_hist[g_legacy + 1], (g_nhist - g_legacy - 1) * sizeof g_hist[0]);
        g_nhist--;
    } else {
        make_key(a, g_hist[g_legacy].key, sizeof g_hist[g_legacy].key);
        snprintf(g_hist[g_legacy].title, sizeof g_hist[g_legacy].title, "%s", a->title);
        snprintf(g_hist[g_legacy].cover, sizeof g_hist[g_legacy].cover, "%s", a->cover);
    }
    save_history();
    g_legacy = -1;
    build_shelves();
}

static void play_selected(void)
{
    if (g_show_st != 2 || g_esel >= g_neps) return;
    char msg[256] = "";
    int ei = g_esel, r;
    if (g_jpref && !strcmp(g_jpref->a.id, g_show.id) &&
        !strcmp(g_jpref->ep, g_eps[ei].num) && !strcmp(g_jpref->mode, g_mode)) {
        job_t *j = g_jpref;
        gui_busy("Finding stream...");
        if (j->th) { threadJoin(j->th, U64_MAX); threadFree(j->th); }
        for (int i = 0; i < NJOBS; i++) if (g_jobs[i] == j) g_jobs[i] = NULL;
        g_jpref = NULL;
        job_free(j);
    }
    for (;;) {
        r = play_episode(ei, g_mode, msg, sizeof msg);
        if (r == 1 && ei + 1 < g_neps) { ei++; continue; }   /* X while playing: straight on */
        break;
    }
    g_busy = NULL;
    if (g_bot_off) { g_bot_off = 0; bottom_light(1); }
    build_shelves();
    find_last();
    ep_select(r >= 0 && ei + 1 < g_neps ? ei + 1 : ei, 0);
    g_panel = 1;
    toast(msg, r < 0);
}

/* ------------------------------------------------------------ settings */
static void set_change(int i, int v)   /* v: option 0 / 1, or -1 / +1 for the size, 2 = toggle */
{
    switch (i) {
    case ST_MODE: strcpy(g_mode, v == 2 ? (strcmp(g_mode, "sub") ? "sub" : "dub") : v ? "dub" : "sub"); break;
    case ST_SUBS: g_subs_on = v == 2 ? !g_subs_on : !v; break;
    case ST_MAXQ: g_maxq = v == 2 ? (g_maxq == 480 ? 720 : 480) : v ? 720 : 480; break;
    case ST_DLQ: {   /* v: 5-7 a choice, -1 / +1 a step */
        static const int q[3] = { 360, 480, 720 };
        int i = g_dlq <= 360 ? 0 : g_dlq <= 480 ? 1 : 2;
        i = v >= 5 ? v - 5 : (i + v + 3) % 3;
        g_dlq = q[i];
        break;
    }
    case ST_WIDE: g_wide = v == 2 ? !g_wide : v; gx_set_wide(g_wide); break;
    case ST_DLPAR:   /* v: -1 / +1, 2 = back to 4 */
        g_dlpar = v == 2 ? 4 : g_dlpar + v;
        if (g_dlpar < 1) g_dlpar = 1;
        if (g_dlpar > 9) g_dlpar = 9;
        dl_config(g_eco, g_dlpar);
        break;
    case ST_POWER: g_eco = v == 2 ? !g_eco : !v ? 1 : 0; dl_config(g_eco, g_dlpar); break;
    case ST_SUBSIZE:
        overlay_set_size(v == 2 ? 100 : g_subsize + v * 25);
        g_subsize = overlay_size();
        break;
    case ST_PICS: g_pics = v == 2 ? !g_pics : !v; img_enable(g_pics); break;
    case ST_UPD:   /* 0 / 1: check at start on / off; 8 (A, the button): check, install or restart */
        if (v == 8 || v == 2) {
            int st = upd_state(NULL, 0, NULL, NULL, 0);
            if (st == UPD_AVAILABLE) upd_install();
            else if (st == UPD_DONE) g_quit_gui = 1;   /* the HOME Menu starts the new version */
            else if (st != UPD_CHECKING && st != UPD_DOWNLOADING && st != UPD_INSTALLING) upd_check();
            g_dirty = 1;
            return;
        }
        g_updchk = !v;
        break;
    case ST_UI:   /* the classic text interface (SELECT there comes back) */
        if (v == 1 || v == 2) { g_ui_text = 1; g_switch = 1; save_config(); }
        return;
    }
    save_config();
    g_dirty = 1;
}

/* ------------------------------------------------------------ drawing helpers */
static float pill(float x, float y, const char *s, u32 bg, u32 fg, float sc)
{
    float w = gx_text_w(s, sc) + 10, h = gx_line_h(sc) + 3;
    gx_rrect(x, y, w, h, h / 2, bg);
    gx_text(x + 5, y + 1.5f, sc, fg, s);
    return w;
}

static void spinner(float cx, float cy, float r, u32 c)
{
    float t = (now_ms() % 1000) / 1000.0f * 6.2832f;
    for (int i = 0; i < 8; i++) {
        float a = t + i * 0.7854f;
        gx_circle(cx + cosf(a) * r, cy + sinf(a) * r, r * 0.22f, RGBA(c, (u8)(40 + 215 * (i + 1) / 8)));
    }
    g_anim = 1;
}

/* a cover with a placeholder in the show's colour until the picture is there */
static void cover(const anime_t *a, float x, float y, float w, float h)
{
    u32 ph = a && a->color ? RGBA(a->color & 0xFFFFFF, 70) : RGB(C_PANEL2);
    float al = 1;
    const C2D_Image *im = a && a->cover[0] ? img_get(a->cover, IMG_COVER, &al) : NULL;
    if (!im || al < 1) gx_rrect(x, y, w, h, w * 0.07f, ph);
    if (im) gx_image(im, x, y, w, h, al);
    else if (a && a->title[0] && !(a->cover[0] && g_pics)) {   /* no picture at all: the title */
        if (w < 50) {
            char ini[8] = "";
            const char *t = a->title;
            size_t n = 1;
            while (t[n] && ((unsigned char)t[n] & 0xC0) == 0x80 && n < 4) n++;
            memcpy(ini, t, n);
            gx_text_c(x + w / 2, y + h / 2 - gx_line_h(S_H) / 2, S_H, RGB(C_SUB), ini);
        } else {
            float ty = y + 24;   /* below a badge */
            gx_text_wrap(x + 5, ty, S_TINY, RGB(C_SUB), a->title, w - 10, (int)((y + h - 4 - ty) / gx_line_h(S_TINY)));
        }
    }
}

static void meta_line(const anime_t *a, char *b, size_t cap)
{
    b[0] = 0;
    size_t n = 0;
#define ADD(...) do { if (n && n + 4 < cap) n += snprintf(b + n, cap - n, " \xc2\xb7 "); if (n < cap) n += snprintf(b + n, cap - n, __VA_ARGS__); } while (0)
    if (a->type[0]) ADD("%s", a->type);
    if (a->season[0]) ADD("%s", a->season);
    if (a->eps > 1) ADD("%d eps", a->eps);
    if (a->dur > 0) ADD("%d min", a->dur);
    if (a->studio[0]) ADD("%s", a->studio);
#undef ADD
}

static float chips(const anime_t *a, float x, float y)
{
    char t[32];
    float x0 = x;
    if (a->score > 0) { snprintf(t, sizeof t, "\xe2\x98\x85 %d.%d", a->score / 10, a->score % 10); x += pill(x, y, t, RGBA(0x000000, 160), RGB(C_GOLD), S_TINY) + 4; }
    if (a->status[0]) x += pill(x, y, a->status, RGBA(0x000000, 160), RGB(C_SUB), S_TINY) + 4;
    if (a->sub > 0) { snprintf(t, sizeof t, "SUB %d", a->sub); x += pill(x, y, t, RGBA(C_ACCD, 230), RGB(C_TEXT), S_TINY) + 4; }
    if (a->dub > 0) { snprintf(t, sizeof t, "DUB %d", a->dub); x += pill(x, y, t, RGBA(0x9a5418, 230), RGB(C_TEXT), S_TINY) + 4; }
    return x - x0;
}

/* top screen background: the show's backdrop, else its cover blown up and darkened */
static void backdrop(const anime_t *a)
{
    float al = 1;
    const C2D_Image *bg = a && a->backdrop[0] ? img_get(a->backdrop, IMG_BACKDROP, &al) : NULL;
    if (bg) gx_image_fill(bg, 0, 0, TOP_W, SCR_H, al, 0.45f);
    else {
        const C2D_Image *cv = a && a->cover[0] ? img_get(a->cover, IMG_COVER, &al) : NULL;
        if (cv) gx_image_fill(cv, -20, -40, TOP_W + 40, SCR_H + 80, al * 0.9f, 0.72f);
        else if (a && a->color) gx_vgrad(0, 0, TOP_W, SCR_H, RGBA(a->color & 0xFFFFFF, 70), RGB(C_BG));
    }
    /* darker where the text is, over the whole width (a shorter gradient left an edge) */
    gx_hgrad(0, 0, TOP_W, SCR_H, RGBA(C_BG, 215), RGBA(C_BG, 70));
    gx_vgrad(0, 100, TOP_W, 140, RGBA(C_BG, 0), RGBA(C_BG, 245));
}

static void top_bar(const char *section)
{
    gx_vgrad(0, 0, TOP_W, 22, RGBA(C_BG, 170), RGBA(C_BG, 0));
    gx_text(10, 3, S_SMALL, RGB(C_ACC), "Miruro3DS");
    if (section && *section) gx_text(14 + gx_text_w("Miruro3DS", S_SMALL), 3, S_SMALL, RGB(C_SUB), section);
    time_t t = time(NULL);
    struct tm *tm = gmtime(&t);
    char clk[8] = "";
    if (tm) snprintf(clk, sizeof clk, "%02d:%02d", tm->tm_hour, tm->tm_min);
    gx_text_r(TOP_W - 10, 3, S_SMALL, RGB(C_SUB), clk);
    int ws = osGetWifiStrength();
    float wx = TOP_W - 18 - gx_text_w(clk, S_SMALL) - 14;
    for (int i = 0; i < 3; i++) gx_rect(wx + i * 5, 13 - i * 3, 3, 3 + i * 3, i < ws ? RGB(C_SUB) : RGBA(C_SUB, 60));
    int chg = 0, bp = battery(&chg);   /* battery left of the Wi-Fi bars: icon and percent */
    if (bp >= 0) {
        char b[16];
        snprintf(b, sizeof b, "%d%%", bp);
        u32 c = chg ? RGB(0x5bd69a) : bp <= 15 ? RGB(C_RED) : RGB(C_SUB);
        float tx = wx - 8 - gx_text_w(b, S_SMALL);
        gx_text(tx, 3, S_SMALL, c, b);
        float ix = tx - 22;
        gx_frame_rr(ix, 6, 17, 9, 2, 1.2f, c);
        gx_rect(ix + 17, 8.5f, 1.5f, 4, c);
        float fw = 13.0f * (bp > 100 ? 100 : bp) / 100;
        if (fw > 0) gx_rect(ix + 2, 8, fw, 5, c);
    }
}

/* the focused entry, like the site's spotlight: cover, title, details, synopsis */
static void top_entry(const anime_t *a, const char *section, const char *note)
{
    backdrop(a);
    top_bar(section);
    if (!a) return;
    if (info_loading(a)) spinner(TOP_W - 16, 36, 5, C_SUB);
    float cx = 14, cy = 28, cw = 92, ch = 130;
    cover(a, cx, cy, cw, ch);
    float tx = cx + cw + 14, tw = TOP_W - tx - 12, y = cy + 1;
    y += gx_text_wrap(tx, y, S_TITLE, RGB(C_TEXT), a->title, tw, 3) * gx_line_h(S_TITLE) + 3;
    char m[200];
    meta_line(a, m, sizeof m);
    if (m[0]) { gx_text_wrap(tx, y, S_SMALL, RGB(C_SUB), m, tw, 2); y += gx_line_h(S_SMALL) * (gx_text_w(m, S_SMALL) > tw ? 2 : 1) + 4; }
    if (chips(a, tx, y) > 0) y += gx_line_h(S_TINY) + 8;
    if (a->genres[0]) { gx_text_fit(tx, y, S_SMALL, RGB(C_DIM), a->genres, tw); y += gx_line_h(S_SMALL) + 2; }
    if (note && *note) { gx_text_fit(tx, y, S_BODY, RGB(C_ACC), note, tw); y += gx_line_h(S_BODY); }
    float sy = cy + ch + 10;
    if (y > sy) sy = y + 2;
    int lines = (int)((SCR_H - 4 - sy) / gx_line_h(S_SMALL));
    if (a->desc[0] && lines > 0) gx_text_wrap(14, sy, S_SMALL, RGB(C_SUB), a->desc, TOP_W - 28, lines);
}

static void top_empty(const char *section, const char *l1, const char *l2)
{
    gx_vgrad(0, 0, TOP_W, SCR_H, RGB(0x15142a), RGB(C_BG));
    top_bar(section);
    gx_text_c(TOP_W / 2, 92, 0.9f, RGB(C_ACC), "Miruro3DS");
    if (l1) gx_text_c(TOP_W / 2, 132, S_BODY, RGB(C_TEXT), l1);
    if (l2) gx_text_c(TOP_W / 2, 152, S_SMALL, RGB(C_SUB), l2);
}

static void top_settings(void)
{
    gx_vgrad(0, 0, TOP_W, SCR_H, RGB(0x15142a), RGB(C_BG));
    top_bar("Settings");
    float y = 30;
    gx_text(16, y, S_TITLE, RGB(C_TEXT), "Miruro3DS " VERSION);
    y += gx_line_h(S_TITLE);
    gx_text(16, y, S_SMALL, RGB(C_SUB), "ani-cli for the New 3DS \xc2\xb7 source: miruro.cx \xc2\xb7 GPL-3.0");
    y += gx_line_h(S_SMALL) + 10;
    static const char *const help[] = {
        "Browsing", "D-pad / Circle Pad move, A open, B back, L / R tabs, X search",
        "", "Y: refresh (Home), remove (History); SELECT: classic interface",
        "", "Touch: tap to select, tap again to open, drag to scroll",
        "Anime page", "A play the selected episode, X download, Y overview / episode, L / R +100",
        "Downloads", "A play (no Wi-Fi needed), Y delete; quality: Settings \xc2\xb7 Download quality",
        "Playback", "Touch controls on the bottom screen; A pause, B stop, Left / Right 10 s, L / R 1 min",
        "", "X next, Y subtitles, Up / Down text size, ZL / ZR volume, SELECT bottom screen off / on",
    };
    for (size_t i = 0; i < sizeof help / sizeof *help; i += 2) {
        if (help[i][0]) { y += 4; gx_text(16, y, S_SMALL, RGB(C_ACC), help[i]); }
        y += gx_text_wrap(96, y, S_SMALL, RGB(C_SUB), help[i + 1], TOP_W - 106, 2) * gx_line_h(S_SMALL);
    }
}

/* the anime page: header like the site's, then the synopsis or the selected episode */
static void top_show(void)
{
    const anime_t *a = &g_show;
    backdrop(a);
    top_bar("");
    float cx = 12, cy = 26, cw = 80, ch = 113;
    cover(a, cx, cy, cw, ch);
    float tx = cx + cw + 12, tw = TOP_W - tx - 10, y = cy;
    y += gx_text_wrap(tx, y, S_TITLE, RGB(C_TEXT), a->title, tw, 2) * gx_line_h(S_TITLE) + 2;
    char m[200];
    meta_line(a, m, sizeof m);
    if (m[0]) { gx_text_fit(tx, y, S_SMALL, RGB(C_SUB), m, tw); y += gx_line_h(S_SMALL) + 4; }
    if (chips(a, tx, y) > 0) y += gx_line_h(S_TINY) + 8;
    if (a->genres[0]) { gx_text_fit(tx, y, S_SMALL, RGB(C_DIM), a->genres, tw); y += gx_line_h(S_SMALL); }
    if (a->next_ep > 0 && a->next_at[0]) {
        char n[64];
        snprintf(n, sizeof n, "Episode %d airs %s", a->next_ep, a->next_at);
        gx_text_fit(tx, y, S_SMALL, RGB(C_DIM), n, tw);
    }

    float py = cy + ch + 8;   /* panel: tabs */
    const episode_t *e = g_show_st == 2 && g_esel < g_neps ? &g_eps[g_esel] : NULL;
    char etab[40] = "Episode";
    if (e) snprintf(etab, sizeof etab, "Episode %s", e->num);
    float w0 = gx_text_w("Overview", S_BODY), w1 = gx_text_w(etab, S_BODY);
    gx_text(14, py, S_BODY, RGB(g_panel ? C_DIM : C_TEXT), "Overview");
    gx_text(30 + w0, py, S_BODY, RGB(g_panel ? C_TEXT : C_DIM), etab);
    gx_rect(g_panel ? 30 + w0 : 14, py + gx_line_h(S_BODY) + 1, g_panel ? w1 : w0, 2, RGB(C_ACC));
    gx_text_r(TOP_W - 12, py + 2, S_TINY, RGB(C_DIM), "Y switch");
    float y2 = py + gx_line_h(S_BODY) + 7;

    if (g_show_st == 1) { spinner(TOP_W / 2, y2 + 30, 10, C_ACC); return; }
    if (g_show_st < 0) { gx_text_wrap(14, y2, S_BODY, RGB(C_RED), g_show_err, TOP_W - 28, 3); return; }
    if (!g_panel || !e) {
        int lines = (int)((SCR_H - 3 - y2) / gx_line_h(S_SMALL));
        gx_text_wrap(14, y2, S_SMALL, RGB(C_SUB), a->desc[0] ? a->desc : "No synopsis.", TOP_W - 28, lines);
        return;
    }
    float ex = 14;
    float al = 1;
    const C2D_Image *st = e->img[0] ? img_get(e->img, IMG_STILL, &al) : NULL;
    if (e->img[0] && g_pics) {
        gx_rrect(14, y2, 112, 63, 4, RGB(C_PANEL2));
        if (st) gx_image_fill(st, 14, y2, 112, 63, al, 0);
        ex = 134;
    }
    float ew = TOP_W - ex - 12, ey = y2 - 1;
    char info[80] = "";
    size_t n = 0;
    if (e->dur > 0) n += snprintf(info + n, sizeof info - n, "%d min", (e->dur + 30) / 60);
    if (e->air[0]) n += snprintf(info + n, sizeof info - n, "%s%s", n ? " \xc2\xb7 " : "", e->air);
    if (e->filler) n += snprintf(info + n, sizeof info - n, "%sFiller", n ? " \xc2\xb7 " : "");
    if (g_esel == g_last_idx) n += snprintf(info + n, sizeof info - n, "%sWatched last", n ? " \xc2\xb7 " : "");
    if (e->title[0]) ey += gx_text_wrap(ex, ey, S_BODY, RGB(C_TEXT), e->title, ew, 2) * gx_line_h(S_BODY);
    else { char t[32]; snprintf(t, sizeof t, "Episode %s", e->num); gx_text(ex, ey, S_BODY, RGB(C_TEXT), t); ey += gx_line_h(S_BODY); }
    if (info[0]) { gx_text_fit(ex, ey, S_TINY, RGB(e->filler ? C_ORANGE : C_DIM), info, ew); ey += gx_line_h(S_TINY) + 2; }
    float dy = ey;
    int lines = (int)((SCR_H - 3 - dy) / gx_line_h(S_TINY));
    if (e->desc && e->desc[0] && lines > 0) gx_text_wrap(ex, dy, S_TINY, RGB(C_SUB), e->desc, ew, lines);
}

/* ------------------------------------------------------------ bottom screen */
static void tab_bar(void)
{
    static const char *const names[TAB_N] = { "Home", "Search", "History", "Downloads", "Settings" };
    gx_rect(0, 0, BOT_W, TAB_H, RGB(C_PANEL));
    gx_rect(0, TAB_H, BOT_W, 1, RGB(C_LINE));
    float w = (BOT_W - 24) / (float)TAB_N;
    gx_text(4, 8, S_TINY, RGB(C_DIM), "L");
    gx_text_r(BOT_W - 4, 8, S_TINY, RGB(C_DIM), "R");
    for (int i = 0; i < TAB_N; i++) {
        float x = 12 + w * i, cx = x + w / 2;
        int on = i == g_tab;
        gx_text_c(cx, 7, S_SMALL, RGB(on ? C_TEXT : C_DIM), names[i]);
        if (i == TAB_DOWNLOADS && dl_active()) gx_circle(cx + gx_text_w(names[i], S_SMALL) / 2 + 4, 9, 2.5f, RGB(C_ACC));
        if (on) gx_rrect(cx - 14, TAB_H - 4, 28, 3, 1.5f, RGB(C_ACC));
        hit(x, 0, w, TAB_H, H_TAB, i);
    }
}

static void card_badge(const shelf_t *s, int i, float x, float y)
{
    char b[24] = "";
    const anime_t *a = &s->v[i];
    if (s->kind == SH_CONT && i < g_nhist) snprintf(b, sizeof b, "EP %s", g_hist[i].ep);
    else if (a->latest > 0) snprintf(b, sizeof b, "EP %d", a->latest);
    else if (a->type[0] && strcmp(a->type, "TV")) snprintf(b, sizeof b, "%s", a->type);
    if (b[0]) pill(x + 3, y + 3, b, RGBA(0x000000, 190), RGB(C_TEXT), S_TINY);
}

static void bot_home(void)
{
    float top = TAB_H + 1, y0 = top - g_home_sy.v;
    for (int r = 0; r < g_nsh; r++) {
        shelf_t *s = &g_sh[r];
        float sy = y0 + r * SHELF_H;
        if (sy > SCR_H || sy + SHELF_H < top) continue;
        int focus = r == g_row;
        gx_text(10, sy + 6, S_H, RGB(focus ? C_TEXT : C_SUB), k_shelf[s->kind]);
        char cnt[16];
        snprintf(cnt, sizeof cnt, "%d", s->n);
        gx_text_r(BOT_W - 10, sy + 8, S_TINY, RGB(C_DIM), cnt);
        float cy = sy + 26;
        for (int i = 0; i < s->n; i++) {
            float cx = 10 + i * (CARD_W + CARD_GAP) - s->sx.v;
            if (cx > BOT_W || cx + CARD_W < 0) continue;
            cover(&s->v[i], cx, cy, CARD_W, CARD_H);
            card_badge(s, i, cx, cy);
            if (focus && i == s->sel) gx_frame_rr(cx - 3, cy - 3, CARD_W + 6, CARD_H + 6, 7, 2, RGB(C_ACC));
            hit(cx, cy, CARD_W, CARD_H, H_CARD, r << 8 | i);
        }
    }
    float ey = y0 + g_nsh * SHELF_H;   /* after the shelves: the site's sections while they load */
    if (g_home_st == 1 || g_home_st == 0) {
        gx_text(10, ey + 6, S_H, RGB(C_SUB), "miruro.cx");
        for (int i = 0; i < 5; i++) gx_rrect(10 + i * (CARD_W + CARD_GAP), ey + 26, CARD_W, CARD_H, 5, RGB(C_PANEL));
        spinner(BOT_W / 2, ey + 26 + CARD_H / 2, 10, C_ACC);
    } else if (g_home_st < 0) {
        gx_rrect(10, ey + 8, BOT_W - 20, 70, 8, RGB(C_PANEL));
        gx_text(20, ey + 16, S_BODY, RGB(C_RED), "Could not load miruro.cx");
        gx_text_fit(20, ey + 34, S_SMALL, RGB(C_SUB), g_home_err, BOT_W - 40);
        float w = pill(20, ey + 52, "Y  Retry", RGB(C_ACC), RGB(C_TEXT), S_SMALL);
        hit(10, ey + 8, BOT_W - 20, 70, H_RETRY, 0);
        (void)w;
    }
}

static void bot_search(void)
{
    float top = TAB_H + 1, y0 = top - g_res_sy.v;
    float by = y0 + 8;
    gx_rrect(10, by, BOT_W - 20, 28, 14, RGB(g_rsel < 0 ? C_PANEL2 : C_PANEL));
    if (g_rsel < 0) gx_frame_rr(10, by, BOT_W - 20, 28, 14, 1.5f, RGB(C_ACC));
    gx_circle(27, by + 13, 6, RGB(C_SUB));        /* magnifier */
    gx_circle(27, by + 13, 4.2f, RGB(g_rsel < 0 ? C_PANEL2 : C_PANEL));
    C2D_DrawLine(31, by + 17, RGB(C_SUB), 36, by + 22, RGB(C_SUB), 2.5f, 0);
    gx_text_fit(42, by + 6, S_BODY, RGB(g_q[0] ? C_TEXT : C_DIM), g_q[0] ? g_q : "Search anime\xe2\x80\xa6", BOT_W - 64);
    hit(10, by, BOT_W - 20, 28, H_SBAR, 0);
    float gy = by + 40;
    if (g_res_st == 1) { spinner(BOT_W / 2, gy + 40, 10, C_ACC); return; }
    if (g_res_st < 0) { gx_text_wrap(16, gy, S_BODY, RGB(C_RED), g_res_err, BOT_W - 32, 3); return; }
    if (!g_nres) {
        gx_text_c(BOT_W / 2, gy + 20, S_BODY, RGB(C_SUB), "Tap the bar or press X to search");
        return;
    }
    float m = (BOT_W - 4 * GRID_W - 3 * 8) / 2.0f;
    for (int i = 0; i < g_nres; i++) {
        float x = m + (i % 4) * (GRID_W + 8), y = gy + (i / 4) * (GRID_H + 8);
        if (y > SCR_H || y + GRID_H < top) continue;
        cover(&g_res[i], x, y, GRID_W, GRID_H);
        if (g_res[i].type[0] && strcmp(g_res[i].type, "TV")) pill(x + 3, y + 3, g_res[i].type, RGBA(0, 190), RGB(C_TEXT), S_TINY);
        if (i == g_rsel) gx_frame_rr(x - 3, y - 3, GRID_W + 6, GRID_H + 6, 7, 2, RGB(C_ACC));
        hit(x, y, GRID_W, GRID_H, H_RES, i);
    }
    if (g_res_more) spinner(BOT_W / 2, gy + ((g_nres + 3) / 4) * (GRID_H + 8) + 20, 9, C_ACC);
}

/* ------------------------------------------------------------ downloads */
static void dl_anime(const dl_t *d, anime_t *a)   /* the show of a download, as an entry */
{
    memset(a, 0, sizeof *a);
    snprintf(a->id, sizeof a->id, "%s", d->id);
    snprintf(a->al, sizeof a->al, "%s", d->al);
    snprintf(a->title, sizeof a->title, "%s", d->show);
    snprintf(a->cover, sizeof a->cover, "%s", d->cover);
    a->color = d->color;
}

static void fmt_size(char *o, size_t cap, long long b)
{
    if (b >= 1000LL * 1000 * 1000) snprintf(o, cap, "%.1f GB", b / 1e9);
    else snprintf(o, cap, "%lld MB", (b + 500000) / 1000000);
}

/* "Downloaded · 120 MB", "42 % · 60 MB", "Waiting", "Failed: ..." */
static void dl_status(const dl_t *d, char *o, size_t cap, u32 *col)
{
    char sz[24];
    fmt_size(sz, sizeof sz, d->bytes);
    switch (d->state) {
    case DL_DONE: snprintf(o, cap, "Downloaded \xc2\xb7 %s", sz); *col = RGB(0x5bd69a); break;
    case DL_RUNNING:
        if (d->total && d->speed > 0)
            snprintf(o, cap, d->speed >= 1000 ? "%d %% \xc2\xb7 %s \xc2\xb7 %.1f MB/s" : "%d %% \xc2\xb7 %s \xc2\xb7 %.0f KB/s",
                     d->done * 100 / d->total, sz, d->speed >= 1000 ? d->speed / 1024.0 : (double)d->speed);
        else if (d->total) snprintf(o, cap, "%d %% \xc2\xb7 %s", d->done * 100 / d->total, sz);
        else snprintf(o, cap, "Starting\xe2\x80\xa6");
        *col = RGB(C_ACC);
        break;
    case DL_FAILED: snprintf(o, cap, "Failed: %s", d->err[0] ? d->err : "?"); *col = RGB(C_RED); break;
    default: snprintf(o, cap, d->total ? "Waiting \xc2\xb7 %d %%" : "Waiting", d->total ? d->done * 100 / d->total : 0); *col = RGB(C_DIM); break;
    }
}

static void ep_dl_refresh(void)
{
    char key[128];
    snprintf(key, sizeof key, "%s|%s|%s|%d", g_show.al, g_show.id, g_mode, g_neps);
    if (g_epdl_ver == dl_version() && !strcmp(key, g_epdl_key) && g_epdl_n == g_neps) return;
    g_epdl_ver = dl_version();
    snprintf(g_epdl_key, sizeof g_epdl_key, "%s", key);
    free(g_epdl);
    g_epdl = g_neps > 0 ? calloc(g_neps, 1) : NULL;
    g_epdl_n = g_epdl ? g_neps : 0;
    int n = dl_count();
    for (int j = 0; j < n && g_epdl; j++) {
        dl_t d;
        if (!dl_get(j, &d) || strcmp(d.mode, g_mode)) continue;
        if (d.al[0] && g_show.al[0] ? strcmp(d.al, g_show.al) : strcmp(d.id, g_show.id)) continue;
        for (int i = 0; i < g_neps; i++)
            if (!strcmp(g_eps[i].num, d.ep)) { g_epdl[i] = (unsigned char)(d.state + 1); break; }
    }
}

static int ep_dl(int i) { return g_epdl && i >= 0 && i < g_epdl_n ? g_epdl[i] - 1 : -1; }

static void ask_download(void)
{
    if (g_show_st != 2 || g_esel >= g_neps) return;
    if (!g_show.id[0]) { toast("Open the anime from Home or Search to download", 1); return; }
    char t[200];
    snprintf(t, sizeof t, "Download in %s, %dp (Settings)", strcmp(g_mode, "dub") ? "sub" : "dub", g_dlq);
    modal(M_DL, g_esel, t);
}

static void download(int from, int all)
{
    int queued = 0, n = all ? g_neps - from : 1;
    for (int i = from; i < from + n && i < g_neps; i++) {
        int r = dl_add(&g_show, &g_eps[i], g_mode, g_dlq);
        if (r == 0) queued++;
        else { toast(r == -2 ? "The download list is full" : "Cannot download this", 1); return; }
    }
    char t[120];
    if (queued > 1) snprintf(t, sizeof t, "%d episodes queued \xc2\xb7 see Downloads", queued);
    else if (queued) snprintf(t, sizeof t, "Episode %s queued \xc2\xb7 see Downloads", g_eps[from].num);
    else snprintf(t, sizeof t, "Already in Downloads");
    toast(t, 0);
}

static int ep_cmp(const void *a, const void *b)
{
    double x = atof(((const episode_t *)a)->num), y = atof(((const episode_t *)b)->num);
    return x < y ? -1 : x > y;
}

/* play download i; the show's other downloaded episodes become its episode list (X: next) */
static void dl_play(int i)
{
    dl_t d;
    if (!dl_get(i, &d)) return;
    if (d.state == DL_FAILED) { dl_retry(i); toast("Trying again\xe2\x80\xa6", 0); return; }
    if (d.state != DL_DONE) { toast(d.state == DL_RUNNING ? "Still downloading" : "Waiting to download", 0); return; }
    int n = dl_count(), k = 0;
    episode_t *v = calloc(n ? n : 1, sizeof *v);
    if (!v) return;
    for (int j = 0; j < n; j++) {
        dl_t e;
        if (!dl_get(j, &e) || e.state != DL_DONE || strcmp(e.mode, d.mode)) continue;
        if (d.al[0] && e.al[0] ? strcmp(d.al, e.al) : strcmp(d.id, e.id)) continue;
        snprintf(v[k].num, sizeof v[k].num, "%s", e.ep);
        snprintf(v[k].title, sizeof v[k].title, "%s", e.eptitle);
        v[k].desc = "";
        k++;
    }
    qsort(v, k, sizeof *v, ep_cmp);
    int ei = 0;
    for (int j = 0; j < k; j++) if (!strcmp(v[j].num, d.ep)) ei = j;
    anime_t a;
    dl_anime(&d, &a);
    info_t *in = info_find(&a);
    g_show = in && in->ok ? in->a : a;
    free(g_eps);
    g_eps = v;
    g_neps = k;
    g_show_st = 0;   /* not an opened anime page */
    char msg[256] = "";
    int r;
    for (;;) {
        r = play_episode(ei, d.mode, msg, sizeof msg);
        if (r == 1 && ei + 1 < g_neps) { ei++; continue; }
        break;
    }
    g_busy = NULL;
    if (g_bot_off) { g_bot_off = 0; bottom_light(1); }
    build_shelves();
    toast(msg, r < 0);
}

static void bot_downloads(void)
{
    float top = TAB_H + 1, y0 = top + 6 - g_dl_sy.v;
    int n = dl_count();
    if (!n) {
        gx_text_c(BOT_W / 2, 92, S_BODY, RGB(C_SUB), "No downloads yet");
        gx_text_c(BOT_W / 2, 114, S_SMALL, RGB(C_DIM), "On an anime's page, X downloads episodes");
        gx_text_c(BOT_W / 2, 132, S_SMALL, RGB(C_DIM), "to watch them without Wi-Fi");
        return;
    }
    if (g_dsel >= n) g_dsel = n - 1;
    for (int i = 0; i < n; i++) {
        float y = y0 + i * HROW_H;
        if (y > SCR_H || y + HROW_H < top) continue;
        dl_t d;
        if (!dl_get(i, &d)) continue;
        anime_t a;
        dl_anime(&d, &a);
        int f = i == g_dsel;
        gx_rrect(8, y, BOT_W - 16, HROW_H - 6, 8, RGB(f ? C_PANEL2 : C_PANEL));
        if (f) gx_rrect(8, y + 10, 3, HROW_H - 26, 1.5f, RGB(C_ACC));
        cover(&a, 16, y + 4, 33, HROW_H - 14);
        float tw = BOT_W - 58 - 46;
        gx_text_fit(58, y + 5, S_SMALL, RGB(C_TEXT), d.show, tw);
        char e[200];
        snprintf(e, sizeof e, "Episode %s \xc2\xb7 %s%s%s", d.ep, strcmp(d.mode, "dub") ? "Sub" : "Dub",
                 d.height > 0 ? " \xc2\xb7 " : "", "");
        if (d.height > 0) snprintf(e + strlen(e), sizeof e - strlen(e), "%dp", d.height);
        gx_text_fit(58, y + 21, S_TINY, RGB(C_SUB), e, tw);
        u32 col;
        dl_status(&d, e, sizeof e, &col);
        gx_text_fit(58, y + 36, S_TINY, col, e, tw);
        if (d.state == DL_RUNNING && d.total) {   /* progress bar */
            gx_rrect(58 + tw * 0.62f, y + 40, tw * 0.38f, 4, 2, RGB(C_LINE));
            gx_rrect(58 + tw * 0.62f, y + 40, tw * 0.38f * d.done / d.total, 4, 2, RGB(C_ACC));
        }
        float bx = BOT_W - 44;   /* delete */
        gx_circle(bx + 16, y + (HROW_H - 6) / 2, 11, RGB(f ? C_PANEL : C_PANEL2));
        gx_text_c(bx + 16, y + (HROW_H - 6) / 2 - 8, S_BODY, RGB(C_DIM), "\xc3\x97");
        hit(8, y, BOT_W - 60, HROW_H - 6, H_DROW, i);
        hit(bx, y, 36, HROW_H - 6, H_DDEL, i);
    }
}

static void ask_dl_remove(int i)
{
    dl_t d;
    if (!dl_get(i, &d)) return;
    char t[260];
    snprintf(t, sizeof t, d.state == DL_DONE ? "Delete episode %s of \"%s\" from the SD card?" : "Cancel episode %s of \"%s\"?", d.ep, d.show);
    modal(M_DDEL, i, t);
}

static void top_downloads(void)
{
    dl_t d;
    if (!dl_get(g_dsel, &d)) {
        top_empty("Downloads", "No downloads yet", "X on an anime's page downloads episodes");
        return;
    }
    anime_t a;
    dl_anime(&d, &a);
    char note[160], st[120];
    u32 col;
    dl_status(&d, st, sizeof st, &col);
    snprintf(note, sizeof note, "Episode %s \xc2\xb7 %s", d.ep, st);
    top_entry(details(&a), "Downloads", note);
}

static void bot_history(void)
{
    float top = TAB_H + 1, y0 = top + 6 - g_hist_sy.v;
    if (!g_nhist) {
        gx_text_c(BOT_W / 2, 100, S_BODY, RGB(C_SUB), "Nothing watched yet");
        gx_text_c(BOT_W / 2, 122, S_SMALL, RGB(C_DIM), "Press X to search for an anime");
        return;
    }
    for (int i = 0; i < g_nhist; i++) {
        float y = y0 + i * HROW_H;
        if (y > SCR_H || y + HROW_H < top) continue;
        int f = i == g_hsel;
        gx_rrect(8, y, BOT_W - 16, HROW_H - 6, 8, RGB(f ? C_PANEL2 : C_PANEL));
        if (f) gx_rrect(8, y + 10, 3, HROW_H - 26, 1.5f, RGB(C_ACC));
        cover(&g_cont[i], 16, y + 4, 33, HROW_H - 14);
        gx_text_wrap(58, y + 6, S_BODY, RGB(C_TEXT), g_hist[i].title, BOT_W - 58 - 46, 2);
        char e[40];
        snprintf(e, sizeof e, "Episode %s", g_hist[i].ep);
        gx_text(58, y + HROW_H - 22, S_SMALL, RGB(C_ACC), e);
        float bx = BOT_W - 44;   /* remove */
        gx_circle(bx + 16, y + (HROW_H - 6) / 2, 11, RGB(f ? C_PANEL : C_PANEL2));
        gx_text_c(bx + 16, y + (HROW_H - 6) / 2 - 8, S_BODY, RGB(C_DIM), "\xc3\x97");
        hit(8, y, BOT_W - 60, HROW_H - 6, H_HIST, i);
        hit(bx, y, 36, HROW_H - 6, H_HDEL, i);
    }
}

static void seg2(float x, float y, float w, const char *a, const char *b, int first, int row)
{
    gx_rrect(x, y, w * 2, 22, 11, RGB(C_PANEL2));
    gx_rrect(first ? x : x + w, y, w, 22, 11, RGB(C_ACC));
    gx_text_c(x + w / 2, y + 4, S_SMALL, RGB(first ? C_TEXT : C_SUB), a);
    gx_text_c(x + w + w / 2, y + 4, S_SMALL, RGB(first ? C_SUB : C_TEXT), b);
    hit(x, y, w, 22, H_SET, row << 4 | 0);
    hit(x + w, y, w, 22, H_SET, row << 4 | 1);
}

static void bot_settings(void)
{
    static const char *const names[ST_N] = {
        "Audio", "Subtitles", "Max quality", "Download quality", "Segments at once", "Download power",
        "Top screen", "Subtitle size", "Cover pictures", "Interface", "Updates",
    };
    float y = TAB_H + 9 - g_set_sy.v, rh = SET_RH;
    for (int i = 0; i < ST_N; i++, y += rh) {
        int f = i == g_ssel;
        if (f) gx_rrect(4, y - 2, BOT_W - 8, rh - 1, 8, RGB(C_PANEL));
        gx_text(14, y + 3, S_BODY, RGB(f ? C_TEXT : C_SUB), names[i]);
        float x = BOT_W - 12 - 2 * 62;
        switch (i) {
        case ST_MODE: seg2(x, y, 62, "Sub", "Dub", !strcmp(g_mode, "sub"), i); break;
        case ST_SUBS: seg2(x, y, 62, "On", "Off", g_subs_on, i); break;
        case ST_MAXQ: seg2(x, y, 62, "480p", "720p", g_maxq == 480, i); break;
        case ST_WIDE: seg2(x, y, 62, "400 px", "800 px", !g_wide, i); break;
        case ST_DLQ: {   /* three choices */
            static const char *const nm[3] = { "360p", "480p", "720p" };
            int sel = g_dlq <= 360 ? 0 : g_dlq <= 480 ? 1 : 2;
            float w = 124 / 3.0f;
            gx_rrect(x, y, 124, 22, 11, RGB(C_PANEL2));
            gx_rrect(x + sel * w, y, w, 22, 11, RGB(C_ACC));
            for (int k = 0; k < 3; k++) {
                gx_text_c(x + k * w + w / 2, y + 4, S_SMALL, RGB(k == sel ? C_TEXT : C_SUB), nm[k]);
                hit(x + k * w, y, w, 22, H_SET, i << 4 | (5 + k));
            }
            break;
        }
        case ST_POWER: seg2(x, y, 62, "Eco", "Normal", g_eco, i); break;
        case ST_DLPAR:
        case ST_SUBSIZE: {
            char t[16];
            if (i == ST_DLPAR) snprintf(t, sizeof t, "%d", g_dlpar);
            else snprintf(t, sizeof t, "%d%%", g_subsize);
            gx_rrect(x, y, 124, 22, 11, RGB(C_PANEL2));
            gx_text_c(x + 14, y + 2, S_BODY, RGB(C_TEXT), "-");
            gx_text_c(x + 62, y + 4, S_SMALL, RGB(C_TEXT), t);
            gx_text_c(x + 110, y + 2, S_BODY, RGB(C_TEXT), "+");
            hit(x, y, 40, 22, H_SET, i << 4 | 2);
            hit(x + 40, y, 44, 22, H_SET, i << 4 | 4);
            hit(x + 84, y, 40, 22, H_SET, i << 4 | 3);
            break;
        }
        case ST_PICS: seg2(x, y, 62, "On", "Off", g_pics, i); break;
        case ST_UPD: {   /* left: check at start on / off; right: the action */
            char v[32], t[48];
            int pct, st = upd_state(v, sizeof v, &pct, NULL, 0);
            switch (st) {
            case UPD_CHECKING: snprintf(t, sizeof t, "Checking\xe2\x80\xa6"); break;
            case UPD_AVAILABLE: snprintf(t, sizeof t, "Install %s", v); break;
            case UPD_DOWNLOADING: snprintf(t, sizeof t, "Loading %d%%", pct); break;
            case UPD_INSTALLING: snprintf(t, sizeof t, "Installing %d%%", pct); break;
            case UPD_DONE: snprintf(t, sizeof t, "Restart now"); break;
            case UPD_LATEST: snprintf(t, sizeof t, "Up to date"); break;
            default: snprintf(t, sizeof t, "Check now"); break;
            }
            seg2(x, y, 62, "Auto", "Off", g_updchk, i);
            float bx = x - 8 - 92;
            gx_rrect(bx, y, 92, 22, 11, RGB(st == UPD_AVAILABLE || st == UPD_DONE ? C_ACC : C_PANEL2));
            gx_text_c(bx + 46, y + 4, S_SMALL, RGB(C_TEXT), t);
            hit(bx, y, 92, 22, H_SET, i << 4 | 8);
            if (st == UPD_CHECKING || st == UPD_DOWNLOADING || st == UPD_INSTALLING) g_anim = 1;
            break;
        }
        case ST_UI:
            seg2(x, y, 62, "Graphic", "Classic", 1, i);
            gx_text(14 + gx_text_w(names[i], S_BODY) + 6, y + 5, S_TINY, RGB(C_DIM), "SELECT");
            break;
        }
    }
}

static void bot_show(void)
{
    float top = 68, y0 = top + 2 - g_ep_sy.v;
    if (g_show_st == 2) ep_dl_refresh();
    if (g_show_st == 2) {
        int end = g_erange + EP_RANGE < g_neps ? g_erange + EP_RANGE : g_neps;
        float m = (BOT_W - EP_COLS * EP_W - (EP_COLS - 1) * 5) / 2.0f;
        for (int i = g_erange; i < end; i++) {
            float x = m + ((i - g_erange) % EP_COLS) * (EP_W + 5), y = y0 + ep_row_y(i);
            if (y > SCR_H || y + EP_H < top) continue;
            const episode_t *e = &g_eps[i];
            int sel = i == g_esel, seen = g_last_idx >= 0 && i <= g_last_idx;
            u32 bg = sel ? RGB(C_ACC) : seen ? RGB(0x1d1b2e) : RGB(C_PANEL);
            gx_rrect(x, y, EP_W, EP_H, 6, bg);
            if (i == g_last_idx && !sel) gx_frame_rr(x, y, EP_W, EP_H, 6, 1.5f, RGB(C_ACC));
            u32 fg = sel ? RGB(C_TEXT) : e->filler ? RGB(C_ORANGE) : seen ? RGB(C_DIM) : RGB(C_TEXT);
            gx_text_c(x + EP_W / 2, y + 5, S_SMALL, fg, e->num);
            int ds = ep_dl(i);   /* downloaded: green dot, queued / loading: accent */
            if (ds >= 0 && ds != DL_FAILED) gx_circle(x + EP_W - 6, y + 6, 2.5f, RGB(ds == DL_DONE ? 0x5bd69a : sel ? C_TEXT : C_ACC));
            hit(x, y, EP_W, EP_H, H_EP, i);
        }
    } else if (g_show_st == 1) {
        spinner(BOT_W / 2, 140, 10, C_ACC);
        gx_text_c(BOT_W / 2, 160, S_SMALL, RGB(C_SUB), "Loading episodes\xe2\x80\xa6");
    } else {
        gx_text_wrap(16, 90, S_BODY, RGB(C_RED), g_show_err, BOT_W - 32, 3);
        pill(16, 140, "Y  Retry", RGB(C_ACC), RGB(C_TEXT), S_SMALL);
        hit(10, 85, BOT_W - 20, 80, H_RETRY, 0);
    }

    /* header over the scrolled grid */
    gx_rect(0, 0, BOT_W, top, RGB(C_BG));
    gx_rect(0, 0, BOT_W, 30, RGB(C_PANEL));
    gx_rect(0, 30, BOT_W, 1, RGB(C_LINE));
    gx_circle(17, 15, 11, RGB(C_PANEL2));
    gx_tri(13, 15, 20, 9, 20, 21, RGB(C_TEXT));
    hit(0, 0, 40, 30, H_BACK, 0);
    gx_text_fit(36, 7, S_BODY, RGB(C_TEXT), g_show.title, BOT_W - 36 - 92);
    int dub = !strcmp(g_mode, "dub");
    float sx = BOT_W - 86;
    gx_rrect(sx, 5, 80, 20, 10, RGB(C_PANEL2));
    gx_rrect(dub ? sx + 40 : sx, 5, 40, 20, 10, RGB(dub ? C_ORANGE : C_ACC));
    gx_text_c(sx + 20, 8, S_TINY, RGB(C_TEXT), "SUB");
    gx_text_c(sx + 60, 8, S_TINY, RGB(g_show.dub || dub ? C_TEXT : C_DIM), "DUB");
    hit(sx, 0, 40, 30, H_MODE, 0);
    hit(sx + 40, 0, 40, 30, H_MODE, 1);

    if (g_show_st == 2 && g_esel < g_neps) {
        char t[48];
        int at = (int)pos_get(&g_show, g_eps[g_esel].num);
        if (at > 0) snprintf(t, sizeof t, "Resume %s at %d:%02d", g_eps[g_esel].num, at / 60, at % 60);
        else snprintf(t, sizeof t, "%s  Episode %s", g_esel == g_last_idx + 1 && g_last_idx >= 0 ? "Continue" : "Play", g_eps[g_esel].num);
        float pw = gx_text_w(t, S_BODY) + 40;
        gx_rrect(10, 36, pw, 26, 13, RGB(C_ACC));
        gx_tri(22, 42, 22, 56, 33, 49, RGB(C_TEXT));
        gx_text(38, 41, S_BODY, RGB(C_TEXT), t);
        hit(10, 36, pw, 26, H_PLAY, 0);
        {   /* download the selected episode (X) */
            float dx = 10 + pw + 6, cx = dx + 13, cy = 49;
            int ds = ep_dl(g_esel);
            u32 bg = ds == DL_DONE ? RGB(0x1f4a37) : ds == DL_FAILED ? RGB(0x4a1a26) : RGB(C_PANEL2);
            gx_circle(cx, cy, 13, bg);
            u32 fg = ds == DL_DONE ? RGB(0x5bd69a) : ds == DL_QUEUED || ds == DL_RUNNING ? RGB(C_ACC) : RGB(C_TEXT);
            gx_rect(cx - 1.5f, cy - 7, 3, 7, fg);
            gx_tri(cx - 5, cy - 1, cx + 5, cy - 1, cx, cy + 5, fg);
            gx_rect(cx - 6, cy + 7, 12, 2, fg);
            hit(dx, 36, 26, 26, H_DL, 0);
        }
        if (g_neps > EP_RANGE) {   /* 1-100, 101-200 ... */
            char r[32];
            int end = g_erange + EP_RANGE < g_neps ? g_erange + EP_RANGE : g_neps;
            snprintf(r, sizeof r, "%s\xe2\x80\x93%s", g_eps[g_erange].num, g_eps[end - 1].num);
            float rw = 112, rx = BOT_W - 10 - rw;
            gx_rrect(rx, 36, rw, 26, 13, RGB(C_PANEL2));
            gx_tri(rx + 10, 49, rx + 17, 44, rx + 17, 54, RGB(g_erange > 0 ? C_TEXT : C_DIM));
            gx_tri(rx + rw - 10, 49, rx + rw - 17, 44, rx + rw - 17, 54, RGB(end < g_neps ? C_TEXT : C_DIM));
            gx_text_c(rx + rw / 2, 42, S_SMALL, RGB(C_TEXT), r);
            hit(rx, 36, rw / 2, 26, H_RANGE, -1);
            hit(rx + rw / 2, 36, rw / 2, 26, H_RANGE, 1);
        } else {
            char c[24];
            snprintf(c, sizeof c, "%d episodes", g_neps);
            gx_text_r(BOT_W - 12, 43, S_SMALL, RGB(C_DIM), c);
        }
    }
}

static void overlays(void)
{
    if (g_busy) {
        gx_rect(0, 0, BOT_W, SCR_H, RGBA(0x000000, 170));
        gx_rrect(30, 78, BOT_W - 60, 84, 12, RGB(C_PANEL2));
        char t[64] = "Getting the video";
        if (g_show_st == 2 && g_esel < g_neps) snprintf(t, sizeof t, "Episode %s", g_eps[g_esel].num);
        gx_text_c(BOT_W / 2, 92, S_H, RGB(C_TEXT), t);
        gx_text_c(BOT_W / 2, 116, S_SMALL, RGB(C_SUB), g_busy);
        gx_text_c(BOT_W / 2, 136, S_TINY, RGB(C_DIM), "B is ignored until the stream opens");
        return;
    }
    if (g_toast[0] && now_ms() < g_toast_end) {
        float w = gx_text_w(g_toast, S_SMALL) + 28;
        if (w > BOT_W - 20) w = BOT_W - 20;
        float x = (BOT_W - w) / 2, y = SCR_H - 40;
        gx_rrect(x - 1, y - 1, w + 2, 30, 15, RGB(g_toast_bad ? C_RED : C_ACC));
        gx_rrect(x, y, w, 28, 14, RGB(g_toast_bad ? 0x4a1a26 : 0x2a2550));
        gx_text_fit(x + 14, y + 6, S_SMALL, RGB(C_TEXT), g_toast, w - 28);
        g_anim = 1;
    } else g_toast[0] = 0;
    if (g_modal == M_DL) {
        gx_rect(0, 0, BOT_W, SCR_H, RGBA(0x000000, 170));
        gx_rrect(20, 50, BOT_W - 40, 140, 12, RGB(C_PANEL2));
        char t[64];
        snprintf(t, sizeof t, "Download episodes");
        gx_text_c(BOT_W / 2, 62, S_H, RGB(C_TEXT), t);
        gx_text_c(BOT_W / 2, 84, S_SMALL, RGB(C_SUB), g_modal_text);
        int i = g_modal_arg < g_neps ? g_modal_arg : 0;
        char a[48], b[64];
        snprintf(a, sizeof a, "A  Episode %s", g_neps ? g_eps[i].num : "");
        snprintf(b, sizeof b, "Y  Episodes %sâ%s", g_neps ? g_eps[i].num : "", g_neps ? g_eps[g_neps - 1].num : "");
        gx_rrect(32, 108, BOT_W - 64, 28, 14, RGB(C_ACC));
        gx_text_c(BOT_W / 2, 113, S_BODY, RGB(C_TEXT), a);
        gx_rrect(32, 142, BOT_W / 2 - 36, 28, 14, RGB(C_PANEL));
        gx_text_c(32 + (BOT_W / 2 - 36) / 2, 147, S_SMALL, RGB(i + 1 < g_neps ? C_TEXT : C_DIM), b);
        gx_rrect(BOT_W / 2 + 4, 142, BOT_W / 2 - 36, 28, 14, RGB(C_PANEL));
        gx_text_c(BOT_W / 2 + 4 + (BOT_W / 2 - 36) / 2, 147, S_SMALL, RGB(C_TEXT), "B  Cancel");
        g_nhits = 0;
        hit(32, 108, BOT_W - 64, 28, H_YES, 0);
        hit(32, 142, BOT_W / 2 - 36, 28, H_DLALL, 0);
        hit(BOT_W / 2 + 4, 142, BOT_W / 2 - 36, 28, H_NO, 0);
    } else if (g_modal) {
        gx_rect(0, 0, BOT_W, SCR_H, RGBA(0x000000, 170));
        gx_rrect(24, 64, BOT_W - 48, 112, 12, RGB(C_PANEL2));
        gx_text_wrap(40, 78, S_BODY, RGB(C_TEXT), g_modal_text, BOT_W - 80, 3);
        gx_rrect(40, 136, 110, 28, 14, RGB(C_ACC));
        gx_text_c(95, 141, S_BODY, RGB(C_TEXT), "A  Yes");
        gx_rrect(BOT_W - 150, 136, 110, 28, 14, RGB(C_PANEL));
        gx_text_c(BOT_W - 95, 141, S_BODY, RGB(C_TEXT), "B  No");
        g_nhits = 0;   /* only the dialog takes taps */
        hit(40, 136, 110, 28, H_YES, 0);
        hit(BOT_W - 150, 136, 110, 28, H_NO, 0);
    }
}

static const anime_t *home_focus(int *hidx)
{
    *hidx = -1;
    if (!g_nsh || g_row >= g_nsh) return NULL;
    shelf_t *s = &g_sh[g_row];
    if (s->sel >= s->n) return NULL;
    if (s->kind == SH_CONT) *hidx = s->sel;
    return &s->v[s->sel];
}

static void render(void)
{
    g_anim = 0;
    gx_frame_begin();
    img_frame();
    /* top */
    gx_target_top(RGB(C_BG));
    gx_shadow(1);
    if (g_in_show) top_show();
    else switch (g_tab) {
    case TAB_HOME: {
        int hi;
        const anime_t *a = home_focus(&hi);
        char note[64] = "";
        if (a && hi >= 0) snprintf(note, sizeof note, "Continue \xc2\xb7 Episode %s", g_hist[hi].ep);
        else if (a && a->latest > 0) snprintf(note, sizeof note, "New: Episode %d", a->latest);
        if (a) top_entry(details(a), "Home", note);
        else top_empty("Home", g_home_st == 1 ? "Loading miruro.cx\xe2\x80\xa6" : "Welcome", "X search");
        break;
    }
    case TAB_SEARCH:
        if (g_rsel >= 0 && g_rsel < g_nres) top_entry(details(&g_res[g_rsel]), "Search", NULL);
        else top_empty("Search", g_res_st == 1 ? "Searching\xe2\x80\xa6" : "Search miruro.cx", "Type a title, results show up below");
        break;
    case TAB_HISTORY:
        if (g_hsel < g_nhist) {
            char note[64];
            snprintf(note, sizeof note, "Continue \xc2\xb7 Episode %s", g_hist[g_hsel].ep);
            top_entry(details(&g_cont[g_hsel]), "History", note);
        } else top_empty("History", "Nothing watched yet", NULL);
        break;
    case TAB_DOWNLOADS:
        top_downloads();
        break;
    default:
        top_settings();
        break;
    }
    gx_shadow(0);
    /* bottom */
    gx_target_bottom(RGB(C_BG));
    g_nhits = 0;
    if (g_in_show) bot_show();
    else {
        switch (g_tab) {
        case TAB_HOME: bot_home(); break;
        case TAB_SEARCH: bot_search(); break;
        case TAB_HISTORY: bot_history(); break;
        case TAB_DOWNLOADS: bot_downloads(); break;
        default: bot_settings(); break;
        }
        tab_bar();
    }
    overlays();
    gx_frame_end();
    if (img_fading()) g_anim = 1;
    g_last_draw = now_ms();
    g_dirty = 0;
}

void gui_busy(const char *what)
{
    if (!g_gui || !gx_ready()) return;
    g_busy = what;
    img_poll();
    render();
}

/* ------------------------------------------------------------ input */
static int job_poll(void)
{
    int changed = 0;
    for (int i = 0; i < NJOBS; i++) {
        job_t *j = g_jobs[i];
        if (!j || !j->done) continue;
        if (j->th) { threadJoin(j->th, U64_MAX); threadFree(j->th); }
        g_jobs[i] = NULL;
        if (j == g_jhome) { g_jhome = NULL; home_done(j); changed = 1; }
        else if (j == g_jsearch) { g_jsearch = NULL; search_done(j); changed = 1; }
        else if (j == g_jshow) { g_jshow = NULL; show_done(j); changed = 1; }
        else if (j == g_jinfo) {
            g_jinfo = NULL;
            int ok = !j->rc || j->a.desc[0] || j->a.genres[0];
            info_put(&j->a, j->rc ? NULL : j->eps, j->neps, ok);   /* tried even when it failed: not again */
            if (!j->rc) j->eps = NULL;
            if (ok && learn_covers(&j->a, 1)) build_shelves();
            changed = 1;
        }
        else if (j == g_jcovers) {
            g_jcovers = NULL;
            for (int k = 0; k < j->ncv; k++) cover_set(j->cv[k].al, j->cv[k].cover);
            build_shelves();
            changed = 1;
        }
        else if (j == g_jpref) g_jpref = NULL;
        job_free(j);
    }
    return changed;
}

/* D-pad / Circle Pad with key repeat */
static u32 dirs(u32 kd, u32 kh)
{
    static u64 next;
    u32 d = kh & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT);
    u32 out = kd & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT);
    u64 t = now_ms();
    if (!d) return 0;
    if (out) { next = t + 330; return out; }
    if (t >= next) { next = t + 75; return d; }
    return 0;
}

static float home_view(void) { return SCR_H - TAB_H - 1; }
static float home_max(void) { return (g_nsh + (g_home_st != 2 ? 1 : 0)) * SHELF_H - home_view(); }
static float shelf_max(const shelf_t *s) { return s->n * (CARD_W + CARD_GAP) + 12 - BOT_W; }
static int res_rows(void) { return (g_nres + 3) / 4; }
static float res_max(void) { return 48 + res_rows() * (GRID_H + 8) + (g_res_next[0] ? 44 : 0) - (SCR_H - TAB_H - 1); }
static float hist_max(void) { return 12 + g_nhist * HROW_H - (SCR_H - TAB_H - 1); }
static float ep_max(void)
{
    int n = g_neps - g_erange;
    if (n > EP_RANGE) n = EP_RANGE;
    return ((n + EP_COLS - 1) / EP_COLS) * (EP_H + 5) + 8 - EP_VIEW;
}

static void home_show_focus(void)
{
    if (!g_nsh) return;
    scr_show(&g_home_sy, g_row * SHELF_H, (g_row + 1) * SHELF_H, home_view());
    shelf_t *s = &g_sh[g_row];
    scr_show(&s->sx, s->sel * (CARD_W + CARD_GAP) - 24, (s->sel + 1) * (CARD_W + CARD_GAP) + 24, BOT_W);
}

static void res_show_focus(void)
{
    if (g_rsel < 0) { g_res_sy.t = 0; return; }
    float y = 48 + (g_rsel / 4) * (GRID_H + 8);
    scr_show(&g_res_sy, y - 8, y + GRID_H + 8, SCR_H - TAB_H - 1);
}

static void open_result(int i)
{
    if (i < 0 || i >= g_nres) return;
    if (g_legacy >= 0) legacy_fix(&g_res[i]);
    show_open(&g_res[i]);
}

static void do_modal(int yes)
{
    int m = g_modal, a = g_modal_arg;
    g_modal = M_NONE;
    g_dirty = 1;
    if (!yes) return;
    if (m == M_EXIT) g_quit_gui = 1;
    if (m == M_DL) download(a, yes == 2);
    if (m == M_DDEL) { dl_remove(a); if (g_dsel >= dl_count() && g_dsel > 0) g_dsel--; }
    if (m == M_HDEL && a >= 0 && a < g_nhist) {
        memmove(&g_hist[a], &g_hist[a + 1], (g_nhist - a - 1) * sizeof g_hist[0]);
        g_nhist--;
        save_history();
        if (g_hsel >= g_nhist && g_hsel > 0) g_hsel--;
        build_shelves();
    }
}

static void ask_remove(int i)
{
    char t[260];
    snprintf(t, sizeof t, "Remove \"%s\" from the history?", g_hist[i].title);
    modal(M_HDEL, i, t);
}

static void tap(int x, int y)
{
    const hit_t *h = hit_at(x, y);
    if (!h) return;
    int a = h->a;
    g_dirty = 1;
    switch (h->id) {
    case H_YES: do_modal(1); break;
    case H_NO: do_modal(0); break;
    case H_DLALL: if (g_modal_arg + 1 < g_neps) do_modal(2); break;
    case H_DL: ask_download(); break;
    case H_DROW: if (g_dsel == a) dl_play(a); else g_dsel = a; break;
    case H_DDEL: g_dsel = a; ask_dl_remove(a); break;
    case H_TAB: g_tab = a; break;
    case H_CARD: {
        int r = a >> 8, i = a & 255;
        if (r >= g_nsh || i >= g_sh[r].n) break;
        if (r == g_row && g_sh[r].sel == i) open_entry(&g_sh[r].v[i], g_sh[r].kind == SH_CONT ? i : -1);
        else { g_row = r; g_sh[r].sel = i; }
        break;
    }
    case H_RETRY: if (g_in_show) show_open(&g_show); else home_load(); break;
    case H_SBAR: g_rsel = -1; ask_search(); break;
    case H_RES: if (g_rsel == a) open_result(a); else g_rsel = a; break;
    case H_HIST: if (g_hsel == a) open_entry(&g_cont[a], a); else g_hsel = a; break;
    case H_HDEL: g_hsel = a; ask_remove(a); break;
    case H_SET: {
        int row = a >> 4, o = a & 15;
        g_ssel = row;
        set_change(row, o == 8 ? 8 : o >= 5 ? o : o == 2 ? -1 : o == 3 ? 1 : o == 4 ? 2 : o);
        break;
    }
    case H_BACK: show_close(); break;
    case H_PLAY: play_selected(); break;
    case H_MODE:
        if (a == 1 && !g_show.dub && strcmp(g_mode, "dub")) { toast("No dub listed for this show", 1); break; }
        set_change(ST_MODE, a);
        break;
    case H_EP: if (g_esel == a) { play_selected(); } else ep_select(a, 1); break;
    case H_RANGE: {
        int r = g_erange + a * EP_RANGE;
        if (r >= 0 && r < g_neps) ep_select(r, 1);
        break;
    }
    }
}

/* touch: a tap acts on what is under it, a drag scrolls the list it started on (with fling) */
static struct { int down, moved, axis, x0, y0, x, y; scr_t *v, *h; float bv, bh, vel; } g_t;

static void touch(u32 kd, u32 kh, u32 ku)
{
    touchPosition p;
    if (kd & KEY_TOUCH) {
        hidTouchRead(&p);
        memset(&g_t, 0, sizeof g_t);
        g_t.down = 1;
        g_t.x0 = g_t.x = p.px;
        g_t.y0 = g_t.y = p.py;
        if (g_modal) return;
        if (g_in_show) { if (p.py > 66) g_t.v = &g_ep_sy; }
        else if (p.py > TAB_H) switch (g_tab) {
        case TAB_HOME: {
            g_t.v = &g_home_sy;
            int r = (int)((p.py - TAB_H - 1 + g_home_sy.v) / SHELF_H);
            if (r >= 0 && r < g_nsh) g_t.h = &g_sh[r].sx;
            break;
        }
        case TAB_SEARCH: g_t.v = &g_res_sy; break;
        case TAB_HISTORY: g_t.v = &g_hist_sy; break;
        case TAB_DOWNLOADS: g_t.v = &g_dl_sy; break;
        case TAB_SETTINGS: g_t.v = &g_set_sy; break;
        }
        if (g_t.v) g_t.bv = g_t.v->v;
        if (g_t.h) g_t.bh = g_t.h->v;
        return;
    }
    if (g_t.down && (kh & KEY_TOUCH)) {
        hidTouchRead(&p);
        int dx = p.px - g_t.x0, dy = p.py - g_t.y0;
        if (!g_t.moved && (abs(dx) > 6 || abs(dy) > 6) && (g_t.v || g_t.h)) {
            g_t.moved = 1;
            g_t.axis = g_t.h && abs(dx) > abs(dy) ? 1 : 0;
            if (g_t.axis == 0 && !g_t.v) g_t.axis = 1;
        }
        if (g_t.moved) {
            scr_t *s = g_t.axis ? g_t.h : g_t.v;
            float nv = (g_t.axis ? g_t.bh - dx : g_t.bv - dy);
            g_t.vel = g_t.axis ? -(float)(p.px - g_t.x) : -(float)(p.py - g_t.y);
            if (s) { s->v = s->t = nv; s->vel = 0; }
            g_dirty = 1;
        }
        g_t.x = p.px;
        g_t.y = p.py;
        return;
    }
    if (g_t.down && (ku & KEY_TOUCH)) {
        g_t.down = 0;
        if (g_t.moved) {
            scr_t *s = g_t.axis ? g_t.h : g_t.v;
            if (s && fabsf(g_t.vel) > 2) s->vel = g_t.vel * 1.2f;
        } else tap(g_t.x, g_t.y);
    }
}

static void keys_home(u32 k)
{
    if (k & KEY_Y) { home_load(); if (g_home_st == 2) toast("Refreshing\xe2\x80\xa6", 0); }
    if (!g_nsh) return;
    shelf_t *s = &g_sh[g_row];
    if ((k & KEY_DOWN) && g_row + 1 < g_nsh) g_row++;
    if ((k & KEY_UP) && g_row > 0) g_row--;
    s = &g_sh[g_row];
    if ((k & KEY_RIGHT) && s->sel + 1 < s->n) s->sel++;
    if ((k & KEY_LEFT) && s->sel > 0) s->sel--;
    if (k & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT)) home_show_focus();
    if (k & KEY_A) open_entry(&s->v[s->sel], s->kind == SH_CONT ? s->sel : -1);
}

static void keys_search(u32 k)
{
    if (k & KEY_A) { if (g_rsel < 0) ask_search(); else open_result(g_rsel); return; }
    if (!g_nres) return;
    int s = g_rsel;
    if (k & KEY_DOWN) s = s < 0 ? 0 : s + 4 < g_nres ? s + 4 : s;
    if (k & KEY_UP) s = s < 4 ? -1 : s - 4;
    if ((k & KEY_RIGHT) && s >= 0 && s + 1 < g_nres) s++;
    if ((k & KEY_LEFT) && s > 0) s--;
    if (s != g_rsel) { g_rsel = s; res_show_focus(); }
}

static void keys_history(u32 k)
{
    if (!g_nhist) return;
    if ((k & KEY_DOWN) && g_hsel + 1 < g_nhist) g_hsel++;
    if ((k & KEY_UP) && g_hsel > 0) g_hsel--;
    if (k & (KEY_UP | KEY_DOWN)) scr_show(&g_hist_sy, g_hsel * HROW_H, (g_hsel + 1) * HROW_H + 12, SCR_H - TAB_H - 1);
    if (k & KEY_A) open_entry(&g_cont[g_hsel], g_hsel);
    if (k & KEY_Y) ask_remove(g_hsel);
}

static void keys_downloads(u32 k)
{
    int n = dl_count();
    if (!n) return;
    if ((k & KEY_DOWN) && g_dsel + 1 < n) g_dsel++;
    if ((k & KEY_UP) && g_dsel > 0) g_dsel--;
    if (k & (KEY_UP | KEY_DOWN)) scr_show(&g_dl_sy, g_dsel * HROW_H, (g_dsel + 1) * HROW_H + 12, SCR_H - TAB_H - 1);
    if (k & KEY_A) dl_play(g_dsel);
    if (k & KEY_Y) ask_dl_remove(g_dsel);
}

static void keys_settings(u32 k)
{
    if ((k & KEY_DOWN) && g_ssel + 1 < ST_N) g_ssel++;
    if ((k & KEY_UP) && g_ssel > 0) g_ssel--;
    if (k & (KEY_UP | KEY_DOWN)) scr_show(&g_set_sy, g_ssel * SET_RH, (g_ssel + 1) * SET_RH + 12, SCR_H - TAB_H - 1);
    if (g_ssel == ST_SUBSIZE || g_ssel == ST_DLQ || g_ssel == ST_DLPAR) {
        if (k & KEY_LEFT) set_change(g_ssel, -1);
        if (k & KEY_RIGHT) set_change(g_ssel, 1);
        if (k & KEY_A) set_change(g_ssel, g_ssel == ST_DLQ ? 1 : 2);
        return;
    }
    if (k & KEY_LEFT) set_change(g_ssel, 0);
    if (k & KEY_RIGHT) set_change(g_ssel, 1);
    if (k & KEY_A) set_change(g_ssel, 2);
}

static void keys_show(u32 k)
{
    if (k & (KEY_B | KEY_START)) { show_close(); return; }
    if (g_show_st != 2) { if ((k & KEY_Y) && g_show_st < 0) show_open(&g_show); return; }
    int e = g_esel;
    if (k & KEY_RIGHT) e++;
    if (k & KEY_LEFT) e--;
    if (k & KEY_DOWN) e += EP_COLS;
    if (k & KEY_UP) e -= EP_COLS;
    if (k & KEY_R) e = g_erange + EP_RANGE < g_neps ? g_erange + EP_RANGE : e;
    if (k & KEY_L) e = g_erange >= EP_RANGE ? g_erange - EP_RANGE : e;
    if (e != g_esel && e >= 0 && e < g_neps) ep_select(e, 1);
    if (k & KEY_Y) { g_panel = !g_panel; g_dirty = 1; }
    if (k & KEY_A) play_selected();
}

static void keys(u32 kd, u32 kh)
{
    u32 k = kd | dirs(kd, kh);
    if (!k) return;
    g_dirty = 1;
    if (g_modal) {
        if (k & KEY_A) do_modal(1);
        else if ((k & KEY_Y) && g_modal == M_DL) { if (g_modal_arg + 1 < g_neps) do_modal(2); }
        else if (k & (KEY_B | KEY_START)) do_modal(0);
        return;
    }
    if (k & KEY_SELECT) { set_change(ST_UI, 2); return; }   /* classic interface */
    if ((k & KEY_X) && g_in_show) { ask_download(); return; }
    if (k & KEY_X) { ask_search(); return; }
    if (g_in_show) { keys_show(k); return; }
    if (k & KEY_L) g_tab = (g_tab + TAB_N - 1) % TAB_N;
    if (k & KEY_R) g_tab = (g_tab + 1) % TAB_N;
    if (k & KEY_START) { modal(M_EXIT, 0, "Leave Miruro3DS?"); return; }
    if ((k & KEY_B) && g_tab != TAB_HOME) { g_tab = TAB_HOME; return; }
    switch (g_tab) {
    case TAB_HOME: keys_home(k); break;
    case TAB_SEARCH: keys_search(k); break;
    case TAB_HISTORY: keys_history(k); break;
    case TAB_DOWNLOADS: keys_downloads(k); break;
    default: keys_settings(k); break;
    }
}

static const anime_t *preview_entry(void)
{
    int hi;
    if (g_in_show || g_modal) return NULL;
    switch (g_tab) {
    case TAB_HOME: return home_focus(&hi);
    case TAB_SEARCH: return g_rsel >= 0 && g_rsel < g_nres ? &g_res[g_rsel] : NULL;
    case TAB_HISTORY: return g_hsel < g_nhist ? &g_cont[g_hsel] : NULL;
    }
    return NULL;
}

static void info_tick(void)
{
    const anime_t *a = preview_entry();
    if (!a || (!a->id[0] && !a->al[0])) { g_focus_on = 0; return; }
    if (!g_focus_on || !same_show(&g_focus, a)) { g_focus = *a; g_focus_on = 1; g_focus_t = now_ms(); return; }
    if (g_jinfo || now_ms() - g_focus_t < 450) return;
    if ((a->genres[0] && a->desc[0]) || info_find(a)) return;   /* complete (spotlight), or done before */
    job_t *j = job_new(J_INFO);
    if (!j) return;
    j->a = *a;
    g_jinfo = j;
    job_go(j);
    g_dirty = 1;
}

/* prefetch the focused episode's server list & master playlist after 500 ms idle on the anime page */
static void prefetch_tick(void)
{
    static char pid[96], pep[16], pmode[8];
    static int pmaxq, pdone;
    static u64 pt;
    if (!g_in_show || g_show_st != 2 || g_modal || g_esel < 0 || g_esel >= g_neps || !g_show.id[0]) {
        pid[0] = 0;
        return;
    }
    const char *ep = g_eps[g_esel].num;
    if (strcmp(pid, g_show.id) || strcmp(pep, ep) || strcmp(pmode, g_mode) || pmaxq != g_maxq) {
        snprintf(pid, sizeof pid, "%s", g_show.id);
        snprintf(pep, sizeof pep, "%s", ep);
        snprintf(pmode, sizeof pmode, "%s", g_mode);
        pmaxq = g_maxq;
        pdone = 0;
        pt = now_ms();
        return;
    }
    if (pdone || g_jpref || now_ms() - pt < 500) return;
    if (dl_active()) return;
    int li = dl_find(&g_show, ep, g_mode);
    dl_t dd;
    if (li >= 0 && dl_get(li, &dd) && dd.state == DL_DONE) { pdone = 1; return; }
    job_t *j = job_new(J_PREFETCH);
    if (!j) return;
    snprintf(j->a.id, sizeof j->a.id, "%s", g_show.id);
    snprintf(j->ep, sizeof j->ep, "%s", ep);
    snprintf(j->mode, sizeof j->mode, "%s", g_mode);
    j->maxq = g_maxq;
    pdone = 1;
    g_jpref = j;
    job_go(j);
}

static int animate(void)
{
    int m = 0;
    if (g_in_show) m |= scr_step(&g_ep_sy, ep_max());
    else switch (g_tab) {
    case TAB_HOME:
        m |= scr_step(&g_home_sy, home_max());
        for (int i = 0; i < g_nsh; i++) m |= scr_step(&g_sh[i].sx, shelf_max(&g_sh[i]));
        break;
    case TAB_SEARCH: m |= scr_step(&g_res_sy, res_max()); break;
    case TAB_HISTORY: m |= scr_step(&g_hist_sy, hist_max()); break;
    case TAB_DOWNLOADS: m |= scr_step(&g_dl_sy, 12 + dl_count() * HROW_H - (SCR_H - TAB_H - 1)); break;
    case TAB_SETTINGS: m |= scr_step(&g_set_sy, 14 + ST_N * SET_RH - (SCR_H - TAB_H - 1)); break;
    }
    return m;
}

/* ------------------------------------------------------------ screens owned / lent to the player */
void gui_suspend(void)
{
    if (!gx_ready()) return;
    info_drop_eps();
    gx_release_targets();
    img_drop_textures();
    img_trim(1u << 20);   /* the player buffers in the heap: keep only the newest 1 MB of downloads */
    gx_fini();
}

void gui_resume(void)
{
    if (!g_gui || gx_ready()) return;
    gx_set_wide(g_wide);   /* the player may have changed it (touch) */
    if (gx_init()) {
        app_log("could not restore graphical interface; switching to text");
        g_ui_text = 1;
        g_switch = 1;
        return;
    }
    img_resume();
    g_dirty = 1;
}

static void apt_hook(APT_HookType t, void *p)
{
    (void)p;
    if (t == APTHOOK_ONRESTORE || t == APTHOOK_ONWAKEUP) g_dirty = 1;
}

static void net_log_file(const char *fmt, ...)
{
    char b[300];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    app_log("%s", b);
}

int gui_run(void)
{
    gx_set_wide(g_wide);
    if (gx_init()) { g_ui_text = 1; return 1; }   /* no GPU memory: the classic interface still works */
    g_gui = 1;
    g_quit_gui = g_switch = 0;
    img_init();
    img_enable(g_pics);
    img_resume();
    void (*old_log)(const char *, ...) = net_log;
    net_log = net_log_file;
    static aptHookCookie cookie;
    aptHook(&cookie, apt_hook, NULL);
    load_history();
    build_shelves();
    if (g_home_st != 2) home_load();
    g_dirty = 1;
    while (aptMainLoop() && !g_quit_gui && !g_switch) {
        hidScanInput();
        u32 kd = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        if (job_poll()) g_dirty = 1;
        if (img_poll()) g_dirty = 1;
        touch(kd, kh, ku);
        if (g_switch || g_quit_gui || aptShouldClose()) break;
        keys(kd & ~KEY_TOUCH, kh);
        if (g_switch || g_quit_gui || aptShouldClose()) break;
        if (animate()) g_dirty = 1;
        info_tick();
        prefetch_tick();
        res_more_tick();
        if (dl_version() != g_dl_ver) { g_dl_ver = dl_version(); g_dirty = 1; }
        {   /* page loads first: downloads start no new files meanwhile */
            int loading = 0;
            for (int i = 0; i < NJOBS; i++)
                loading |= g_jobs[i] && g_jobs[i]->type != J_INFO && g_jobs[i]->type != J_PREFETCH;
            dl_yield(loading);
        }
        {   /* the update check waits for the home page (or 15 s), so it does not slow it down */
            static int upd_started;
            static u64 t_start;
            if (!t_start) t_start = now_ms();
            if (!upd_started && g_updchk && (g_home_st == 2 || g_home_st < 0 || now_ms() - t_start > 15000)) {
                upd_started = 1;
                upd_check();
            }
        }
        {
            static int last_upd = -1;
            char v[32], e[160];
            int st = upd_state(v, sizeof v, NULL, e, sizeof e);
            if (st != last_upd) {
                char t[220];
                if (st == UPD_AVAILABLE) { snprintf(t, sizeof t, "Miruro3DS %s is out \xc2\xb7 Settings \xe2\x86\x92 Updates", v); toast(t, 0); }
                if (st == UPD_DONE) { snprintf(t, sizeof t, "Version %s installed \xc2\xb7 restart Miruro3DS", v); toast(t, 0); }
                if (st == UPD_FAILED && last_upd >= UPD_DOWNLOADING) { snprintf(t, sizeof t, "Update: %s", e); toast(t, 1); }
                last_upd = st;
                g_dirty = 1;
            }
        }
        if (now_ms() - g_last_draw > 15000) g_dirty = 1;   /* the clock */
        if (g_dirty || g_anim) render();
        else gspWaitForVBlank();
    }
    net_log = old_log;
    aptUnhook(&cookie);
    if (gx_ready()) {
        gx_release_targets();
        img_drop_textures();
        gx_fini();
    }
    g_gui = 0;
    return g_switch ? 1 : 0;
}

/* the app ends: wait a little for page loads and picture downloads; how many threads are still busy */
int gui_stop(void)
{
    int left = 0;
    for (int i = 0; i < NJOBS; i++) {
        job_t *j = g_jobs[i];
        if (!j) continue;
        if (j->th && R_SUCCEEDED(threadJoin(j->th, 3000000000ULL))) {
            threadFree(j->th);
            job_free(j);
            g_jobs[i] = NULL;
        } else left++;
    }
    return left + img_exit();
}
