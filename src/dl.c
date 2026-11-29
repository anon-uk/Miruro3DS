/*
 * Episode downloads (see dl.h). The queue lives in memory and in one info.txt per episode
 * folder; a single worker thread downloads one file at a time straight to the SD card.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <stdint.h>
#include <unistd.h>
#include "dl.h"
#include "net.h"

#ifdef __3DS__
#include <3ds.h>
static LightLock g_lk;
static Thread g_th;
#define LOCK() LightLock_Lock(&g_lk)
#define UNLOCK() LightLock_Unlock(&g_lk)
static void nap(int ms) { svcSleepThread((s64)ms * 1000000LL); }
typedef u64 u64_t;
#else
#include <pthread.h>
#include <unistd.h>
static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_th;
static int g_th_ok;
#define LOCK() pthread_mutex_lock(&g_lk)
#define UNLOCK() pthread_mutex_unlock(&g_lk)
static void nap(int ms) { usleep(ms * 1000); }
typedef unsigned long long u64_t;
#endif

#define DL_MAX 300

static dl_t *g_dl;
static int g_n;
static volatile unsigned g_ver;
static volatile int g_quit, g_pause, g_stop, g_fail, g_abort, g_started;
static volatile int g_eco, g_par = 4;
static volatile int g_yield;          /* pages or a stream are loading: no new segments meanwhile */    /* settings: one core only, segments at once (1-9) */
static char g_cur[64];              /* folder being downloaded ("" none) */
static volatile int g_cur_removed;  /* ... and it was removed meanwhile: delete when it stops */

static void bump(void) { g_ver++; }
static void set_abort(void) { g_abort = g_quit || g_pause || g_stop || g_fail; }

/* ------------------------------------------------------------ files */
static void dir_path(const char *dir, char *out, size_t cap) { snprintf(out, cap, "%s/%s", DL_DIR, dir); }

static long long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) ? -1 : (long long)st.st_size;
}

static void rm_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        char p[512];
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(p, sizeof p, "%s/%s", path, e->d_name);
            remove(p);
        }
        closedir(d);
    }
    rmdir(path);
}

static void put(FILE *f, const char *k, const char *v)
{
    fprintf(f, "%s=", k);
    for (; *v; v++) fputc(*v == '\n' || *v == '\r' ? ' ' : *v, f);
    fputc('\n', f);
}

static void save_info(const dl_t *d)
{
    char p[256], t[256];
    dir_path(d->dir, p, sizeof p);
    mkdir(p, 0777);
    snprintf(t, sizeof t, "%s/info.tmp", p);
    FILE *f = fopen(t, "w");
    if (!f) return;
    put(f, "id", d->id); put(f, "al", d->al); put(f, "show", d->show); put(f, "cover", d->cover);
    put(f, "ep", d->ep); put(f, "eptitle", d->eptitle); put(f, "mode", d->mode); put(f, "err", d->err);
    fprintf(f, "color=%u\nmaxq=%d\nstate=%d\ndone=%d\ntotal=%d\nheight=%d\nbytes=%lld\nadded=%lld\n",
            d->color, d->maxq, d->state, d->done, d->total, d->height, d->bytes, d->added);
    fclose(f);
    snprintf(p + strlen(p), sizeof p - strlen(p), "/info.txt");
    remove(p);
    rename(t, p);
}

static int load_info(const char *dir, dl_t *d)
{
    char p[256], l[512];
    snprintf(p, sizeof p, "%s/%s/info.txt", DL_DIR, dir);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    memset(d, 0, sizeof *d);
    snprintf(d->dir, sizeof d->dir, "%s", dir);
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char *v = strchr(l, '=');
        if (!v) continue;
        *v++ = 0;
#define S(k) if (!strcmp(l, #k)) snprintf(d->k, sizeof d->k, "%s", v);
        S(id) S(al) S(show) S(cover) S(ep) S(eptitle) S(mode) S(err)
#undef S
        if (!strcmp(l, "color")) d->color = (unsigned)strtoul(v, NULL, 10);
        if (!strcmp(l, "maxq")) d->maxq = atoi(v);
        if (!strcmp(l, "state")) d->state = atoi(v);
        if (!strcmp(l, "done")) d->done = atoi(v);
        if (!strcmp(l, "total")) d->total = atoi(v);
        if (!strcmp(l, "height")) d->height = atoi(v);
        if (!strcmp(l, "bytes")) d->bytes = atoll(v);
        if (!strcmp(l, "added")) d->added = atoll(v);
    }
    fclose(f);
    if (d->state == DL_RUNNING) d->state = DL_QUEUED;   /* the app ended while it ran: continue */
    if (!d->maxq) d->maxq = 480;
    return d->ep[0] && (d->id[0] || d->al[0]);
}

