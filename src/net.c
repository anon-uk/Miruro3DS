/*
 * HTTP(S) for Miruro3DS: libcurl with a shared connection/TLS-session cache.
 * On the 3DS, curl's mbedtls backend would re-parse the CA file for every
 * connection (seconds each), so the CA chain is parsed once and injected.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>
#include "net.h"
#include "pb.h"

#ifdef __3DS__
#include <3ds.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/ssl_ciphersuites.h>
static mbedtls_x509_crt g_cacert;
static int g_cacert_ok;
static LightLock g_locks[CURL_LOCK_DATA_LAST];
/* cipher suites: ChaCha20-Poly1305 first. The 3DS's ARM11 has no AES instructions, and
 * ChaCha20 is the cheaper cipher in software, so a server that honours the client's order
 * (most do) decrypts faster here; every other suite mbedtls has follows, unchanged. */
static int g_suites[256];
static void suites_init(void)
{
    static const int first[] = {
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        MBEDTLS_TLS_DHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    };
    int n = 0;
    for (size_t i = 0; i < sizeof first / sizeof *first; i++)
        if (mbedtls_ssl_ciphersuite_from_id(first[i])) g_suites[n++] = first[i];
    for (const int *p = mbedtls_ssl_list_ciphersuites(); *p && n < 255; p++) {
        int dup = 0;
        for (int k = 0; k < n; k++) dup |= g_suites[k] == *p;
        if (!dup) g_suites[n++] = *p;
    }
    g_suites[n] = 0;
}

static CURLcode sslctx_cb(CURL *curl, void *sslctx, void *parm)
{
    if (g_cacert_ok) mbedtls_ssl_conf_ca_chain((mbedtls_ssl_config *)sslctx, &g_cacert, NULL);
    if (g_suites[0]) mbedtls_ssl_conf_ciphersuites((mbedtls_ssl_config *)sslctx, g_suites);
    return CURLE_OK;
}
static void lk(CURL *h, curl_lock_data d, curl_lock_access a, void *u) { LightLock_Lock(&g_locks[d]); }
static void ulk(CURL *h, curl_lock_data d, void *u) { LightLock_Unlock(&g_locks[d]); }
#else
#include <pthread.h>
static pthread_mutex_t g_locks[CURL_LOCK_DATA_LAST];
static void lk(CURL *h, curl_lock_data d, curl_lock_access a, void *u) { pthread_mutex_lock(&g_locks[d]); }
static void ulk(CURL *h, curl_lock_data d, void *u) { pthread_mutex_unlock(&g_locks[d]); }
#endif

/* same desktop UA ani-cli sends; the site serves the full markup to it */
#define UA "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"

static CURLSH *g_share;
static void nolog(const char *fmt, ...) { (void)fmt; }
void (*net_log)(const char *fmt, ...) = nolog;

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
    suites_init();
#else
    (void)ca_bundle;
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_init(&g_locks[i], NULL);
#endif
    if (curl_global_init(CURL_GLOBAL_DEFAULT)) return -1;
    g_share = curl_share_init();
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
    curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, lk);
    curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, ulk);
    return 0;
}

void net_exit(void)
{
    if (g_share) curl_share_cleanup(g_share);
    g_share = NULL;
    curl_global_cleanup();
}

