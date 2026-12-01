#ifndef APP_H
#define APP_H
/* what the graphical interface (gui.c) shares with the app core (main3ds.c: settings, history,
 * playback, classic text interface) */
#include <stddef.h>
#include "scrape.h"

#define VERSION "0.4.7"
#define HIST_MAX 40

/* key: "al:<anilist>:<miruro id>", "mi:<miruro id>", or a 0.1.x hianime slug */
typedef struct { char key[160]; char title[200]; char ep[16]; char cover[160]; } hist_t;
extern hist_t g_hist[HIST_MAX];
extern int g_nhist;

/* settings (config.txt) */
extern char g_mode[8];      /* "sub" | "dub" */
extern int g_subs_on, g_maxq, g_wide, g_subsize, g_bot_off;
extern int g_ui_text;       /* classic text interface instead of the graphical one */
extern int g_pics;          /* cover pictures in the graphical interface */
extern int g_dlq;           /* download quality: 360 / 480 / 720 */
extern int g_dlpar;         /* segments downloaded at once, 1-9 */
extern int g_eco;           /* downloads on one core only (saves power) */
extern int g_updchk;        /* check for updates at start */
void save_config(void);
void bottom_light(int on);

/* history */
void load_history(void);
void save_history(void);
int parse_key(const char *key, anime_t *a);   /* 1 = current format */
void make_key(const anime_t *a, char *out, size_t cap);
int hist_find(const anime_t *a);
const char *history_ep(const anime_t *a);
/* where an episode was left (seconds, 0 = from the start); kept in positions.txt between sessions */
double pos_get(const anime_t *a, const char *ep);

/* the show being watched and its episodes (play_episode plays g_eps[ei] of g_show) */
extern anime_t g_show;
extern episode_t *g_eps;
extern int g_neps;
/* 0 played, 1 next episode requested (X) / finished, <0 error; msg says what happened */
int play_episode(int ei, const char *mode, char *msg, size_t msglen);

void app_log(const char *fmt, ...);
/* battery charge in percent (-1 unknown); *charging set when plugged in (may be NULL) */
int battery(int *charging);

/* gui.c */
extern int g_gui;                   /* the graphical interface owns the screens */
int gui_run(void);                  /* 0 = leave the app, 1 = switch to the classic interface */
void gui_busy(const char *what);    /* a status line while play_episode works */
void gui_suspend(void);             /* before the player takes the screens */
void gui_resume(void);              /* after it */
int gui_stop(void);                 /* the app ends: threads still busy (then curl must stay) */
#endif
