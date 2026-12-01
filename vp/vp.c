/*
 * Video player core. Threads:
 *   reader  - av_read_frame() into per-stream packet queues (network bound)
 *   decoder - MVD hardware H.264 into a small ring of screen-sized frames,
 *             audio decode into NDSP wave buffers (runs on core 2 on New 3DS)
 *   main    - picks the frame due at the audio clock, draws the top screen,
 *             handles buttons (A pause, B back, LEFT/RIGHT seek 10 s)
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <malloc.h>
#include "libavformat/avformat.h"
#include "libavcodec/avcodec.h"
#include "libswresample/swresample.h"
#include "libavutil/base64.h"
#include "libavutil/channel_layout.h"
#include "libavutil/opt.h"
#include <citro2d.h>
#include "vp.h"
#include "overlay.h"
#include "hls.h"

#define TOP_W 400
#define TOP_H 240
#define SUB_TEX_H 256
#define SIG_N 240
#define VRING 6                 /* decoded frames waiting for display */
#define NBUF 20                 /* NDSP wave buffers */
#define BUF_FRAMES 2048         /* stereo s16 frames per wave buffer */
#define PKT_OVERHEAD 256        /* heap per queued packet besides its data: AVPacket, buffer refs, padding, node */
#define MEM_RESERVE (16u << 20) /* heap left free while buffering: ffmpeg/hls, download rings, fragmentation */
#define MEM_MIN (4u << 20)      /* smallest buffer budget */
#define AUD_CH 0

/* free bytes in the app heap: what malloc has not taken from the system yet plus its free lists */
extern u32 __ctru_heap_size;
static size_t heap_free(void)
{
    struct mallinfo mi = mallinfo();
    size_t used = mi.arena > mi.fordblks ? mi.arena - mi.fordblks : 0;
    return used < __ctru_heap_size ? __ctru_heap_size - used : 0;
}

static const vp_ui *g_ui;
void vp_set_ui(const vp_ui *ui) { g_ui = ui; }
volatile int vp_quit_req;
int vp_max_h = 480;   /* hls: largest variant height to prefer (smallest variant if none fits) */
int vp_sub_w = 400;
const char *vp_master_url, *vp_master_text;
volatile u32 vp_inject_keys;
volatile double vp_seek_req = -1;
double vp_start_at;
int vp_wide;
int vp_gain = 100;

void vp_log(const char *fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_ui && g_ui->log) g_ui->log(b); else { fputs(b, stderr); fputc('\n', stderr); }
}

/* ------------------------------------------------------------------ packet queue */
typedef struct pnode { AVPacket *p; struct pnode *next; } pnode;
typedef struct { pnode *head, *tail; int count; size_t bytes; } pqueue;

typedef struct {
    /* shared state */
    LightLock lock;
    volatile int quit, reader_eof, decoder_done, seek_req, reader_parked, decoder_parked, audio_parked;
    double seek_to;
    int reader_err;
    pqueue vq, aq;              /* read ahead, not decoded yet */
    pqueue pv, pa;              /* already decoded, kept for seeking back without the network */
    size_t cap_ahead, cap_past; /* byte budgets of the two (from the free heap at start) */

    AVFormatContext *fmt;
    int vidx, aidx;
    double vtb, atb;            /* time bases */
    double start_time;

    /* video */
    AVCodecParameters *vpar;
    int mvd_ok, mvd_first, need_key;
    int pw, ph;                 /* padded coded size */
    int ow, oh;                 /* MVD output size */
    int vis_w, vis_h, ox, oy;   /* visible area on screen */
    int src_w, src_h;           /* size of the frames in the ring */
    int scr_w;                  /* top screen width: 400, or 800 in wide mode */
    int pic_w, pic_h;           /* the picture inside the decoded frame (MVD may shrink it) */
    u8 *mvd_in; size_t mvd_in_cap;
    u8 *mvd_out;
    MVDSTD_Config cfg;
    double pts_list[48]; int npts;
    u16 *ring[VRING]; double ring_pts[VRING]; u32 ring_hash[VRING];
    int nslot;                  /* ring slots allocated (<= VRING); one stays free for the GPU */
    int r_head, r_count;
    int avcc, nal_len;

    /* audio */
    AVCodecContext *actx;
    SwrContext *swr;
    AVFrame *aframe;
    int rate;
    ndspWaveBuf wb[NBUF];
    s16 *wbdata;
    double wb_pts[NBUF];
    double clock_last;              /* audio clock never steps back by small amounts */
    int q_head, q_tail;         /* submitted range [q_head, q_tail) */
    int fill;                   /* frames already in wb[q_tail] */
    double next_apts;           /* pts of the next sample to be written */
    int key_wait;               /* after a seek: audio waits until the video's first keyframe is known */
    double audio_from;          /* ... and audio before that keyframe is dropped (< -1e8: off) */
    double last_end_pts;
    int ndsp_ok, audio_started;
    volatile int dphase;            /* debug: what the decoder thread is doing */
    int frames_out, render_fail, nproc, npkt_v, shown, skipped;
    u32 last_hash; int fc_drawn, fc_new, fc_dec0, fps_drawn, fps_new, fps_dec; u64 fps_t;
    int loops, nblit; u64 work_sum, work_max, blit_sum, blit_max, vbl_sum;   /* debug timing */
    double last_cpts, dp_min, dp_max, dc_min, dc_max, prev_clock; char ptslog[400]; int nptslog;
    int nsig; u8 sig[SIG_N][16]; float sig_pts[SIG_N];
    Result last_r, last_rr;
    int drain, n_proc_out, n_render_out, n_drain_out;   /* MVD output bookkeeping */

    /* GPU display (like Core-2-Extreme's player): the full-size decoded frame is copied into
     * tiled RGB565 textures (at most 1024x1024 each) and drawn scaled with linear filtering */
    C3D_RenderTarget *target;
    int ntx, nty, tx[4], ty[4], tw[4], th[4];       /* tile grid over the padded picture */
    C3D_Tex rtex[16];           /* the frame on screen, rearranged by the GPU's transfer engine */
    u16 *stage;                 /* tile columns cut out of the frame (contiguous), per tile */
    Tex3DS_SubTexture rsub[16];
    int stex_ok, srows, gpu_ok, c2d_ok;
    u64 cp_sum, cp_max, dec_sum, dec_max; int ncp, ndec;   /* debug timing: frame copy, packet decode */
    double av_sum, av_min, av_max; int nav;               /* debug: audio clock minus shown frame time */
    volatile double late;       /* how far the picture on screen is behind the audio clock (s) */
    int catching_up, n_skipped_dec, skip_to_key;
    C3D_Tex stex;               /* subtitle text, (512 | 1024) x 256 RGBA8 */
    int sw, stw;                /* subtitle mask width (400 / 800) and texture width */
} vp_ctx;

static void pq_push(vp_ctx *c, pqueue *q, AVPacket *p)
{
    pnode *n = malloc(sizeof *n);
    n->p = p; n->next = NULL;
    LightLock_Lock(&c->lock);
    if (q->tail) q->tail->next = n; else q->head = n;
    q->tail = n;
    q->count++;
    q->bytes += p->size + PKT_OVERHEAD;
    LightLock_Unlock(&c->lock);
}
static AVPacket *pq_pop(vp_ctx *c, pqueue *q)
{
    LightLock_Lock(&c->lock);
    pnode *n = q->head;
    AVPacket *p = NULL;
    if (n) {
        q->head = n->next;
        if (!q->head) q->tail = NULL;
        q->count--;
        q->bytes -= n->p->size + PKT_OVERHEAD;
        p = n->p;
        free(n);
    }
    LightLock_Unlock(&c->lock);
    return p;
}
/* packet time in seconds on the player's clock (pts, else dts) */
static double pkt_time(const vp_ctx *c, const AVPacket *p, double tb)
{
    int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
    return ts != AV_NOPTS_VALUE ? ts * tb - c->start_time : -1;
}
/* keep a decoded packet for seeking back; the oldest kept ones go when over budget */
static void past_keep(vp_ctx *c, pqueue *q, AVPacket *p)
{
    pq_push(c, q, p);
    for (;;) {
        LightLock_Lock(&c->lock);
        int over = c->pv.bytes + c->pa.bytes > c->cap_past;
        pqueue *o = NULL;
        if (over) {   /* drop from whichever stream reaches further back */
            if (!c->pa.head) o = &c->pv;
            else if (!c->pv.head) o = &c->pa;
            else o = pkt_time(c, c->pv.head->p, c->vtb) <= pkt_time(c, c->pa.head->p, c->atb) ? &c->pv : &c->pa;
        }
        LightLock_Unlock(&c->lock);
        if (!o) break;
        AVPacket *d = pq_pop(c, o);
        if (!d) break;
        av_packet_free(&d);
    }
}
static void pq_clear(vp_ctx *c, pqueue *q)
{
    AVPacket *p;
    while ((p = pq_pop(c, q))) av_packet_free(&p);
}
static double pq_span(vp_ctx *c, pqueue *q, double tb)
{
    double r = 0;
    LightLock_Lock(&c->lock);
    if (q->head && q->tail && q->head->p->dts != AV_NOPTS_VALUE && q->tail->p->dts != AV_NOPTS_VALUE)
        r = (q->tail->p->dts - q->head->p->dts) * tb;
    LightLock_Unlock(&c->lock);
    return r;
}

/* ------------------------------------------------------------------ helpers */
static char *url_join(const char *base, const char *rel)
{
    char *out;
    if (strstr(rel, "://")) return strdup(rel);
    const char *sch = strstr(base, "://");
    if (!sch) return strdup(rel);
    if (rel[0] == '/' && rel[1] == '/') {
        size_t n = sch - base + 1;
        out = malloc(n + strlen(rel) + 1);
        memcpy(out, base, n); strcpy(out + n, rel);
        return out;
    }
    const char *host_end = sch + 3 + strcspn(sch + 3, "/?#");
    if (rel[0] == '/') {
        size_t n = host_end - base;
        out = malloc(n + strlen(rel) + 1);
        memcpy(out, base, n); strcpy(out + n, rel);
        return out;
    }
    const char *q = base + strcspn(base, "?#");
    const char *slash = q;
    while (slash > host_end && slash[-1] != '/') slash--;
    size_t n = slash > host_end ? (size_t)(slash - base) : (size_t)(host_end - base);
    out = malloc(n + 1 + strlen(rel) + 1);
    memcpy(out, base, n);
    if (slash <= host_end) out[n++] = '/';
    strcpy(out + n, rel);
    return out;
}

