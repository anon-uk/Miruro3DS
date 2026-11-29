#ifndef FT_H
#define FT_H
/* TrueType text (FreeType) for the subtitles and the player's touch controls: UTF-8 strings
 * rendered as 8-bit coverage into a caller's buffer. One face, used from the main thread only. */
#include <stddef.h>

int ft_init(const char *path);   /* 0 ok (romfs:/NotoSans-SemiBold.ttf on the 3DS) */
void ft_exit(void);
int ft_ok(void);

/* text metrics at px pixels (em size) */
int ft_line_h(int px);
int ft_ascent(int px);
int ft_text_w(const char *s, int px);           /* one line ('\n' ends it) */

/* coverage 0-255 of s, baseline at (x, y), into buf (w x h bytes, stride bytes per row);
 * existing values are kept where they are higher. Returns the advance width. */
int ft_draw(unsigned char *buf, int w, int h, int stride, int x, int y, const char *s, int px);

/* next code point of a UTF-8 string (advances *p; malformed bytes count as one char) */
unsigned ft_utf8_next(const char **p);
#endif
