/* host test of the download manager against a public HLS stream (scraper stubbed):
 * build/td [master-url] [maxq] [episode] [parallel 1-9] [sub|dub] -> build/downloads/..., then check with ffprobe */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "dl.h"
#include "net.h"

static const char *g_url;
int ani_sources(const char *id, const char *ep, const char *mode, source_t **out, char *err, size_t errlen)
{
    source_t *s = calloc(1, sizeof *s);
    snprintf(s->url, sizeof s->url, "%s", g_url);
    snprintf(s->track, sizeof s->track, "%s", mode);
    s->hls = 1;
    *out = s;
    return 1;
}
int ani_pick(source_t *v, int n, int maxq, char *err, size_t errlen) { return 0; }
char *ani_master_text(const char *url) { (void)url; return NULL; }

int main(int argc, char **argv)
{
    g_url = argc > 1 ? argv[1] : "https://test-streams.mux.dev/x36xhzz/x36xhzz.m3u8";
    const char *mode = argc > 5 ? argv[5] : "sub";
    net_init(NULL);
    dl_config(0, argc > 4 ? atoi(argv[4]) : 4);
    dl_init();
    anime_t a = { 0 };
    strcpy(a.id, "test-show"); strcpy(a.al, "1"); strcpy(a.title, "Test show");
    episode_t e = { 0 };
    strcpy(e.num, argc > 3 ? argv[3] : "1"); e.desc = "";
    printf("add: %d\n", dl_add(&a, &e, mode, argc > 2 ? atoi(argv[2]) : 200));
    for (;;) {
        dl_t d;
        int i = dl_find(&a, e.num, mode);
        if (!dl_get(i, &d)) { printf("gone\n"); break; }
        printf("\rstate %d %d/%d %lld bytes %dp %d KB/s %s   ", d.state, d.done, d.total, d.bytes, d.height, d.speed, d.err);
        fflush(stdout);
        if (d.state == DL_DONE || d.state == DL_FAILED) {
            char url[300], subs[300];
            printf("\npaths %d: ", dl_paths(i, url, sizeof url, subs, sizeof subs));
            printf("%s\n", url);
            break;
        }
        sleep(1);
    }
    dl_exit();
    return 0;
}