/* Reduce the master to the requested variant and audio before FFmpeg probes it. */
static char *hls_choose(const char *url, int dub, int *no_dub)
{
    long status;
    const char *master = vp_master_url && !strcmp(url, vp_master_url) ? vp_master_text : NULL;
    char *fetched = NULL;
    if (!master) master = fetched = vp_fetch_text(url, &status);
    if (!master) return NULL;
    hls_variant_t variant;
    int result = hls_pick_variant(master, vp_max_h, dub, &variant);
    free(fetched);
    if (result < 0) {
        *no_dub = result == HLS_NO_DUB;
        return NULL;   /* media playlist or no supported variant */
    }
    char *vuri = url_join(url, variant.video);
    vp_log("hls: picked variant (%dp, %d bps)", variant.height, variant.bandwidth);
    if (!variant.audio[0] || !vuri) return vuri;
    char *aabs = url_join(url, variant.audio);
    if (!aabs) { free(vuri); return NULL; }

    /* Fetch the audio playlist while FFmpeg opens the video playlist. */
    vp_net_prefetch_url(aabs);
    size_t cap = strlen(vuri) + strlen(aabs) + 512;
    char *m3u = malloc(cap);
    if (!m3u) { free(vuri); free(aabs); return NULL; }
    snprintf(m3u, cap,
             "#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"a\",DEFAULT=YES,AUTOSELECT=YES,%sURI=\"%s\"\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=%d,AUDIO=\"a\"\n%s\n", hls_language_attribute(variant.language), aabs,
             variant.bandwidth ? variant.bandwidth : 1000000, vuri);
    free(vuri); free(aabs);
    size_t len = strlen(m3u);
    size_t b64 = AV_BASE64_SIZE(len);
    char *out = malloc(64 + b64);
    if (out) {
        strcpy(out, "data:application/vnd.apple.mpegurl;base64,");
        av_base64_encode(out + strlen(out), b64, (const uint8_t *)m3u, len);
    }
    free(m3u);
    return out;
}

static int interrupt_cb(void *u) { return vp_net_interrupted(); }

/* ------------------------------------------------------------------ audio */
static void audio_reclaim(vp_ctx *c)
{
    while (c->q_head != c->q_tail && c->wb[c->q_head].status == NDSP_WBUF_DONE)
        c->q_head = (c->q_head + 1) % NBUF;
}
static int audio_queued(vp_ctx *c) { return (c->q_tail - c->q_head + NBUF) % NBUF; }
static double audio_clock(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    audio_reclaim(c);
    double t;
    if (c->q_head == c->q_tail) t = c->last_end_pts;
    else {
        /* NDSP updates the playing buffer's sequence id together with the sample position; the DONE
         * flags used for q_head lead/lag them at every buffer boundary (every 46 ms), which made the
         * clock jump +-1 buffer and the display dropped about half of the video frames as late */
        u16 seq = ndspChnGetWaveBufSeq(AUD_CH);
        u32 pos = ndspChnGetSamplePos(AUD_CH);
        int found = -1;
        for (int i = 0; i < NBUF; i++)
            if (c->wb[i].sequence_id == seq && c->wb[i].nsamples) { found = i; break; }
        if (found >= 0) t = c->wb_pts[found] + (double)pos / c->rate;
        else t = c->wb_pts[c->q_head] + (double)pos / c->rate;
    }
    if (t < c->clock_last && c->clock_last - t < 0.25) t = c->clock_last;   /* jitter, not a seek */
    c->clock_last = t;
    LightLock_Unlock(&c->lock);
    return t;
}
static double audio_ahead(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    audio_reclaim(c);
    double s = audio_queued(c) * (double)BUF_FRAMES / c->rate;
    LightLock_Unlock(&c->lock);
    return s;
}
static int audio_free_slots(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    audio_reclaim(c);
    int f = (NBUF - 1) - audio_queued(c);
    LightLock_Unlock(&c->lock);
    return f;
}
static void audio_submit(vp_ctx *c)
{
    if (!c->fill) return;
    ndspWaveBuf *b = &c->wb[c->q_tail];
    b->nsamples = c->fill;
    DSP_FlushDataCache(b->data_pcm16, c->fill * 4);
    LightLock_Lock(&c->lock);
    c->last_end_pts = c->wb_pts[c->q_tail] + (double)c->fill / c->rate;
    ndspChnWaveBufAdd(AUD_CH, b);
    c->q_tail = (c->q_tail + 1) % NBUF;
    LightLock_Unlock(&c->lock);
    c->fill = 0;
}
/* append decoded samples; returns 0 when the queue is full (try again later) */
static int audio_room(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    audio_reclaim(c);
    int ok = audio_queued(c) < NBUF - 1;
    LightLock_Unlock(&c->lock);
    return ok;
}
static void audio_write(vp_ctx *c, const s16 *pcm, int frames)
{
    while (frames > 0) {
        while (!audio_room(c) && !c->quit && !c->seek_req) svcSleepThread(4000000);
        if (c->quit || c->seek_req) return;
        if (c->fill == 0) c->wb_pts[c->q_tail] = c->next_apts;
        int n = BUF_FRAMES - c->fill;
        if (n > frames) n = frames;
        s16 *dst = c->wb[c->q_tail].data_pcm16 + c->fill * 2;
        memcpy(dst, pcm, n * 4);
        if (vp_gain != 100) {   /* louder than decoded: scale and clip (quiet streams) */
            int g = vp_gain * 1024 / 100;
            for (int i = 0; i < n * 2; i++) {
                int v = (dst[i] * g) >> 10;
                dst[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
            }
        }
        c->fill += n; pcm += n * 2; frames -= n;
        c->next_apts += (double)n / c->rate;
        if (c->fill == BUF_FRAMES) audio_submit(c);
    }
}
static void audio_decode(vp_ctx *c, AVPacket *p)
{
    if (avcodec_send_packet(c->actx, p) < 0) return;
    while (avcodec_receive_frame(c->actx, c->aframe) == 0) {
        AVFrame *f = c->aframe;
        int64_t ts = f->best_effort_timestamp;
        if (ts != AV_NOPTS_VALUE) {
            double t = ts * c->atb - c->start_time;
            if (fabs(t - c->next_apts) > 0.15) { audio_submit(c); c->next_apts = t; }
        }
        int maxout = swr_get_out_samples(c->swr, f->nb_samples);
        s16 *tmp = malloc(maxout * 4 + 64);
        uint8_t *outp[1] = { (uint8_t *)tmp };
        int got = swr_convert(c->swr, outp, maxout, (const uint8_t **)f->extended_data, f->nb_samples);
        if (got > 0) audio_write(c, tmp, got);
        free(tmp);
    }
}

/* decode one queued audio packet; 0 = none queued. After a seek the picture can only start at the
 * next keyframe (with these HLS streams up to a whole segment after the target), so audio before
 * it is dropped and both start there together. */
static int audio_step(vp_ctx *c)
{
    AVPacket *p = pq_pop(c, &c->aq);
    if (!p) return 0;
    if (c->audio_from > -1e8) {
        int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
        if (ts != AV_NOPTS_VALUE) {
            double t = ts * c->atb - c->start_time, d = p->duration > 0 ? p->duration * c->atb : 0;
            if (t + d <= c->audio_from) { past_keep(c, &c->pa, p); return 1; }
        }
        c->audio_from = -1e9;
    }
    audio_decode(c, p);
    past_keep(c, &c->pa, p);
    return 1;
}

/* ------------------------------------------------------------------ video (MVD) */
static int round_up16(int v) { return (v + 15) & ~15; }

static int video_setup(vp_ctx *c)
{
    int w = c->vpar->width, h = c->vpar->height;
    c->pw = round_up16(w); c->ph = round_up16(h);
    /* citro2d draws in 400x240 coordinates on the top screen also in wide mode (the 800 px
     * target just has twice the pixels across), so the layout is the same in both */
    double s = fmin((double)TOP_W / w, (double)TOP_H / h);
    c->vis_w = (int)(w * s) & ~1; c->vis_h = (int)(h * s) & ~1;
    if (c->vis_w > TOP_W) c->vis_w = TOP_W;
    if (c->vis_h > TOP_H) c->vis_h = TOP_H;
    c->ox = (TOP_W - c->vis_w) / 2; c->oy = (TOP_H - c->vis_h) / 2;
    /* MVD's output is at most 1024 x 480. Its scaler drops whole lines (stair steps, rows one step
     * above black in dark scenes when it shrinks a lot), so up to that size it decodes at full size
     * and the GPU scales, with filtering. Larger video is shrunk by MVD first, to exactly half
     * where possible: half size is far cheaper for MVD than odd factors (busy 3D 720p took 42-45 ms
     * a frame at 1024x576 or 864x480, too slow for 30 fps, but 34-36 ms at 640x352, with no frames
     * left out). The GPU's averaging hides the lines MVD drops; 800 px mode stretches 640 a little. */
    if (c->pw > 1024 || c->ph > 480) {
        double f = fmin(640.0 / c->pw, 360.0 / c->ph);   /* 1280x720 -> 640x352 */
        c->ow = (((int)(c->pw * f)) + 15) & ~15;
        if (c->ow > 1024) c->ow = 1024;
        c->oh = (int)(c->ph * f) & ~15;
        c->pic_w = w * c->ow / c->pw; c->pic_h = h * c->oh / c->ph;
    } else {
        c->ow = c->pw; c->oh = c->ph;
        c->pic_w = w; c->pic_h = h;
    }

    /* MVD's work buffer must hold every reference frame the stream may use, and the mvd module
     * does not check it. Size it like MVDSTD:CalculateWorkBufSize does with a
     * level: frame = macroblocks * 384 bytes, refs = the level's DPB limit / macroblocks (max 16),
     * (refs + 1) frames, plus 1/6, plus a safety margin. Unknown or high levels count as 4.2. */
    int mbs = (c->pw / 16) * (c->ph / 16), lvl = c->vpar->level;
    int dpb = lvl > 0 && lvl <= 30 ? 8100 : lvl == 31 ? 18000 : lvl == 32 ? 20480 :
              (lvl == 40 || lvl == 41) ? 32768 : 34816;
    int refs = dpb / mbs; if (refs > 16) refs = 16; if (refs < 1) refs = 1;
    u32 need = (u32)mbs * 384 * (refs + 1); need += need / 6; need += 0x2000;
    if (need < MVD_DEFAULT_WORKBUF_SIZE) need = MVD_DEFAULT_WORKBUF_SIZE;
    vp_log("mvd work buffer %lu KB (level %d, %d refs, linear free %lu KB)", (unsigned long)(need >> 10), lvl, refs,
           (unsigned long)(linearSpaceFree() >> 10));
    Result r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, need, NULL);
    if (r && c->ph <= 736)   /* 720p and smaller ran fine with up to 14 MB before: old fallback */
        for (int mb = 14; mb >= 5 && r; mb--)
            r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, mb * 1000000, NULL);
    if (r) { vp_log("mvdstdInit failed: %08lx (needed %lu KB, linear free %lu KB)", r, (unsigned long)(need >> 10),
                    linearSpaceFree() / 1024); return -1; }
    c->mvd_ok = 1;
    c->src_w = c->ow; c->src_h = c->oh;
    c->ntx = c->nty = 1;
    c->tx[0] = c->ty[0] = 0;
    for (c->tw[0] = 8; c->tw[0] < c->ow; c->tw[0] <<= 1) ;
    for (c->th[0] = 8; c->th[0] < c->oh; c->th[0] <<= 1) ;
    c->nslot = 0;
    /* frames in linear memory: MVD decodes straight into the next free one and the GPU's transfer
     * engine reads them (+4 KB: a tile transfer may read a little past the last row) */
    for (int i = 0; i < VRING; i++) {
        c->ring[i] = linearAlloc(c->ow * c->oh * 2 + 4096);
        if (!c->ring[i]) break;
        c->nslot++;
    }
    c->mvd_out = (u8 *)c->ring[0];
    c->stage = c->tw[0] != c->ow ? linearAlloc(c->tw[0] * c->oh * 2) : NULL;
    if (c->tw[0] != c->ow && !c->stage) { vp_log("no linear memory for the tile buffer"); return -1; }
    {
        int n = 0;
        for (int a = 0; a < c->nty; a++)
            for (int b = 0; b < c->ntx; b++, n++) {
                C3D_Tex *t = &c->rtex[n];
                if (!C3D_TexInit(t, c->tw[b], c->th[a], GPU_RGB565)) { vp_log("no linear memory for the picture"); return -1; }
                C3D_TexSetFilter(t, GPU_LINEAR, GPU_LINEAR);
                C3D_TexSetWrap(t, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            }
    }
    if (c->nslot < 3) { vp_log("no memory for frames (%d slots, linear free %lu KB)", c->nslot, linearSpaceFree() / 1024); return -1; }
    {   /* what of each tile is picture (the rest is the 16px padding) */
        int w = c->pic_w, h = c->pic_h, n = 0;
        for (int a = 0; a < c->nty; a++)
            for (int b = 0; b < c->ntx; b++, n++) {
                int uw = w - c->tx[b], uh = h - c->ty[a];
                if (uw > c->tw[b]) uw = c->tw[b];
                if (uh > c->th[a]) uh = c->th[a];
                if (uw < 0) uw = 0;
                if (uh < 0) uh = 0;
                Tex3DS_SubTexture *st = &c->rsub[n];
                st->width = uw; st->height = uh;
                st->left = 0; st->top = 1.0f;
                st->right = (float)uw / c->tw[b];
                st->bottom = 1.0f - (float)uh / c->th[a];
            }
    }
    mvdstdGenerateDefaultConfig(&c->cfg, c->pw, c->ph, c->ow, c->oh, NULL, NULL, NULL);
    c->mvd_first = 1;
    c->need_key = 1;
    c->avcc = c->vpar->extradata_size > 7 && c->vpar->extradata[0] == 1;
    c->nal_len = c->avcc ? (c->vpar->extradata[4] & 3) + 1 : 4;
    vp_log("video %dx%d -> %dx%d on screen (mvd out %dx%d, %dx%d tiles, %d slots, %s)", w, h, c->vis_w, c->vis_h, c->ow, c->oh,
           c->ntx, c->nty, c->nslot, c->avcc ? "mp4/avcC" : "annex-b");
    return 0;
}


