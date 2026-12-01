#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "hls.h"

static audio_language_t tagged_language(const char *text)
{
    if (!text || !text[0]) return AUDIO_UNSPECIFIED;
    size_t len = strcspn(text, " -_(");
    if ((len == 2 && !strncasecmp(text, "en", len)) || (len == 3 && !strncasecmp(text, "eng", len)) ||
        (len == 7 && !strncasecmp(text, "english", len))) return AUDIO_ENGLISH;
    if ((len == 2 && !strncasecmp(text, "ja", len)) || (len == 3 && !strncasecmp(text, "jpn", len)) ||
        (len == 8 && !strncasecmp(text, "japanese", len))) return AUDIO_JAPANESE;
    return AUDIO_UNSPECIFIED;
}

audio_language_t audio_language(const char *language, const char *name)
{
    if (language && language[0] && strcasecmp(language, "und") && strcasecmp(language, "mul"))
        return tagged_language(language);
    return tagged_language(name);
}

const char *hls_language_attribute(audio_language_t language)
{
    if (language == AUDIO_ENGLISH) return "LANGUAGE=\"en\",";
    if (language == AUDIO_JAPANESE) return "LANGUAGE=\"ja\",";
    return "";
}

int hls_attr(const char *line, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    const char *p = strchr(line, ':');
    if (!p) return 0;
    size_t keylen = strlen(key);
    for (p++; *p && *p != '\r' && *p != '\n';) {
        p += strspn(p, " ,\t");
        const char *end = p + strcspn(p, "=,\r\n");
        if (*end != '=') break;
        const char *value = end + 1;
        int quoted = *value == '"';
        value += quoted;
        size_t len = strcspn(value, quoted ? "\"\r\n" : ",\r\n");
        if ((size_t)(end - p) == keylen && !memcmp(p, key, keylen)) {
            if (len >= cap) len = cap - 1;
            memcpy(out, value, len);
            out[len] = 0;
            return 1;
        }
        p = value + len;
        if (quoted && *p == '"') p++;
    }
    return 0;
}

/* Copy one line so attribute scans never run into the next tag. */
static const char *next_line(const char *p, char *line, size_t cap)
{
    const char *end = p + strcspn(p, "\n");
    size_t len = (size_t)(end - p);
    while (len && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
    if (len >= cap) len = cap - 1;
    memcpy(line, p, len);
    line[len] = 0;
    return *end ? end + 1 : end;
}

static int select_audio(const char *master, const char *group, int dub, hls_variant_t *variant)
{
    int best = -1, japanese = 0;
    char line[4096];
    for (const char *p = master; *p;) {
        if (strncmp(p, "#EXT-X-MEDIA:", 13)) { p += strcspn(p, "\n"); if (*p) p++; continue; }
        p = next_line(p, line, sizeof line);
        char type[16], id[128], language[32], name[128], automatic[8], uri[2048];
        if (!hls_attr(line, "TYPE", type, sizeof type) || strcmp(type, "AUDIO") ||
            !hls_attr(line, "GROUP-ID", id, sizeof id) || strcmp(id, group)) continue;
        hls_attr(line, "LANGUAGE", language, sizeof language);
        hls_attr(line, "NAME", name, sizeof name);
        audio_language_t lang = audio_language(language, name);
        if (dub && lang == AUDIO_JAPANESE) { japanese = 1; continue; }
        hls_attr(line, "URI", uri, sizeof uri);
        if (!dub && !uri[0]) continue;
        hls_attr(line, "DEFAULT", automatic, sizeof automatic);
        int score = (dub && lang == AUDIO_ENGLISH ? 2 : 0) + !strcmp(automatic, "YES");
        if (score > best) {
            best = score;
            strcpy(variant->audio, uri);
            variant->language = lang;
        }
    }
    return japanese && best < 0 ? HLS_NO_DUB : 0;
}

int hls_pick_variant(const char *master, int maxq, int dub, hls_variant_t *out)
{
    int best = -1, rejected = 0;
    char line[2048], inf[1024] = "";
    memset(out, 0, sizeof *out);
    for (const char *p = master; *p;) {
        p = next_line(p, line, sizeof line);
        if (!strncmp(line, "#EXT-X-STREAM-INF:", 18)) {
            size_t len = strnlen(line, sizeof inf - 1);
            memcpy(inf, line, len);
            inf[len] = 0;
            continue;
        }
        if (!inf[0] || !line[0] || line[0] == '#') continue;
        char codecs[256], res[32], group[128], bandwidth[32];
        hls_attr(inf, "CODECS", codecs, sizeof codecs);
        hls_attr(inf, "RESOLUTION", res, sizeof res);
        hls_attr(inf, "AUDIO", group, sizeof group);
        hls_attr(inf, "BANDWIDTH", bandwidth, sizeof bandwidth);
        inf[0] = 0;
        if (codecs[0] && !strstr(codecs, "avc1") && !strstr(codecs, "avc3")) continue;
        if (strstr(codecs, "hvc1") || strstr(codecs, "hev1") || strstr(codecs, "av01") ||
            strstr(codecs, "vp09") || strstr(codecs, "dvh")) continue;
        size_t width_len = strcspn(res, "x");
        int w = atoi(res), h = res[width_len] ? atoi(res + width_len + 1) : 0;
        int bw = atoi(bandwidth);
        int score = h && h <= maxq && w <= (maxq > 480 ? 1920 : 1152) ? 100000 + h :
                    h ? 50000 - h : 1000 + bw / 1000;
        hls_variant_t variant = { .width = w, .height = h, .bandwidth = bw };
        if (group[0] && select_audio(master, group, dub, &variant) == HLS_NO_DUB) {
            rejected = 1;
            continue;
        }
        if (dub && variant.language == AUDIO_ENGLISH) score += 10000;
        if (score > best || (score == best && bw > out->bandwidth)) {
            best = score;
            strcpy(variant.video, line);
            *out = variant;
        }
    }
    if (best >= 0) return 0;
    return rejected ? HLS_NO_DUB : HLS_NO_VARIANT;
}