/* used by the player's download threads too */
void pb_curl_prepare(void *ce)
{
    CURL *e = ce;
    curl_easy_setopt(e, CURLOPT_SHARE, g_share);
    curl_easy_setopt(e, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(e, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(e, CURLOPT_USERAGENT, UA);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
#ifdef __3DS__
    curl_easy_setopt(e, CURLOPT_CAINFO, NULL);
    curl_easy_setopt(e, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(e, CURLOPT_SSL_CTX_FUNCTION, sslctx_cb);
    curl_easy_setopt(e, CURLOPT_BUFFERSIZE, 65536L);
#endif
}

typedef struct { char *p; size_t n, cap; } buf_t;
static size_t on_body(char *d, size_t sz, size_t n, void *u)
{
    buf_t *b = u;
    size_t t = sz * n;
    if (b->n + t + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 65536;
        while (b->n + t + 1 > nc) nc *= 2;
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
    CURL *e = curl_easy_init();
    struct curl_slist *hl = NULL;
    buf_t b = { 0 };
    char eb[CURL_ERROR_SIZE] = "";
    *status = 0;
    if (err && errlen) err[0] = 0;
    if (!e) { if (err) snprintf(err, errlen, "curl init failed"); return NULL; }
    pb_curl_prepare(e);
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(e, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, eb);
    if (referer && referer[0]) curl_easy_setopt(e, CURLOPT_REFERER, referer);
    if (origin && origin[0]) {
        char h[300];
        snprintf(h, sizeof h, "Origin: %s", origin);
        hl = curl_slist_append(hl, h);
        curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    }
    CURLcode rc = curl_easy_perform(e);
    curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, status);
    curl_easy_cleanup(e);
    curl_slist_free_all(hl);
    if (rc != CURLE_OK) {
        if (err) snprintf(err, errlen, "%s", eb[0] ? eb : curl_easy_strerror(rc));
        net_log("GET failed %.120s: %s\n", url, eb[0] ? eb : curl_easy_strerror(rc));
        free(b.p);
        return NULL;
    }
    if (!b.p) { b.p = malloc(1); b.p[0] = 0; }
    if (len) *len = b.n;
    return b.p;
}

/* ------------------------------------------------------------ downloads to a file */
typedef struct { FILE *f; volatile int *abort; long long *bytes; } save_t;

static size_t on_file(char *d, size_t sz, size_t n, void *u)
{
    save_t *s = u;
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

#define SAVE_BUF (256 * 1024)   /* the SD card is much faster with large writes */

void net_save_done(void **reuse)
{
    if (reuse && *reuse) { curl_easy_cleanup(*reuse); *reuse = NULL; }
}

int net_save(const char *url, const char *referer, const char *origin, const char *path,
             volatile int *abort, long long *bytes, char *err, size_t errlen, void **reuse)
{
    if (err && errlen) err[0] = 0;
    FILE *f = fopen(path, "wb");
    if (!f) { if (err) snprintf(err, errlen, "cannot write to the SD card"); return -1; }
    char *fbuf = malloc(SAVE_BUF);   /* several downloads can run at once: one buffer each */
    if (fbuf) setvbuf(f, fbuf, _IOFBF, SAVE_BUF);
    /* a handle kept by the caller keeps its connection open for the next file (no new
     * TCP + TLS handshake per segment); curl_easy_reset keeps that, clears the options */
    CURL *e = reuse && *reuse ? *reuse : curl_easy_init();
    if (e && reuse && *reuse) curl_easy_reset(e);
    if (!e) { fclose(f); free(fbuf); if (err) snprintf(err, errlen, "curl init failed"); return -1; }
    struct curl_slist *hl = NULL;
    char eb[CURL_ERROR_SIZE] = "";
    save_t s = { f, abort, bytes };
    pb_curl_prepare(e);
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_file);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &s);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, &s);
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, eb);
    if (referer && referer[0]) curl_easy_setopt(e, CURLOPT_REFERER, referer);
    if (origin && origin[0]) {
        char h[300];
        snprintf(h, sizeof h, "Origin: %s", origin);
        hl = curl_slist_append(hl, h);
        curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    }
    CURLcode rc = curl_easy_perform(e);
    if (reuse && rc == CURLE_OK) *reuse = e;
    else {   /* a failed transfer may leave the connection broken: start fresh next time */
        curl_easy_cleanup(e);
        if (reuse) *reuse = NULL;
    }
    curl_slist_free_all(hl);
    int bad = fclose(f) != 0;
    free(fbuf);
    if (rc != CURLE_OK || bad) {
        if (err) snprintf(err, errlen, "%s", rc == CURLE_ABORTED_BY_CALLBACK ? "stopped" : bad ? "cannot write to the SD card" : eb[0] ? eb : curl_easy_strerror(rc));
        remove(path);
        return rc == CURLE_ABORTED_BY_CALLBACK ? -2 : -1;
    }
    return 0;
}