static u8 *mvd_buf(vp_ctx *c, size_t need)
{
    if (need > c->mvd_in_cap) {
        if (c->mvd_in) linearFree(c->mvd_in);
        c->mvd_in_cap = need + 65536;
        c->mvd_in = linearAlloc(c->mvd_in_cap);
        if (!c->mvd_in) c->mvd_in_cap = 0;
    }
    return c->mvd_in;
}

static size_t put_nal(u8 *dst, const u8 *src, size_t n)
{
    dst[0] = 0; dst[1] = 0; dst[2] = 1;
    memcpy(dst + 3, src, n);
    return n + 3;
}

static void pts_insert(vp_ctx *c, double t)
{
    if (c->npts == 48) { memmove(c->pts_list, c->pts_list + 1, 47 * sizeof(double)); c->npts--; }
    int i = c->npts;
    while (i > 0 && c->pts_list[i - 1] > t) { c->pts_list[i] = c->pts_list[i - 1]; i--; }
    c->pts_list[i] = t;
    c->npts++;
}
#define PTS_UNSET (-1000.0)
static double pts_take_min(vp_ctx *c);
/* lock held: give the first n queued frames (display order) their timestamps */
static void label_queue(vp_ctx *c, int n)
{
    for (int k = 0; k < n && k < c->r_count; k++) {
        int i = (c->r_head + k) % c->nslot;
        if (c->ring_pts[i] != PTS_UNSET) continue;
        double t = c->npts ? pts_take_min(c) : -1;
        c->ring_pts[i] = t;
        if (vp_debug && t >= 0) {   /* timestamp spacing check */
            double dp = t - c->last_cpts;
            if (c->last_cpts > 0) { if (dp < c->dp_min) c->dp_min = dp; if (dp > c->dp_max) c->dp_max = dp; }
            c->last_cpts = t;
            if (c->nptslog < 16) {
                size_t L = strlen(c->ptslog);
                snprintf(c->ptslog + L, sizeof c->ptslog - L, "%.3f ", t);
                if (++c->nptslog == 16) vp_log("first frame pts: %s", c->ptslog);
            }
        }
    }
}
static double pts_take_min(vp_ctx *c)
{
    if (!c->npts) return -1;
    double t = c->pts_list[0];
    memmove(c->pts_list, c->pts_list + 1, (c->npts - 1) * sizeof(double));
    c->npts--;
    return t;
}

/* marker pixels in the output corners: changed = MVD wrote a picture */
#define MVD_MARK 0x1111
static void mark_lines(vp_ctx *c, int flush)
{
    u16 *o = (u16 *)c->mvd_out; int w = c->src_w, h = c->src_h;
    u16 *px[4] = { o, o + w - 1, o + (h - 1) * w, o + h * w - 1 };
    for (int i = 0; i < 4; i++) {
        u32 a = (u32)px[i] & ~31u;
        if (flush) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, a, 32);
        else svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, a, 32);
    }
}
static void mvd_target(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    int slot = (c->r_head + c->r_count) % c->nslot;
    LightLock_Unlock(&c->lock);
    c->mvd_out = (u8 *)c->ring[slot];
    c->cfg.physaddr_outdata0 = osConvertVirtToPhys(c->mvd_out);
}
static void mvd_mark(vp_ctx *c)
{
    mvd_target(c);
    u16 *o = (u16 *)c->mvd_out; int w = c->src_w, h = c->src_h;
    o[0] = o[w - 1] = o[(h - 1) * w] = o[h * w - 1] = MVD_MARK;
    mark_lines(c, 1);
}
static int mvd_written(vp_ctx *c)
{
    u16 *o = (u16 *)c->mvd_out; int w = c->src_w, h = c->src_h;
    mark_lines(c, 0);
    return o[0] != MVD_MARK || o[w - 1] != MVD_MARK || o[(h - 1) * w] != MVD_MARK || o[h * w - 1] != MVD_MARK;
}
static void mvd_set_out(vp_ctx *c)
{
    c->cfg.physaddr_outdata0 = osConvertVirtToPhys(c->mvd_out);
    MVDSTD_SetConfig(&c->cfg);
}
/* ask MVD for a pending picture; 1 = one was written to mvd_out */
static int mvd_render_one(vp_ctx *c)
{
    mvd_mark(c);
    for (int spin = 0; spin < 500 && !c->quit; spin++) {
        Result r = mvdstdRenderVideoFrame(&c->cfg, false);   /* stock libctru refuses NULL (-1) */
        if (mvd_written(c)) return 1;
        if (r == MVD_STATUS_BUSY) { svcSleepThread(200000); continue; }
        if (r != MVD_STATUS_OK && r != 0) {
            c->last_rr = r;
            if (c->render_fail++ < 5) vp_log("mvd render failed %08lx", r);
            /* only a real MVD error (not libctru's -1..-3 argument errors) means scaling was refused */
        }
        return 0;
    }
    return 0;
}
/* copy the picture in mvd_out into the display queue (waits for a free slot); 0 = quit/seek */
static int mvd_emit(vp_ctx *c)
{
    c->dphase = 6;
    if (c->quit || c->seek_req) return 0;
    int slot = 0;
    while (slot < c->nslot - 1 && c->ring[slot] != (u16 *)c->mvd_out) slot++;
    {   /* a few points of the picture for the 'new frames' counter */
        u16 *o = (u16 *)c->mvd_out;
        u32 n = c->src_w * c->src_h, h = 2166136261u;
        for (int k = 1; k < 16; k++) {
            u16 *px = o + n / 16 * k + c->src_w / 2;
            svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)px & ~31u, 32);
            h ^= *px; h *= 16777619u;
        }
        c->ring_hash[slot] = h;
    }
    /* no timestamp yet: label_queue gives the smallest pending pts when the display takes it */
    LightLock_Lock(&c->lock);
    c->ring_pts[slot] = PTS_UNSET;
    c->r_count++;
    LightLock_Unlock(&c->lock);
    if (c->frames_out++ == 0) vp_log("first frame decoded");
    /* the next picture needs a free slot that is not the one on screen: wait for room.
     * Keep the sound going meanwhile: after a seek the audio starts at the target but the video
     * only at the next keyframe, and the display takes frames only when the audio clock reaches
     * them (the audio has its own thread) */
    for (;;) {
        LightLock_Lock(&c->lock);
        int full = c->r_count >= c->nslot - 1;
        LightLock_Unlock(&c->lock);
        if (!full || c->quit || c->seek_req) break;
        svcSleepThread(3000000);
    }
    return 1;
}

