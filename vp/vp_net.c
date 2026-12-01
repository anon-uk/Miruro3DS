/*
 * Network streams for the player: libavformat's http/https protocol (pbnet.c in
 * our ffmpeg) calls these. Each open stream has a curl download thread that
 * fills a ring buffer using the shared host-matched CURLM connection pool and
 * adaptive poll timeouts; reads block until data arrives; seeks restart the
 * download with an HTTP Range request (or skip ahead if close).
 *
 * For HLS streams, media playlists passing through pbnet_read are parsed so
 * the next segment of each playlist (video / audio) is prefetched in the
 * background while the current segment plays, eliminating inter-segment gaps
 * and overlapping two TCP windows across high-latency links.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <curl/curl.h>
#include "pb.h"
#include "vp.h"

#define RING_MAX    (1024 * 1024)    /* 1 MiB max ring per stream */
#define RING_MIN    (16 * 1024)      /* 16 KiB min (playlists, AES keys) */
#define SKIP_MAX    (384 * 1024)     /* forward seeks shorter than this just read ahead */
#define M3U_MAX     (256 * 1024)     /* max media playlist size we sniff for prefetch */
#define PL_MAX      2                /* video + optional separate audio playlist */
#define PF_SLOTS    (PL_MAX + 1)     /* 1 prefetch per playlist + 1 ad-hoc URL (e.g. audio m3u8) */

typedef struct {
    char *url;
    Thread th;
    LightLock lock;
    CondVar cv;                   /* signalled on any state change */
    u8 *ring;
    size_t ring_cap, rpos, fill;
    int64_t pos;                  /* stream offset of ring read position */
    int64_t req_start;            /* offset the current request started at */
    int64_t size;                 /* total size or -1 */
    int64_t drop;                 /* bytes to throw away: a resumed request the server answered from the start */
    long status;
    volatile int stop, done, headers, ranged, awaiting;
    int err;
    char errbuf[CURL_ERROR_SIZE];
    /* HLS media playlist sniffing (for next-segment prefetch) */
    char *m3u;
    size_t m3u_len, m3u_cap;
    int m3u_state;                /* 0 unknown, 1 collecting, -1 not a media playlist */
} vstream;

typedef struct {
    char *base;
    char **urls;
    int n;
} pl_t;

typedef struct {
    vstream *s;
    int pl_idx;
    int seg_idx;
} pf_slot_t;

volatile int vp_net_abort;        /* set by the player to unblock everything */

int vp_net_interrupted(void)
{
    return vp_net_abort || vp_quit_req || aptShouldJumpToHome() || aptShouldClose();
}
char vp_referer[1024];
char vp_origin[256];
static s32 g_net_prio = 0x30;
vp_net_stats_t vp_net_stats;

static LightLock g_pf_lock;
static int g_pf_init;
static pl_t g_pl[PL_MAX];
static int g_pl_next;
static pf_slot_t g_pf[PF_SLOTS];

static void pf_start_slot(int slot, int pl_idx, int seg_idx, const char *url);

static void pf_ensure_init(void)
{
    if (!g_pf_init) {
        LightLock_Init(&g_pf_lock);
        g_pf_init = 1;
    }
}

void vp_net_set_priority(s32 prio) { g_net_prio = prio; }

/* ------------------------------------------------------------------ HLS playlist / prefetch */
static char *net_url_join(const char *base, const char *rel)
{
    char *out;
    if (strstr(rel, "://")) return strdup(rel);
    const char *sch = strstr(base, "://");
    if (!sch) return strdup(rel);
    if (rel[0] == '/' && rel[1] == '/') {
        size_t n = (size_t)(sch - base + 1);
        out = malloc(n + strlen(rel) + 1);
        if (!out) return NULL;
        memcpy(out, base, n); strcpy(out + n, rel);
        return out;
    }
    const char *host_end = sch + 3 + strcspn(sch + 3, "/?#");
    if (rel[0] == '/') {
        size_t n = (size_t)(host_end - base);
        out = malloc(n + strlen(rel) + 1);
        if (!out) return NULL;
        memcpy(out, base, n); strcpy(out + n, rel);
        return out;
    }
    const char *q = base + strcspn(base, "?#");
    const char *slash = q;
    while (slash > host_end && slash[-1] != '/') slash--;
    size_t n = slash > host_end ? (size_t)(slash - base) : (size_t)(host_end - base);
    out = malloc(n + 1 + strlen(rel) + 1);
    if (!out) return NULL;
    memcpy(out, base, n);
    if (slash <= host_end) out[n++] = '/';
    strcpy(out + n, rel);
    return out;
}

