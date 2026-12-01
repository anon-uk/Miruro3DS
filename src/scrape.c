/*
 * miruro scraping, mirroring ani-cli 5.2.0 (miruro_search / miruro_episodes / miruro_media):
 *   search   GET /search?q=Q           -> page data items:[{id, external_ids:{anilist,mal}, title:{english,romaji}, ..}]
 *   episodes GET /watch/<id>/x?ep=1    -> episodes:[{number, title, image, description, ..}, ..], media:{details}
 *   media    GET /watch/<id>/x?ep=N    -> tracks:[{track:"ssub"|"sub"|"dub", providers:[{provider, subtitles:[..],
 *                                          servers:[{server, headers:{Origin,Referer}, streams:[{url, format}]}]}]}]
 *   home     GET /                     -> hero:[..], sub:[..], dub:[..] (latest episodes), airing:[..], upcoming:[..]
 * The data is SvelteKit's JavaScript (devalue) output, read with js.c. Text stays UTF-8.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include "scrape.h"
#include "net.h"
#include "js.h"

#ifdef __3DS__
#include <3ds.h>
static LightLock g_mlock;
static int g_mlock_ok;
#define MLOCK() do { if (!g_mlock_ok) { LightLock_Init(&g_mlock); g_mlock_ok = 1; } LightLock_Lock(&g_mlock); } while (0)
#define MUNLOCK() LightLock_Unlock(&g_mlock)
#else
#include <pthread.h>
static pthread_mutex_t g_mlock = PTHREAD_MUTEX_INITIALIZER;
#define MLOCK() pthread_mutex_lock(&g_mlock)
#define MUNLOCK() pthread_mutex_unlock(&g_mlock)
#endif

/* the master playlists the probes fetched, so the player need not fetch them again */
#define NMC 16
static struct { char *url, *text; } g_mc[NMC];
static int g_mc_next;

/* last provider/server that actually started playback cleanly (tried first within its group) */
static char g_pref_prov[24], g_pref_srv[64];

/* recent episode source lists (5 min TTL so tokens stay fresh; Ep 1 is also filled by ani_show) */
#define NSC 6
#define SRC_TTL_S 300
typedef struct {
    char id[96], ep[16], mode[8];
    source_t *v;
    int n;
    time_t at;
} src_cache_t;
static src_cache_t g_sc[NSC];
static int g_sc_next;

static void master_keep(const char *url, char *text)
{
    char *key = strdup(url);
    if (!key) { free(text); return; }
    MLOCK();
    int i = -1;
    for (int k = 0; k < NMC; k++)
        if (g_mc[k].url && !strcmp(g_mc[k].url, url)) { i = k; break; }
    if (i < 0) i = g_mc_next++ % NMC;
    free(g_mc[i].url);
    free(g_mc[i].text);
    g_mc[i].url = key;
    g_mc[i].text = text;
    MUNLOCK();
}

char *ani_master_text(const char *url)
{
    char *r = NULL;
    MLOCK();
    for (int i = 0; i < NMC && !r; i++)
        if (g_mc[i].url && !strcmp(g_mc[i].url, url)) r = strdup(g_mc[i].text);
    MUNLOCK();
    return r;
}

void ani_prefer(const char *provider, const char *server)
{
    if (!provider || !provider[0]) return;
    MLOCK();
    snprintf(g_pref_prov, sizeof g_pref_prov, "%s", provider);
    snprintf(g_pref_srv, sizeof g_pref_srv, "%s", server ? server : "");
    MUNLOCK();
}

static void sc_put(const char *id, const char *ep, const char *mode, const source_t *v, int n)
{
    if (!id || !id[0] || !ep || !ep[0] || !mode || !mode[0] || !v || n <= 0) return;
    source_t *cp = malloc((size_t)n * sizeof *cp);
    if (!cp) return;
    memcpy(cp, v, (size_t)n * sizeof *cp);
    time_t now = time(NULL);
    MLOCK();
    int i = -1;
    for (int k = 0; k < NSC; k++)
        if (!strcmp(g_sc[k].id, id) && !strcmp(g_sc[k].ep, ep) && !strcmp(g_sc[k].mode, mode)) { i = k; break; }
    if (i < 0) i = g_sc_next++ % NSC;
    free(g_sc[i].v);
    snprintf(g_sc[i].id, sizeof g_sc[i].id, "%s", id);
    snprintf(g_sc[i].ep, sizeof g_sc[i].ep, "%s", ep);
    snprintf(g_sc[i].mode, sizeof g_sc[i].mode, "%s", mode);
    g_sc[i].v = cp;
    g_sc[i].n = n;
    g_sc[i].at = now;
    MUNLOCK();
}