static int pkt_disposable(vp_ctx *c, const AVPacket *p)
{
    const u8 *d = p->data;
    int n = p->size, slices = 0;
    if (p->flags & AV_PKT_FLAG_KEY) return 0;
    if (c->avcc) {
        int o = 0;
        while (o + c->nal_len < n) {
            int len = 0;
            for (int i = 0; i < c->nal_len; i++) len = (len << 8) | d[o + i];
            o += c->nal_len;
            if (len <= 0 || o + len > n) break;
            int t = d[o] & 31;
            if (t == 1 || t == 5) { slices++; if (d[o] & 0x60) return 0; }
            o += len;
        }
    } else {
        for (int i = 0; i + 3 < n; i++)
            if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
                int t = d[i + 3] & 31;
                if (t == 1 || t == 5) { slices++; if (d[i + 3] & 0x60) return 0; }
                i += 3;
            }
    }
    return slices > 0;
}

static void video_decode(vp_ctx *c, AVPacket *p)
{
    if (c->need_key) {
        if (!(p->flags & AV_PKT_FLAG_KEY)) return;
        c->need_key = 0;
    }
    const u8 *ex = c->vpar->extradata;
    if (c->mvd_first && c->avcc) {
        /* hand SPS and PPS to the decoder first */
        int nsps = ex[5] & 31, off = 6;
        for (int k = 0; k < 2; k++) {
            int cnt = k == 0 ? nsps : ex[off++];
            for (int i = 0; i < cnt && off + 2 <= c->vpar->extradata_size; i++) {
                int len = (ex[off] << 8) | ex[off + 1];
                off += 2;
                if (off + len > c->vpar->extradata_size) break;
                u8 *b = mvd_buf(c, len + 16);
                size_t n = put_nal(b, ex + off, len);
                Result r = mvdstdProcessVideoFrame(b, n, 0, NULL);
                if (!MVD_CHECKNALUPROC_SUCCESS(r)) vp_log("mvd: param set rejected %08lx", r);
                off += len;
            }
        }
    }
    u8 *b = mvd_buf(c, p->size * 2 + 64);
    if (!b) return;
    size_t n = 0;
    if (c->avcc) {
        int so = 0;
        while (so + c->nal_len <= p->size) {
            int len = 0;
            for (int i = 0; i < c->nal_len; i++) len = (len << 8) | p->data[so + i];
            so += c->nal_len;
            if (len <= 0 || so + len > p->size) break;
            n += put_nal(b + n, p->data + so, len);
            so += len;
        }
    } else {
        memcpy(b, p->data, p->size);
        n = p->size;
    }
    if (vp_debug && c->npkt_v++ < 2) {
        char t[160]; int k = 0;
        for (size_t i = 0; i + 3 < n && k < 150; i++)
            if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) k += snprintf(t + k, sizeof t - k, "%d ", b[i + 3] & 31);
        t[k] = 0;
        vp_log("pkt %d bytes key=%d nal types: %s", p->size, !!(p->flags & AV_PKT_FLAG_KEY), t);
    }
    /* pictures still pending from the last packet come out first */
    if (c->drain) {
        c->dphase = 5;
        while (!c->quit && !c->seek_req && mvd_render_one(c)) {
            c->n_drain_out++;
            if (!mvd_emit(c)) return;
        }
        c->drain = 0;
    }
    if (c->quit || c->seek_req) return;
    mvd_mark(c);
    mvd_set_out(c);
    c->dphase = 4;
    Result r = mvdstdProcessVideoFrame(b, n, 0, NULL);
    c->nproc++;
    c->last_r = r;
    if (c->mvd_first) r = mvdstdProcessVideoFrame(b, n, 0, NULL);
    c->mvd_first = 0;
    if (MVD_CHECKNALUPROC_SUCCESS(r)) {
        int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
        LightLock_Lock(&c->lock);
        pts_insert(c, ts == AV_NOPTS_VALUE ? -1 : ts * c->vtb - c->start_time);
        LightLock_Unlock(&c->lock);
    } else {
        static int warned;
        if (warned++ < 5) vp_log("mvd: frame rejected %08lx", r);
    }
    if (mvd_written(c)) {            /* a picture came out while processing */
        c->n_proc_out++;
        c->drain = 1;                /* more may be pending: drain before the next packet */
        mvd_emit(c);
    } else if (MVD_CHECKNALUPROC_SUCCESS(r)) {
        c->dphase = 5;
        if (mvd_render_one(c)) { c->n_render_out++; mvd_emit(c); }
    }
}

/* ------------------------------------------------------------------ threads */
static void reader_thread(void *arg)
{
    vp_ctx *c = arg;
    while (!c->quit) {
        if (c->seek_req) { c->reader_parked = 1; svcSleepThread(5000000); continue; }
        c->reader_parked = 0;
        LightLock_Lock(&c->lock);
        size_t bytes = c->vq.bytes + c->aq.bytes;
        int acount = c->aq.count;
        LightLock_Unlock(&c->lock);
        if (bytes > c->cap_ahead && (c->aidx < 0 || acount > 30)) { svcSleepThread(10000000); continue; }
        /* the budget is an estimate: also stop reading if the heap itself gets low */
        static int nread, low;
        if (++nread % 128 == 0 || low) low = heap_free() < (6u << 20);
        if (low && bytes > (2u << 20)) { svcSleepThread(50000000); continue; }
        AVPacket *p = av_packet_alloc();
        int r = av_read_frame(c->fmt, p);
        if (r == AVERROR(EAGAIN)) { av_packet_free(&p); svcSleepThread(5000000); continue; }
        if (r < 0) {
            av_packet_free(&p);
            if (c->seek_req) continue;
            c->reader_err = r == AVERROR_EOF ? 0 : r;
            c->reader_eof = 1;
            while (!c->quit && !c->seek_req) svcSleepThread(20000000);
            if (c->quit) break;
            continue;
        }
        if (p->stream_index == c->vidx) pq_push(c, &c->vq, p);
        else if (p->stream_index == c->aidx) pq_push(c, &c->aq, p);
        else av_packet_free(&p);
    }
}

static void decoder_thread(void *arg)
{
    vp_ctx *c = arg;
    while (!c->quit) {
        if (c->seek_req) { c->decoder_parked = 1; svcSleepThread(3000000); continue; }
        c->decoder_parked = 0;
        int did = 0;
        if (c->vidx >= 0 && c->mvd_ok) {
            LightLock_Lock(&c->lock);
            int room = c->r_count < c->nslot - 1;
            LightLock_Unlock(&c->lock);
            if (room) {
                AVPacket *p = pq_pop(c, &c->vq);
                if (p && c->key_wait && (p->flags & AV_PKT_FLAG_KEY)) {   /* first keyframe after a seek */
                    int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
                    c->audio_from = ts != AV_NOPTS_VALUE ? ts * c->vtb - c->start_time : -1e9;
                    /* playback really starts here, not at the seek target (HLS lands on the segment's
                     * keyframe, up to several seconds earlier): the clock must say so until the sound
                     * runs, or the first frames count as seconds late and the decoder jumps ahead to
                     * the next keyframe - the picture then froze for seconds after a seek */
                    if (c->audio_from > -1e8) {
                        LightLock_Lock(&c->lock);
                        c->last_end_pts = c->next_apts = c->clock_last = c->audio_from;
                        LightLock_Unlock(&c->lock);
                    }
                    if (vp_debug) vp_log("seek: first keyframe at %.2fs", c->audio_from);
                    c->key_wait = 0;
                }
                /* behind the sound (the decoder is just barely fast enough for 720p, so a slow stretch
                 * cannot be made up by dropping late frames at the display - none are waiting there):
                 * leave out frames no other frame refers to until the picture has caught up */
                if (p && !c->key_wait) {
                    double late = c->late;
                    if (late > 0.10) c->catching_up = 1;
                    else if (late < 0.03) c->catching_up = 0;
                    /* far behind (more than disposable frames can make up): jump to the next keyframe */
                    if (late > 1.0 && !c->skip_to_key && !c->need_key) {
                        c->skip_to_key = 1;
                        if (vp_debug) vp_log("decoder %.2fs behind: jumping to the next keyframe", late);
                    }
                    if (c->skip_to_key && (p->flags & AV_PKT_FLAG_KEY)) { c->skip_to_key = 0; c->late = 0; }
                    if (c->skip_to_key || (c->catching_up && !c->need_key && pkt_disposable(c, p))) {
                        c->n_skipped_dec++;
                        past_keep(c, &c->pv, p);
                        p = NULL;
                        did = 1;
                    }
                }
                if (p) {
                    c->dphase = 3;
                    u64 d0 = svcGetSystemTick(), cp_before = c->cp_sum;
                    video_decode(c, p);
                    u64 dt = svcGetSystemTick() - d0 - (c->cp_sum - cp_before);   /* without the frame copies */
                    c->dec_sum += dt; c->ndec++;
                    if (dt > c->dec_max) c->dec_max = dt;
                    past_keep(c, &c->pv, p); did = 1; c->dphase = 0;
                }
            }
        }
        if (!did) {
            LightLock_Lock(&c->lock);
            int empty = !c->vq.count && !c->aq.count;
            LightLock_Unlock(&c->lock);
            if (c->reader_eof && empty) c->decoder_done = 1;
            svcSleepThread(2000000);
        }
    }
}

/* audio has its own thread (as in Core-2-Extreme's player): copying full-size video frames on
 * the decoder thread can never delay the sound */
static void audio_thread(void *arg)
{
    vp_ctx *c = arg;
    while (!c->quit) {
        if (c->seek_req) { c->audio_parked = 1; svcSleepThread(3000000); continue; }
        c->audio_parked = 0;
        if (!c->key_wait && audio_free_slots(c) >= 3 && audio_step(c)) continue;
        LightLock_Lock(&c->lock);
        int empty = !c->aq.count;
        LightLock_Unlock(&c->lock);
        if (c->reader_eof && empty && c->fill) audio_submit(c);
        svcSleepThread(2000000);
    }
}

