#ifndef CTRL_H_INCLUDED
#define CTRL_H_INCLUDED
/* The player's touch controls on the bottom screen: title, seek bar (tap or drag), transport
 * buttons and quick settings, drawn in software (RGB565) with the TrueType font (ft.c).
 * No 3DS calls in here: main3ds.c feeds input and puts the picture on the screen. */
#include <stdint.h>

#define CTRL_W 320
#define CTRL_H 240

enum {
    CT_NONE, CT_PAUSE, CT_BACK, CT_FWD, CT_STOP, CT_NEXT, CT_SEEK,
    CT_SUBS, CT_SUB_MINUS, CT_SUB_PLUS, CT_VOL_MINUS, CT_VOL_PLUS, CT_WIDE, CT_SCREEN,
};

typedef struct {
    const char *title;           /* the show */
    const char *sub;             /* "Episode 5 · The title" */
    double pos, dur, buffered;   /* seconds */
    double seek_to;              /* L/R presses being added up (< 0 none) */
    int paused, buffering, height, fps;
    double kbps;
    int subs_on, has_subs, subsize, vol, wide, has_next, local;
    const char *note;            /* a short status / log line, or NULL */
    int batt, charging;          /* battery percent (-1 unknown), plugged in */
} ctrl_view_t;

void ctrl_reset(void);
/* one touch sample per loop: down / held / up as from the HID; returns a CT_* action.
 * CT_SEEK comes on release of the seek bar with the position in *seek. */
int ctrl_touch(int down, int held, int up, int x, int y, double dur, double *seek);
/* the seek bar is being dragged: where to (for drawing between status updates) */
int ctrl_dragging(void);
/* the picture, CTRL_W x CTRL_H row-major RGB565 */
void ctrl_render(const ctrl_view_t *v, uint16_t *px);
#endif