/* ------------------------------------------------------------ HLS */
static char *url_join(const char *base, const char *rel)
{
    char *out;
    if (strstr(rel, "://")) return strdup(rel);
    const char *sch = strstr(base, "://");
    if (!sch) return strdup(rel);
    if (rel[0] == '/' && rel[1] == '/') {
        size_t n = sch - base + 1;
        out = malloc(n + strlen(rel) + 1);
        memcpy(out, base, n); strcpy(out + n, rel);
        return out;
    }
    const char *host_end = sch + 3 + strcspn(sch + 3, "/?#");
    if (rel[0] == '/') {
        size_t n = host_end - base;
        out = malloc(n + strlen(rel) + 1);
        memcpy(out, base, n); strcpy(out + n, rel);
        return out;
    }
    const char *q = base + strcspn(base, "?#");
    const char *slash = q;
    while (slash > host_end && slash[-1] != '/') slash--;
    size_t n = slash > host_end ? (size_t)(slash - base) : (size_t)(host_end - base);
    out = malloc(n + 1 + strlen(rel) + 1);
    memcpy(out, base, n);
    if (slash <= host_end) out[n++] = '/';
    strcpy(out + n, rel);
    return out;
}

static int attr_str(const char *line, const char *key, char *out, size_t cap)
{
    const char *p = strstr(line, key);
    out[0] = 0;
    if (!p) return 0;
    p += strlen(key);
    size_t n = 0;
    if (*p == '"') { p++; while (*p && *p != '"' && n + 1 < cap) out[n++] = *p++; }
    else while (*p && *p != ',' && *p != '\r' && *p != '\n' && n + 1 < cap) out[n++] = *p++;
    out[n] = 0;
    return 1;
}

void dl_free_list(dl_list_t *l)
{
    for (int i = 0; i < l->n; i++) { free(l->url[i]); free(l->name[i]); }
    free(l->url); free(l->name);
    memset(l, 0, sizeof *l);
}

/* the local name for a remote resource (the same URL, e.g. byte ranges of one file, once) */
static const char *list_add(dl_list_t *l, char *abs, const char *prefix, const char *ext)
{
    for (int i = 0; i < l->n; i++)
        if (!strcmp(l->url[i], abs)) { free(abs); return l->name[i]; }
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 256;
        l->url = realloc(l->url, l->cap * sizeof *l->url);
        l->name = realloc(l->name, l->cap * sizeof *l->name);
    }
    char nm[32];
    snprintf(nm, sizeof nm, "%s%05d%s", prefix, l->n, ext);
    l->url[l->n] = abs;
    l->name[l->n] = strdup(nm);
    return l->name[l->n++];
}

