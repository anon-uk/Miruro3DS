#ifndef PB_H
#define PB_H
/* the shared video player (vp_net.c) uses these to configure and run curl transfers */
void pb_curl_prepare(void *curl);

/* thread-safe pool of reusable (CURLM + CURL) handles with private connection caches:
 * acquire prefers a warm handle for url's host; release returns it to the pool when keep_alive != 0
 * (or destroys it when 0). pb_conn_perform drives the transfer with adaptive curl_multi_poll
 * timeouts (avoiding the 3DS's 1 s connect poll stall) and prompt abort checks. */
void *pb_conn_acquire(const char *url);
void *pb_conn_easy(void *conn);
int   pb_conn_perform(void *conn, volatile int *awaiting, volatile int *abort1, volatile int *abort2);
void  pb_conn_release(void *conn, const char *url, int keep_alive);
#endif
