/* In-app updates (see upd.h). One background thread at a time: check, or download + install. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "upd.h"
#include "net.h"
#include "app.h"

#ifdef __3DS__
#include <3ds.h>
#define UPD_FILE "sdmc:/3ds/Miruro3DS/update.cia"
#else
#define UPD_FILE "build/update.cia"
#endif

static volatile int g_state = UPD_IDLE, g_pct;
static char g_ver[32], g_url[512], g_err[160];
static volatile int g_busy;
#ifdef __3DS__
static Thread g_th;
#endif

int upd_cmp(const char *a, const char *b)
{
    if (*a == 'v' || *a == 'V') a++;
    if (*b == 'v' || *b == 'V') b++;
    for (int i = 0; i < 4; i++) {
        long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return 0;
}

/* the string value of "key": "value" at or after p (GitHub's JSON, pretty-printed or not) */
static const char *json_str(const char *p, const char *key, char *out, size_t cap)
{
    char k[64];
    snprintf(k, sizeof k, "\"%s\"", key);
    const char *q = strstr(p, k);
    out[0] = 0;
    if (!q) return NULL;
    q += strlen(k);
    while (*q == ' ' || *q == ':' || *q == '\t' || *q == '\n' || *q == '\r') q++;
    if (*q != '"') return NULL;
    q++;
    size_t n = 0;
    while (*q && *q != '"' && n + 1 < cap) out[n++] = *q++;
    out[n] = 0;
    return q;
}

static void check(void)
{
    long st = 0;
    char err[200];
    char *j = net_get("https://api.github.com/repos/" UPD_REPO "/releases/latest", NULL, &st, NULL, err, sizeof err);
    if (!j || st != 200) {
        snprintf(g_err, sizeof g_err, "%s", j ? "GitHub did not answer" : err);
        free(j);
        g_state = UPD_FAILED;
        return;
    }
    char tag[32], url[512];
    json_str(j, "tag_name", tag, sizeof tag);
    g_url[0] = 0;
    /* the release's CIA, from GitHub only */
    for (const char *p = j; (p = json_str(p, "browser_download_url", url, sizeof url));)
        if (!strncmp(url, "https://github.com/" UPD_REPO "/releases/download/", 19 + strlen(UPD_REPO) + 19) &&
            strlen(url) > 4 && !strcmp(url + strlen(url) - 4, ".cia")) {
            snprintf(g_url, sizeof g_url, "%s", url);
            break;
        }
    free(j);
    snprintf(g_ver, sizeof g_ver, "%s", tag[0] == 'v' ? tag + 1 : tag);
    if (!tag[0]) { snprintf(g_err, sizeof g_err, "no release found"); g_state = UPD_FAILED; return; }
    if (upd_cmp(tag, VERSION) <= 0) { g_state = UPD_LATEST; return; }
    if (!g_url[0]) { snprintf(g_err, sizeof g_err, "the release has no CIA"); g_state = UPD_FAILED; return; }
    g_state = UPD_AVAILABLE;
}

#ifdef __3DS__

static int install(void)
{
    FILE *f = fopen(UPD_FILE, "rb");
    if (!f) { snprintf(g_err, sizeof g_err, "cannot read the download"); return -1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (R_FAILED(amInit())) { fclose(f); snprintf(g_err, sizeof g_err, "no access to the install service (am)"); return -1; }
    Handle h;
    Result r = AM_StartCiaInstall(MEDIATYPE_SD, &h);
    if (R_FAILED(r)) { amExit(); fclose(f); snprintf(g_err, sizeof g_err, "install refused (%08lx)", (unsigned long)r); return -1; }
    static u8 buf[128 * 1024];
    u64 off = 0;
    int ok = 1;
    for (;;) {
        size_t n = fread(buf, 1, sizeof buf, f);
        if (!n) break;
        u32 w = 0;
        if (R_FAILED(r = FSFILE_Write(h, &w, off, buf, n, 0)) || w != n) { ok = 0; break; }
        off += n;
        g_pct = size > 0 ? (int)(off * 100 / size) : 0;
    }
    fclose(f);
    if (ok && off == (u64)size) r = AM_FinishCiaInstall(h);
    else { AM_CancelCIAInstall(h); ok = 0; }
    amExit();
    if (!ok || R_FAILED(r)) { snprintf(g_err, sizeof g_err, "install failed (%08lx)", (unsigned long)r); return -1; }
    return 0;
}

static void download_install(void)
{
    char err[200];
    g_state = UPD_DOWNLOADING;
    g_pct = 0;
    long long got = 0;
    int r = net_save(g_url, NULL, NULL, UPD_FILE, NULL, &got, err, sizeof err, NULL);
    if (r) { snprintf(g_err, sizeof g_err, "download failed: %s", err); g_state = UPD_FAILED; return; }
    g_state = UPD_INSTALLING;
    g_pct = 0;
    r = install();
    remove(UPD_FILE);
    g_state = r ? UPD_FAILED : UPD_DONE;
}

static void worker(void *arg)
{
    if (arg) download_install();
    else check();
    g_busy = 0;
}

static void start(int inst)
{
    if (g_busy) return;
    if (g_th) { threadJoin(g_th, U64_MAX); threadFree(g_th); g_th = NULL; }
    g_busy = 1;
    if (!inst) g_state = UPD_CHECKING;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_th = threadCreate(worker, inst ? (void *)1 : NULL, 64 * 1024, prio + 1, -2, false);
    if (!g_th) { g_busy = 0; g_state = UPD_FAILED; snprintf(g_err, sizeof g_err, "cannot start a thread"); }
}

void upd_check(void) { start(0); }
void upd_install(void) { if (g_state == UPD_AVAILABLE || g_state == UPD_FAILED) { if (g_url[0]) start(1); } }

void upd_exit(void)
{
    if (g_th) { threadJoin(g_th, 10000000000ULL); threadFree(g_th); g_th = NULL; }
}
#else
/* host build (tests): checks only, in the caller's thread */
void upd_check(void) { g_state = UPD_CHECKING; check(); }
void upd_install(void) { snprintf(g_err, sizeof g_err, "only on the 3DS"); g_state = UPD_FAILED; }
void upd_exit(void) {}
#endif

int upd_state(char *ver, size_t vcap, int *pct, char *err, size_t ecap)
{
    if (ver) snprintf(ver, vcap, "%s", g_ver);
    if (pct) *pct = g_pct;
    if (err) snprintf(err, ecap, "%s", g_err);
    return g_state;
}