/* ------------------------------------------------------------------ display */
static void sub_upload(vp_ctx *c, const u8 *m, int rows)
{
    u32 *d = (u32 *)c->stex.data;
    memset(d, 0, c->stw * SUB_TEX_H * 4);
    for (int y = 0; y < rows && y < SUB_TEX_H; y++) {
        int rb = (y >> 3) * (c->stw / 8) * 64 + (((y & 1) << 1) | ((y & 2) << 2) | ((y & 4) << 3));
        for (int x = 0; x < c->sw; x++) {
            u8 v = m[y * c->sw + x];
            if (!v) continue;
            /* white text over a black outline, both with coverage as alpha (anti-aliased edges) */
            u32 t = v >> 4, o = v & 15, a = t > o ? t : o, g = 255 * t / a;
            int i = rb + (x >> 3) * 64 + ((x & 1) | ((x & 2) << 1) | ((x & 4) << 2));
            d[i] = g << 24 | g << 16 | g << 8 | a * 17;
        }
    }
    C3D_TexFlush(&c->stex);
}

/* one new picture: the frame's tiles scaled to the screen with linear filtering, subtitles on top */
static void gpu_draw(vp_ctx *c, int slot, double pts)
{
    C3D_FrameBegin(0);   /* waits until the last frame is drawn (textures free); no extra VBlank wait */
    {   /* linear frame -> tiled texture by the GPU's transfer engine (no CPU copy), queued ahead of
         * this frame's drawing. A frame narrower than the texture first gets its rows spread to the
         * texture's width (TextureCopy with an output gap), as DisplayTransfer needs equal widths. */
        const u16 *src = c->ring[slot];
        int tw = c->tw[0], rows = (c->rsub[0].height + 7) & ~7;
        const u16 *blk = src;
        if (tw != c->src_w) {
            GX_TextureCopy((u32 *)src, GX_BUFFER_DIM(c->src_w * 2 / 16, 0),
                           (u32 *)c->stage, GX_BUFFER_DIM(c->src_w * 2 / 16, (tw - c->src_w) * 2 / 16),
                           c->src_w * rows * 2, GX_TRANSFER_RAW_COPY(1));
            blk = c->stage;
        }
        GX_DisplayTransfer((u32 *)blk, GX_BUFFER_DIM(tw, rows), (u32 *)c->rtex[0].data, GX_BUFFER_DIM(tw, rows),
            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) |
            GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
            GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    }
    C2D_TargetClear(c->target, C2D_Color32(0, 0, 0, 255));
    C2D_SceneBegin(c->target);
    float sx = (float)c->vis_w / c->pic_w, sy = (float)c->vis_h / c->pic_h;
    /* plain bilinear filtering only looks at 2x2 source pixels per screen pixel: shrinking 2-3x
     * that aliases (grain and dark gradients turn into dotted patterns). Average four bilinear
     * taps half a source pixel apart instead (~3x3 pixel footprint, like a small box filter). */
    int taps = (sx < 0.9f || sy < 0.9f) ? 4 : 1;
    for (int k = 0; k < taps; k++) {
        float dx = taps > 1 ? ((k & 1) ? 0.5f : -0.5f) * sx : 0;
        float dy = taps > 1 ? ((k & 2) ? 0.5f : -0.5f) * sy : 0;
        C2D_ImageTint tint;
        C2D_AlphaImageTint(&tint, 1.0f / (k + 1));    /* running average: 1, 1/2, 1/3, 1/4 */
        int n = 0;
        for (int a = 0; a < c->nty; a++)
            for (int b = 0; b < c->ntx; b++, n++) {
                if (!c->rsub[n].width || !c->rsub[n].height) continue;
                C2D_Image img = { &c->rtex[n], &c->rsub[n] };
                C2D_DrawImageAt(img, c->ox + c->tx[b] * sx + dx, c->oy + c->ty[a] * sy + dy, 0.5f + k * 0.01f,
                                k ? &tint : NULL, sx, sy);
            }
    }
    if (c->stex_ok && g_ui && g_ui->sub_mask) {
        int rows = 0, changed = 0;
        const u8 *m = g_ui->sub_mask(pts, &rows, &changed);
        if (rows > SUB_TEX_H) rows = SUB_TEX_H;
        if (changed) sub_upload(c, m, rows);
        if (m && rows > 0) {
            /* an 800 px mask (wide mode) is drawn at half scale: the 400 px coordinates map to 800 pixels */
            float k = (float)TOP_W / c->sw;
            Tex3DS_SubTexture st = { (u16)c->sw, (u16)rows, 0, 1.0f, (float)c->sw / c->stw, 1.0f - (float)rows / SUB_TEX_H };
            C2D_Image img = { &c->stex, &st };
            C2D_DrawImageAt(img, 0, TOP_H - 4 - rows * k, 0.6f, NULL, k, k);
        }
    }
    C3D_FrameEnd(0);
}
static void clear_top(int scr_w)
{
    for (int i = 0; i < 2; i++) {
        u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
        memset(fb, 0, scr_w * TOP_H * 3);
        gfxFlushBuffers();
        gfxScreenSwapBuffers(GFX_TOP, false);
        gspWaitForVBlank();
    }
}

/* ------------------------------------------------------------------ seek */
/* join kept + queued packets of one stream (they are consecutive) and split them again at `at`:
 * everything before it becomes the kept part, `at` and after the queue. Lock held. */
static void requeue(pqueue *past, pqueue *q, pnode *at)
{
    pnode *all = past->head;
    if (past->tail) past->tail->next = q->head; else all = q->head;
    pnode *tail = q->tail ? q->tail : past->tail;
    int cnt = past->count + q->count;
    size_t bytes = past->bytes + q->bytes;
    memset(past, 0, sizeof *past);
    for (pnode *n = all; n && n != at; n = n->next) {
        if (!past->head) past->head = n;
        past->tail = n;
        past->count++;
        past->bytes += n->p->size + PKT_OVERHEAD;
    }
    if (past->tail) past->tail->next = NULL;
    q->head = at;
    q->tail = at ? tail : NULL;
    q->count = cnt - past->count;
    q->bytes = bytes - past->bytes;
}

/* seek inside the packets in memory (decoder parked). Starts at the last keyframe before the
 * target (late frames are skipped by the display) unless that is more than 3 s back and a later
 * keyframe is there. 0 = the target is not in memory. */
static int seek_in_memory(vp_ctx *c, double target, double *audio_start)
{
    if (c->vidx < 0) return 0;
    LightLock_Lock(&c->lock);
    pnode *kb = NULL, *ka = NULL;
    double tb = 0, ta = 0, last = -1;
    pqueue *qs[2] = { &c->pv, &c->vq };
    for (int k = 0; k < 2; k++)
        for (pnode *n = qs[k]->head; n; n = n->next) {
            double t = pkt_time(c, n->p, c->vtb);
            if (t > last) last = t;
            if (!(n->p->flags & AV_PKT_FLAG_KEY) || t < 0) continue;
            if (t <= target) { kb = n; tb = t; }
            else if (!ka) { ka = n; ta = t; }
        }
    /* the target has to be covered: some read-ahead after it, or the whole file read */
    /* a keyframe at or shortly after the target; one far after it means the target itself was
     * already dropped from memory (seeking back after a long skip): load it from the network */
    int ok = (kb || (ka && ta - target <= 4.0)) && (last >= target + 1.0 || (c->reader_eof && last >= target));
    pnode *at = NULL;
    double audio_from = target;
    if (ok) {
        /* picture and sound both start at the keyframe: starting the sound at the target instead
         * left the decoder up to 3 s behind it, more than 720p can make up, so it jumped ahead
         * to the next keyframe and the picture stood still for seconds */
        if (kb && (target - tb <= 3.0 || !ka)) { at = kb; audio_from = tb; }
        else { at = ka; audio_from = ta; }
        requeue(&c->pv, &c->vq, at);
        pnode *aat = NULL;   /* audio: from the first packet still sounding at audio_from */
        pqueue *as[2] = { &c->pa, &c->aq };
        for (int k = 0; k < 2 && !aat; k++)
            for (pnode *n = as[k]->head; n; n = n->next) {
                double t = pkt_time(c, n->p, c->atb), d = n->p->duration > 0 ? n->p->duration * c->atb : 0;
                if (t < 0 || t + d > audio_from) { aat = n; break; }
            }
        requeue(&c->pa, &c->aq, aat);
    }
    LightLock_Unlock(&c->lock);
    if (!ok) return 0;
    *audio_start = audio_from;
    vp_log("seek %.1fs from memory (keyframe %.1fs)", target, at == kb ? tb : ta);
    return 1;
}

/* number keyboard for START: the minute to jump to (-1: cancelled) */
static int ask_minute(int cur_min, int dur_min)
{
    SwkbdState kb;
    char buf[8] = "", hint[64];
    swkbdInit(&kb, SWKBD_TYPE_NUMPAD, 2, 3);
    snprintf(hint, sizeof hint, "Go to minute (now %d, max %d)", cur_min, dur_min);
    swkbdSetHintText(&kb, hint);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (swkbdInputText(&kb, buf, sizeof buf) != SWKBD_BUTTON_CONFIRM || !buf[0]) return -1;
    return atoi(buf);
}

static int do_seek(vp_ctx *c, double target)
{
    if (target < 0) target = 0;
    c->seek_req = 1;
    for (int i = 0; i < 300 && !(c->decoder_parked && c->audio_parked); i++) svcSleepThread(10000000);
    if (!(c->decoder_parked && c->audio_parked)) return -1;
    double audio_start = -1e9;
    int mem = seek_in_memory(c, target, &audio_start);
    if (!mem) {
        vp_net_abort = 1;                 /* unblock a reader waiting on the network */
        for (int i = 0; i < 300 && !c->reader_parked; i++) svcSleepThread(10000000);
        if (!c->reader_parked) return -1;  /* av_read_frame and avformat_seek_file must never overlap */
        vp_net_cancel_prefetch();
        vp_net_abort = 0;
        pq_clear(c, &c->vq); pq_clear(c, &c->aq);
        pq_clear(c, &c->pv); pq_clear(c, &c->pa);
        int64_t ts = (int64_t)((target + c->start_time) * AV_TIME_BASE);
        int r = avformat_seek_file(c->fmt, -1, INT64_MIN, ts, ts, 0);
        if (r < 0) vp_log("seek failed (%d)", r);
        pq_clear(c, &c->vq); pq_clear(c, &c->aq);
    }
    if (c->actx) avcodec_flush_buffers(c->actx);
    if (c->ndsp_ok) {
        ndspChnWaveBufClear(AUD_CH);
        /* let the DSP take the clear (it is handed over on its next frames, ~5 ms each) before new
         * buffers come: from memory they came at once, and the channel could then sit with a full
         * queue that never played - sound and picture stood still until the next seek */
        svcSleepThread(30000000);
    }
    double t0 = mem ? audio_start : target;
    LightLock_Lock(&c->lock);
    c->q_head = c->q_tail = 0;
    c->fill = 0;
    for (int i = 0; i < NBUF; i++) c->wb[i].status = NDSP_WBUF_DONE;
    c->r_count = 0;
    c->npts = 0;
    c->next_apts = t0;
    c->last_end_pts = t0;
    c->clock_last = t0;
    LightLock_Unlock(&c->lock);
    c->need_key = 1;
    /* from the network the first keyframe is not known yet: audio waits for it; from memory the
     * start was chosen above */
    c->key_wait = !mem && c->aidx >= 0 && c->vidx >= 0 && c->mvd_ok;
    c->audio_from = mem ? audio_start : -1e9;
    c->late = 0; c->catching_up = 0; c->skip_to_key = 0;
    c->drain = 0;
    c->reader_eof = 0;
    c->decoder_done = 0;
    c->audio_started = 0;
    c->seek_req = 0;
    return 0;
}