static void pl_free_data(pl_t *pl)
{
    free(pl->base);
    for (int i = 0; i < pl->n; i++) free(pl->urls[i]);
    free(pl->urls);
    memset(pl, 0, sizeof *pl);
}

static void pl_register(const char *base, const char *text)
{
    if (!base || !text || !strstr(text, "#EXTINF") || strstr(text, "#EXT-X-BYTERANGE")) return;
    int cap = 128, n = 0;
    char **urls = malloc((size_t)cap * sizeof *urls);
    if (!urls) return;
    const char *p = text;
    while (*p) {
        const char *start = p;
        const char *e = p + strcspn(p, "\n");
        size_t L = (size_t)(e - p);
        while (L && (start[L - 1] == '\r' || start[L - 1] == ' ')) L--;
        p = *e ? e + 1 : e;
        if (!L || start[0] == '#') continue;
        char line[2048];
        if (L >= sizeof line) continue;
        memcpy(line, start, L);
        line[L] = 0;
        char *abs = net_url_join(base, line);
        if (!abs) break;
        if (n == cap) {
            cap *= 2;
            char **nu = realloc(urls, (size_t)cap * sizeof *urls);
            if (!nu) { free(abs); break; }
            urls = nu;
        }
        urls[n++] = abs;
    }
    if (n < 2) {
        for (int i = 0; i < n; i++) free(urls[i]);
        free(urls);
        return;
    }
    char *bdup = strdup(base);
    if (!bdup) {
        for (int i = 0; i < n; i++) free(urls[i]);
        free(urls);
        return;
    }
    pf_ensure_init();
    pl_t old = { 0 };
    LightLock_Lock(&g_pf_lock);
    int slot = -1;
    for (int i = 0; i < PL_MAX; i++)
        if (g_pl[i].base && !strcmp(g_pl[i].base, base)) { slot = i; break; }
    if (slot < 0) {
        for (int i = 0; i < PL_MAX; i++) if (!g_pl[i].base) { slot = i; break; }
    }
    if (slot < 0) slot = g_pl_next++ % PL_MAX;
    old = g_pl[slot];
    int first_reg = (old.n == 0);
    char *seg0 = (first_reg && !g_pf[slot].s && !vp_net_abort) ? strdup(urls[0]) : NULL;
    g_pl[slot].base = bdup;
    g_pl[slot].urls = urls;
    g_pl[slot].n = n;
    LightLock_Unlock(&g_pf_lock);
    pl_free_data(&old);
    if (vp_debug) vp_log("net: indexed %d HLS segments for prefetch", n);
    if (seg0) {
        pf_start_slot(slot, slot, 0, seg0);
        free(seg0);
    }
}

/* ------------------------------------------------------------------ ring & curl callbacks */
/* lock held: lazily allocate ring sized to the resource (16 KiB .. 1 MiB) */
static int ring_ensure(vstream *s, size_t want)
{
    if (s->ring) return 1;
    if (want < RING_MIN) want = RING_MIN;
    if (want > RING_MAX) want = RING_MAX;
    s->ring = malloc(want);
    if (!s->ring && want > 256 * 1024) { want = 256 * 1024; s->ring = malloc(want); }
    if (!s->ring) return 0;
    s->ring_cap = want;
    return 1;
}