int ani_sources_cached(const char *id, const char *ep, const char *mode)
{
    if (!id || !id[0] || !ep || !ep[0] || !mode || !mode[0]) return 0;
    time_t now = time(NULL);
    int ok = 0;
    MLOCK();
    for (int k = 0; k < NSC; k++)
        if (g_sc[k].v && !strcmp(g_sc[k].id, id) && !strcmp(g_sc[k].ep, ep) &&
            !strcmp(g_sc[k].mode, mode) && now - g_sc[k].at < SRC_TTL_S) {
            ok = 1;
            break;
        }
    MUNLOCK();
    return ok;
}

void ani_sources_drop(const char *id, const char *ep)
{
    if (!id || !id[0] || !ep || !ep[0]) return;
    MLOCK();
    for (int k = 0; k < NSC; k++)
        if (g_sc[k].v && !strcmp(g_sc[k].id, id) && !strcmp(g_sc[k].ep, ep)) {
            free(g_sc[k].v);
            g_sc[k].v = NULL;
            g_sc[k].n = 0;
            g_sc[k].id[0] = 0;
        }
    MUNLOCK();
}

/* ------------------------------------------------------------ small helpers */

static void set_err(char *err, size_t n, const char *fmt, const char *a)
{
    if (err && n) snprintf(err, n, fmt, a ? a : "");
}

static void cpy(char *dst, size_t cap, const char *src) { snprintf(dst, cap, "%s", src ? src : ""); }