/* ------------------------------------------------------------------ main entry */
int vp_debug;
static void vp_av_log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > av_log_get_level()) return;
    char b[400];
    vsnprintf(b, sizeof b, fmt, vl);
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r')) b[--n] = 0;
    if (n) vp_log("ff: %s", b);
}

/* A dual-audio file can contain both languages even when the catalog requested Dub. */
static int dub_stream(AVFormatContext *fmt, int video, int fallback)
{
    int english = -1, other = -1;
    AVProgram *program = video >= 0 ? av_find_program_from_stream(fmt, NULL, video) : NULL;
    if (program && fallback >= 0) {
        /* FFmpeg may have fallen back to audio outside the video's program. */
        unsigned i = 0;
        while (i < program->nb_stream_indexes && program->stream_index[i] != (unsigned)fallback) i++;
        if (i == program->nb_stream_indexes) program = NULL;
    }
    for (unsigned i = 0, n = program ? program->nb_stream_indexes : fmt->nb_streams; i < n; i++) {
        unsigned index = program ? program->stream_index[i] : i;
        AVStream *stream = fmt->streams[index];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO ||
            !avcodec_find_decoder(stream->codecpar->codec_id)) continue;
        const AVDictionaryEntry *lang = av_dict_get(stream->metadata, "language", NULL, 0);
        const AVDictionaryEntry *name = av_dict_get(stream->metadata, "title", NULL, 0);
        if (!name) name = av_dict_get(stream->metadata, "handler_name", NULL, 0);
        audio_language_t preferred = audio_language(lang ? lang->value : NULL, name ? name->value : NULL);
        if (preferred == AUDIO_ENGLISH && (english < 0 || (int)index == fallback)) english = (int)index;
        if (preferred == AUDIO_UNSPECIFIED && (other < 0 || (int)index == fallback)) other = (int)index;
    }
    if (english >= 0) return english;
    if (other >= 0) return other;
    return HLS_NO_DUB;
}

