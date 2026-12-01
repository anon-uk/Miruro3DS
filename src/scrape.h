#ifndef SCRAPE_H
#define SCRAPE_H
/* C port of ani-cli 5.2.0's miruro provider (search, episodes, media tracks),
 * plus the home page sections and show details for the graphical interface */
#include <stddef.h>

#define ANI_BASE "https://miruro.cx"

/* all text is UTF-8 (the classic console UI converts to its charset when printing) */
typedef struct {
    char id[96];         /* miruro show id (used in /watch/<id>/..) */
    char al[16];         /* AniList id: what history is keyed on (ids can change, AniList does not) */
    char title[200];     /* english, else romaji */
    char type[16];       /* TV, Movie, OVA ... */
    int sub, dub;        /* released episode counts (0 = unknown/none) */
    /* details (empty / 0 when the page did not have them) */
    char cover[160];     /* AniList cover image */
    char backdrop[160];  /* wide background picture (TMDB) */
    char banner[160];    /* AniList banner (very wide) */
    char genres[96];     /* "Action, Fantasy" */
    char status[16];     /* Airing, Finished, Upcoming, ... */
    char season[24];     /* "Fall 2023" or "2023" */
    char studio[48];
    char next_at[12];    /* next episode's air date (YYYY-MM-DD) */
    int next_ep;         /* ... and its number */
    int score;           /* AniList average score 0-100 */
    int eps;             /* planned episode count */
    int dur;             /* minutes per episode */
    int latest;          /* "latest episodes" lists: the new episode's number */
    unsigned color;      /* cover colour 0xFFRRGGBB (0 = none) */
    char desc[768];      /* synopsis, plain text */
} anime_t;

typedef struct {
    char num[16];        /* episode number as listed ("1", "12.5") */
    char title[120];
    char img[160];       /* still picture ("" = none) */
    char air[12];        /* air date YYYY-MM-DD */
    int dur;             /* seconds */
    int filler;
    const char *desc;    /* description: lives in the same allocation as the array (one free), never NULL */
} episode_t;

typedef struct {
    char track[8];       /* ssub (soft subs), sub (hard subs), dub */
    char provider[24], server[64];
    char url[1536];      /* hls master playlist (or a direct file) */
    char referer[256], origin[128];
    int hls;
    char subs[1024];     /* this provider's English subtitle file, or "" */
    int height;          /* set by ani_pick: 0 unchecked, >0 best fitting variant, -1 none fits, -2 failed, -4 no dub;
                          * the caller sets -3 when playback failed, so the next ani_pick skips it */
    int width;
} source_t;

/* the site's home page */
enum { HOME_SPOT, HOME_SUB, HOME_DUB, HOME_AIRING, HOME_UPCOMING, HOME_N };
typedef struct { anime_t *v[HOME_N]; int n[HOME_N]; } home_t;

/* all return a count / index, or <0 on error with err filled */
int ani_search(const char *query, anime_t **out, char *err, size_t errlen);
/* one page of results (24 on the site); cursor NULL/"" for the first. next gets the cursor of
 * the following page, "" when there are no more */
int ani_search_page(const char *query, const char *cursor, anime_t **out, char *next, size_t ncap, char *err, size_t errlen);
int ani_episodes(const char *id, episode_t **out, char *err, size_t errlen);
/* episodes plus the show's details (info may be NULL; filled fields overwrite, the rest is kept) */
int ani_show(const char *id, anime_t *info, episode_t **out, char *err, size_t errlen);
/* 0 ok: the sections of the home page (spotlight, latest sub / dub episodes, airing, upcoming) */
int ani_home(home_t *h, char *err, size_t errlen);
void ani_home_free(home_t *h);
/* every server for one episode, in the order they should be tried */
int ani_sources(const char *id, const char *ep, const char *mode /* "sub" | "dub" */, source_t **out, char *err, size_t errlen);
/* check master playlists and return the source to play: in the first group (track + subs)
 * that has anything fitting, the first one with a variant of exactly maxq, else the tallest
 * that fits (<= maxq, H.264). Sources with height -3 (failed to play) are skipped. */
int ani_pick(source_t *v, int n, int maxq, char *err, size_t errlen);
/* a copy of the master playlist ani_pick fetched for url (malloc'd), or NULL */
char *ani_master_text(const char *url);
/* remember the last provider/server that played cleanly (tried first within its group) */
void ani_prefer(const char *provider, const char *server);
/* episode source cache helpers (5-minute TTL; Episode 1 is also cached by ani_show) */
int ani_sources_cached(const char *id, const char *ep, const char *mode);
void ani_sources_drop(const char *id, const char *ep);
/* warm source list + winning master playlist in the background */
void ani_prefetch(const char *id, const char *ep, const char *mode, int maxq);
#endif