static size_t on_write(char *d, size_t sz, size_t n, void *u)
{
    vstream *s = u;
    size_t total = sz * n, done = 0;
    s->awaiting = 0;

    /* sniff small HLS media playlists (on_write runs only on dl_thread) */
    if (s->req_start == 0 && total > 0 && s->m3u_state >= 0) {
        if (s->m3u_state == 0)
            s->m3u_state = (total >= 7 && !memcmp(d, "#EXTM3U", 7)) ? 1 : -1;
        if (s->m3u_state == 1) {
            if (s->m3u_len + total <= M3U_MAX) {
                if (s->m3u_len + total + 1 > s->m3u_cap) {
                    size_t nc = s->m3u_cap ? s->m3u_cap * 2 : 16384;
                    while (s->m3u_len + total + 1 > nc) nc *= 2;
                    if (nc > M3U_MAX + 1) nc = M3U_MAX + 1;
                    char *np = realloc(s->m3u, nc);
                    if (np) { s->m3u = np; s->m3u_cap = nc; }
                    else { free(s->m3u); s->m3u = NULL; s->m3u_len = s->m3u_cap = 0; s->m3u_state = -1; }
                }
                if (s->m3u) {
                    memcpy(s->m3u + s->m3u_len, d, total);
                    s->m3u_len += total;
                    s->m3u[s->m3u_len] = 0;
                }
            } else {
                free(s->m3u); s->m3u = NULL; s->m3u_len = s->m3u_cap = 0; s->m3u_state = -1;
            }
        }
    }

    LightLock_Lock(&s->lock);
    if (!ring_ensure(s, RING_MAX)) { LightLock_Unlock(&s->lock); return 0; }
    while (done < total) {
        if (s->drop > 0) {
            size_t k = (size_t)s->drop < total - done ? (size_t)s->drop : total - done;
            s->drop -= k; done += k;
            continue;
        }
        while (s->fill == s->ring_cap && !s->stop && !vp_net_abort)
            CondVar_WaitTimeout(&s->cv, &s->lock, 100 * 1000000LL);
        if (s->stop || vp_net_abort) { LightLock_Unlock(&s->lock); return 0; }
        size_t wpos = (s->rpos + s->fill) % s->ring_cap;
        size_t room = s->ring_cap - s->fill;
        size_t chunk = s->ring_cap - wpos;
        if (chunk > room) chunk = room;
        if (chunk > total - done) chunk = total - done;
        memcpy(s->ring + wpos, d + done, chunk);
        s->fill += chunk;
        done += chunk;
        vp_net_stats.bytes += chunk;
        CondVar_Broadcast(&s->cv);
    }
    LightLock_Unlock(&s->lock);
    return total;
}

static size_t on_header(char *d, size_t sz, size_t n, void *u)
{
    vstream *s = u;
    size_t len = sz * n;
    LightLock_Lock(&s->lock);
    if (len > 5 && !strncmp(d, "HTTP/", 5)) {
        const char *sp = memchr(d, ' ', len);
        s->status = sp ? strtol(sp + 1, NULL, 10) : 0;
        s->size = -1;
        s->ranged = 0;
    } else if (len > 15 && !strncasecmp(d, "Content-Range:", 14)) {
        const char *sl = memchr(d, '/', len);
        if (sl && sl[1] != '*') s->size = strtoll(sl + 1, NULL, 10);
        s->ranged = 1;
    } else if (len > 15 && !strncasecmp(d, "Content-Length:", 15) && s->status == 200) {
        s->size = s->req_start + strtoll(d + 15, NULL, 10);
    } else if (len <= 2 && s->status >= 200 && s->status < 300) {
        /* end of the final header block */
        if (s->status == 200 && s->req_start > 0 && !s->ranged) {
            /* the server ignored the Range header: skip what was already read */
            s->drop = s->req_start;
            if (s->size >= 0) s->size -= s->req_start;
        }
        if (s->size >= 0) {
            int64_t rem = s->size - s->req_start;
            ring_ensure(s, rem > 0 ? (size_t)rem : RING_MIN);
        }
        s->awaiting = 0;
        s->headers = 1;
        CondVar_Broadcast(&s->cv);
    }
    LightLock_Unlock(&s->lock);
    return len;
}

