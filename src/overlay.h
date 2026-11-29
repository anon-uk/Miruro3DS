#ifndef OVERLAY_H
#define OVERLAY_H
#include <3ds/types.h>
/* draw subtitle text (UTF-8, '\n' separated; NULL = nothing) onto the top framebuffer */
void overlay_draw(u16 *fb, const char *text);
void overlay_reset(void);
/* subtitle text size in percent (100 = 14 px on the 400 px screen; default 100, OVERLAY_MIN_PCT..200) */
#define OVERLAY_MIN_PCT 75
void overlay_set_size(int pct);
int overlay_size(void);
/* the text as a mask for GPU drawing, overlay_width() bytes per row, at most OVERLAY_MAX_ROWS rows:
 * per pixel high nibble = text coverage 0-15, low nibble = black outline coverage 0-15 (text wins) */
#define OVERLAY_MAX_ROWS 240
void overlay_set_width(int w);   /* 400, or 800 for the wide top screen (sharper text) */
int overlay_width(void);         /* the mask's width: 400 / 800 (400 with the fallback font) */
const u8 *overlay_mask(const char *text, int *rows, int *changed);
#endif