int vp_play(const char *url, const char *referer, const char *title, int dub, char *err, size_t errlen)
{
    vp_ctx *c = calloc(1, sizeof *c);
    int ret = -1;
    Thread treader = NULL, tdec = NULL, taud = NULL;
    char *open_url = NULL;
    GSPGPU_FramebufferFormat old_fmt = gfxGetScreenFormat(GFX_TOP);
    bool old_3d = gfxIs3D();
    err[0] = 0;
    LightLock_Init(&c->lock);
    c->vidx = c->aidx = -1;
    c->audio_from = -1e9;
    c->scr_w = vp_wide ? 2 * TOP_W : TOP_W;
    vp_net_abort = 0;
    vp_net_reset();
    vp_quit_req = 0;
    snprintf(vp_referer, sizeof vp_referer, "%s", referer ? referer : "");
    memset(&vp_net_stats, 0, sizeof vp_net_stats);

    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* downloads below the display loop: the loop sleeps in VBlank waits most of the time, so they
     * still get nearly all of the core, but can no longer delay a frame when the read-ahead fills */
    vp_net_set_priority(prio + 1);
    av_log_set_level(vp_debug ? AV_LOG_VERBOSE : AV_LOG_ERROR);
    if (vp_debug) av_log_set_callback(vp_av_log_cb);
    u64 t_open = osGetTime();

    vp_log("opening %.180s", url);
    const AVInputFormat *ifmt = NULL;
    const char *path_end = url + strcspn(url, "?#");
    int is_m3u8 = path_end - url > 5 && !strncmp(path_end - 5, ".m3u8", 5);
    int local = !strncmp(url, "file:", 5);   /* a download on the SD card */
    if (is_m3u8 || strstr(url, "m3u8")) {
        int no_dub = 0;
        if (!local) open_url = hls_choose(url, dub, &no_dub);
        if (no_dub) { snprintf(err, errlen, "no dubbed audio on this server"); goto out; }
        ifmt = av_find_input_format("hls");
    }
    c->fmt = avformat_alloc_context();
    c->fmt->interrupt_callback.callback = interrupt_cb;
    /* vp.c never uses r_frame_rate; fps_probe_size = 0 stops avformat_find_stream_info
     * from software-decoding 20-40 H.264 frames on the 3DS CPU before MVD starts */
    c->fmt->fps_probe_size = 0;
    c->fmt->probesize = ifmt ? (1024 * 1024) : (2 * 1024 * 1024);
    c->fmt->max_analyze_duration = ifmt ? (15 * AV_TIME_BASE / 10) : (3 * AV_TIME_BASE);
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "protocol_whitelist", "http,https,crypto,data,file,tcp,tls", 0);
    /* hls would try to reuse the previous segment's connection through ffmpeg's own http
     * protocol (not built here); the fallback then leaks one stream (1.5 MB + a thread) per segment */
    av_dict_set(&opts, "http_persistent", "0", 0);
    /* local playlists point at file: segments and keys (.ts / .m4s / .key ...) */
    if (local) av_dict_set(&opts, "allowed_extensions", "ALL", 0);
    int r = avformat_open_input(&c->fmt, open_url ? open_url : url, ifmt, &opts);
    av_dict_free(&opts);
    if (r < 0) {
        char e[128]; av_strerror(r, e, sizeof e);
        snprintf(err, errlen, "cannot open stream (%s)", e);
        c->fmt = NULL;
        goto out;
    }
    vp_log("opened input (%s) in %.1fs", c->fmt->iformat ? c->fmt->iformat->name : "?", (osGetTime() - t_open) / 1000.0);
    r = avformat_find_stream_info(c->fmt, NULL);
    vp_log("stream info done at %.1fs", (osGetTime() - t_open) / 1000.0);
    if (r < 0) { snprintf(err, errlen, "cannot read stream info"); goto out; }
    c->vidx = av_find_best_stream(c->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    c->aidx = av_find_best_stream(c->fmt, AVMEDIA_TYPE_AUDIO, -1, c->vidx, NULL, 0);
    if (dub && c->aidx >= 0) {
        c->aidx = dub_stream(c->fmt, c->vidx, c->aidx);
        if (c->aidx < 0) { snprintf(err, errlen, "no playable dubbed audio"); goto out; }
    }
    if (c->vidx < 0 && c->aidx < 0) { snprintf(err, errlen, "no audio or video found"); goto out; }
    for (unsigned i = 0; i < c->fmt->nb_streams; i++)
        if ((int)i != c->vidx && (int)i != c->aidx) c->fmt->streams[i]->discard = AVDISCARD_ALL;
    c->start_time = c->fmt->start_time != AV_NOPTS_VALUE ? (double)c->fmt->start_time / AV_TIME_BASE : 0;
    double duration = c->fmt->duration > 0 ? (double)c->fmt->duration / AV_TIME_BASE : 0;

    const char *vcodec = "none";
    if (c->vidx >= 0) {
        AVStream *st = c->fmt->streams[c->vidx];
        c->vpar = st->codecpar;
        c->vtb = av_q2d(st->time_base);
        vcodec = avcodec_get_name(c->vpar->codec_id);
        if (c->vpar->codec_id != AV_CODEC_ID_H264) {
            snprintf(err, errlen, "video codec %s is not supported (only H.264)", vcodec);
            goto out;
        }
        /* the New 3DS decoder's system module crashes on 1080p input, whatever the work buffer
         * size (a null read inside mvd, takes the whole console down - seen on hardware), and
         * 3DS Wi-Fi could not keep up with those bitrates anyway. Cinema-wide 1920x818 does decode,
         * but at 52 ms a frame - too slow. Widescreen 720p (e.g. 1690x720) is allowed. */
        if (c->vpar->height > 720 || c->vpar->width > 1920) {
            snprintf(err, errlen, "only available in %dx%d here - too big for the 3DS", c->vpar->width, c->vpar->height);
            goto out;
        }
        if (video_setup(c)) { snprintf(err, errlen, "hardware video decoder unavailable"); goto out; }
    }
    if (c->aidx >= 0) {
        AVStream *st = c->fmt->streams[c->aidx];
        c->atb = av_q2d(st->time_base);
        const AVCodec *ac = avcodec_find_decoder(st->codecpar->codec_id);
        if (ac) {
            c->actx = avcodec_alloc_context3(ac);
            avcodec_parameters_to_context(c->actx, st->codecpar);
            if (avcodec_open2(c->actx, ac, NULL) < 0) { avcodec_free_context(&c->actx); }
        }
        if (!c->actx) { vp_log("audio codec %s not supported - playing without sound", avcodec_get_name(st->codecpar->codec_id)); c->aidx = -1; }
    }
    if (c->aidx >= 0) {
        c->rate = c->actx->sample_rate > 0 ? c->actx->sample_rate : 44100;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&c->swr, &stereo, AV_SAMPLE_FMT_S16, c->rate,
                                &c->actx->ch_layout, c->actx->sample_fmt, c->rate, 0, NULL) < 0 || swr_init(c->swr) < 0) {
            vp_log("audio resampler failed - no sound");
            c->aidx = -1;
        }
        c->aframe = av_frame_alloc();
    }
    if (c->aidx >= 0) {
        Result nr = ndspInit();
        if (R_FAILED(nr)) { vp_log("ndspInit failed %08lx (is sdmc:/3ds/dspfirm.cdc there?) - no sound", nr); c->aidx = -1; }
        else {
            c->ndsp_ok = 1;
            ndspSetOutputMode(NDSP_OUTPUT_STEREO);
            ndspChnReset(AUD_CH);
            ndspChnSetInterp(AUD_CH, NDSP_INTERP_LINEAR);
            ndspChnSetRate(AUD_CH, c->rate);
            ndspChnSetFormat(AUD_CH, NDSP_FORMAT_STEREO_PCM16);
            float mix[12] = { 1.0f, 1.0f };
            ndspChnSetMix(AUD_CH, mix);
            c->wbdata = linearAlloc(NBUF * BUF_FRAMES * 4);
            for (int i = 0; i < NBUF; i++) {
                memset(&c->wb[i], 0, sizeof c->wb[i]);
                c->wb[i].data_pcm16 = c->wbdata + i * BUF_FRAMES * 2;
                c->wb[i].status = NDSP_WBUF_DONE;
            }
            ndspChnSetPaused(AUD_CH, true);
        }
    }
    vp_log("streams: video %s%s, audio %s, duration %.0fs", vcodec, c->vidx >= 0 ? "" : "",
           c->aidx >= 0 ? avcodec_get_name(c->actx->codec_id) : "none", duration);

    {   /* use the free heap for packets: 3/4 read ahead, 1/4 kept behind for seeking back */
        size_t fr = heap_free();
        size_t budget = fr > MEM_RESERVE + MEM_MIN ? fr - MEM_RESERVE : MEM_MIN;
        c->cap_ahead = budget / 4 * 3;
        c->cap_past = budget - c->cap_ahead;
        vp_log("memory: heap %lu/%lu KB free, linear %lu KB free -> buffer %lu KB ahead, %lu KB behind",
               (unsigned long)(fr >> 10), (unsigned long)(__ctru_heap_size >> 10), (unsigned long)(linearSpaceFree() >> 10),
               (unsigned long)(c->cap_ahead >> 10), (unsigned long)(c->cap_past >> 10));
    }
    /* top screen: double buffered, 2D, drawn by the GPU */
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);   /* citro2d renders 8 bits per channel: no 565 banding */
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSet3D(false);
    gfxSetWide(c->scr_w > TOP_W);
    clear_top(c->scr_w);
    if (!(c->gpu_ok = C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) || !(c->c2d_ok = C2D_Init(C2D_DEFAULT_MAX_OBJECTS))) {
        snprintf(err, errlen, "could not initialize the display");
        goto out;
    }
    C2D_Prepare();
    /* C2D_CreateScreenTarget is always 400 wide. */
    c->target = C3D_RenderTargetCreate(TOP_H, c->scr_w, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    if (!c->target) { snprintf(err, errlen, "could not allocate the top screen"); goto out; }
    C3D_RenderTargetSetOutput(c->target, GFX_TOP, GFX_LEFT,
        GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    vp_log("top screen ready (%d px)", c->scr_w);
    c->sw = vp_sub_w > TOP_W && c->scr_w > TOP_W ? 2 * TOP_W : TOP_W;
    c->stw = c->sw > 512 ? 1024 : 512;
    if (C3D_TexInit(&c->stex, c->stw, SUB_TEX_H, GPU_RGBA8)) {
        /* 1:1 at 400 px; in wide mode linear filtering keeps the half-scale vertical step smooth */
        C3D_TexSetFilter(&c->stex, c->sw > TOP_W ? GPU_LINEAR : GPU_NEAREST, c->sw > TOP_W ? GPU_LINEAR : GPU_NEAREST);
        memset(c->stex.data, 0, c->stw * SUB_TEX_H * 4);
        C3D_TexFlush(&c->stex);
        c->stex_ok = 1;
    }

    double shown_pts = 0;
    /* Resume while we still own the demuxer. The reader starts at the new position. */
    if (vp_start_at > 1 && (duration <= 0 || vp_start_at < duration - 2)) {
        vp_log("starting at %.0fs", vp_start_at);
        c->reader_parked = c->decoder_parked = c->audio_parked = 1;
        do_seek(c, vp_start_at);
        c->reader_parked = c->decoder_parked = c->audio_parked = 0;
        shown_pts = vp_start_at;
    }
    vp_start_at = 0;

    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    treader = threadCreate(reader_thread, c, 96 * 1024, prio + 2, -2, false);
    tdec = threadCreate(decoder_thread, c, 96 * 1024, prio - 1, n3ds ? 2 : 1, false);
    if (tdec) vp_log("decoder thread on core %d", n3ds ? 2 : 1);
    if (!tdec) { tdec = threadCreate(decoder_thread, c, 96 * 1024, prio - 1, -2, false); vp_log("decoder thread on the app core (core 2 refused)"); }
    if (c->aidx >= 0) {
        taud = threadCreate(audio_thread, c, 64 * 1024, prio - 2, n3ds ? 2 : 1, false);
        if (!taud) taud = threadCreate(audio_thread, c, 64 * 1024, prio - 2, -2, false);
    } else c->audio_parked = 1;
    if (!treader || !tdec || (c->aidx >= 0 && !taud)) { snprintf(err, errlen, "cannot start threads"); goto stop; }

    int paused = 0, started = 0, lid_closed = 0;
    double skip_sum = 0;   /* L/R presses added up, not yet jumped */
    double stall_clock = -1; u64 stall_t = 0;   /* sound watchdog */
    u64 skip_t = 0;        /* time of the last L/R press (0: none pending) */
    u64 end_wait = 0;
    u64 wall0 = 0;
    double wall_base = 0, last_status = 0;
    u64 last_bytes = 0, last_bytes_t = osGetTime();
    double kbps = 0;
    while (!aptShouldClose()) {
        aptHandleSleep();
        if (aptShouldClose()) break;
        /* HOME releases GSP and suspends the DSP. Let the caller jump after teardown. */
        if (aptShouldJumpToHome()) { ret = VP_PLAY_HOME; goto stop; }
        if (vp_quit_req) break;
        u64 it0 = svcGetSystemTick();
        c->loops++;
        hidScanInput();
        u32 k = hidKeysDown();
        /* lid closed: pause right away and ignore the buttons (the shoulder buttons can still be
         * pressed and would skip). The console does not always go to sleep with the lid shut - it
         * kept playing unseen. After opening, A continues as after any pause. */
        if ((c->loops & 3) == 0) {
            u8 open = 1;
            if (R_SUCCEEDED(PTMU_GetShellState(&open))) lid_closed = !open;
        }
        if (lid_closed) {
            k = 0;
            if (!paused) k = KEY_A;
        }
        if (g_ui && g_ui->tick && !lid_closed) g_ui->tick(k, shown_pts);
        if (!lid_closed) k |= vp_inject_keys;   /* the touch controls' buttons act like keys */
        vp_inject_keys = 0;
        if ((k & KEY_B) || vp_quit_req) break;
        if (k & KEY_A) {
            paused = !paused;
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, paused || !started);
            if (!paused && c->aidx < 0) { wall0 = osGetTime(); wall_base = shown_pts; }
        }
        /* seeking: Left/Right jump 10 s at once; L/R add up 1 min per press and jump 1 s after the
         * last one (several minutes without loading in between); START asks for a minute */
        double seek_tgt = -1e9;
        if ((k & (KEY_L | KEY_R)) && duration > 0) {
            skip_sum += (k & KEY_R) ? 60 : -60;
            skip_t = osGetTime();
            last_status = 0;   /* show the target right away */
        }
        if ((k & (KEY_LEFT | KEY_RIGHT)) && duration > 0) {
            seek_tgt = shown_pts + skip_sum + ((k & KEY_RIGHT) ? 10 : -10);
            skip_sum = 0; skip_t = 0;
        }
        if (vp_seek_req >= 0 && duration > 0) {   /* the touch controls' seek bar */
            seek_tgt = vp_seek_req;
            skip_sum = 0; skip_t = 0;
        }
        vp_seek_req = -1;
        if (skip_t && osGetTime() - skip_t >= 1000) {
            seek_tgt = shown_pts + skip_sum;
            skip_sum = 0; skip_t = 0;
        }
        if ((k & KEY_START) && duration > 0) {
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, true);
            int m = ask_minute((int)shown_pts / 60, (int)duration / 60);
            gfxSetWide(c->scr_w > TOP_W);   /* the keyboard applet may have reset the top screen mode */
            stall_t = osGetTime();          /* the clock stood still while the keyboard was open */
            if (m >= 0) { seek_tgt = m * 60.0; skip_sum = 0; skip_t = 0; }
            else if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, paused || !started);
            last_status = 0;
        }
        if (seek_tgt > -1e8) {
            if (seek_tgt > duration - 1) seek_tgt = duration - 1;
            if (seek_tgt < 0) seek_tgt = 0;
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, true);
            if (do_seek(c, seek_tgt)) { snprintf(err, errlen, "player could not pause for seek"); goto stop; }
            started = 0;
            shown_pts = seek_tgt;
        }

        /* prebuffer before starting (and after a seek / underrun) */
        LightLock_Lock(&c->lock);
        label_queue(c, 2);
        LightLock_Unlock(&c->lock);
        int vready = c->vidx < 0 || c->r_count >= 2 || c->decoder_done;
        int aready = c->aidx < 0 || audio_ahead(c) > 0.4 || c->decoder_done;
        if (!started && vready && aready && !paused) {
            started = 1;
            c->late = 0; c->catching_up = 0; c->skip_to_key = 0;   /* nothing is late before it runs */
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, false);
            wall0 = osGetTime();
            wall_base = c->r_count ? c->ring_pts[c->r_head] : shown_pts;
        }
        double clock;
        if (c->aidx >= 0) clock = audio_clock(c);
        else clock = (started && !paused) ? wall_base + (osGetTime() - wall0) / 1000.0 : wall_base;
        /* watchdog: sound queued and playing, but the clock has not moved for 1.5 s - the audio
         * channel got stuck; start again from here instead of standing still */
        if (c->aidx >= 0 && started && !paused && !lid_closed && audio_queued(c) > 0) {
            if (clock != stall_clock) { stall_clock = clock; stall_t = osGetTime(); }
            else if (osGetTime() - stall_t > 1500) {
                vp_log("sound stuck at %.1fs - restarting playback there", clock);
                if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, true);
                if (do_seek(c, clock)) { snprintf(err, errlen, "player could not pause for seek"); goto stop; }
                started = 0;
                shown_pts = clock;
                stall_t = osGetTime();
                continue;
            }
        } else stall_t = osGetTime();
        int buffering = !started || (c->aidx >= 0 && audio_ahead(c) == 0 && !c->decoder_done);
        if (vp_debug && started && !paused) {   /* clock step per loop */
            double dc = clock - c->prev_clock;
            if (dc < c->dc_min) c->dc_min = dc;
            if (dc > c->dc_max) c->dc_max = dc;
        }
        c->prev_clock = clock;

        /* show the newest frame that is due (late frames are dropped) */
        if (started && c->vidx >= 0) {
            int show = -1;
            LightLock_Lock(&c->lock);
            label_queue(c, 2);
            while (c->r_count > 1 && c->ring_pts[(c->r_head + 1) % c->nslot] <= clock + 0.02) {
                c->r_head = (c->r_head + 1) % c->nslot;
                c->r_count--;
                label_queue(c, 2);
                c->skipped++;          /* late frame dropped */
            }
            if (c->r_count > 0 && (c->ring_pts[c->r_head] <= clock + 0.02 || c->ring_pts[c->r_head] < 0))
                show = c->r_head;
            LightLock_Unlock(&c->lock);
            if (show >= 0) {
                u64 b0 = svcGetSystemTick();
                if (c->ring_pts[show] >= 0) c->late = started ? clock - c->ring_pts[show] : 0;
                if (vp_debug && c->ring_pts[show] >= 0) {
                    double av = clock - c->ring_pts[show];
                    if (!c->nav || av < c->av_min) c->av_min = av;
                    if (!c->nav || av > c->av_max) c->av_max = av;
                    c->av_sum += av; c->nav++;
                }
                gpu_draw(c, show, c->ring_pts[show] >= 0 ? c->ring_pts[show] : shown_pts);
                if (!c->shown) vp_log("first video frame queued");
                c->shown++;
                {   /* frame counter for the bottom screen */
                    u32 h = c->ring_hash[show];
                    c->fc_drawn++;
                    if (h != c->last_hash) c->fc_new++;
                    c->last_hash = h;
                }
                if (c->ring_pts[show] >= 0) shown_pts = c->ring_pts[show];
                LightLock_Lock(&c->lock);
                c->r_head = (c->r_head + 1) % c->nslot;
                c->r_count--;
                LightLock_Unlock(&c->lock);
                u64 bt = svcGetSystemTick() - b0;
                c->blit_sum += bt; c->nblit++;
                if (bt > c->blit_max) c->blit_max = bt;
            }
        } else if (c->vidx < 0) shown_pts = clock;

        /* finished? Frames still queued when the sound has run out can never come due (the audio
         * clock stopped with it): after 2 s of that, end anyway instead of hanging */
        {
            int out_of_data = c->decoder_done && (c->aidx < 0 || audio_ahead(c) == 0);
            if (!out_of_data || c->r_count == 0) end_wait = 0;
            else if (!end_wait) end_wait = osGetTime();
            if (out_of_data && (c->r_count == 0 || osGetTime() - end_wait > 2000)) {
                if (c->reader_err) { char e[96]; av_strerror(c->reader_err, e, sizeof e); snprintf(err, errlen, "stream error: %s", e); }
                else if (duration > 0 && shown_pts < duration - 20)   /* the stream broke off: reopen there */
                    snprintf(err, errlen, "stream ended early at %d:%02d", (int)shown_pts / 60, (int)shown_pts % 60);
                break;
            }
        }

        u64 now = osGetTime();
        if (now - last_bytes_t >= 1000) {
            kbps = (vp_net_stats.bytes - last_bytes) * 8.0 / (now - last_bytes_t);
            last_bytes = vp_net_stats.bytes;
            last_bytes_t = now;
        }
        static u64 last_dbg;
        if (vp_debug && now - last_dbg >= 2000) {
            last_dbg = now;
            vp_log("dbg: started=%d ring=%d vq=%d aq=%d ahead=%.2f phase=%d frames=%d shown=%d skip=%d rfail=%d nproc=%d r=%08lx rr=%08lx pos=%.1f",
                   started, c->r_count, c->vq.count, c->aq.count, c->aidx >= 0 ? audio_ahead(c) : -1.0, c->dphase,
                   c->frames_out, c->shown, c->skipped, c->render_fail, c->nproc, c->last_r, c->last_rr, shown_pts);
            const double tms = SYSCLOCK_ARM11 / 1000.0;
            vp_log("dbg2: loops=%d work avg %.1f max %.1f ms | draw n=%d avg %.1f max %.1f ms | vblank wait avg %.1f ms",
                   c->loops, c->loops ? c->work_sum / tms / c->loops : 0, c->work_max / tms,
                   c->nblit, c->nblit ? c->blit_sum / tms / c->nblit : 0, c->blit_max / tms,
                   c->loops ? c->vbl_sum / tms / c->loops : 0);
            vp_log("dbg3: frame pts gap min %.1f max %.1f ms | clock step per loop min %.1f max %.1f ms",
                   c->dp_min * 1000, c->dp_max * 1000, c->dc_min * 1000, c->dc_max * 1000);
            vp_log("dbg4: mvd pictures: %d while processing, %d by render, %d drained afterwards (packets %d)",
                   c->n_proc_out, c->n_render_out, c->n_drain_out, c->nproc);
            vp_log("dbg6: frame copy n=%d avg %.1f max %.1f ms | packet decode n=%d avg %.1f max %.1f ms",
                   c->ncp, c->ncp ? c->cp_sum / tms / c->ncp : 0, c->cp_max / tms,
                   c->ndec, c->ndec ? c->dec_sum / tms / c->ndec : 0, c->dec_max / tms);
            vp_log("dbg7: audio minus video avg %.0f min %.0f max %.0f ms (n=%d), skipped to catch up %d", c->nav ? c->av_sum / c->nav * 1000 : 0,
                   c->av_min * 1000, c->av_max * 1000, c->nav, c->n_skipped_dec);
            c->av_sum = 0; c->nav = 0;
            c->cp_sum = c->cp_max = c->dec_sum = c->dec_max = 0; c->ncp = c->ndec = 0;
            c->dp_min = c->dc_min = 1e9; c->dp_max = c->dc_max = -1e9;
            c->loops = c->nblit = 0;
            c->work_sum = c->work_max = c->blit_sum = c->blit_max = c->vbl_sum = 0;
        }
        if (now - c->fps_t >= 1000) {
            double k = c->fps_t ? 1000.0 / (now - c->fps_t) : 0;
            c->fps_drawn = (int)(c->fc_drawn * k + 0.5);
            c->fps_new = (int)(c->fc_new * k + 0.5);
            c->fps_dec = (int)((c->frames_out - c->fc_dec0) * k + 0.5);
            c->fc_drawn = c->fc_new = 0; c->fc_dec0 = c->frames_out; c->fps_t = now;
        }
        if (g_ui && g_ui->status && now - last_status >= 250) {
            vp_state s = { shown_pts, duration, pq_span(c, &c->vq, c->vtb), buffering, paused,
                           c->vpar ? c->vpar->width : 0, c->vpar ? c->vpar->height : 0, vcodec, kbps };
            s.fps_drawn = c->fps_drawn; s.fps_new = c->fps_new; s.fps_dec = c->fps_dec;
            s.seek_to = -1;
            if (skip_t) s.seek_to = fmax(0, fmin(duration - 1, shown_pts + skip_sum));
            g_ui->status(title, &s);
            last_status = now;
        }
        u64 wt = svcGetSystemTick() - it0;
        c->work_sum += wt;
        if (wt > c->work_max) c->work_max = wt;
        u64 v0 = svcGetSystemTick();
        gspWaitForVBlank();
        c->vbl_sum += svcGetSystemTick() - v0;
    }
    ret = 0;