typedef struct { char *p; size_t n, cap; } sb_t;
static void sb_add(sb_t *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        while (b->n + n + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 65536;
        b->p = realloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_str(sb_t *b, const char *s) { sb_add(b, s, strlen(s)); }

char *dl_rewrite(const char *base, const char *text, const char *local_dir, const char *prefix, dl_list_t *list)
{
    sb_t o = { 0 };
    int fmp4 = 0;
    const char *p = text;
    while (*p) {
        const char *e = p + strcspn(p, "\n");
        size_t L = e - p;
        while (L && (p[L - 1] == '\r' || p[L - 1] == ' ')) L--;
        char line[4096];
        if (L >= sizeof line) L = sizeof line - 1;
        memcpy(line, p, L);
        line[L] = 0;
        p = *e ? e + 1 : e;
        if (!line[0]) continue;
        int is_key = !strncmp(line, "#EXT-X-KEY:", 11) || !strncmp(line, "#EXT-X-SESSION-KEY:", 19);
        int is_map = !strncmp(line, "#EXT-X-MAP:", 11);
        if ((is_key || is_map) && strstr(line, "URI=\"")) {
            char uri[2048];
            attr_str(line, "URI=", uri, sizeof uri);
            if (is_map) fmp4 = 1;
            const char *nm = list_add(list, url_join(base, uri), prefix, is_key ? ".key" : ".mp4");
            char *u = strstr(line, "URI=\"") + 5, *ue = strchr(u, '"');
            if (!ue) continue;
            sb_add(&o, line, u - line);
            sb_str(&o, "file:"); sb_str(&o, local_dir); sb_str(&o, "/"); sb_str(&o, nm);
            sb_str(&o, ue);
            sb_str(&o, "\n");
            continue;
        }
        if (line[0] != '#') {   /* a segment */
            const char *nm = list_add(list, url_join(base, line), prefix, fmp4 ? ".m4s" : ".ts");
            sb_str(&o, "file:"); sb_str(&o, local_dir); sb_str(&o, "/"); sb_str(&o, nm); sb_str(&o, "\n");
            continue;
        }
        sb_str(&o, line);
        sb_str(&o, "\n");
    }
    if (o.p && !strstr(o.p, "#EXT-X-ENDLIST")) sb_str(&o, "#EXT-X-ENDLIST\n");
    return o.p;
}

/* the master playlist's variant to save: like the player's choice (H.264, the tallest up to maxq) */
static int pick_variant(const char *master, int maxq, char *uri, size_t ucap, char *audio_uri, size_t acap, int *height)
{
    int best = -1, best_bw = 0;
    char inf[1024] = "", group[128] = "";
    uri[0] = audio_uri[0] = 0;
    *height = 0;
    const char *p = master;
    while (*p) {
        const char *e = p + strcspn(p, "\n");
        char line[2048];
        size_t L = e - p;
        while (L && (p[L - 1] == '\r' || p[L - 1] == ' ')) L--;
        if (L >= sizeof line) L = sizeof line - 1;
        memcpy(line, p, L);
        line[L] = 0;
        p = *e ? e + 1 : e;
        if (!strncmp(line, "#EXT-X-STREAM-INF:", 18)) { snprintf(inf, sizeof inf, "%s", line); continue; }
        if (!inf[0] || !line[0] || line[0] == '#') continue;
        char codecs[256], res[32], aud[128], bwv[32];
        attr_str(inf, "CODECS=", codecs, sizeof codecs);
        attr_str(inf, "RESOLUTION=", res, sizeof res);
        attr_str(inf, "AUDIO=", aud, sizeof aud);
        attr_str(inf, "BANDWIDTH=", bwv, sizeof bwv);
        int bw = atoi(bwv), w = 0, h = 0;
        if (res[0]) sscanf(res, "%dx%d", &w, &h);
        int h264 = !codecs[0] || strstr(codecs, "avc1") || strstr(codecs, "avc3");
        int bad = strstr(codecs, "hvc1") || strstr(codecs, "hev1") || strstr(codecs, "av01") || strstr(codecs, "vp09") || strstr(codecs, "dvh");
        if (h264 && !bad) {
            int score = (h && h <= maxq && w <= (maxq > 480 ? 1920 : 1152)) ? 100000 + h : (h ? 50000 - h : 1000 + bw / 1000);
            if (score > best || (score == best && bw > best_bw)) {
                best = score; best_bw = bw;
                snprintf(uri, ucap, "%s", line);
                snprintf(group, sizeof group, "%s", aud);
                *height = h;
            }
        }
        inf[0] = 0;
    }
    if (!uri[0]) return -1;
    if (group[0]) {   /* separate audio rendition of that group (the default one) */
        int best_def = -1;
        p = master;
        while (*p) {
            const char *e = p + strcspn(p, "\n");
            char line[2048];
            size_t L = e - p < (long)sizeof line - 1 ? (size_t)(e - p) : sizeof line - 1;
            memcpy(line, p, L);
            line[L] = 0;
            p = *e ? e + 1 : e;
            if (strncmp(line, "#EXT-X-MEDIA:", 13) || !strstr(line, "TYPE=AUDIO")) continue;
            char g[128], u[2048];
            attr_str(line, "GROUP-ID=", g, sizeof g);
            if (strcmp(g, group) || !attr_str(line, "URI=", u, sizeof u) || !u[0]) continue;
            int def = strstr(line, "DEFAULT=YES") != NULL;
            if (def > best_def) { best_def = def; snprintf(audio_uri, acap, "%s", u); }
        }
    }
    return 0;
}

/* ------------------------------------------------------------ the worker */
static dl_t *find_dir(const char *dir)   /* under the lock */
{
    for (int i = 0; i < g_n; i++) if (!strcmp(g_dl[i].dir, dir)) return &g_dl[i];
    return NULL;
}

static void progress(const char *dir, int done, int total, long long bytes, int height)
{
    LOCK();
    dl_t *d = find_dir(dir);
    if (d) {
        d->done = done; d->total = total; d->bytes = bytes;
        if (height) d->height = height;
        bump();
    }
    UNLOCK();
}

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    int ok = fputs(text, f) >= 0;
    ok &= fclose(f) == 0;
    return ok ? 0 : -1;
}

/* one file with retries; 0 ok, -2 stopped, -1 failed */
static int fetch(const char *url, const source_t *s, const char *path, long long *bytes, char *err, size_t errlen, void **h)
{
    char part[300];
    snprintf(part, sizeof part, "%s.part", path);
    for (int tr = 0; tr < 4; tr++) {
        if (g_abort) return -2;
        long long b0 = *bytes;
        int r = net_save(url, s->referer, s->origin, part, &g_abort, bytes, err, errlen, h);
        if (r == 0) { remove(path); return rename(part, path) ? -1 : 0; }
        *bytes = b0;
        if (r == -2 || g_abort) return -2;
        for (int w = 0; w < 10 * (tr + 1) && !g_abort; w++) nap(200);   /* Wi-Fi hiccup: wait a little */
    }
    return -1;
}

/* ------------------------------------------------------------ parallel segment downloads */
typedef struct {
    dl_list_t *list;
    const source_t *s;
    const char *dirp, *dir;
    int next, done, since, failed, running;
    long long bytes;
    volatile long long live[9];   /* bytes of the file each fetcher is on (not yet in bytes) */
    char err[100];
} pool_t;
static pool_t g_pool;

#ifdef __3DS__
static void fetcher(void *arg)
#else
static void *fetcher(void *arg)
#endif
{
    pool_t *pl = &g_pool;
    char path[320], err[200];
    int slot = (int)(intptr_t)arg;
    void *h = NULL;   /* this fetcher's connection, kept from file to file */
    while (!g_abort) {
        if (g_yield) { nap(100); continue; }   /* the current file finished; the next one waits */
        LOCK();
        int i = pl->next < pl->list->n ? pl->next++ : -1;
        UNLOCK();
        if (i < 0) break;
        snprintf(path, sizeof path, "%s/%s", pl->dirp, pl->list->name[i]);
        if (file_size(path) > 0) continue;   /* saved before (already counted) */
        pl->live[slot] = 0;
        int r = fetch(pl->list->url[i], pl->s, path, (long long *)&pl->live[slot], err, sizeof err, &h);
        long long b = pl->live[slot];
        if (r == -2) { pl->live[slot] = 0; break; }
        LOCK();
        pl->live[slot] = 0;
        if (r < 0) {
            if (!pl->failed) { pl->failed = 1; snprintf(pl->err, sizeof pl->err, "segment %d: %s", i + 1, err); }
            g_fail = 1;   /* the others stop too */
            set_abort();
            UNLOCK();
            break;
        }
        pl->bytes += b;
        pl->done++;
        dl_t *e = find_dir(pl->dir);
        if (e) {
            e->done = pl->done;
            e->bytes = pl->bytes;
            if (++pl->since >= 25) { pl->since = 0; save_info(e); }   /* survives a crash or power off */
            bump();
        }
        UNLOCK();
    }
    net_save_done(&h);
    LOCK();
    pl->running--;
    UNLOCK();
#ifndef __3DS__
    return NULL;
#endif
}

static u64_t now_ms(void)
{
#ifdef __3DS__
    return osGetTime();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}

/* while the fetchers run: the download speed (KB/s, smoothed) for the Downloads tab */
static void pool_watch(void)
{
    pool_t *pl = &g_pool;
    u64_t t0 = now_ms();
    long long b0 = pl->bytes;
    double kbs = -1;
    for (;;) {
        nap(250);
        LOCK();
        int running = pl->running;
        long long b = pl->bytes;
        for (int i = 0; i < 9; i++) b += pl->live[i];
        u64_t t = now_ms();
        if (t - t0 >= 1000) {
            double inst = (b - b0) / 1024.0 / ((t - t0) / 1000.0);
            kbs = kbs < 0 ? inst : kbs * 0.6 + inst * 0.4;
            t0 = t;
            b0 = b;
            dl_t *e = find_dir(pl->dir);
            if (e) { e->speed = (int)(kbs + 0.5); bump(); }
        }
        UNLOCK();
        if (!running) break;
    }
    LOCK();
    dl_t *e = find_dir(pl->dir);
    if (e) e->speed = 0;
    UNLOCK();
}

/* n fetchers until the list is done, stopped or failed. Normal mode: spread over the New 3DS's
 * extra core (2), the app core (0) and, when the system lets the app have some of its time,
 * the system core (1); eco mode: all on the app core (one core busy, less power) */
static void pool_run(int n, int eco)
{
#ifdef __3DS__
    Thread th[9];
    int nt = 0;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    /* the system core runs the network services too: lend the app only a quarter of it */
    u32 old_limit = 0;
    int core1 = !eco && n >= 3 && R_SUCCEEDED(APT_GetAppCpuTimeLimit(&old_limit)) && R_SUCCEEDED(APT_SetAppCpuTimeLimit(25));
    prio += 1;   /* below the download manager, the interface and page loads */
    static const int spread[3] = { 2, -2, 1 };
    g_pool.running = n;
    for (int i = 0; i < n; i++) {
        int core = eco ? -2 : spread[i % 3];
        if (core == 2 && !n3ds) core = -2;
        if (core == 1 && !core1) core = n3ds ? 2 : -2;
        th[nt] = threadCreate(fetcher, (void *)(intptr_t)i, 96 * 1024, prio, core, false);
        if (!th[nt] && core != -2) th[nt] = threadCreate(fetcher, (void *)(intptr_t)i, 96 * 1024, prio, -2, false);
        if (th[nt]) nt++;
    }
    LOCK();
    g_pool.running -= n - nt;   /* the ones that could not start */
    UNLOCK();
    if (!nt) { g_pool.running = 1; fetcher(NULL); }   /* no thread could be made: here */
    else pool_watch();
    for (int i = 0; i < nt; i++) { threadJoin(th[i], U64_MAX); threadFree(th[i]); }
    if (core1) APT_SetAppCpuTimeLimit(old_limit ? old_limit : 5);   /* the system core back to the system */
#else
    pthread_t th[9];
    int nt = 0;
    (void)eco;
    g_pool.running = n;
    for (int i = 0; i < n; i++) if (!pthread_create(&th[nt], NULL, fetcher, (void *)(intptr_t)i)) nt++;
    LOCK();
    g_pool.running -= n - nt;
    UNLOCK();
    if (!nt) { g_pool.running = 1; fetcher(NULL); }
    else pool_watch();
    for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
#endif
}

/* the episode in d: 0 done, -2 stopped (pause, exit, removed), -1 failed (d->err) */
static int run(dl_t *d)
{
    char dirp[256], path[320];
    dir_path(d->dir, dirp, sizeof dirp);
    mkdir(DL_DIR, 0777);
    mkdir(dirp, 0777);
    source_t *src = NULL;
    char err[200] = "";
    int n = ani_sources(d->id, d->ep, d->mode, &src, err, sizeof err);
    if (g_abort) { free(src); return -2; }
    if (n <= 0) { snprintf(d->err, sizeof d->err, "%s", err[0] ? err : "no servers"); free(src); return -1; }
    int k = ani_pick(src, n, d->maxq, err, sizeof err);
    if (g_abort) { free(src); return -2; }
    if (k < 0) { snprintf(d->err, sizeof d->err, "%s", err); free(src); return -1; }
    source_t *s = &src[k];
    long long bytes = 0;
    int ret = -1;

    /* subtitles (not fatal: the host may want another server's Referer, as in main3ds.c) */
    if (s->subs[0]) {
        snprintf(path, sizeof path, "%s/subs.vtt", dirp);
        if (file_size(path) <= 0)
            for (int i = -1; i < n && file_size(path) <= 0 && !g_abort; i++) {
                const source_t *h = i < 0 ? s : &src[i];
                if (i >= 0 && (strcmp(h->provider, s->provider) || strcmp(h->subs, s->subs) || !strcmp(h->referer, s->referer))) continue;
                long long sb = 0;
                net_save(s->subs, h->referer, h->origin, path, &g_abort, &sb, err, sizeof err, NULL);
            }
    }
    if (g_abort) { free(src); return -2; }

    if (!s->hls) {   /* one file */
        progress(d->dir, 0, 1, 0, s->height);
        snprintf(path, sizeof path, "%s/video.mp4", dirp);
        int r = fetch(s->url, s, path, &bytes, err, sizeof err, NULL);
        if (r == 0) { progress(d->dir, 1, 1, bytes, 0); ret = 0; }
        else if (r == -2) ret = -2;
        else snprintf(d->err, sizeof d->err, "%s", err);
        free(src);
        return ret;
    }

    /* HLS: master -> the variant (+ audio) -> rewritten local playlists */
    long st = 0;
    char *master = net_get2(s->url, s->referer, s->origin, &st, NULL, err, sizeof err);
    if (!master || st != 200) { snprintf(d->err, sizeof d->err, "playlist: %s", master ? "HTTP error" : err); free(master); free(src); return g_abort ? -2 : -1; }
    char vrel[2048], arel[2048];
    int height = s->height > 0 ? s->height : 0;
    char *vurl, *aurl = NULL;
    if (strstr(master, "#EXT-X-STREAM-INF")) {
        int h = 0;
        if (pick_variant(master, d->maxq, vrel, sizeof vrel, arel, sizeof arel, &h)) {
            snprintf(d->err, sizeof d->err, "no H.264 stream");
            free(master); free(src);
            return -1;
        }
        if (h) height = h;
        vurl = url_join(s->url, vrel);
        if (arel[0]) aurl = url_join(s->url, arel);
        free(master);
        master = NULL;
    } else vurl = strdup(s->url);

    dl_list_t list = { 0 };
    char *vtxt = master ? master : net_get2(vurl, s->referer, s->origin, &st, NULL, err, sizeof err);
    char *atxt = aurl ? net_get2(aurl, s->referer, s->origin, &st, NULL, err, sizeof err) : NULL;
    char *vloc = NULL, *aloc = NULL;
    if (!vtxt || (aurl && !atxt) || !strstr(vtxt, "#EXTINF")) {
        snprintf(d->err, sizeof d->err, "playlist: %s", err[0] ? err : "unexpected content");
        ret = g_abort ? -2 : -1;
        goto out;
    }
    vloc = dl_rewrite(vurl, vtxt, dirp, "v", &list);
    if (atxt) aloc = dl_rewrite(aurl, atxt, dirp, "a", &list);
    if (d->total && d->total != list.n) {   /* another stream than last time: start over */
        DIR *dd = opendir(dirp);
        if (dd) {
            struct dirent *e;
            while ((e = readdir(dd)))
                if ((e->d_name[0] == 'v' || e->d_name[0] == 'a') && strchr(e->d_name, '.')) {
                    snprintf(path, sizeof path, "%s/%s", dirp, e->d_name);
                    remove(path);
                }
            closedir(dd);
        }
    }
    {
        char ip[300];
        if (aloc) {
            snprintf(path, sizeof path, "%s/v.m3u8", dirp);
            snprintf(ip, sizeof ip, "%s/a.m3u8", dirp);
            if (write_text(path, vloc) || write_text(ip, aloc)) { snprintf(d->err, sizeof d->err, "cannot write to the SD card"); goto out; }
            char m[1024];
            snprintf(m, sizeof m,
                     "#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"a\",DEFAULT=YES,AUTOSELECT=YES,URI=\"file:%s/a.m3u8\"\n"
                     "#EXT-X-STREAM-INF:BANDWIDTH=1000000,AUDIO=\"a\"\nfile:%s/v.m3u8\n", dirp, dirp);
            snprintf(ip, sizeof ip, "%s/index.m3u8.tmp", dirp);
            if (write_text(ip, m)) { snprintf(d->err, sizeof d->err, "cannot write to the SD card"); goto out; }
        } else {
            snprintf(ip, sizeof ip, "%s/index.m3u8.tmp", dirp);
            if (write_text(ip, vloc)) { snprintf(d->err, sizeof d->err, "cannot write to the SD card"); goto out; }
        }
    }
    int done = 0;
    for (int i = 0; i < list.n; i++) {
        snprintf(path, sizeof path, "%s/%s", dirp, list.name[i]);
        long long sz = file_size(path);
        if (sz > 0) { done++; bytes += sz; }
    }
    progress(d->dir, done, list.n, bytes, height);
    d->total = list.n;
    {   /* the missing files, several at once (Settings: simultaneous downloads, power mode) */
        pool_t *pl = &g_pool;
        memset(pl, 0, sizeof *pl);
        pl->list = &list; pl->s = s; pl->dirp = dirp; pl->dir = d->dir;
        pl->done = done; pl->bytes = bytes;
        g_fail = 0;
        set_abort();
        int n = g_par < 1 ? 1 : g_par > 9 ? 9 : g_par;
        if (n > list.n - done) n = list.n - done > 0 ? list.n - done : 1;
        pool_run(n, g_eco);
        if (pl->failed) { snprintf(d->err, sizeof d->err, "%s", pl->err); g_fail = 0; set_abort(); goto out; }
        if (g_abort || pl->done < list.n) { ret = -2; goto out; }
        LOCK();
        dl_t *e = find_dir(d->dir);
        if (e) save_info(e);
        UNLOCK();
    }
    {   /* complete: the playlist the player opens appears only now */
        char tmp[320];
        snprintf(tmp, sizeof tmp, "%s/index.m3u8.tmp", dirp);
        snprintf(path, sizeof path, "%s/index.m3u8", dirp);
        remove(path);
        ret = rename(tmp, path) ? -1 : 0;
        if (ret) snprintf(d->err, sizeof d->err, "cannot write to the SD card");
    }
out:
    free(vtxt); free(atxt); free(vloc); free(aloc); free(vurl); free(aurl);
    dl_free_list(&list);
    free(src);
    return ret;
}

#ifdef __3DS__
static void worker(void *arg)
#else
static void *worker(void *arg)
#endif
{
    (void)arg;
    while (!g_quit) {
        if (g_pause) { nap(300); continue; }
#ifdef __3DS__
        {   /* no Wi-Fi (offline, or just woke up): wait instead of failing the queue */
            u32 ws = 0;
            if (R_FAILED(ACU_GetWifiStatus(&ws)) || !ws) { nap(2000); continue; }
        }
#endif
        dl_t job;
        int have = 0;
        LOCK();
        for (int i = 0; i < g_n; i++)
            if (g_dl[i].state == DL_QUEUED) {
                g_dl[i].state = DL_RUNNING;
                g_dl[i].err[0] = 0;
                job = g_dl[i];
                snprintf(g_cur, sizeof g_cur, "%s", job.dir);
                g_cur_removed = 0;
                g_stop = 0;
                set_abort();
                have = 1;
                save_info(&g_dl[i]);
                bump();
                break;
            }
        UNLOCK();
        if (!have) { nap(500); continue; }
        int r = run(&job);
        char dirp[256];
        LOCK();
        dl_t *d = find_dir(job.dir);
        if (g_cur_removed || !d) {
            dir_path(job.dir, dirp, sizeof dirp);
            rm_tree(dirp);
        } else {
            d->state = r == 0 ? DL_DONE : r == -2 ? DL_QUEUED : DL_FAILED;
            if (r == -1) snprintf(d->err, sizeof d->err, "%s", job.err);
            if (r == 0) d->err[0] = 0;
            save_info(d);
        }
        g_cur[0] = 0;
        g_cur_removed = 0;
        bump();
        UNLOCK();
        if (r == -2 && !g_quit) nap(300);
    }
#ifndef __3DS__
    return NULL;
#endif
}

/* ------------------------------------------------------------ the list */
static int cmp_added(const void *a, const void *b)
{
    const dl_t *x = a, *y = b;
    return x->added < y->added ? -1 : x->added > y->added;
}

void dl_init(void)
{
    if (g_started) return;
#ifdef __3DS__
    LightLock_Init(&g_lk);
#endif
    g_dl = calloc(DL_MAX, sizeof *g_dl);
    if (!g_dl) return;
    mkdir(DL_DIR, 0777);
    DIR *d = opendir(DL_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && g_n < DL_MAX) {
            if (e->d_name[0] == '.') continue;
            if (load_info(e->d_name, &g_dl[g_n])) g_n++;
        }
        closedir(d);
    }
    qsort(g_dl, g_n, sizeof *g_dl, cmp_added);
    g_quit = 0;
#ifdef __3DS__
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_th = threadCreate(worker, NULL, 128 * 1024, prio + 2, -2, false);
    g_started = g_th != NULL;
#else
    g_th_ok = !pthread_create(&g_th, NULL, worker, NULL);
    g_started = g_th_ok;
#endif
}

