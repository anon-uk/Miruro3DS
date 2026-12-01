#ifndef PB_H
#define PB_H
#include <stddef.h>

/* thread-safe pool of reusable (CURLM + CURL) handles with private connection caches:
 * acquire prefers a warm handle for url's host; release returns it to the pool when keep_alive != 0
 * (or destroys it when 0). pb_conn_perform drives the transfer with adaptive curl_multi_poll
 * timeouts (avoiding the 3DS's 1 s connect poll stall) and prompt abort checks. */
void *pb_conn_acquire(const char *url);
void *pb_conn_easy(void *conn);
void  pb_conn_headers(void *conn, size_t (*header)(char *, size_t, size_t, void *), void *data);
/* error must point to a CURL_ERROR_SIZE buffer. */
int   pb_conn_perform(void *conn, const char *url, char *error, volatile int *awaiting,
                      volatile int *abort1, volatile int *abort2);
void  pb_conn_release(void *conn, const char *url, int keep_alive);
#endif