/* like cpy, but never cuts a UTF-8 sequence in half */
static void cpy8(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* synopsis to plain text: tags dropped (<br> counts as a line break), entities decoded,
 * runs of line breaks become one; cut at a character boundary with "..." when it does not fit */
static void clean_desc(char *dst, size_t cap, const char *src)
{
    static const struct { const char *e, *r; } ent[] = {
        { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" }, { "&#039;", "'" }, { "&#39;", "'" },
        { "&apos;", "'" }, { "&nbsp;", " " }, { "&mdash;", "\xe2\x80\x94" }, { "&ndash;", "\xe2\x80\x93" },
        { "&hellip;", "\xe2\x80\xa6" },
    };
    size_t n = 0;
    int nl = 0;
    const char *p = src ? src : "";
    if (cap < 16) { if (cap) dst[0] = 0; return; }
    while (*p == ' ' || *p == '\n' || *p == '\r') p++;
    for (; *p && n + 12 < cap;) {
        if (*p == '<') {
            const char *e = strchr(p, '>');
            if (!e) break;
            if (!strncasecmp(p, "<br", 3)) nl++;
            p = e + 1;
            continue;
        }
        if (*p == '\r') { p++; continue; }
        if (*p == '\n') { nl++; p++; continue; }
        if (nl && n) dst[n++] = '\n';
        nl = 0;
        if (*p == '&') {
            size_t k;
            for (k = 0; k < sizeof ent / sizeof *ent; k++) {
                size_t L = strlen(ent[k].e);
                if (!strncmp(p, ent[k].e, L)) { size_t R = strlen(ent[k].r); memcpy(dst + n, ent[k].r, R); n += R; p += L; break; }
            }
            if (k < sizeof ent / sizeof *ent) continue;
        }
        dst[n++] = *p++;
    }
    if (*p) {   /* did not fit */
        size_t k = n;   /* drop a character cut in half */
        while (k > 0 && ((unsigned char)dst[k - 1] & 0xC0) == 0x80) k--;
        if (k > 0) {
            unsigned char c = dst[k - 1];
            size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            if (k - 1 + len > n) n = k - 1;
        } else n = 0;
        size_t sp = n;  /* end after a whole word if one ends in the last 30 bytes */
        while (sp > 0 && n - sp < 30 && dst[sp - 1] != ' ' && dst[sp - 1] != '\n') sp--;
        if (sp > 0 && n - sp < 30) n = sp;
        while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\n')) n--;
        memcpy(dst + n, "\xe2\x80\xa6", 3);
        n += 3;
    }
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\n')) n--;
    dst[n] = 0;
}

static void url_encode_query(const char *q, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; *q && n + 4 < cap; q++) {
        unsigned char c = *q;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = c;
        else if (c == ' ') out[n++] = '+';
        else { out[n++] = '%'; out[n++] = hex[c >> 4]; out[n++] = hex[c & 15]; }
    }
    out[n] = 0;
}

static char *get_page(const char *url, const char *ref, const char *origin, char *err, size_t errlen)
{
    long st;
    char e[200];
    char *body = net_get2(url, ref, origin, &st, NULL, e, sizeof e);
    if (!body) { set_err(err, errlen, "connection error: %s", e); return NULL; }
    if (strstr(body, "<title>Just a moment")) {
        free(body);
        set_err(err, errlen, "blocked by Cloudflare%s", "");
        return NULL;
    }
    if (st < 200 || st >= 300) {
        char s[16];
        snprintf(s, sizeof s, "%ld", st);
        free(body);
        set_err(err, errlen, "HTTP %s from site", s);
        return NULL;
    }
    return body;
}

static jdoc *get_data(const char *url, char *err, size_t errlen)
{
    char *page = get_page(url, NULL, NULL, err, errlen);
    if (!page) return NULL;
    jdoc *d = js_page(page);
    free(page);
    if (!d || !js_roots(d)) { js_free(d); set_err(err, errlen, "site changed (no page data)%s", ""); return NULL; }
    return d;
}

/* ------------------------------------------------------------ show entries */

static const char *nice_format(const char *f)
{
    static const struct { const char *in, *out; } m[] = {
        { "TV_SHORT", "Short" }, { "MOVIE", "Movie" }, { "SPECIAL", "Special" }, { "MUSIC", "Music" },
    };
    if (!f) return "";
    for (size_t i = 0; i < sizeof m / sizeof *m; i++) if (!strcmp(f, m[i].in)) return m[i].out;
    return f;
}

static const char *nice_status(const char *s)
{
    static const struct { const char *in, *out; } m[] = {
        { "RELEASING", "Airing" }, { "FINISHED", "Finished" }, { "NOT_YET_RELEASED", "Upcoming" },
        { "CANCELLED", "Cancelled" }, { "HIATUS", "Hiatus" },
    };
    if (!s) return "";
    for (size_t i = 0; i < sizeof m / sizeof *m; i++) if (!strcmp(s, m[i].in)) return m[i].out;
    return s;
}

/* the first of two member names that is there and not null (the site mixes snake_case and camelCase) */
static const jval *get2(const jval *o, const char *a, const char *b)
{
    const jval *v = js_get(o, a);
    if (v && js_type(v) != J_NULL) return v;
    return b ? js_get(o, b) : NULL;
}
static const char *str2(const jval *o, const char *a, const char *b) { return js_str(get2(o, a, b)); }
static int num2(const jval *o, const char *a, const char *b) { return (int)js_num(get2(o, a, b), 0); }

/* "2026-12-05T14:00:00.000Z" or a unix time -> "2026-12-05" */
static void day_of(const jval *v, char *out, size_t cap)
{
    out[0] = 0;
    const char *s = js_str(v);
    if (s) { snprintf(out, cap, "%.10s", s); return; }
    double t = js_num(v, 0);
    if (t > 0) {
        time_t tt = (time_t)t;
        struct tm *tm = gmtime(&tt);
        if (tm) strftime(out, cap, "%Y-%m-%d", tm);
    }
}

/* one show from any of the site's lists (search, home sections, a watch page's media) */
static int fill_anime(const jval *it, anime_t *a)
{
    const char *id = js_str(js_get(it, "animeId"));   /* latest-episode lists */
    if (!id) id = js_str(js_get(it, "id"));
    if (!id || !id[0]) return 0;
    memset(a, 0, sizeof *a);
    cpy(a->id, sizeof a->id, id);
    const jval *ext = get2(it, "external_ids", "externalIds");
    cpy(a->al, sizeof a->al, js_raw(js_at(js_get(ext, "anilist"), 0)));
    const jval *t = js_get(it, "title");
    const char *title = js_str(js_get(t, "english"));
    if (!title || !title[0]) title = js_str(js_get(t, "romaji"));
    if (!title || !title[0]) title = js_str(t);
    if (!title || !title[0]) title = id;
    cpy8(a->title, sizeof a->title, title);
    cpy(a->type, sizeof a->type, nice_format(js_str(js_get(it, "format"))));
    const jval *ec = get2(it, "episode_counts", "episodeCounts");
    a->sub = (int)js_num(js_get(ec, "sub"), 0);
    a->dub = (int)js_num(js_get(ec, "dub"), 0);

    const jval *ci = js_get(it, "coverImage");
    const char *cv = str2(it, "cover_url", "coverUrl");
    if (!cv) cv = js_str(js_get(ci, "large"));
    if (!cv) cv = js_str(js_get(ci, "extraLarge"));
    cpy(a->cover, sizeof a->cover, cv);
    const char *col = str2(it, "cover_color", "coverColor");
    if (!col) col = js_str(js_get(ci, "color"));
    if (col && col[0] == '#' && strlen(col) == 7) a->color = 0xFF000000u | (unsigned)strtoul(col + 1, NULL, 16);
    const char *bd = str2(it, "background_url", "backdropUrl");
    if (!bd) bd = js_str(js_get(it, "backgroundImage"));
    cpy(a->backdrop, sizeof a->backdrop, bd);
    cpy(a->banner, sizeof a->banner, str2(it, "banner_url", "bannerImage"));

    for (const jslot *s = js_first(js_get(it, "genres")); s; s = js_next(s)) {
        const char *g = js_str(js_val(s));
        size_t L = strlen(a->genres);
        if (!g || L + strlen(g) + 3 >= sizeof a->genres) continue;
        if (L) strcat(a->genres, ", ");
        strcat(a->genres, g);
    }
    cpy(a->status, sizeof a->status, nice_status(js_str(js_get(it, "status"))));
    int year = num2(it, "season_year", "seasonYear");
    const char *se = js_str(js_get(it, "season"));
    if (se && se[0] && year) {
        char s2[12];
        snprintf(s2, sizeof s2, "%s", se);
        for (int i = 1; s2[i]; i++) s2[i] = tolower((unsigned char)s2[i]);
        snprintf(a->season, sizeof a->season, "%s %d", s2, year);
    } else if (year) snprintf(a->season, sizeof a->season, "%d", year);
    a->score = num2(it, "average_score", "averageScore");
    a->eps = num2(it, "episode_count", "episodeCount");
    if (!a->eps && js_type(js_get(it, "episodes")) == J_NUM) a->eps = (int)js_num(js_get(it, "episodes"), 0);
    a->dur = num2(it, "episode_duration_minutes", "durationMinutes");
    if (!a->dur && js_type(js_get(it, "duration")) == J_NUM) a->dur = (int)js_num(js_get(it, "duration"), 0);
    a->latest = (int)js_num(js_get(it, "episode"), 0);
    const jval *na = get2(it, "next_airing", "nextAiring");
    if (!na) na = js_get(it, "nextAiringEpisode");
    if (na && js_type(na) == J_OBJ) {
        a->next_ep = num2(na, "episode_number", "episode");
        day_of(get2(na, "air_at", "airingAt"), a->next_at, sizeof a->next_at);
    }
    const jval *st = js_get(it, "studios");
    if (js_type(st) == J_ARR) cpy8(a->studio, sizeof a->studio, js_str(js_at(st, 0)));
    else {   /* {edges:[{isMain, node:{name}}]}: the main studio, else the first */
        const jval *edges = js_get(st, "edges");
        for (const jslot *s = js_first(edges); s; s = js_next(s)) {
            const jval *e = js_val(s);
            if (!a->studio[0] || js_true(js_get(e, "isMain"))) cpy8(a->studio, sizeof a->studio, js_str(js_get(js_get(e, "node"), "name")));
            if (js_true(js_get(e, "isMain"))) break;
        }
    }
    clean_desc(a->desc, sizeof a->desc, js_str(js_get(it, "description")));
    return 1;
}

static int read_list(const jval *arr, anime_t **out, int max)
{
    int cap = js_len(arr);
    if (cap > max) cap = max;
    *out = NULL;
    if (cap <= 0) return 0;
    anime_t *v = calloc(cap, sizeof *v);
    if (!v) return 0;
    int n = 0;
    for (const jslot *s = js_first(arr); s && n < cap; s = js_next(s))
        if (fill_anime(js_val(s), &v[n])) n++;
    if (!n) { free(v); return 0; }
    *out = v;
    return n;
}

/* ------------------------------------------------------------ search */

static int is_items(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "external_ids"); }

