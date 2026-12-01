/*
 * HTTP(S) for Miruro3DS: libcurl with a shared DNS/TLS-session/cookie cache
 * and a thread-safe pool of per-handle CURLM connection caches.
 * On the 3DS:
 *  - curl's mbedtls backend would re-parse the CA file for every connection
 *    (seconds each), so the CA chain is parsed once and injected.
 *  - soc:U defaults to an 8 KiB TCP receive buffer without window scaling,
 *    capping throughput; raising SO_RCVBUF to 48 KiB (< 64 KiB) lifts that.
 *  - soc:U poll() does not wake on POLLOUT when a non-blocking connect()
 *    finishes, so curl_easy_perform()'s 1 s poll timeout stalls every new
 *    connection by a second; pb_conn_perform() polls every 10 ms until a
 *    response starts arriving.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <curl/curl.h>
#include "net.h"
#include "pb.h"

#ifdef __3DS__
#include <3ds.h>
#include <sys/socket.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
static mbedtls_x509_crt g_cacert;
static int g_cacert_ok;
static LightLock g_locks[CURL_LOCK_DATA_LAST];
static LightLock g_pool_lk;
#define PLOCK()   LightLock_Lock(&g_pool_lk)
#define PUNLOCK() LightLock_Unlock(&g_pool_lk)
/* mbedtls 2.28 defaults to secp521r1/secp384r1 first and x25519 12th; on the 3DS's
 * 32-bit ARM11 (software bignum math), X25519 and P-256 cut handshake CPU time 3x-10x. */
static const mbedtls_ecp_group_id g_curves[] = {
    MBEDTLS_ECP_DP_CURVE25519,
    MBEDTLS_ECP_DP_SECP256R1,
    MBEDTLS_ECP_DP_SECP384R1,
    MBEDTLS_ECP_DP_NONE,
};
static CURLcode sslctx_cb(CURL *curl, void *sslctx, void *parm)
{
    if (g_cacert_ok) mbedtls_ssl_conf_ca_chain((mbedtls_ssl_config *)sslctx, &g_cacert, NULL);
    mbedtls_ssl_conf_curves((mbedtls_ssl_config *)sslctx, g_curves);
    return CURLE_OK;
}
static void lk(CURL *h, curl_lock_data d, curl_lock_access a, void *u) { LightLock_Lock(&g_locks[d]); }
static void ulk(CURL *h, curl_lock_data d, void *u) { LightLock_Unlock(&g_locks[d]); }
#else
#include <pthread.h>
static pthread_mutex_t g_locks[CURL_LOCK_DATA_LAST];
static pthread_mutex_t g_pool_lk = PTHREAD_MUTEX_INITIALIZER;
#define PLOCK()   pthread_mutex_lock(&g_pool_lk)
#define PUNLOCK() pthread_mutex_unlock(&g_pool_lk)
static void lk(CURL *h, curl_lock_data d, curl_lock_access a, void *u) { pthread_mutex_lock(&g_locks[d]); }
static void ulk(CURL *h, curl_lock_data d, void *u) { pthread_mutex_unlock(&g_locks[d]); }
#endif

/* same desktop UA ani-cli sends; the site serves the full markup to it */
#define UA "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"

#define SAVE_BUF (256 * 1024)   /* the SD card is much faster with large writes */
#define CONN_POOL_MAX 8         /* idle reusable handles kept across requests/segments */

typedef struct {
    CURLM *m;
    CURL *e;
    char host[128];             /* "scheme://host[:port]" last used on this handle */
    char *fbuf;                 /* persistent stdio buffer for net_save reuse handles */
    size_t (*header)(char *, size_t, size_t, void *);
    void *header_data;
    CURLcode filter_error;
    int saw_location;
} pb_conn_t;

static pb_conn_t *g_pool[CONN_POOL_MAX];
static int g_pool_n;
static CURLSH *g_share;
static void nolog(const char *fmt, ...) { (void)fmt; }
void (*net_log)(const char *fmt, ...) = nolog;

