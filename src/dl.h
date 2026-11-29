#ifndef DL_H
#define DL_H
/* Episode downloads for watching offline. One background thread works through the queue:
 * it finds the episode's stream like playback does (ani_sources + ani_pick, up to the max
 * quality), saves the subtitles, and for HLS every segment (plus keys and init segments) with
 * playlists rewritten to the local files, so the player opens them like a stream. Downloads
 * survive restarts and continue where they stopped (finished segments are kept).
 * Files: <DL_DIR>/<show>-<mode>-<episode>/{info.txt, index.m3u8 | video.mp4, subs.vtt, ...} */
#include <stddef.h>
#include "scrape.h"

#ifdef __3DS__
#define DL_DIR "sdmc:/3ds/Miruro3DS/downloads"
#else
#define DL_DIR "build/downloads"
#endif

enum { DL_QUEUED, DL_RUNNING, DL_DONE, DL_FAILED };

typedef struct {
    char dir[64];           /* folder name under DL_DIR */
    char id[96], al[16];    /* the show (miruro id, AniList id) */
    char show[200], cover[160];
    unsigned color;
    char ep[16], eptitle[120];
    char mode[8];           /* sub | dub */
    int maxq;               /* quality limit it was queued with */
    int state, done, total; /* files saved / to save */
    int height;             /* picked stream */
    long long bytes;
    char err[100];
    long long added;        /* queued at (seconds), keeps the list in order */
    int speed;              /* KB/s while running (0 otherwise) */
} dl_t;

void dl_init(void);         /* scan DL_DIR and start the worker */
void dl_exit(void);         /* stop the worker (a running download continues next time) */
void dl_pause(int on);
/* eco: segment downloads on the app core only (less power); else also on the New 3DS's extra core.
 * parallel: segments downloaded at once, 1-9. Used from the next episode / restart of the queue on. */
void dl_config(int eco, int parallel);
/* pages or a stream are loading: downloads finish their current files but start no new ones */
void dl_yield(int on);      /* while a video plays: the network and memory are the player's */

/* queue an episode; 0 queued, 1 already there (queued, running or done), <0 error */
int dl_add(const anime_t *a, const episode_t *e, const char *mode, int maxq);
int dl_count(void);
int dl_get(int i, dl_t *out);              /* copy of entry i (0 = none) */
int dl_find(const anime_t *a, const char *ep, const char *mode);   /* index or -1 */
void dl_remove(int i);                     /* stop it if running, delete its files */
void dl_retry(int i);                      /* a failed one: back into the queue */
unsigned dl_version(void);                 /* changes whenever an entry does (for redraws) */
int dl_active(void);                       /* queued or running entries */

/* what to open: "file:..." url for the player, and the subtitle file ("" none) */
int dl_paths(int i, char *url, size_t ucap, char *subs, size_t scap);

/* for tests: rewrite an HLS media playlist fetched from base so that every URI points at a
 * local file named <prefix><n><ext> in local_dir ("file:" + local_dir + "/" + name). The
 * remote resources to fetch are listed in urls / names (malloc'd, caller frees with dl_free_list). */
typedef struct { char **url, **name; int n, cap; } dl_list_t;
char *dl_rewrite(const char *base, const char *text, const char *local_dir, const char *prefix, dl_list_t *list);
void dl_free_list(dl_list_t *l);
#endif
