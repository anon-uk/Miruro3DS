#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <curl/curl.h>
#include "net.h"
#include "pb.h"
#include "scrape.h"
#include "hls.h"

static void make_source(source_t *s, const char *base, const char *path, const char *track)
{
    snprintf(s->url, sizeof s->url, "%s%s", base, path);
    snprintf(s->provider, sizeof s->provider, "%s", path);
    snprintf(s->track, sizeof s->track, "%s", track);
    s->hls = 1;
}

static size_t count_headers(char *data, size_t size, size_t count, void *arg)
{
    size_t len = size * count;
    if (len >= 5 && !memcmp(data, "HTTP/", 5)) (*(int *)arg)++;
    return len;
}

static double now(void)
{
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *cancel_download(void *arg)
{
    const struct timespec delay = { .tv_nsec = 200000000 };
    nanosleep(&delay, NULL);
    atomic_store((atomic_int *)arg, 1);
    return NULL;
}

static void check_cancel(const char *base)
{
    char url[256], err[CURL_ERROR_SIZE];
    long status;
    atomic_int cancel = 0;
    pthread_t thread;
    snprintf(url, sizeof url, "%s/slow-subtitles", base);
    assert(!pthread_create(&thread, NULL, cancel_download, &cancel));
    double start = now();
    assert(!net_get_cancel(url, NULL, NULL, &cancel, &status, NULL, err, sizeof err));
    assert(now() - start < 2);
    assert(!pthread_join(thread, NULL));
}

static void check_dub(const char *base)
{
    static const char master[] =
        "#EXTM3U\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"main\",LANGUAGE=\"ja\",NAME=\"Japanese\",DEFAULT=YES,URI=\"ja.m3u8\"\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"main\",ASSOC-LANGUAGE=\"ja\",LANGUAGE=\"en-US\",NAME=\"English, Stereo\",URI=\"en.m3u8\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=10000,RESOLUTION=640x480,AUDIO=\"main\"\nvideo.m3u8\n";
    hls_variant_t variant;
    assert(!hls_pick_variant(master, 480, 0, &variant) && !strcmp(variant.audio, "ja.m3u8"));
    assert(!hls_pick_variant(master, 480, 1, &variant) && !strcmp(variant.audio, "en.m3u8"));
    assert(variant.language == AUDIO_ENGLISH);
    assert(audio_language("eng", NULL) == AUDIO_ENGLISH);
    assert(audio_language("und", "English (US)") == AUDIO_ENGLISH);
    assert(audio_language("jpn", "English subtitles") == AUDIO_JAPANESE);

    source_t sources[2] = {0};
    char err[160];
    make_source(&sources[0], base, "/japanese-only", "dub");
    make_source(&sources[1], base, "/untagged", "dub");
    assert(ani_pick(sources, 1, 720, err, sizeof err) < 0 && strstr(err, "no dubbed audio"));
    assert(ani_pick(sources, 2, 720, err, sizeof err) == 1);
}

int main(int argc, char **argv)
{
    assert(argc == 3 && !net_init(NULL));
    char url[256], err[CURL_ERROR_SIZE];
    long status = 0;

    char *body = net_get("http://adnxs.com.allowed.test/ok", NULL, &status, NULL, err, sizeof err);
    assert(body && status == 200 && !strcmp(body, "ok"));
    free(body);
    assert(!net_get("http://Sub.AdNxS.CoM./blocked", NULL, &status, NULL, err, sizeof err));
    assert(status == 0 && strstr(err, "network filter"));
    assert(!net_get("file:///unused", NULL, &status, NULL, err, sizeof err));

    snprintf(url, sizeof url, "%s/relative", argv[1]);
    void *conn = pb_conn_acquire(url);
    CURL *easy = pb_conn_easy(conn);
    assert(easy);
    int headers = 0;
    pb_conn_headers(conn, count_headers, &headers);
    curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
    assert(pb_conn_perform(conn, url, err, NULL, NULL, NULL) == CURLE_OK);
    assert(headers == 2);
    pb_conn_release(conn, url, 1);

    void *reuse = NULL;
    assert(!net_save(url, NULL, NULL, argv[2], NULL, NULL, err, sizeof err, &reuse));
    snprintf(url, sizeof url, "%s/chain", argv[1]);
    assert(!net_get(url, NULL, &status, NULL, err, sizeof err));
    assert(status == 0 && strstr(err, "network filter"));
    assert(net_save(url, NULL, NULL, argv[2], NULL, NULL, err, sizeof err, &reuse) == NET_SAVE_BLOCKED);
    assert(!reuse && access(argv[2], F_OK) == -1);

    snprintf(url, sizeof url, "%s/file", argv[1]);
    assert(!net_get(url, NULL, &status, NULL, err, sizeof err));

    source_t race[2] = {0};
    make_source(&race[0], argv[1], "/slow", "sub");
    make_source(&race[1], argv[1], "/fast", "sub");
    double start = now();
    assert(ani_pick(race, 2, 720, err, sizeof err) == 1);
    double elapsed = now() - start;
    assert(elapsed < 2 && race[0].height == 0 && race[1].height == 720);
    printf("Mirror selected in %.2f s with a 4 s alternative\n", elapsed);
    race[1].height = -3;
    assert(ani_pick(race, 2, 720, err, sizeof err) == 0);

    source_t quality[3] = {0};
    make_source(&quality[0], argv[1], "/360", "ssub");
    make_source(&quality[1], argv[1], "/480", "ssub");
    make_source(&quality[2], argv[1], "/other-group", "sub");
    assert(ani_pick(quality, 3, 720, err, sizeof err) == 1);
    assert(quality[1].height == 480 && quality[2].height == 0);

    check_dub(argv[1]);
    check_cancel(argv[1]);
    net_exit();
    puts("Network filter, redirects, connection reuse, and stream selection passed");
    return 0;
}