/* Sorted little-endian domain hashes, linked read-only from 3ds/net-blocklist.S. */
extern const uint64_t net_blocklist[];
extern const uint32_t net_blocklist_count;

static int domain_blocked(const char *host)
{
    size_t len = strlen(host);
    if (len && host[len - 1] == '.') len--;
    const char *end = host + len;
    for (const char *label = host; label < end;) {
        uint64_t hash = UINT64_C(14695981039346656037);
        const char *dot = NULL;
        for (const char *p = label; p < end; p++) {
            unsigned char ch = *p;
            if (!dot && ch == '.') dot = p;
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            hash = (hash ^ ch) * UINT64_C(1099511628211);
        }
        if (!dot) break;
        size_t lo = 0, hi = net_blocklist_count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            uint64_t entry = net_blocklist[mid];
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            entry = __builtin_bswap64(entry);
#endif
            if (entry == hash) return 1;
            if (entry < hash) lo = mid + 1;
            else hi = mid;
        }
        label = dot + 1;
    }
    return 0;
}

static CURLcode check_url(const char *url, const char *base)
{
    CURLU *parsed = curl_url();
    if (!parsed) return CURLE_OUT_OF_MEMORY;
    char *scheme = NULL, *host = NULL;
    CURLcode result = CURLE_URL_MALFORMAT;
    unsigned int flags = base ? CURLU_URLENCODE | CURLU_ALLOW_SPACE : 0;
    if ((!base || !curl_url_set(parsed, CURLUPART_URL, base, 0)) &&
        !curl_url_set(parsed, CURLUPART_URL, url, flags) &&
        !curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0)) {
        if (strcmp(scheme, "http") && strcmp(scheme, "https")) result = CURLE_UNSUPPORTED_PROTOCOL;
        else if (!curl_url_get(parsed, CURLUPART_HOST, &host, CURLU_PUNYCODE)) {
            if (domain_blocked(host)) {
                net_log("[net] blocked host: %s\n", host);
                result = CURLE_REMOTE_ACCESS_DENIED;
            } else result = CURLE_OK;
        }
    }
    curl_free(scheme);
    curl_free(host);
    curl_url_cleanup(parsed);
    return result;
}

static size_t filter_header(char *data, size_t size, size_t n, void *arg)
{
    pb_conn_t *c = arg;
    size_t len = size * n;
    if (len >= 5 && !memcmp(data, "HTTP/", 5)) c->saw_location = 0;
    if (!c->saw_location && len > 9 && !strncasecmp(data, "Location:", 9)) {
        long status = 0;
        curl_easy_getinfo(c->e, CURLINFO_RESPONSE_CODE, &status);
        if (status >= 300 && status < 400) {
            const char *start = data + 9, *end = data + len;
            while (start < end && (*start == ' ' || *start == '\t')) start++;
            while (end > start && strchr(" \t\r\n", end[-1])) end--;
            if (start < end) {
                char *location = strndup(start, (size_t)(end - start));
                char *base = NULL;
                c->saw_location = 1;
                curl_easy_getinfo(c->e, CURLINFO_EFFECTIVE_URL, &base);
                c->filter_error = location ? check_url(location, base) : CURLE_OUT_OF_MEMORY;
                free(location);
                /* libcurl follows Location after delivering the headers. */
                if (c->filter_error != CURLE_OK) return 0;
            }
        }
    }
    return c->header ? c->header(data, size, n, c->header_data) : len;
}

static void url_host(const char *url, char *out, size_t cap)
{
    out[0] = 0;
    if (!url) return;
    const char *sch = strstr(url, "://");
    if (!sch) return;
    const char *end = sch + 3 + strcspn(sch + 3, "/?#");
    size_t n = (size_t)(end - url);
    if (n >= cap) n = cap - 1;
    memcpy(out, url, n);
    out[n] = 0;
}