stop:
    vp_log("stopping: threads");
    c->quit = 1;
    vp_net_abort = 1;
    if (treader) { threadJoin(treader, U64_MAX); threadFree(treader); }
    if (tdec) { threadJoin(tdec, U64_MAX); threadFree(tdec); }
    if (taud) { threadJoin(taud, U64_MAX); threadFree(taud); }
    vp_log("stopping: threads done");
out:
    vp_net_abort = 1;
    vp_log("stopping: audio and network");
    if (c->ndsp_ok) { ndspChnWaveBufClear(AUD_CH); ndspChnReset(AUD_CH); ndspExit(); }
    if (c->fmt) avformat_close_input(&c->fmt);
    vp_net_reset();
    vp_net_abort = 0;
    pq_clear(c, &c->vq); pq_clear(c, &c->aq);
    pq_clear(c, &c->pv); pq_clear(c, &c->pa);
    if (c->actx) avcodec_free_context(&c->actx);
    if (c->swr) swr_free(&c->swr);
    if (c->aframe) av_frame_free(&c->aframe);
    if (c->mvd_ok) {
        vp_log("stopping: video decoder");
        mvdstdExit();
    }
    if (c->mvd_in) linearFree(c->mvd_in);
    if (vp_debug && c->nsig == SIG_N)
        for (int i = 0; i < SIG_N; i++) {
            char h[40];
            for (int k = 0; k < 16; k++) snprintf(h + k * 2, 3, "%02x", c->sig[i][k]);
            vp_log("sig %d %.3f %s", i, c->sig_pts[i], h);
        }
    if (c->wbdata) linearFree(c->wbdata);
    vp_log("stopping: gpu");
    /* Deleting the target drains Citro3D's queue before we free transfer sources and textures. */
    if (c->target) C3D_RenderTargetDelete(c->target);
    for (int i = 0; i < VRING; i++) if (c->ring[i]) linearFree(c->ring[i]);
    if (c->stage) linearFree(c->stage);
    for (int n = 0; n < c->ntx * c->nty; n++) if (c->rtex[n].data) C3D_TexDelete(&c->rtex[n]);
    if (c->stex_ok) C3D_TexDelete(&c->stex);
    if (c->c2d_ok) C2D_Fini();
    if (c->gpu_ok) C3D_Fini();
    free(open_url);
    free(c);
    gfxSetScreenFormat(GFX_TOP, old_fmt);
    gfxSetWide(false);
    gfxSet3D(old_3d);
    vp_log("stopping: display released");
    if (!aptShouldClose() && aptShouldJumpToHome()) {
        err[0] = 0;    /* also handles a HOME request that interrupted opening or seeking */
        return VP_PLAY_HOME;
    }
    if (err[0]) { vp_log("error: %s", err); ret = -1; }
    return ret;
}
