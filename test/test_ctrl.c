/* host preview of the player's touch controls and the subtitle font: build/ctrl.ppm
 * gcc -Isrc test/test_ctrl.c src/ctrl.c src/ft.c $(pkg-config --cflags --libs freetype2) -lm */
#include <stdio.h>
#include <stdint.h>
#include "ctrl.h"
#include "ft.h"

static uint16_t px[CTRL_H * CTRL_W];

static void save(const char *path)
{
    FILE *f = fopen(path, "wb");
    fprintf(f, "P6\n%d %d\n255\n", CTRL_W, CTRL_H);
    for (int i = 0; i < CTRL_W * CTRL_H; i++) {
        uint16_t p = px[i];
        unsigned char c[3] = { (p >> 11) << 3, (p >> 5 & 63) << 2, (p & 31) << 3 };
        fwrite(c, 1, 3, f);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    if (ft_init(argc > 1 ? argv[1] : "3ds/fonts/NotoSans-SemiBold.ttf")) { fprintf(stderr, "no font\n"); return 1; }
    ctrl_view_t v = { "Frieren: Beyond Journey's End", "Episode 12 \xc2\xb7 A Real Hero", 734, 1440, 95, -1,
                      0, 0, 720, 24, 1450, 1, 1, 100, 150, 1, 1, 0, NULL, 85, 0 };
    ctrl_render(&v, px);
    save(argc > 2 ? argv[2] : "build/ctrl.ppm");
    double t;
    ctrl_touch(1, 1, 0, 200, 90, v.dur, &t);   /* dragging the seek bar, paused, offline */
    v.paused = 1; v.local = 1;
    ctrl_render(&v, px);
    save(argc > 3 ? argv[3] : "build/ctrl2.ppm");
    return 0;
}
