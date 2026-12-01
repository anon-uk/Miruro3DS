#ifndef NET_H
#define NET_H
#include <stddef.h>
#include <stdatomic.h>

/* one-time setup; ca_bundle may be NULL on Linux (system store) */
int net_init(const char *ca_bundle);
void net_exit(void);

/* GET url completely; referer may be NULL. returns malloc'd NUL-terminated body
 * (also on HTTP errors, check *status), NULL on transport failure (err filled). */
char *net_get(const char *url, const char *referer, long *status, size_t *len, char *err, size_t errlen);
/* same, with an Origin header (may be NULL) */
char *net_get2(const char *url, const char *referer, const char *origin, long *status, size_t *len, char *err, size_t errlen);
/* Same as net_get2, canceling when the flag is set. */
char *net_get_cancel(const char *url, const char *referer, const char *origin, const atomic_int *cancel,
                     long *status, size_t *len, char *err, size_t errlen);
/* same, with custom connect and total timeouts in seconds (0 = default) */
char *net_get_to(const char *url, const char *referer, const char *origin, long connect_to, long total_to,
                 long *status, size_t *len, char *err, size_t errlen);
/* Small HLS playlist probe with short timeouts and optional cancellation. */
char *net_get_playlist(const char *url, const char *referer, const char *origin,
                       const atomic_int *cancel, long *status);

/* GET url into the file at path (replaced). abort (may be NULL) stops it when it becomes non-zero,
 * bytes (may be NULL) counts what arrived. reuse (may be NULL): a handle kept between calls so the
 * connection stays open; free it with net_save_done. 0 ok, -2 stopped by abort, -1 failed,
 * NET_SAVE_BLOCKED for a blocked domain. On failure err is filled and the file is removed. */
#define NET_SAVE_BLOCKED (-3)
int net_save(const char *url, const char *referer, const char *origin, const char *path,
             volatile int *abort, long long *bytes, char *err, size_t errlen, void **reuse);
void net_save_done(void **reuse);

/* log sink, set by the app */
extern void (*net_log)(const char *fmt, ...);
#endif