static int is_strv(const jval *v) { return js_type(v) == J_STR; }

int ani_search_page(const char *query, const char *cursor, anime_t **out, char *next, size_t ncap, char *err, size_t errlen)
{
    char q[512], c[768], url[1400];
    url_encode_query(query, q, sizeof q);
    if (cursor && *cursor) {
        url_encode_query(cursor, c, sizeof c);
        snprintf(url, sizeof url, ANI_BASE "/search?q=%s&cursor=%s", q, c);
    } else snprintf(url, sizeof url, ANI_BASE "/search?q=%s", q);
    *out = NULL;
    if (next && ncap) next[0] = 0;
    jdoc *d = get_data(url, err, errlen);
    if (!d) return -1;
    int n = read_list(js_find(d, "items", is_items), out, 200);
    if (next && ncap && n > 0 && js_true(js_find(d, "hasMore", NULL))) {
        const char *nc = js_str(js_find(d, "nextCursor", is_strv));
        if (nc && strlen(nc) < ncap) snprintf(next, ncap, "%s", nc);
    }
    js_free(d);
    if (!n) { set_err(err, errlen, "no results%s", ""); return 0; }
    return n;
}

int ani_search(const char *query, anime_t **out, char *err, size_t errlen)
{
    return ani_search_page(query, NULL, out, NULL, 0, err, errlen);
}

/* ------------------------------------------------------------ home page */

static int is_spot(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "coverUrl") && js_get(js_at(v, 0), "id"); }
static int is_latest(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "animeId"); }
static int is_list(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "cover_url"); }

int ani_home(home_t *h, char *err, size_t errlen)
{
    static const struct { const char *key; int (*ok)(const jval *); } sec[HOME_N] = {
        { "hero", is_spot }, { "sub", is_latest }, { "dub", is_latest }, { "airing", is_list }, { "upcoming", is_list },
    };
    memset(h, 0, sizeof *h);
    jdoc *d = get_data(ANI_BASE "/", err, errlen);
    if (!d) return -1;
    int any = 0;
    for (int i = 0; i < HOME_N; i++) {
        h->n[i] = read_list(js_find(d, sec[i].key, sec[i].ok), &h->v[i], 120);   /* everything the page has (~50 new episodes each) */
        any += h->n[i];
    }
    js_free(d);
    if (!any) { set_err(err, errlen, "site changed (no home sections)%s", ""); return -1; }
    return 0;
}