void dl_exit(void)
{
    if (!g_started) return;
    g_quit = 1;
    set_abort();
#ifdef __3DS__
    threadJoin(g_th, 5000000000ULL);
    threadFree(g_th);
#else
    pthread_join(g_th, NULL);
#endif
    g_started = 0;
}

void dl_yield(int on) { g_yield = on; }

void dl_config(int eco, int parallel)
{
    g_eco = eco;
    g_par = parallel < 1 ? 1 : parallel > 9 ? 9 : parallel;
}

void dl_pause(int on)
{
    g_pause = on;
    set_abort();
}

static void sanitize(char *s)
{
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '.' || *s == '-')) *s = '_';
}

static int same(const dl_t *d, const anime_t *a, const char *ep, const char *mode)
{
    if (strcmp(d->ep, ep) || strcmp(d->mode, mode)) return 0;
    if (d->al[0] && a->al[0]) return !strcmp(d->al, a->al);
    return d->id[0] && !strcmp(d->id, a->id);
}

int dl_add(const anime_t *a, const episode_t *e, const char *mode, int maxq)
{
    if (!g_dl) return -1;
    if (!a->id[0]) return -1;
    LOCK();
    for (int i = 0; i < g_n; i++)
        if (same(&g_dl[i], a, e->num, mode)) {
            int r = 1;
            if (g_dl[i].state == DL_FAILED) { g_dl[i].state = DL_QUEUED; g_dl[i].err[0] = 0; save_info(&g_dl[i]); bump(); r = 0; }
            UNLOCK();
            return r;
        }
    if (g_n >= DL_MAX) { UNLOCK(); return -2; }
    dl_t *d = &g_dl[g_n];
    memset(d, 0, sizeof *d);
    char key[40];
    snprintf(key, sizeof key, "%.24s", a->al[0] ? a->al : a->id);
    sanitize(key);
    char ep[16];
    snprintf(ep, sizeof ep, "%s", e->num);
    sanitize(ep);
    snprintf(d->dir, sizeof d->dir, "%s-%s-%s", key, mode, ep);
    snprintf(d->id, sizeof d->id, "%s", a->id);
    snprintf(d->al, sizeof d->al, "%s", a->al);
    snprintf(d->show, sizeof d->show, "%s", a->title);
    snprintf(d->cover, sizeof d->cover, "%s", a->cover);
    snprintf(d->ep, sizeof d->ep, "%s", e->num);
    snprintf(d->eptitle, sizeof d->eptitle, "%s", e->title);
    snprintf(d->mode, sizeof d->mode, "%s", mode);
    d->color = a->color;
    d->maxq = maxq;
    d->state = DL_QUEUED;
    d->added = (long long)time(NULL) * 1000 + g_n;   /* unique, in queue order */
    save_info(d);
    g_n++;
    bump();
    UNLOCK();
    return 0;
}