static int on_xfer(void *u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
    vstream *s = u;
    return s->stop || vp_net_abort;
}

static void dl_thread(void *arg)
{
    vstream *s = arg;
    void *conn = pb_conn_acquire(s->url);
    CURL *e = pb_conn_easy(conn);
    if (!e) {
        LightLock_Lock(&s->lock);
        s->err = CURLE_FAILED_INIT;
        snprintf(s->errbuf, sizeof s->errbuf, "curl init failed");
        s->done = 1;
        s->headers = 1;
        CondVar_Broadcast(&s->cv);
        LightLock_Unlock(&s->lock);
        return;
    }
    curl_easy_setopt(e, CURLOPT_BUFFERSIZE, 131072L);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_write);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, s);
    pb_conn_headers(conn, on_header, s);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, on_xfer);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, s);
    struct curl_slist *hl = NULL;
    char line[1100];
    if (vp_referer[0]) {
        snprintf(line, sizeof line, "Referer: %s", vp_referer);
        hl = curl_slist_append(hl, line);
    }
    if (vp_origin[0]) {
        snprintf(line, sizeof line, "Origin: %s", vp_origin);
        hl = curl_slist_append(hl, line);
    }
    hl = curl_slist_append(hl, "Accept: */*");
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    if (s->req_start > 0) {
        char r[48];
        snprintf(r, sizeof r, "%lld-", (long long)s->req_start);
        curl_easy_setopt(e, CURLOPT_RANGE, r);
    }
    CURLcode rc = (CURLcode)pb_conn_perform(conn, s->url, s->errbuf, &s->awaiting, &s->stop, &vp_net_abort);
    long code = 0;
    if (rc != CURLE_REMOTE_ACCESS_DENIED) curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &code);
    char *pl_base = NULL, *pl_txt = NULL;
    if (rc == CURLE_OK && code >= 200 && code < 300 && s->m3u_state == 1 && s->m3u) {
        char *eff = NULL;
        curl_easy_getinfo(e, CURLINFO_EFFECTIVE_URL, &eff);
        pl_base = strdup(eff && eff[0] ? eff : s->url);
        pl_txt = s->m3u;
        s->m3u = NULL;
        s->m3u_len = s->m3u_cap = 0;
    } else {
        free(s->m3u);
        s->m3u = NULL;
        s->m3u_len = s->m3u_cap = 0;
    }
    /* return the warm keep-alive socket before pl_register starts prefetching segment 0 */
    pb_conn_release(conn, s->url, !s->stop && !vp_net_abort && rc == CURLE_OK && code < 400);
    curl_slist_free_all(hl);
    if (pl_base && pl_txt) pl_register(pl_base, pl_txt);
    free(pl_base);
    free(pl_txt);
    LightLock_Lock(&s->lock);
    if (!s->stop) {
        if (rc != CURLE_OK) s->err = (int)rc;
        else if (code >= 400) s->err = (int)code;
        if (s->err && !s->errbuf[0]) snprintf(s->errbuf, sizeof s->errbuf, "HTTP %ld", code);
    }
    if (code) s->status = code;
    s->done = 1;
    s->headers = 1;
    CondVar_Broadcast(&s->cv);
    LightLock_Unlock(&s->lock);
}

static vstream *vstream_new(const char *url)
{
    vstream *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->url = strdup(url);
    if (!s->url) { free(s); return NULL; }
    s->size = -1;
    LightLock_Init(&s->lock);
    CondVar_Init(&s->cv);
    return s;
}