void ani_home_free(home_t *h)
{
    for (int i = 0; i < HOME_N; i++) free(h->v[i]);
    memset(h, 0, sizeof *h);
}

/* ------------------------------------------------------------ episodes + details */

static int is_episodes(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "number"); }
static int is_media(const jval *v) { return js_type(v) == J_OBJ && js_get(v, "title") && (js_get(v, "coverImage") || js_get(v, "episodeCounts")); }

static int cmp_ep(const void *a, const void *b)
{
    double d = atof(((const episode_t *)a)->num) - atof(((const episode_t *)b)->num);
    return d < 0 ? -1 : d > 0;
}

#define EP_DESC_MAX 400

static int is_tracks(const jval *v);
static int ani_sources_extract_(const jval *tracks, const char *mode, source_t **out);

int ani_show(const char *id, anime_t *info, episode_t **out, char *err, size_t errlen)
{
    *out = NULL;
    char url[300];
    snprintf(url, sizeof url, ANI_BASE "/watch/%s/x?ep=1", id);
    jdoc *d = get_data(url, err, errlen);
    if (!d) return -1;
    const jval *m = info ? js_find(d, "media", is_media) : NULL;
    anime_t t;
    if (m && fill_anime(m, &t)) {   /* what the page has overrides, the rest (AniList id, list fields) stays */
#define MS(f) if (t.f[0]) memcpy(info->f, t.f, sizeof t.f)
#define MI(f) if (t.f) info->f = t.f
        MS(title); MS(type); MS(cover); MS(backdrop); MS(banner); MS(genres); MS(status); MS(season); MS(studio);
        MS(next_at); MS(desc);
        MI(sub); MI(dub); MI(score); MI(eps); MI(dur); MI(next_ep); MI(color);
#undef MS
#undef MI
    }
    const jval *eps = js_find(d, "episodes", is_episodes);
    int cap = js_len(eps), n = 0;
    size_t pool = 0;
    for (const jslot *s = js_first(eps); s; s = js_next(s)) {
        const char *ds = js_str(js_get(js_val(s), "description"));
        size_t L = ds ? strlen(ds) : 0;
        pool += (L < EP_DESC_MAX ? L : EP_DESC_MAX) + 16;
    }
    episode_t *v = malloc((cap + 1) * sizeof *v + pool + 1);
    if (!v) { js_free(d); set_err(err, errlen, "out of memory%s", ""); return -1; }
    char *pp = (char *)(v + cap + 1);
    for (const jslot *s = js_first(eps); s; s = js_next(s)) {
        const jval *e = js_val(s);
        const char *num = js_raw(js_get(e, "number"));
        if (!num || !num[0] || js_num(js_get(e, "number"), -1) < 0) continue;
        episode_t *x = &v[n++];
        memset(x, 0, sizeof *x);
        cpy(x->num, sizeof x->num, num);
        cpy8(x->title, sizeof x->title, js_str(js_get(e, "title")));
        cpy(x->img, sizeof x->img, js_str(js_get(e, "image")));
        day_of(js_get(e, "airDate"), x->air, sizeof x->air);
        x->dur = (int)js_num(js_get(e, "duration"), 0);
        x->filler = js_true(js_get(e, "filler"));
        const char *ds = js_str(js_get(e, "description"));
        size_t L = ds ? strlen(ds) : 0;
        clean_desc(pp, (L < EP_DESC_MAX ? L : EP_DESC_MAX) + 16, ds);
        x->desc = pp;
        pp += strlen(pp) + 1;
    }
    {   /* ani_show fetched ?ep=1: keep its tracks so opening Episode 1 skips a network round-trip */
        const jval *tracks = js_find(d, "tracks", is_tracks);
        if (tracks) {
            source_t *sv = NULL;
            int sn;
            if ((sn = ani_sources_extract_(tracks, "sub", &sv)) > 0) { sc_put(id, "1", "sub", sv, sn); free(sv); }
            if ((sn = ani_sources_extract_(tracks, "dub", &sv)) > 0) { sc_put(id, "1", "dub", sv, sn); free(sv); }
        }
    }
    js_free(d);
    /* like ani-cli's sort -nu */
    qsort(v, n, sizeof *v, cmp_ep);
    int w = 0;
    for (int i = 0; i < n; i++)
        if (!w || atof(v[w - 1].num) != atof(v[i].num)) v[w++] = v[i];
    n = w;
    if (!n) { free(v); set_err(err, errlen, "no episodes found%s", ""); return 0; }
    *out = v;
    return n;
}

int ani_episodes(const char *id, episode_t **out, char *err, size_t errlen)
{
    return ani_show(id, NULL, out, err, errlen);
}

/* ------------------------------------------------------------ media */

static int is_tracks(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "track"); }