static int sockopt_cb(void *u, curl_socket_t fd, curlsocktype purpose)
{
    if (purpose == CURLSOCKTYPE_IPCXN) {
        if (u) *(volatile int *)u = 1;
#ifdef __3DS__
        /* 3DS soc:U defaults to 8 KiB SO_RCVBUF and does not scale the 16-bit TCP window
         * (>= 64 KiB overflows it and stalls). 48 KiB stays below 64 KiB and multiplies speed. */
        int sz = 48 * 1024;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz) < 0) {
            sz = 32 * 1024;
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
        }
#else
        (void)fd;
#endif
    }
    return CURL_SOCKOPT_OK;
}

static pb_conn_t *conn_new(void)
{
    pb_conn_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->m = curl_multi_init();
    c->e = curl_easy_init();
    if (!c->m || !c->e) {
        if (c->e) curl_easy_cleanup(c->e);
        if (c->m) curl_multi_cleanup(c->m);
        free(c);
        return NULL;
    }
    curl_multi_setopt(c->m, CURLMOPT_MAXCONNECTS, 4L);
    return c;
}

static void conn_free(pb_conn_t *c)
{
    if (!c) return;
    if (c->e) curl_easy_cleanup(c->e);
    if (c->m) curl_multi_cleanup(c->m);
    free(c->fbuf);
    free(c);
}

int net_init(const char *ca_bundle)
{
#ifdef __3DS__
    mbedtls_x509_crt_init(&g_cacert);
    if (ca_bundle) {
        int r = mbedtls_x509_crt_parse_file(&g_cacert, ca_bundle);
        g_cacert_ok = r >= 0;
        if (r != 0) net_log("[tls] CA bundle: %d (%s)\n", r, g_cacert_ok ? "partly ok" : "FAILED");
    }
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) LightLock_Init(&g_locks[i]);
    LightLock_Init(&g_pool_lk);
#else
    (void)ca_bundle;
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_init(&g_locks[i], NULL);
#endif
    if (curl_global_init(CURL_GLOBAL_DEFAULT)) return -1;
    g_share = curl_share_init();
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    /* CURL_LOCK_DATA_CONNECT is intentionally NOT shared: libcurl does not support
     * sharing a connection cache across concurrent threads. Each pb_conn_t keeps its
     * own CURLM connection cache instead. */
    curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, lk);
    curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, ulk);
    return 0;
}

void net_exit(void)
{
    PLOCK();
    pb_conn_t *old[CONN_POOL_MAX];
    int n = g_pool_n;
    memcpy(old, g_pool, (size_t)n * sizeof *old);
    g_pool_n = 0;
    PUNLOCK();
    for (int i = 0; i < n; i++) conn_free(old[i]);
    if (g_share) curl_share_cleanup(g_share);
    g_share = NULL;
    curl_global_cleanup();
}

