#ifndef VP_H
#define VP_H
/* PlayerBox video player for New 3DS: HLS / MP4 (H.264 + AAC/MP3/Opus),
 * hardware H.264 decoding (MVD), fullscreen on the top screen. */
#include <3ds/types.h>

typedef struct { volatile u64 bytes; volatile int opens, seeks, waiting; } vp_net_stats_t;
extern vp_net_stats_t vp_net_stats;
extern volatile int vp_net_abort;
int vp_net_interrupted(void);     /* includes a pending HOME or application close request */
extern char vp_referer[1024];
extern char vp_origin[256];       /* sent as Origin with every request when set (miruro's stream hosts want it) */
extern double vp_start_at;        /* start playback at this position (seconds) when > 0 */
extern int vp_wide;
extern int vp_gain;               /* audio volume in percent (100 = as decoded, up to 400) */               /* 800x240 top screen (twice the pixels across) */
void vp_net_set_priority(s32 prio);
void vp_net_prefetch_url(const char *url);
void vp_net_cancel_prefetch(void);
void vp_net_reset(void);
char *vp_fetch_text(const char *url, long *status);
void vp_log(const char *fmt, ...);

typedef struct {
    double pos, dur, buffered;   /* seconds */
    int buffering, paused;
    int width, height;           /* source video size */
    const char *codec;
    double net_kbps;
    int fps_drawn, fps_new, fps_dec;   /* last second: frames drawn, of them a changed picture, decoded */
    double seek_to;              /* L/R presses being added up: where it will jump (< 0: none) */
} vp_state;

typedef struct {
    void (*log)(const char *line);                       /* diagnostics */
    void (*status)(const char *title, const vp_state *s); /* ~4x per second, for the bottom screen */
    /* Miruro3DS additions (optional, may be NULL) */
    void (*overlay)(u16 *fb, double pts);   /* top framebuffer (rotated 240x400 RGB565) after each new frame */
    void (*tick)(u32 kdown, double pts);    /* once per UI loop iteration, with that iteration's keys */
    /* subtitle mask for pts: vp_sub_w x rows bytes (high nibble text, low nibble outline coverage 0-15); *changed when it differs */
    const u8 *(*sub_mask)(double pts, int *rows, int *changed);
} vp_ui;
extern volatile int vp_quit_req;
extern int vp_max_h;                        /* hls: prefer the largest variant up to this height (default 480) */
extern const char *vp_master_url, *vp_master_text;   /* that master playlist, already fetched (may be NULL) */
extern int vp_sub_w;                        /* width of the sub_mask masks: 400, or 800 (wide top screen) */
extern volatile u32 vp_inject_keys;         /* set from tick: keys to act on as if pressed (touch controls) */
extern volatile double vp_seek_req;         /* set from tick: jump to this position (seconds; < 0 none) */
extern int vp_debug;                        /* verbose ffmpeg + network logging */            /* set (e.g. from tick) to leave vp_play like B does */
void vp_set_ui(const vp_ui *ui);

/* VP_PLAY_HOME tells the caller to enter HOME after the player's resources are freed. */
enum { VP_PLAY_HOME = 1 };
/* Returns 0 when playback ran, VP_PLAY_HOME on HOME, or <0 on error. */
int vp_play(const char *url, const char *referer, const char *title, int dub, char *err, size_t errlen);
#endif