/* ani-cli: language en / en-XX / eng / English, or a label starting with English */
static int is_english(const jval *s)
{
    const char *l = js_str(js_get(s, "language")), *lb = js_str(js_get(s, "label"));
    if (l && (!strcmp(l, "en") || !strncmp(l, "en-", 3) || !strcmp(l, "eng") || !strcasecmp(l, "english"))) return 1;
    return lb && !strncasecmp(lb, "english", 7);
}

/* the first English track, or the last English one marked default */
static const char *english_subs(const jval *prov)
{
    const char *pick = NULL;
    for (const jslot *s = js_first(js_get(prov, "subtitles")); s; s = js_next(s)) {
        const jval *t = js_val(s);
        const char *f = js_str(js_get(t, "file"));
        if (!f || !f[0] || !is_english(t)) continue;
        if (!pick || js_true(js_get(t, "default"))) pick = f;
    }
    return pick;
}

static void origin_of(const char *url, char *out, size_t cap)
{
    const char *h = strstr(url, "://");
    if (!h) { out[0] = 0; return; }
    size_t n = (h + 3 - url) + strcspn(h + 3, "/?#");
    snprintf(out, cap, "%.*s", (int)n, url);
}

static int add_provider(const char *track, const jval *prov, int want_subs, source_t **v, int *n, int *cap)
{
    const char *subs = english_subs(prov);
    if ((want_subs == 1 && !subs) || (want_subs == 0 && subs)) return 0;
    const char *pname = js_str(js_get(prov, "provider"));
    int added = 0;
    for (const jslot *ss = js_first(js_get(prov, "servers")); ss; ss = js_next(ss)) {
        const jval *srv = js_val(ss);
        const char *name = js_str(js_get(srv, "server"));
        if (!name || !name[0]) continue;
        const jval *hd = js_get(srv, "headers");
        const char *ref = js_str(js_get(hd, "Referer")), *org = js_str(js_get(hd, "Origin"));
        for (const jslot *st = js_first(js_get(srv, "streams")); st; st = js_next(st)) {
            const jval *strm = js_val(st);
            const char *url = js_str(js_get(strm, "url"));
            if (!url || strncmp(url, "http", 4)) continue;
            if (*n == *cap) { *cap *= 2; *v = realloc(*v, *cap * sizeof **v); }
            source_t *s = &(*v)[(*n)++];
            memset(s, 0, sizeof *s);
            cpy(s->track, sizeof s->track, track);
            cpy(s->provider, sizeof s->provider, pname);
            cpy(s->server, sizeof s->server, name);
            cpy(s->url, sizeof s->url, url);
            cpy(s->referer, sizeof s->referer, ref);
            if (org && org[0]) cpy(s->origin, sizeof s->origin, org);
            else if (ref) origin_of(ref, s->origin, sizeof s->origin);
            cpy(s->subs, sizeof s->subs, subs);
            const char *fmt = js_str(js_get(strm, "format"));
            s->hls = fmt ? strstr(fmt, "hls") != NULL : strstr(url, ".m3u8") != NULL;
            if (!s->hls) {   /* direct file: trust the listed quality ("720p"), unknown = may try */
                int q = atoi(js_raw(js_get(strm, "quality")) ? js_raw(js_get(strm, "quality")) : "");
                s->height = q > 0 ? q : 0;
            }
            added++;
        }
    }
    return added;
}

static int same_group(const source_t *a, const source_t *b)
{
    return !strcmp(a->track, b->track) && !a->subs[0] == !b->subs[0];
}

static int ani_sources_extract_(const jval *tracks, const char *mode, source_t **out)
{
    *out = NULL;
    if (!tracks) return 0;
    /* ani-cli tries ssub, then sub; here: soft subs with an English track, then hard subs,
     * then soft subs without English text. dub is dub only. */
    static const struct { const char *track; int subs; } sub_order[] = { { "ssub", 1 }, { "sub", -1 }, { "ssub", 0 } },
                                                          dub_order[] = { { "dub", -1 } };
    int dub = !strcmp(mode, "dub");
    int passes = dub ? 1 : 3;
    int cap = 32, n = 0;
    source_t *v = calloc(cap, sizeof *v);
    if (!v) return 0;
    for (int p = 0; p < passes; p++) {
        const char *want = dub ? dub_order[p].track : sub_order[p].track;
        int ws = dub ? dub_order[p].subs : sub_order[p].subs;
        for (const jslot *t = js_first(tracks); t; t = js_next(t)) {
            const jval *tr = js_val(t);
            const char *name = js_str(js_get(tr, "track"));
            if (!name || strcmp(name, want)) continue;
            for (const jslot *pv = js_first(js_get(tr, "providers")); pv; pv = js_next(pv))
                add_provider(name, js_val(pv), ws, &v, &n, &cap);
        }
    }
    if (!n) { free(v); return 0; }
    *out = v;
    return n;
}