static void conn_prepare(pb_conn_t *c)
{
    CURL *e = c->e;
    c->header = NULL;
    c->header_data = NULL;
    curl_easy_setopt(e, CURLOPT_SHARE, g_share);
    curl_easy_setopt(e, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(e, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(e, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, filter_header);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, c);
    curl_easy_setopt(e, CURLOPT_USERAGENT, UA);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(e, CURLOPT_DNS_CACHE_TIMEOUT, 1800L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_SOCKOPTFUNCTION, sockopt_cb);
    curl_easy_setopt(e, CURLOPT_SOCKOPTDATA, NULL);
#ifdef __3DS__
    curl_easy_setopt(e, CURLOPT_CAINFO, NULL);
    curl_easy_setopt(e, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(e, CURLOPT_SSL_CTX_FUNCTION, sslctx_cb);
    curl_easy_setopt(e, CURLOPT_BUFFERSIZE, 65536L);
#endif
}

void *pb_conn_acquire(const char *url)
{
    char host[128];
    url_host(url, host, sizeof host);
    pb_conn_t *c = NULL;
    PLOCK();
    if (host[0]) {
        /* prefer the most recently used handle for the same host (warm keep-alive) */
        for (int i = g_pool_n - 1; i >= 0; i--)
            if (!strcmp(g_pool[i]->host, host)) {
                c = g_pool[i];
                memmove(&g_pool[i], &g_pool[i + 1], (size_t)(g_pool_n - i - 1) * sizeof *g_pool);
                g_pool_n--;
                break;
            }
    }
    if (!c && g_pool_n >= CONN_POOL_MAX) {
        c = g_pool[0];
        memmove(&g_pool[0], &g_pool[1], (size_t)(g_pool_n - 1) * sizeof *g_pool);
        g_pool_n--;
    }
    PUNLOCK();
    if (!c) c = conn_new();
    else curl_easy_reset(c->e);
    if (c) conn_prepare(c);
    return c;
}

void *pb_conn_easy(void *conn)
{
    return conn ? ((pb_conn_t *)conn)->e : NULL;
}

void pb_conn_headers(void *conn, size_t (*header)(char *, size_t, size_t, void *), void *data)
{
    pb_conn_t *c = conn;
    c->header = header;
    c->header_data = data;
}

void pb_conn_release(void *conn, const char *url, int keep_alive)
{
    pb_conn_t *c = conn;
    if (!c) return;
    if (!keep_alive || !g_share) { conn_free(c); return; }
    url_host(url, c->host, sizeof c->host);
    pb_conn_t *evict = NULL;
    PLOCK();
    if (g_pool_n >= CONN_POOL_MAX) {
        evict = g_pool[0];
        memmove(&g_pool[0], &g_pool[1], (size_t)(g_pool_n - 1) * sizeof *g_pool);
        g_pool_n--;
    }
    g_pool[g_pool_n++] = c;
    PUNLOCK();
    if (evict) conn_free(evict);
}

static CURLcode conn_perform(pb_conn_t *c, const char *url, char *error,
                             volatile int *awaiting, volatile int *abort1, volatile int *abort2,
                             const atomic_int *cancel)
{
    if (!c || !c->m || !c->e) return CURLE_FAILED_INIT;
    c->saw_location = 0;
    c->filter_error = check_url(url, NULL);
    if (c->filter_error != CURLE_OK) goto filtered;
    volatile int local_await = 1;
    volatile int *aw = awaiting ? awaiting : &local_await;
    *aw = 1;
    curl_easy_setopt(c->e, CURLOPT_URL, url);
    curl_easy_setopt(c->e, CURLOPT_ERRORBUFFER, error);
    curl_easy_setopt(c->e, CURLOPT_SOCKOPTDATA, (void *)aw);

    CURLMcode mc = curl_multi_add_handle(c->m, c->e);
    if (mc != CURLM_OK) return CURLE_FAILED_INIT;

    int running = 0, aborted = 0;
    CURLcode res = CURLE_OK;
    for (;;) {
        if ((abort1 && *abort1) || (abort2 && *abort2) || (cancel && atomic_load(cancel))) {
            aborted = 1;
            break;
        }
        mc = curl_multi_perform(c->m, &running);
        if (mc != CURLM_OK || running == 0) break;
        int wait_ms = *aw ? 10 : 50;
        mc = curl_multi_poll(c->m, NULL, 0, wait_ms, NULL);
        if (mc != CURLM_OK) break;
    }
    if (aborted) res = CURLE_ABORTED_BY_CALLBACK;
    else if (mc != CURLM_OK) res = mc == CURLM_OUT_OF_MEMORY ? CURLE_OUT_OF_MEMORY : CURLE_RECV_ERROR;
    else {
        int q = 0;
        CURLMsg *msg;
        while ((msg = curl_multi_info_read(c->m, &q)))
            if (msg->msg == CURLMSG_DONE && msg->easy_handle == c->e) res = msg->data.result;
    }
    curl_multi_remove_handle(c->m, c->e);
    if (c->filter_error == CURLE_OK) return res;
filtered:
    snprintf(error, CURL_ERROR_SIZE, "%s", c->filter_error == CURLE_REMOTE_ACCESS_DENIED
             ? "blocked by the network filter" : curl_easy_strerror(c->filter_error));
    return c->filter_error;
}

int pb_conn_perform(void *conn, const char *url, char *error, volatile int *awaiting,
                    volatile int *abort1, volatile int *abort2)
{
    return conn_perform(conn, url, error, awaiting, abort1, abort2, NULL);
}

typedef struct { char *p; size_t n, cap, limit; volatile int *awaiting; } buf_t;
static size_t on_body(char *d, size_t sz, size_t n, void *u)
{
    buf_t *b = u;
    if (b->awaiting) *b->awaiting = 0;
    size_t t = sz * n;
    if (t > b->limit - b->n) return 0;
    if (b->n + t + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 65536;
        while (b->n + t + 1 > nc) nc = nc > b->limit / 2 ? b->limit + 1 : nc * 2;
        char *np = realloc(b->p, nc);
        if (!np) return 0;
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->n, d, t);
    b->n += t;
    b->p[b->n] = 0;
    return t;
}

char *net_get(const char *url, const char *referer, long *status, size_t *len, char *err, size_t errlen)
{
    return net_get2(url, referer, NULL, status, len, err, errlen);
}

char *net_get2(const char *url, const char *referer, const char *origin, long *status, size_t *len, char *err, size_t errlen)
{
    return net_get_to(url, referer, origin, 0, 0, status, len, err, errlen);
}

static char *net_get_transfer(const char *url, const char *referer, const char *origin,
                              long connect_to, long total_to, size_t limit, const atomic_int *cancel,
                              long *status, size_t *len, char *err, size_t errlen)
{
    pb_conn_t *conn = pb_conn_acquire(url);
    CURL *e = pb_conn_easy(conn);
    struct curl_slist *hl = NULL;
    volatile int awaiting = 1;
    buf_t b = { .limit = limit, .awaiting = &awaiting };
    char eb[CURL_ERROR_SIZE] = "";
    *status = 0;
    if (err && errlen) err[0] = 0;
    if (!e) { if (err) snprintf(err, errlen, "curl init failed"); return NULL; }
    curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");
    if (connect_to > 0) curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, connect_to);
    curl_easy_setopt(e, CURLOPT_TIMEOUT, total_to > 0 ? total_to : 30L);
    if (total_to > 0 && total_to < 20) curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, total_to);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &b);
    if (referer && referer[0]) curl_easy_setopt(e, CURLOPT_REFERER, referer);
    if (origin && origin[0]) {
        char h[300];
        snprintf(h, sizeof h, "Origin: %s", origin);
        hl = curl_slist_append(hl, h);
        curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    }
    CURLcode rc = conn_perform(conn, url, eb, &awaiting, NULL, NULL, cancel);
    if (conn->filter_error == CURLE_OK) curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, status);
    pb_conn_release(conn, url, rc == CURLE_OK);
    curl_slist_free_all(hl);
    if (rc != CURLE_OK) {
        if (err) snprintf(err, errlen, "%s", eb[0] ? eb : curl_easy_strerror(rc));
        if (rc != CURLE_ABORTED_BY_CALLBACK && rc != CURLE_REMOTE_ACCESS_DENIED)
            net_log("GET failed %.120s: %s\n", url, eb[0] ? eb : curl_easy_strerror(rc));
        free(b.p);
        return NULL;
    }
    if (!b.p) b.p = calloc(1, 1);
    if (len) *len = b.n;
    return b.p;
}

