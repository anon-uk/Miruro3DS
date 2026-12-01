#ifndef HLS_H
#define HLS_H
#include <stddef.h>

typedef enum { AUDIO_UNSPECIFIED, AUDIO_ENGLISH, AUDIO_JAPANESE } audio_language_t;
audio_language_t audio_language(const char *language, const char *name);
const char *hls_language_attribute(audio_language_t language);

int hls_attr(const char *line, const char *key, char *out, size_t cap);

typedef struct {
    char video[2048], audio[2048];
    int width, height, bandwidth;
    audio_language_t language;
} hls_variant_t;

enum { HLS_NO_VARIANT = -1, HLS_NO_DUB = -4 };
int hls_pick_variant(const char *master, int maxq, int dub, hls_variant_t *out);
#endif