/* stably move the last proven-working provider/server to the front of each preference group */
static void apply_pref(source_t *v, int n)
{
    char prov[24], srv[64];
    MLOCK();
    snprintf(prov, sizeof prov, "%s", g_pref_prov);
    snprintf(srv, sizeof srv, "%s", g_pref_srv);
    MUNLOCK();
    if (!prov[0] || n < 2) return;
    source_t *tmp = malloc((size_t)n * sizeof *tmp);
    if (!tmp) return;
    int i = 0;
    while (i < n) {
        int j = i + 1;
        while (j < n && same_group(&v[i], &v[j])) j++;
        int w = 0;
        for (int pass = 0; pass < 3; pass++) {
            for (int k = i; k < j; k++) {
                int exact = !strcmp(v[k].provider, prov) && srv[0] && !strcmp(v[k].server, srv);
                int samep = !exact && !strcmp(v[k].provider, prov);
                int want = pass == 0 ? exact : pass == 1 ? samep : (!exact && !samep);
                if (want) tmp[w++] = v[k];
            }
        }
        memcpy(&v[i], tmp, (size_t)(j - i) * sizeof *v);
        i = j;
    }
    free(tmp);
}

int ani_sources(const char *id, const char *ep, const char *mode, source_t **out, char *err, size_t errlen)
{
    *out = NULL;
    /* check fresh in-memory cache (populated by ani_show for Ep 1, previous calls, or ani_prefetch) */
    {
        time_t now = time(NULL);
        source_t *cp = NULL;
        int cn = 0;
        MLOCK();
        for (int k = 0; k < NSC; k++)
            if (g_sc[k].v && !strcmp(g_sc[k].id, id) && !strcmp(g_sc[k].ep, ep) &&
                !strcmp(g_sc[k].mode, mode) && now - g_sc[k].at < SRC_TTL_S) {
                cp = malloc((size_t)g_sc[k].n * sizeof *cp);
                if (cp) { memcpy(cp, g_sc[k].v, (size_t)g_sc[k].n * sizeof *cp); cn = g_sc[k].n; }
                break;
            }
        MUNLOCK();
        if (cp && cn > 0) {
            apply_pref(cp, cn);
            *out = cp;
            return cn;
        }
        free(cp);
    }

    char url[300];
    snprintf(url, sizeof url, ANI_BASE "/watch/%s/x?ep=%s", id, ep);
    jdoc *d = get_data(url, err, errlen);
    if (!d) return -1;
    const jval *tracks = js_find(d, "tracks", is_tracks);
    source_t *v = NULL, *other = NULL;
    int n = ani_sources_extract_(tracks, mode, &v);
    const char *omode = !strcmp(mode, "dub") ? "sub" : "dub";
    int on = ani_sources_extract_(tracks, omode, &other);
    js_free(d);
    if (n > 0) sc_put(id, ep, mode, v, n);
    if (on > 0) { sc_put(id, ep, omode, other, on); free(other); }
    if (!n) {
        free(v);
        if (!tracks) set_err(err, errlen, "miruro has no video for this episode%s", "");
        else set_err(err, errlen, "no %s source for this episode", mode);
        return -1;
    }
    apply_pref(v, n);
    *out = v;
    return n;
}

/* best variant height that fits maxq in an HLS master playlist (same rules as the player's
 * hls_choose: H.264 only, <= maxq high, <= 1152 wide at 480p / 1920 at 720p) */
static int master_fit(const char *m3u, int maxq, int *wout)
{
    int best = -1, bw = 0, have_inf = 0, any = 0;
    char inf[1024] = "";
    for (const char *l = m3u; *l;) {
        const char *e = l + strcspn(l, "\r\n");
        size_t L = e - l;
        if (L > 18 && !strncmp(l, "#EXT-X-STREAM-INF:", 18)) { snprintf(inf, sizeof inf, "%.*s", (int)L, l); have_inf = 1; }
        else if (have_inf && L && l[0] != '#') {
            any = 1;
            have_inf = 0;
            const char *c = strstr(inf, "CODECS=\"");
            char codecs[256] = "";
            if (c) { c += 8; snprintf(codecs, sizeof codecs, "%.*s", (int)strcspn(c, "\""), c); }
            int h264 = !codecs[0] || strstr(codecs, "avc1") || strstr(codecs, "avc3");
            if (strstr(codecs, "hvc1") || strstr(codecs, "hev1") || strstr(codecs, "av01") || strstr(codecs, "vp09")) h264 = 0;
            int w = 0, h = 0;
            const char *r = strstr(inf, "RESOLUTION=");
            if (r) sscanf(r + 11, "%dx%d", &w, &h);
            if (!h) h = 1;   /* unknown size: the player decides */
            if (h264 && h <= maxq && w <= (maxq > 480 ? 1920 : 1152) && h > best) { best = h; bw = w; }
        }
        l = *e ? e + 1 : e;
        if (*l == '\n') l++;
    }
    if (!any) best = 1;   /* a media playlist, not a master: one quality, size unknown */
    if (wout) *wout = bw;
    return best;
}