char *net_get_to(const char *url, const char *referer, const char *origin, long connect_to, long total_to,
                 long *status, size_t *len, char *err, size_t errlen)
{
    return net_get_transfer(url, referer, origin, connect_to, total_to, SIZE_MAX - 1, NULL,
                            status, len, err, errlen);
}

char *net_get_cancel(const char *url, const char *referer, const char *origin, const atomic_int *cancel,
                     long *status, size_t *len, char *err, size_t errlen)
{
    return net_get_transfer(url, referer, origin, 0, 0, SIZE_MAX - 1, cancel,
                            status, len, err, errlen);
}

char *net_get_playlist(const char *url, const char *referer, const char *origin,
                       const atomic_int *cancel, long *status)
{
    return net_get_transfer(url, referer, origin, 5L, 10L, 2 * 1024 * 1024, cancel,
                            status, NULL, NULL, 0);
}

/* ------------------------------------------------------------ downloads to a file */
typedef struct { FILE *f; volatile int *abort; long long *bytes; volatile int *awaiting; } save_t;

static size_t on_file(char *d, size_t sz, size_t n, void *u)
{
    save_t *s = u;
    if (s->awaiting) *s->awaiting = 0;
    if (s->abort && *s->abort) return 0;
    size_t t = sz * n;
    if (fwrite(d, 1, t, s->f) != t) return 0;   /* SD card full: curl stops with a write error */
    if (s->bytes) *s->bytes += t;
    return t;
}