static int start_request(vstream *s, int64_t off)
{
    s->rpos = s->fill = 0;
    s->pos = s->req_start = off;
    s->stop = s->done = s->headers = s->err = 0;
    s->drop = 0; s->ranged = 0; s->awaiting = 1;
    s->status = 0;
    s->errbuf[0] = 0;
    free(s->m3u); s->m3u = NULL; s->m3u_len = s->m3u_cap = 0;
    s->m3u_state = off == 0 ? 0 : -1;
    s->th = threadCreate(dl_thread, s, 64 * 1024, g_net_prio, -2, false);
    return s->th ? 0 : -1;
}

static void stop_request(vstream *s)
{
    if (!s->th) return;
    LightLock_Lock(&s->lock);
    s->stop = 1;
    CondVar_Broadcast(&s->cv);
    LightLock_Unlock(&s->lock);
    threadJoin(s->th, U64_MAX);
    threadFree(s->th);
    s->th = NULL;
}

static void vstream_destroy(vstream *s)
{
    if (!s) return;
    stop_request(s);
    free(s->ring);
    free(s->url);
    free(s->m3u);
    free(s);
}

/* wait for the response headers; 0 on success */
static int wait_headers(vstream *s)
{
    LightLock_Lock(&s->lock);
    while (!s->headers && !vp_net_interrupted())
        CondVar_WaitTimeout(&s->cv, &s->lock, 100 * 1000000LL);
    int st = s->status, err = s->err;
    LightLock_Unlock(&s->lock);
    if (vp_net_interrupted()) return -1;
    if (err || st >= 400 || st == 0) return -5;
    return 0;
}

/* take a prefetched stream for url if one is already running/ready */
static vstream *pf_take(const char *url)
{
    pf_ensure_init();
    vstream *s = NULL;
    LightLock_Lock(&g_pf_lock);
    for (int i = 0; i < PF_SLOTS; i++)
        if (g_pf[i].s && !strcmp(g_pf[i].s->url, url)) {
            s = g_pf[i].s;
            g_pf[i].s = NULL;
            break;
        }
    LightLock_Unlock(&g_pf_lock);
    return s;
}

static void pf_start_slot(int slot, int pl_idx, int seg_idx, const char *url)
{
    if (!url || !url[0] || vp_net_abort || slot < 0 || slot >= PF_SLOTS) return;
    pf_ensure_init();
    vstream *ns = vstream_new(url);
    if (!ns) return;
    if (start_request(ns, 0)) { vstream_destroy(ns); return; }

    vstream *old = NULL;
    LightLock_Lock(&g_pf_lock);
    if (!vp_net_abort) {
        if (!g_pf[slot].s) {
            g_pf[slot].s = ns;
            g_pf[slot].pl_idx = pl_idx;
            g_pf[slot].seg_idx = seg_idx;
            ns = NULL;
        } else if (slot >= PL_MAX) {
            old = g_pf[slot].s;
            g_pf[slot].s = ns;
            g_pf[slot].pl_idx = pl_idx;
            g_pf[slot].seg_idx = seg_idx;
            ns = NULL;
        }
    }
    LightLock_Unlock(&g_pf_lock);
    if (old) vstream_destroy(old);
    if (ns) vstream_destroy(ns);
}

void vp_net_prefetch_url(const char *url)
{
    pf_start_slot(PL_MAX, -1, -1, url);
}