static int probe_cached(source_t *s, int maxq)
{
    char *m = ani_master_text(s->url);
    if (!m) return 0;
    s->height = master_fit(m, maxq, &s->width);
    free(m);
    return 1;
}

static int probe(source_t *s, int maxq, const atomic_int *cancel)
{
    long st;
    char *m = net_get_playlist(s->url, s->referer, s->origin, cancel, &st);
    if (!m || st != 200 || !strstr(m, "#EXTM3U")) {
        free(m);
        /* A canceled mirror remains eligible if playback of the winner fails. */
        return cancel && atomic_load(cancel) ? 0 : -2;
    }
    int h = master_fit(m, maxq, &s->width);
    master_keep(s->url, m);
    return h;
}

typedef struct {
    source_t *sources[2];
    int maxq;
    atomic_int winner, cancel[2];
} probe_pair_t;

static void probe_slot(probe_pair_t *pair, int slot)
{
    source_t *s = pair->sources[slot];
    s->height = probe(s, pair->maxq, &pair->cancel[slot]);
    int none = -1;
    if (s->height >= pair->maxq && atomic_compare_exchange_strong(&pair->winner, &none, slot))
        atomic_store(&pair->cancel[1 - slot], 1);
}

#ifdef __3DS__
static void probe_worker(void *arg) { probe_slot(arg, 1); }
#else
static void *probe_worker(void *arg) { probe_slot(arg, 1); return NULL; }
#endif

/* Both mirrors are in the same preference group. Only a match at the target
 * quality can end the race early. Otherwise the ordered selection below
 * compares the results and can fall back to a lower quality or another group. */
static int probe_pair(source_t *first, source_t *second, int maxq, int *probes)
{
    (*probes)++;
    if (second) {
        probe_pair_t pair = { .sources = { first, second }, .maxq = maxq, .winner = -1 };
#ifdef __3DS__
        s32 priority = 0x30;
        svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
        Thread thread = threadCreate(probe_worker, &pair, 64 * 1024, priority, -2, false);
        if (thread) {
            probe_slot(&pair, 0);
            threadJoin(thread, U64_MAX);
            threadFree(thread);
#else
        pthread_t thread;
        if (!pthread_create(&thread, NULL, probe_worker, &pair)) {
            probe_slot(&pair, 0);
            pthread_join(thread, NULL);
#endif
            (*probes)++;
            return atomic_load(&pair.winner);
        }
    }
    first->height = probe(first, maxq, NULL);
    return first->height >= maxq ? 0 : -1;
}

static int same_mirror(const source_t *a, const source_t *b)
{
    return !strcmp(a->track, b->track) && !strcmp(a->provider, b->provider) &&
           !strcmp(a->referer, b->referer);
}

int ani_pick(source_t *v, int n, int maxq, char *err, size_t errlen)
{
    enum { MAX_PROBES = 8 };
    int best = -1, probes = 0;
    const source_t *skip = NULL;
    for (int i = 0; i < n; i++) {
        source_t *s = &v[i];
        /* groups (soft subs, hard subs, soft without English) are in preference order:
         * a fitting stream of an earlier group wins over a taller one of a later group */
        if (best >= 0 && !same_group(&v[best], s)) break;
        if (s->height == -3) continue;   /* failed to play */
        /* a provider's servers on the same host are mirrors of the same encodes: once one
         * answered, skip the others (different hosts, like bee's VidPlay, can differ) */
        if (skip && same_mirror(skip, s)) continue;
        if (!s->hls) {
            if (!s->height) s->height = 1;
            if (s->height > maxq) s->height = -1;
        } else if (!s->height && !probe_cached(s, maxq)) {
            if (probes >= MAX_PROBES) continue;
            int other = -1;
            if (probes + 1 < MAX_PROBES) {
                for (int j = i + 1; j < n && same_group(s, &v[j]); j++) {
                    if (v[j].height < 0 || same_mirror(s, &v[j]) || (skip && same_mirror(skip, &v[j]))) continue;
                    if (v[j].hls && !v[j].height && !probe_cached(&v[j], maxq)) other = j;
                    break;
                }
            }
            int winner = probe_pair(s, other < 0 ? NULL : &v[other], maxq, &probes);
            if (winner >= 0) return winner ? other : i;
        }
        int h = s->height;
        if (h >= maxq) return i;
        if (h > 0 && (best < 0 || h > v[best].height)) best = i;
        if (h == -1 || h > 0) skip = s;
    }
    if (best >= 0) return best;
    char m[32];
    snprintf(m, sizeof m, "%dp", maxq);
    set_err(err, errlen, "no stream up to %s found (only larger ones?)", m);
    return -1;
}

void ani_prefetch(const char *id, const char *ep, const char *mode, int maxq)
{
    if (!id || !id[0] || !ep || !ep[0] || !mode || !mode[0]) return;
    source_t *src = NULL;
    char err[200];
    int n = ani_sources(id, ep, mode, &src, err, sizeof err);
    if (n > 0) ani_pick(src, n, maxq, err, sizeof err);
    free(src);
}