static int on_progress(void *u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
    save_t *s = u;
    return s->abort && *s->abort;
}

void net_save_done(void **reuse)
{
    if (reuse && *reuse) { conn_free(*reuse); *reuse = NULL; }
}

int net_save(const char *url, const char *referer, const char *origin, const char *path,
             volatile int *abort, long long *bytes, char *err, size_t errlen, void **reuse)
{
    if (err && errlen) err[0] = 0;
    FILE *f = fopen(path, "wb");
    if (!f) { if (err) snprintf(err, errlen, "cannot write to the SD card"); return -1; }

    pb_conn_t *c = NULL;
    char *tmp_fbuf = NULL;
    if (reuse) {
        /* a handle kept by the caller keeps its own CURLM connection cache and stdio
         * write buffer across segments (no TCP/TLS handshake or 256 KB malloc per part) */
        c = *reuse;
        if (c) curl_easy_reset(c->e);
        else c = conn_new();
        if (c) conn_prepare(c);
        if (c && !c->fbuf) c->fbuf = malloc(SAVE_BUF);
        if (c && c->fbuf) setvbuf(f, c->fbuf, _IOFBF, SAVE_BUF);
    } else {
        c = pb_conn_acquire(url);
        tmp_fbuf = malloc(SAVE_BUF);
        if (tmp_fbuf) setvbuf(f, tmp_fbuf, _IOFBF, SAVE_BUF);
    }
    if (!c) { fclose(f); free(tmp_fbuf); if (err) snprintf(err, errlen, "curl init failed"); return -1; }

    CURL *e = c->e;
    struct curl_slist *hl = NULL;
    char eb[CURL_ERROR_SIZE] = "";
    volatile int awaiting = 1;
    save_t s = { f, abort, bytes, &awaiting };
    curl_easy_setopt(e, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_file);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &s);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, &s);
#ifdef __3DS__
    curl_easy_setopt(e, CURLOPT_BUFFERSIZE, 131072L);
#endif
    if (referer && referer[0]) curl_easy_setopt(e, CURLOPT_REFERER, referer);
    if (origin && origin[0]) {
        char h[300];
        snprintf(h, sizeof h, "Origin: %s", origin);
        hl = curl_slist_append(hl, h);
        curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    }
    CURLcode rc = conn_perform(c, url, eb, &awaiting, abort, NULL, NULL);
    curl_slist_free_all(hl);
    int bad = fclose(f) != 0;
    free(tmp_fbuf);
    int aborted = rc == CURLE_ABORTED_BY_CALLBACK || (abort && *abort);
    if (reuse) {
        if (rc == CURLE_OK && !bad) *reuse = c;
        else { conn_free(c); *reuse = NULL; }
    } else {
        pb_conn_release(c, url, rc == CURLE_OK && !bad);
    }
    if (rc != CURLE_OK || bad) {
        if (err) snprintf(err, errlen, "%s", aborted ? "stopped" : bad ? "cannot write to the SD card" : eb[0] ? eb : curl_easy_strerror(rc));
        remove(path);
        if (aborted) return -2;
        return rc == CURLE_REMOTE_ACCESS_DENIED ? NET_SAVE_BLOCKED : -1;
    }
    return 0;
}