/* if url is segment k of a known HLS media playlist, start prefetching segment k + 1 */
static void pf_kick(const char *url)
{
    if (vp_net_abort) return;
    pf_ensure_init();
    char *next_url = NULL;
    int pl_idx = -1, seg_idx = -1;
    vstream *stale = NULL;

    LightLock_Lock(&g_pf_lock);
    for (int p = 0; p < PL_MAX && pl_idx < 0; p++) {
        for (int i = 0; i < g_pl[p].n; i++) {
            if (!strcmp(g_pl[p].urls[i], url)) {
                pl_idx = p;
                seg_idx = i + 1;
                break;
            }
        }
    }
    if (pl_idx >= 0) {
        if (seg_idx < g_pl[pl_idx].n) {
            const char *nu = g_pl[pl_idx].urls[seg_idx];
            if (!g_pf[pl_idx].s || strcmp(g_pf[pl_idx].s->url, nu)) {
                stale = g_pf[pl_idx].s;
                g_pf[pl_idx].s = NULL;
                next_url = strdup(nu);
            }
        } else {
            stale = g_pf[pl_idx].s;
            g_pf[pl_idx].s = NULL;
        }
    }
    LightLock_Unlock(&g_pf_lock);

    if (stale) vstream_destroy(stale);
    if (!next_url) return;
    pf_start_slot(pl_idx, pl_idx, seg_idx, next_url);
    free(next_url);
}

void vp_net_cancel_prefetch(void)
{
    pf_ensure_init();
    vstream *old[PF_SLOTS] = { 0 };
    LightLock_Lock(&g_pf_lock);
    for (int i = 0; i < PF_SLOTS; i++) { old[i] = g_pf[i].s; g_pf[i].s = NULL; }
    LightLock_Unlock(&g_pf_lock);
    for (int i = 0; i < PF_SLOTS; i++) if (old[i]) vstream_destroy(old[i]);
}

void vp_net_reset(void)
{
    vp_net_cancel_prefetch();
    pf_ensure_init();
    pl_t old[PL_MAX] = { 0 };
    LightLock_Lock(&g_pf_lock);
    for (int i = 0; i < PL_MAX; i++) { old[i] = g_pl[i]; memset(&g_pl[i], 0, sizeof g_pl[i]); }
    g_pl_next = 0;
    LightLock_Unlock(&g_pf_lock);
    for (int i = 0; i < PL_MAX; i++) pl_free_data(&old[i]);
}

static int request_rejected(const vstream *s)
{
    return s->err == CURLE_REMOTE_ACCESS_DENIED || s->err == CURLE_URL_MALFORMAT ||
           s->err == CURLE_UNSUPPORTED_PROTOCOL;
}

/* Wait for Wi-Fi after connection failures. Rejected requests and HTTP errors are final. */
static int net_down(const vstream *s)
{
    return s->err > 0 && s->err < 400 && s->status < 400 && !request_rejected(s);
}

/* wait up to `ms` unless the player aborts; 0 = aborted */
static int net_pause(int ms)
{
    for (int i = 0; i < ms / 100; i++) {
        if (vp_net_interrupted()) return 0;
        svcSleepThread(100 * 1000000LL);
    }
    return !vp_net_interrupted();
}
#define NET_RETRY_S 120           /* how long a lost connection is waited for before giving up */

int pbnet_open(const char *url, void **handle, int64_t *size)
{
    if (vp_net_interrupted()) return -5;
    vp_net_stats.opens++;
    vstream *pf = pf_take(url);
    if (pf) {
        if (!wait_headers(pf)) {
            if (vp_debug) vp_log("net open (prefetched) %.160s -> HTTP %ld, %lld bytes", url, pf->status, (long long)pf->size);
            *size = pf->size;
            *handle = pf;
            pf_kick(url);
            return 0;
        }
        int rejected = vp_net_interrupted() || request_rejected(pf);
        vstream_destroy(pf);
        if (rejected) return -5;
    }

    vstream *s = vstream_new(url);
    if (!s) return -12;
    int ok = !start_request(s, 0) && !wait_headers(s);
    /* no connection (Wi-Fi dropped for a moment): keep trying instead of failing - ffmpeg would
     * skip the segment after a few failures, and after a longer outage end the stream */
    for (int t = 0; !ok && net_down(s) && t < NET_RETRY_S; t++) {
        if (t == 0) vp_log("no connection (%s) - waiting for the network", s->errbuf);
        stop_request(s);
        if (!net_pause(1000)) break;
        ok = !start_request(s, 0) && !wait_headers(s);
        if (ok) vp_log("connection back after %d s", t + 1);
    }
    if (!ok) {
        vp_log("open failed: %.200s (%ld %s)", url, s->status, s->errbuf);
        vstream_destroy(s);
        return -5;
    }
    if (vp_debug) vp_log("net open %.160s -> HTTP %ld, %lld bytes", url, s->status, (long long)s->size);
    *size = s->size;
    *handle = s;
    pf_kick(url);
    return 0;
}