int dl_count(void) { return g_n; }
unsigned dl_version(void) { return g_ver; }

int dl_get(int i, dl_t *out)
{
    int ok = 0;
    LOCK();
    if (i >= 0 && i < g_n) { *out = g_dl[i]; ok = 1; }
    UNLOCK();
    return ok;
}

int dl_active(void)
{
    int n = 0;
    LOCK();
    for (int i = 0; i < g_n; i++) n += g_dl[i].state == DL_QUEUED || g_dl[i].state == DL_RUNNING;
    UNLOCK();
    return n;
}

int dl_find(const anime_t *a, const char *ep, const char *mode)
{
    int r = -1;
    LOCK();
    for (int i = 0; i < g_n && r < 0; i++) if (same(&g_dl[i], a, ep, mode)) r = i;
    UNLOCK();
    return r;
}

void dl_remove(int i)
{
    char p[256] = "";
    LOCK();
    if (i < 0 || i >= g_n) { UNLOCK(); return; }
    if (g_dl[i].state == DL_RUNNING && !strcmp(g_cur, g_dl[i].dir)) {   /* the worker deletes it once it stops */
        g_cur_removed = 1;
        g_stop = 1;
        set_abort();
    } else dir_path(g_dl[i].dir, p, sizeof p);
    memmove(&g_dl[i], &g_dl[i + 1], (g_n - i - 1) * sizeof *g_dl);
    g_n--;
    bump();
    UNLOCK();
    if (p[0]) rm_tree(p);
}

void dl_retry(int i)
{
    LOCK();
    if (i >= 0 && i < g_n && g_dl[i].state == DL_FAILED) {
        g_dl[i].state = DL_QUEUED;
        g_dl[i].err[0] = 0;
        save_info(&g_dl[i]);
        bump();
    }
    UNLOCK();
}

int dl_paths(int i, char *url, size_t ucap, char *subs, size_t scap)
{
    dl_t d;
    if (!dl_get(i, &d) || d.state != DL_DONE) return -1;
    char dirp[256], p[320];
    dir_path(d.dir, dirp, sizeof dirp);
    snprintf(p, sizeof p, "%s/index.m3u8", dirp);
    if (file_size(p) > 0) snprintf(url, ucap, "file:%s", p);
    else {
        snprintf(p, sizeof p, "%s/video.mp4", dirp);
        if (file_size(p) <= 0) return -1;
        snprintf(url, ucap, "file:%s", p);
    }
    snprintf(p, sizeof p, "%s/subs.vtt", dirp);
    if (file_size(p) > 0) snprintf(subs, scap, "%s", p);
    else subs[0] = 0;
    return 0;
}