int pbnet_read(void *h, unsigned char *buf, int n)
{
    vstream *s = h;
    LightLock_Lock(&s->lock);
    for (int t = 0;; t++) {
        while (!s->fill && !s->done && !vp_net_interrupted()) {
            vp_net_stats.waiting = 1;
            CondVar_WaitTimeout(&s->cv, &s->lock, 100 * 1000000LL);
        }
        vp_net_stats.waiting = 0;
        if (vp_net_interrupted() || s->fill || !net_down(s) || t >= NET_RETRY_S) break;
        /* the connection broke in the middle of a download: continue from where it stopped */
        LightLock_Unlock(&s->lock);
        if (t == 0) vp_log("download interrupted at %lld (%s) - resuming", (long long)s->pos, s->errbuf);
        stop_request(s);
        int go = net_pause(1000);
        if (go) start_request(s, s->pos);
        LightLock_Lock(&s->lock);
        if (!go) break;
    }
    if (vp_net_interrupted()) { LightLock_Unlock(&s->lock); return -0x54495845; /* AVERROR_EXIT */ }
    if (!s->fill) {
        int err = s->err;
        LightLock_Unlock(&s->lock);
        return err ? -5 : 0;
    }
    size_t take = (size_t)n < s->fill ? (size_t)n : s->fill;
    size_t first = s->ring_cap - s->rpos;
    if (first > take) first = take;
    memcpy(buf, s->ring + s->rpos, first);
    if (take > first) memcpy(buf + first, s->ring, take - first);
    s->rpos = (s->rpos + take) % s->ring_cap;
    s->fill -= take;
    s->pos += take;
    CondVar_Broadcast(&s->cv);
    LightLock_Unlock(&s->lock);
    return (int)take;
}

int64_t pbnet_seek(void *h, int64_t pos)
{
    vstream *s = h;
    if (pos == s->pos) return pos;
    if (pos > s->pos && pos - s->pos <= SKIP_MAX) {
        unsigned char tmp[4096];
        while (s->pos < pos) {
            int want = pos - s->pos > (int64_t)sizeof tmp ? (int)sizeof tmp : (int)(pos - s->pos);
            if (pbnet_read(s, tmp, want) <= 0) break;
        }
        if (s->pos == pos) return pos;
    }
    stop_request(s);
    if (s->size >= 0 && pos >= s->size) {
        s->rpos = s->fill = 0;
        s->pos = pos;
        s->done = 1;
        return pos;
    }
    vp_net_stats.seeks++;
    if (start_request(s, pos) || wait_headers(s)) return -5;
    if (pos > 0 && s->status == 200) {
        vp_log("server does not support seeking: %.200s", s->url);
        return -38;   /* AVERROR(ENOSYS) */
    }
    return pos;
}

void pbnet_close(void *h)
{
    vstream_destroy((vstream *)h);
}

/* fetch a small text resource completely (playlists) */
char *vp_fetch_text(const char *url, long *status)
{
    void *h;
    int64_t size;
    *status = 0;
    if (pbnet_open(url, &h, &size) < 0) return NULL;
    vstream *s = h;
    size_t cap = 65536, n = 0;
    char *out = malloc(cap);
    for (;;) {
        if (n + 4096 + 1 > cap) { cap *= 2; out = realloc(out, cap); }
        int r = pbnet_read(h, (unsigned char *)out + n, 4096);
        if (r <= 0) break;
        n += r;
        if (n > 4 * 1024 * 1024) break;
    }
    out[n] = 0;
    *status = s->status;
    pbnet_close(h);
    return out;
}
