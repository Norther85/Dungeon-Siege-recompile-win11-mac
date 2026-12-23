/*
 * mss6.c - Miles Sound System 6.1c as Dungeon Siege (mss32.dll, the export
 * names the game binds to) calls it: the digital driver, samples and 3D
 * samples, streams, and timers, mixed onto win32hle's audio streams.
 *
 * The game reads its sounds out of its own .dsres archives, so Miles never
 * opens a file itself: Dungeon Siege hands over file callbacks
 * (_AIL_set_file_callbacks), and everything here is read through them (with a
 * fallback to the host path for a plain file). A sample is the whole sound,
 * decoded to 16-bit PCM at open: WAV is parsed here, MP3 through the ASI
 * codec in mss.c on ffmpeg. Playback is then just walking a PCM buffer, and
 * the mixer thread mixes the playing ones into one stereo stream at the
 * digital driver's rate.
 *
 * Handles are small indices in disguise, as win32hle's handles are: HSAMPLE
 * and H3DSAMPLE are opaque to the game. All the calls are stdcall (@n).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include "win32hle.h"

/* Miles statuses (mss.h), the same numbers for samples and streams. The game
 * goes by them: its voice allocator takes a SMP_DONE voice, and when there is
 * none steals the SMP_PLAYING one nearest its end; 4 and 8 both count as busy. */
#define SMP_FREE     1
#define SMP_DONE     2         /* finished, or never started */
#define SMP_PLAYING  4
#define SMP_STOPPED  8         /* AIL_stop_sample / AIL_pause_stream: resumable */

#define MAX_SAMPLES  256
#define MAX_STREAMS  64
#define MAX_TIMERS   32
#define MIX_FRAMES   2048

typedef struct {
    int16_t *pcm;              /* the whole sound, interleaved, at `rate` */
    uint32_t frames;           /* frames of it */
    int channels, rate;
    double pos;                /* where playback is, in frames */
    int used;
    int status;                /* SMP_DONE, SMP_PLAYING or SMP_STOPPED */
    int32_t loop_count;        /* as Miles has it: 0 forever, else times to play */
    int32_t loops_left;        /* times still to play, this time round */
    int volume;                /* 0..127 */
    float gain;                /* derived from volume */
    int play_rate;             /* Hz it should play at */
    uint32_t eos_cb;           /* end-of-sample callback, (HSAMPLE) */
    int is3d;
    float p[3];                /* 3D: where it is, in the game's space */
    float min_d, max_d;
    int stream;                /* 1 + the index of the stream it plays, else 0 */
} msample;

/* A stream is a voice of its own, with the end-of-stream callback (HSTREAM). */
typedef struct { int used; int sample; uint32_t cb; } mstream;
static mstream g_str[MAX_STREAMS];

/* The 3D listener, as AIL_set_3D_position / _orientation put it: Miles'
 * left-handed space (DirectSound's), so its right is up x face. */
static float g_lpos[3], g_lface[3] = { 0, 0, 1 }, g_lup[3] = { 0, 1, 0 };

static int g_log = -1;         /* HLE_MSS_LOG=1: what the game asks for */
static int mss_log(void) {
    if (g_log < 0) { const char *e = getenv("HLE_MSS_LOG"); g_log = e && *e && *e != '0'; }
    return g_log;
}

static msample g_smp[MAX_SAMPLES];
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static int g_npref = 256;
/* Miles fills this table with defaults (Mss32.dll's initializer, its +0x12e0
 * into the array at its data +0x50828); nothing else does, so a zero table is
 * not a harmless stub. Dungeon Siege sizes a stream read as
 * (AIL_get_preference(1) - already) * 20 bytes, and with preference 1 at 0
 * instead of 64 that count goes negative and the length wraps to 0xFFFFFF88,
 * which the CRT allocator then splits into a zero-size block and corrupts the
 * heap. These are the values from the game's own Mss32.dll. */
static const int32_t k_pref_default[46] = {
    131,  64, 127, 120,   8, 127,   1,   0,   2,   0, 1536, 49152,
      5,  16, 8192,   0, 32768, 44100,   0, 4096, 120,  24,   0,   1,
      0,   1,   0,   1,   1,   0,   0,   1, 2048,   0,   8,  96,
      0,   0,   0, 32768,   0, 250,   8,   1,   1, 100
};
static int32_t g_pref[256] = {
    131,  64, 127, 120,   8, 127,   1,   0,   2,   0, 1536, 49152,
      5,  16, 8192,   0, 32768, 44100,   0, 4096, 120,  24,   0,   1,
      0,   1,   0,   1,   1,   0,   0,   1, 2048,   0,   8,  96,
      0,   0,   0, 32768,   0, 250,   8,   1,   1, 100
};
static uint32_t g_master = 127;      /* 0..127 */
static int g_rate = 22050, g_bits = 16, g_channels = 2;
static int g_out = -1;               /* win32hle's audio stream id */
static pthread_t g_mixer;
static int g_mixer_run;
static uint32_t g_last_error_va;     /* a guest string, "" unless set */

/* The game's Miles file callbacks, in the order AIL_set_file_callbacks takes
 * them: open, close, seek, read. Mss32.dll's own AIL_file_size calls them as
 * open(name, &handle) -> nonzero, seek(handle, 0, 2) -> size, close(handle),
 * and read(handle, buf, len) -> bytes; so open's *return* is only a flag and
 * the handle is what it wrote through the out pointer — which is why reading
 * the size back out of that same slot and passing the return value to close
 * walks straight off into NULL. */
static uint32_t g_open_fn, g_close_fn, g_seek_fn, g_read_fn;

/* ------------------------------------------------------------ handles */
#define H_SAMPLE   0x00600000u
#define H_STREAM   0x00700000u
#define H_DIG      0x00500001u
#define H_3DPROV   0x00500101u
#define H_3DLIST   0x00500201u
#define H_TIMER    0x00800000u

static msample *smp_of(uint32_t h, int *i_out) {
    uint32_t k = (h - H_SAMPLE) >> 2;
    if (h < H_SAMPLE || k >= MAX_SAMPLES || !g_smp[k].used) return NULL;
    if (i_out) *i_out = (int)k;
    return &g_smp[k];
}

/* ------------------------------------------------------------- files */
typedef struct { uint32_t user; long size; FILE *f; } mfile;

/* the game's seek, whence 0/1/2 as in the CRT: the new position */
static long mfile_seek(mfile *m, long off, uint32_t whence) {
    uint32_t a[3] = { m->user, (uint32_t)off, whence };
    return (long)(int32_t)hle_call_guest(g_seek_fn, 3, a);
}

static int mfile_open(mfile *m, const char *name) {
    memset(m, 0, sizeof *m);
    if (!name || !*name) return 0;
    if (g_open_fn) {
        uint32_t mark = hle_scratch_mark();
        uint32_t nva = hle_scratch_copy(name, (uint32_t)strlen(name) + 1);
        uint32_t hva = hle_scratch(4);
        uint32_t a[2] = { nva, hva };
        uint32_t ok = hle_call_guest(g_open_fn, 2, a);
        m->user = MEM32(hva);
        hle_scratch_release(mark);
        if (!ok || !m->user) { m->user = 0; return 0; }
        if (g_seek_fn) {
            long end = mfile_seek(m, 0, 2);          /* SEEK_END is the size */
            mfile_seek(m, 0, 0);
            m->size = end;
        }
        return 1;
    }
    char host[1024];
    if (!hle_host_path(name, host, sizeof host)) return 0;
    m->f = fopen(host, "rb");
    if (!m->f) return 0;
    fseek(m->f, 0, SEEK_END), m->size = ftell(m->f), fseek(m->f, 0, SEEK_SET);
    return 1;
}
static long mfile_read(mfile *m, void *dest, long bytes) {
    if (m->f) return (long)fread(dest, 1, (size_t)bytes, m->f);
    if (!g_read_fn) return -1;
    /* through the guest scratch, which is 256 KB, so a piece at a time —
     * Mss32.dll reads its own files in 0x8000-byte bites for the same reason */
    uint8_t *d = (uint8_t *)dest;
    long got = 0;
    while (got < bytes) {
        long want = bytes - got;
        if (want > 0x8000l) want = 0x8000l;
        uint32_t mark = hle_scratch_mark();
        uint32_t va = hle_scratch((uint32_t)want);
        uint32_t a[3] = { m->user, va, (uint32_t)want };
        long n = (long)(int32_t)hle_call_guest(g_read_fn, 3, a);
        if (n > 0) memcpy(d + got, hle_ptr(va), (size_t)(n < want ? n : want));
        hle_scratch_release(mark);
        if (n <= 0) break;
        got += n;
        if (n < want) break;
    }
    return got;
}
static void mfile_close(mfile *m) {
    if (m->f) fclose(m->f), m->f = NULL;
    else if (m->user && g_close_fn) {
        uint32_t a[1] = { m->user };
        hle_call_guest(g_close_fn, 1, a);
    }
    m->user = 0;
}
/* the whole file, malloc'd; NULL when it cannot be read */
static uint8_t *mfile_all(const char *name, long *len) {
    mfile m;
    if (!mfile_open(&m, name)) return NULL;
    if (m.size <= 0 || m.size > (256l << 20)) { mfile_close(&m); return NULL; }
    uint8_t *b = (uint8_t *)malloc((size_t)m.size);
    long got = b ? mfile_read(&m, b, m.size) : -1;
    mfile_close(&m);
    if (!b || got <= 0) { free(b); return NULL; }
    *len = got;                     /* what the callbacks actually gave */
    return b;
}

/* --------------------------------------------------------------- WAV */
static uint16_t ld16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t ld32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

typedef struct { const uint8_t *data; uint32_t len, channels, rate, bits; } wav_t;

/* The PCM body of a RIFF/WAVE block, and what it says. */
static int wav_parse(const uint8_t *b, long n, wav_t *w) {
    memset(w, 0, sizeof *w);
    if (n < 44 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) return 0;
    long p = 12;
    while (p + 8 <= n) {
        uint32_t id = ld32(b + p), len = ld32(b + p + 4);
        const uint8_t *d = b + p + 8;
        if ((long)len > n - (p + 8)) len = (uint32_t)(n - (p + 8));
        if (id == 0x20746D66u && len >= 16) {          /* "fmt " */
            w->channels = ld16(d + 2);
            w->rate = ld32(d + 4);
            w->bits = ld16(d + 14);
        } else if (id == 0x61746164u) {                /* "data" */
            w->data = d, w->len = len;
        }
        p += 8 + len + (len & 1);
    }
    return w->data && w->rate && w->channels && (w->bits == 8 || w->bits == 16);
}

#ifdef HLE_WITH_FFMPEG
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>

typedef struct { uint8_t *buf; long len; long pos; } mbuf;
static int mb_read(void *o, uint8_t *d, int n) {
    mbuf *m = (mbuf *)o;
    if (m->pos >= m->len) return AVERROR_EOF;
    if ((long)n > m->len - m->pos) n = (int)(m->len - m->pos);
    memcpy(d, m->buf + m->pos, (size_t)n), m->pos += n;
    return n;
}
static int64_t mb_seek(void *o, int64_t off, int wh) {
    mbuf *m = (mbuf *)o;
    wh &= ~AVSEEK_FORCE;
    if (wh == AVSEEK_SIZE) return m->len;
    int64_t to = wh == SEEK_SET ? off : wh == SEEK_CUR ? m->pos + off : m->len + off;
    if (to < 0 || to > m->len) return -1;
    return m->pos = (long)to;
}

/* A compressed sound (MP3) to 16-bit PCM at `want` channels. */
static int16_t *decode_mp3(uint8_t *buf, long len, uint32_t *frames, int *rate, int *channels) {
    int16_t *out = NULL;
    uint32_t cap = 0, n = 0;
    mbuf mb = { buf, len, 0 };
    AVIOContext *io = avio_alloc_context((uint8_t *)av_malloc(65536), 65536, 0, &mb, mb_read, NULL, mb_seek);
    AVFormatContext *fmt = avformat_alloc_context();
    AVCodecContext *dec = NULL;
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    SwrContext *swr = NULL;
    int as = -1, rc = -1;
    if (!io) goto out;
    fmt->pb = io;
    if (avformat_open_input(&fmt, NULL, NULL, NULL) < 0 || avformat_find_stream_info(fmt, NULL) < 0) goto out;
    as = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (as < 0) goto out;
    const AVCodec *c = avcodec_find_decoder(fmt->streams[as]->codecpar->codec_id);
    dec = c ? avcodec_alloc_context3(c) : NULL;
    if (!dec || avcodec_parameters_to_context(dec, fmt->streams[as]->codecpar) < 0 || avcodec_open2(dec, c, NULL) < 0) goto out;
    frame = av_frame_alloc(), pkt = av_packet_alloc();
    int ch = dec->ch_layout.nb_channels > 1 ? 2 : 1;
    AVChannelLayout outl = ch == 2 ? (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO
                                   : (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO;
    if (swr_alloc_set_opts2(&swr, &outl, AV_SAMPLE_FMT_S16, dec->sample_rate,
                            &dec->ch_layout, dec->sample_fmt, dec->sample_rate, 0, NULL) < 0 ||
        swr_init(swr) < 0) goto out;
    for (;;) {
        int r = avcodec_receive_frame(dec, frame);
        if (r == 0) {
            int max = swr_get_out_samples(swr, frame->nb_samples);
            if ((uint32_t)(n + max) * ch > cap) { cap = (uint32_t)(n + max) * ch + 4096; out = (int16_t *)realloc(out, (size_t)cap * 2); }
            uint8_t *o = (uint8_t *)(out + n * ch);
            int k = swr_convert(swr, &o, max, (const uint8_t **)frame->extended_data, frame->nb_samples);
            if (k > 0) n += (uint32_t)k;
            continue;
        }
        if (r != AVERROR(EAGAIN)) break;
        if (av_read_frame(fmt, pkt) < 0) { avcodec_send_packet(dec, NULL); continue; }
        if (pkt->stream_index == as) avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
    }
    *frames = n / (uint32_t)ch;
    *rate = (int)dec->sample_rate;
    *channels = ch;
    rc = 0;
out:
    if (swr) swr_free(&swr);
    if (dec) avcodec_free_context(&dec);
    if (frame) av_frame_free(&frame);
    if (pkt) av_packet_free(&pkt);
    if (fmt) avformat_close_input(&fmt);
    if (io) { av_freep(&io->buffer); avio_context_free(&io); }
    if (rc) free(out);
    return rc ? NULL : out;
}
#endif

/* A sound file to PCM. Returns NULL when its format is not supported. */
static int16_t *decode_sound(uint8_t *file, long len, uint32_t *frames, int *rate, int *channels) {
    wav_t w;
    if (wav_parse(file, len, &w)) {
        uint32_t n = w.len / (w.bits / 8) / w.channels;
        int16_t *pcm = (int16_t *)malloc((size_t)n * w.channels * 2 + 4);
        if (!pcm) return NULL;
        if (w.bits == 16) memcpy(pcm, w.data, (size_t)n * w.channels * 2);
        else for (uint32_t i = 0; i < n * w.channels; i++) pcm[i] = (int16_t)(((int)w.data[i] - 128) << 8);
        *frames = n, *rate = (int)w.rate, *channels = (int)w.channels;
        return pcm;
    }
#ifdef HLE_WITH_FFMPEG
    return decode_mp3(file, len, frames, rate, channels);
#else
    (void)frames, (void)rate, (void)channels;
    return NULL;
#endif
}

/* ------------------------------------------------------------ mixing */
/* A 3D voice's gains: Miles' software provider's rolloff (full up to the
 * minimum distance, min/d past it, silent past the maximum) and a pan from
 * where it is to the listener's right. */
static void gains_3d(const msample *s, float *lg, float *rg) {
    float v[3] = { s->p[0] - g_lpos[0], s->p[1] - g_lpos[1], s->p[2] - g_lpos[2] };
    float r[3] = { g_lup[1] * g_lface[2] - g_lup[2] * g_lface[1],
                   g_lup[2] * g_lface[0] - g_lup[0] * g_lface[2],
                   g_lup[0] * g_lface[1] - g_lup[1] * g_lface[0] };
    float rl = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    float d = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    float f = 1.0f;
    if (s->max_d > 0 && d > s->max_d) f = 0;
    else if (s->min_d > 0 && d > s->min_d) f = s->min_d / d;
    float pan = d > 0.01f && rl > 1e-6f ? (v[0] * r[0] + v[1] * r[1] + v[2] * r[2]) / (d * rl) : 0;
    if (pan > 1) pan = 1;
    if (pan < -1) pan = -1;
    *lg *= f * (1.0f - 0.7f * (pan > 0 ? pan : 0));
    *rg *= f * (1.0f + 0.7f * (pan < 0 ? pan : 0));
}

/* Linear resampling from the sample's rate to the driver's. The callbacks of
 * the voices that ended are called once the mix is done and the lock is let
 * go, as Miles calls them from its own thread. */
static void render(int16_t *out, int frames) {
    struct { uint32_t fn, arg; } cbs[MAX_SAMPLES];
    int ncb = 0;
    memset(out, 0, (size_t)frames * 2 * sizeof(int16_t));
    pthread_mutex_lock(&g_mx);
    for (int i = 0; i < MAX_SAMPLES; i++) {
        msample *s = &g_smp[i];
        if (!s->used || !s->frames || s->status != SMP_PLAYING) continue;
        double step = s->play_rate > 0 ? (double)s->play_rate / (double)g_rate : 1.0;
        float lg = s->gain, rg = s->gain;
        if (s->is3d) gains_3d(s, &lg, &rg);
        int ch = s->channels;
        for (int f = 0; f < frames; f++) {
            if (s->pos >= s->frames) {
                if (s->loop_count == 0 || --s->loops_left > 0) {
                    s->pos -= s->frames;
                    if (s->pos < 0 || s->pos >= s->frames) s->pos = 0;
                } else {
                    s->status = SMP_DONE;
                    uint32_t fn = s->stream ? g_str[s->stream - 1].cb : s->eos_cb;
                    uint32_t arg = s->stream ? H_STREAM + 4u * (uint32_t)(s->stream - 1) : H_SAMPLE + 4u * (uint32_t)i;
                    if (fn && ncb < MAX_SAMPLES) cbs[ncb].fn = fn, cbs[ncb].arg = arg, ncb++;
                    if (mss_log()) fprintf(stderr, "[mss] %s %08X ended%s\n", s->stream ? "stream" : "sample", arg, fn ? ", callback" : "");
                    break;
                }
            }
            uint32_t i0 = (uint32_t)s->pos, i1 = i0 + 1 < s->frames ? i0 + 1 : i0;
            float t = (float)(s->pos - i0);
            float l = s->pcm[i0 * ch] * (1 - t) + s->pcm[i1 * ch] * t;
            float r = (ch > 1 ? s->pcm[i0 * ch + 1] * (1 - t) + s->pcm[i1 * ch + 1] * t : l);
            int32_t o0 = out[2 * f] + (int32_t)(l * lg), o1 = out[2 * f + 1] + (int32_t)(r * rg);
            out[2 * f] = o0 > 32767 ? 32767 : o0 < -32768 ? -32768 : (int16_t)o0;
            out[2 * f + 1] = o1 > 32767 ? 32767 : o1 < -32768 ? -32768 : (int16_t)o1;
            s->pos += step;
        }
    }
    pthread_mutex_unlock(&g_mx);
    for (int k = 0; k < ncb; k++) {
        uint32_t a[1] = { cbs[k].arg };
        hle_call_guest(cbs[k].fn, 1, a);
    }
}

static void *mixer(void *unused) {
    (void)unused;
    int16_t buf[MIX_FRAMES * 2];
    while (g_mixer_run) {
        if (g_out >= 0 && hle_audio_stream_queued(g_out) < MIX_FRAMES * 2) {
            render(buf, MIX_FRAMES);
            hle_audio_stream_push(g_out, buf, MIX_FRAMES);
        }
        usleep(8000);
    }
    return NULL;
}

/* -------------------------------------------------------------- timers */
typedef struct { int used, killed; uint32_t proc, user, period; pthread_t thread; volatile int inflight; } mtimer;
static mtimer g_tim[MAX_TIMERS];
static void *timer_main(void *arg) {
    mtimer *t = (mtimer *)arg;
    uint32_t due = hle_ticks_ms();
    while (!t->killed) {
        if (t->proc && !t->inflight) {
            uint32_t a[1] = { t->user };
            __sync_fetch_and_add(&t->inflight, 1);
            hle_call_guest(t->proc, 1, a);
            __sync_fetch_and_sub(&t->inflight, 1);
        }
        uint32_t ms = t->period >= 1000 ? t->period / 1000 : 1;
        due += ms;
        while (!t->killed && (int32_t)(hle_ticks_ms() - due) < 0) usleep(500);
    }
    return NULL;
}

/* ============================================================= imports */

static void a_startup(void) {                           /* AIL_startup */
    memset(g_smp, 0, sizeof g_smp);
    memcpy(g_pref, k_pref_default, sizeof k_pref_default);   /* Miles refills them */
    memset(g_pref + (sizeof k_pref_default / sizeof k_pref_default[0]), 0,
           sizeof g_pref - sizeof k_pref_default);
    RET(1, 0);
}
static void a_shutdown(void) {                          /* AIL_shutdown */
    if (g_mixer_run) { g_mixer_run = 0; pthread_join(g_mixer, NULL); }
    if (g_out >= 0) hle_audio_stream_close(g_out), g_out = -1;
    RETV(0);
}
static void a_set_redist_directory(void) { RET(0, 1); }
static void a_set_file_callbacks(void) {                /* (open, close, seek, read) */
    g_open_fn = A32(0), g_close_fn = A32(1), g_seek_fn = A32(2), g_read_fn = A32(3);
    fprintf(stderr, "[mss] file callbacks open=%08X close=%08X seek=%08X read=%08X\n",
            g_open_fn, g_close_fn, g_seek_fn, g_read_fn);
    RETV(4);
}
static void a_last_error(void) {
    if (!g_last_error_va) g_last_error_va = hle_va(hle_alloc(1));
    MEM8(g_last_error_va) = 0;
    RET(g_last_error_va, 0);
}
static void a_get_preference(void) {
    uint32_t n = A32(0);
    uint32_t r = n < (uint32_t)g_npref ? (uint32_t)g_pref[n] : 0u;
    RET(r, 1);
}
static void a_set_preference(void) {
    uint32_t n = A32(0);
    int32_t prev = n < (uint32_t)g_npref ? g_pref[n] : 0;
    if (n < (uint32_t)g_npref) g_pref[n] = (int32_t)A32(1);
    RET((uint32_t)prev, 2);
}

/* ---- the digital driver ---- */
static void a_open_digital_driver(void) {               /* (rate, bits, channels, flags) */
    if (A32(0) > 0) g_rate = (int)A32(0);
    if (A32(1) == 8 || A32(1) == 16) g_bits = (int)A32(1);
    if (A32(2) == 1 || A32(2) == 2) g_channels = (int)A32(2);
    if (g_out < 0) {
        g_out = hle_audio_stream_open(g_rate, 2);
        if (g_out >= 0 && !g_mixer_run) {
            g_mixer_run = 1;
            if (pthread_create(&g_mixer, NULL, mixer, NULL) == 0) pthread_detach(g_mixer);
            else g_mixer_run = 0;
        }
    }
    fprintf(stderr, "[mss] digital driver %d Hz %d bit %d ch (stream %d)\n", g_rate, g_bits, g_channels, g_out);
    RET(H_DIG, 4);
}
static void a_set_digital_master_volume(void) {         /* (driver, volume 0..127) */
    uint32_t v = A32(1);
    g_master = v > 127 ? 127 : v;
    if (g_out >= 0) hle_audio_stream_gain(g_out, (float)g_master / 127.0f);
    RETV(2);
}

/* ---- 3D providers and the listener ---- */
static void a_enumerate_3D_providers(void) {            /* (&last, &next, &name) */
    uint32_t last = A32(0), next = A32(1), name = A32(2);
    int first = !MEM32(last);
    if (first) {
        if (next) MEM32(next) = H_3DPROV;
        if (name) {
            static uint32_t nm;
            if (!nm) { char *s = (char *)hle_alloc(32); strcpy(s, "Miles Fast 2D Positional Audio"); nm = hle_va(s); }
            MEM32(name) = nm;
        }
    } else if (next) MEM32(next) = 0;
    RETV(3);
}
static void a_open_3D_provider(void) { RET(1, 1); }     /* SUCCESS */
static void a_close_3D_provider(void) { RETV(1); }
static void a_open_3D_listener(void)  { RET(H_3DLIST, 1); }
static void a_close_3D_listener(void) { RETV(1); }
static void a_set_3D_room_type(void)  { RETV(2); }
/* (object, face xyz, up xyz): the listener's is where its right comes from;
 * a sample's (a sound cone) is not modelled */
static void a_set_3D_orientation(void) {
    if (A32(0) == H_3DLIST) {
        uint32_t raw[6] = { A32(1), A32(2), A32(3), A32(4), A32(5), A32(6) };
        float v[6];
        memcpy(v, raw, sizeof v);
        pthread_mutex_lock(&g_mx);
        memcpy(g_lface, v, 3 * sizeof(float)), memcpy(g_lup, v + 3, 3 * sizeof(float));
        pthread_mutex_unlock(&g_mx);
    }
    RETV(7);
}

/* ---- samples ---- */
static int alloc_sample(void) {
    for (int i = 0; i < MAX_SAMPLES; i++)
        if (!g_smp[i].used) return i;
    return -1;
}
/* a voice as Miles hands it out or AIL_init_sample resets it */
static void sample_defaults(msample *s) {
    s->status = SMP_DONE, s->pos = 0;
    s->loop_count = 1, s->loops_left = 1;
    s->volume = 127, s->gain = 1.0f;
    s->play_rate = s->rate;
}
static void a_allocate_sample_handle(void) {
    int i = alloc_sample();
    if (i < 0) RET(0, 1);
    pthread_mutex_lock(&g_mx);
    memset(&g_smp[i], 0, sizeof g_smp[i]);
    g_smp[i].used = 1;
    sample_defaults(&g_smp[i]);
    pthread_mutex_unlock(&g_mx);
    RET(H_SAMPLE + 4u * (uint32_t)i, 1);
}
static void a_allocate_3D_sample_handle(void) {
    int i = alloc_sample();
    if (i < 0) RET(0, 1);
    pthread_mutex_lock(&g_mx);
    memset(&g_smp[i], 0, sizeof g_smp[i]);
    g_smp[i].used = 1;
    sample_defaults(&g_smp[i]);
    g_smp[i].is3d = 1, g_smp[i].min_d = 1, g_smp[i].max_d = 100;
    pthread_mutex_unlock(&g_mx);
    RET(H_SAMPLE + 4u * (uint32_t)i, 1);
}
static void a_release_sample_handle(void) {
    msample *s = smp_of(A32(0), NULL);
    if (s) { pthread_mutex_lock(&g_mx); free(s->pcm); memset(s, 0, sizeof *s); pthread_mutex_unlock(&g_mx); }
    RETV(1);
}
/* AIL_init_sample: stopped, no data, the default loop count (play once),
 * volume and callbacks. Dungeon Siege calls it before each 2D sound, and sets
 * a loop count only for the sounds that loop, so a voice that last played a
 * loop must not keep looping. */
static void a_init_sample(void) {
    msample *s = smp_of(A32(0), NULL);
    if (s) {
        pthread_mutex_lock(&g_mx);
        free(s->pcm), s->pcm = NULL, s->frames = 0;
        sample_defaults(s);
        s->eos_cb = 0;
        pthread_mutex_unlock(&g_mx);
    }
    RETV(1);
}
/* A new sound in the voice: from its start, played once until told otherwise
 * (the game sets the loop count after the file, for the sounds that loop).
 * Takes the file (malloc'd) and frees it. */
static int install_sound(msample *s, uint8_t *file, long len, const char *what) {
    if (!file) return 0;
    uint32_t frames = 0;
    int rate = 0, ch = 0;
    int16_t *pcm = decode_sound(file, len, &frames, &rate, &ch);
    free(file);
    if (!pcm || !frames) { free(pcm); return 0; }
    if (mss_log()) fprintf(stderr, "[mss] load %s: %ld bytes, %u frames %d Hz %d ch\n", what, len, frames, rate, ch);
    pthread_mutex_lock(&g_mx);
    free(s->pcm);
    s->pcm = pcm, s->frames = frames, s->rate = rate, s->channels = ch;
    s->status = SMP_DONE, s->pos = 0;
    s->loop_count = 1, s->loops_left = 1;
    s->play_rate = rate;
    pthread_mutex_unlock(&g_mx);
    return 1;
}
/* A file by name, through the game's file callbacks: a stream's. */
static int load_sample_named(msample *s, const char *name) {
    long len = 0;
    uint8_t *file = mfile_all(name, &len);
    return install_sound(s, file, len, name ? name : "(null)");
}
/* AIL_set_sample_file and AIL_set_3D_sample_file take the file's image in the
 * caller's memory, not a name: a WAV (PCM, or ADPCM or MP3 inside, which go to
 * ffmpeg), its RIFF header giving the size. Dungeon Siege hands over the tank
 * view of the sound (FileMgr GetData), which pages in when touched, so the
 * image is copied out first, under no lock of ours: the page-in runs the
 * game's own filter. */
static int load_sample_image(msample *s, uint32_t va) {
    if (!va) return 0;
    const uint8_t *p = (const uint8_t *)hle_ptr(va);
    if (memcmp(p, "RIFF", 4) != 0 || memcmp(p + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "[mss] sample image at %08X is no WAV (%02X %02X %02X %02X)\n", va, p[0], p[1], p[2], p[3]);
        return 0;
    }
    uint32_t n = ld32(p + 4) + 8u;
    if (n < 44u || n > (64u << 20)) return 0;
    uint8_t *file = (uint8_t *)malloc(n);
    if (!file) return 0;
    memcpy(file, p, n);
    char what[32];
    snprintf(what, sizeof what, "image %08X", va);
    return install_sound(s, file, (long)n, what);
}
static void a_set_sample_file(void) {                   /* (sample, file image, block) */
    msample *s = smp_of(A32(0), NULL);
    int ok = s && load_sample_image(s, A32(1));
    if (!ok) fprintf(stderr, "[mss] cannot load sample image %08X\n", A32(1));
    RET(ok, 3);
}
static void a_set_3D_sample_file(void) {                /* (sample, file image) */
    msample *s = smp_of(A32(0), NULL);
    int ok = s && load_sample_image(s, A32(1));
    if (!ok) fprintf(stderr, "[mss] cannot load 3D sample image %08X\n", A32(1));
    RET(ok, 2);
}

static void a_set_sample_loop_count(void) {             /* (sample, count): 0 forever */
    msample *s = smp_of(A32(0), NULL);
    int32_t n = (int32_t)A32(1);
    if (s) { pthread_mutex_lock(&g_mx); s->loop_count = s->loops_left = n > 0 ? n : 0; pthread_mutex_unlock(&g_mx); }
    if (mss_log()) fprintf(stderr, "[mss] sample %08X loop count %d\n", A32(0), (int)n);
    RETV(2);
}
static void a_set_sample_volume(void) {
    msample *s = smp_of(A32(0), NULL);
    uint32_t v = A32(1);
    if (s) { s->volume = (int)(v > 127 ? 127 : v); s->gain = (float)s->volume / 127.0f; }
    RETV(2);
}
static void a_set_sample_playback_rate(void) {
    msample *s = smp_of(A32(0), NULL);
    if (s) s->play_rate = (int)A32(1);
    RETV(2);
}
static void a_sample_playback_rate(void) {
    msample *s = smp_of(A32(0), NULL);
    RET(s ? (uint32_t)(s->play_rate ? s->play_rate : s->rate) : 0u, 1);
}
/* Positions and lengths in bytes, as Miles counts them; here bytes of the
 * 16-bit PCM, which is all the game needs: it only compares them with each
 * other and hands back what it read. */
static uint32_t frame_bytes(const msample *s) { return (uint32_t)(s->channels > 0 ? s->channels : 1) * 2u; }
static void a_set_sample_position(void) {               /* (sample, bytes) */
    msample *s = smp_of(A32(0), NULL);
    if (s) {
        pthread_mutex_lock(&g_mx);
        double f = (double)(A32(1) / frame_bytes(s));
        s->pos = f < s->frames ? f : 0;
        pthread_mutex_unlock(&g_mx);
    }
    RETV(2);
}
static void a_sample_position(void) {
    msample *s = smp_of(A32(0), NULL);
    RET(s ? (uint32_t)s->pos * frame_bytes(s) : 0u, 1);
}
static void a_sample_ms_position(void) {                /* (sample, &total ms, &current ms) */
    msample *s = smp_of(A32(0), NULL);
    uint32_t tot = A32(1), cur = A32(2);
    if (s) {
        uint32_t rate = s->rate ? (uint32_t)s->rate : 22050;
        if (tot) MEM32(tot) = (uint32_t)((uint64_t)s->frames * 1000 / rate);
        if (cur) MEM32(cur) = (uint32_t)((uint64_t)s->pos * 1000 / rate);
    }
    RETV(3);
}
static void a_3D_sample_length(void) {                  /* bytes */
    msample *s = smp_of(A32(0), NULL);
    RET(s ? s->frames * frame_bytes(s) : 0u, 1);
}
static void a_3D_sample_volume(void) {
    msample *s = smp_of(A32(0), NULL);
    RET(s ? (uint32_t)s->volume : 0u, 1);
}
/* AIL_start_sample: playing, every loop to come; from the start unless the
 * game put it somewhere first (it sets a position, then starts). */
static void a_start_sample(void) {
    msample *s = smp_of(A32(0), NULL);
    if (s) {
        pthread_mutex_lock(&g_mx);
        if (s->pos >= s->frames) s->pos = 0;
        s->loops_left = s->loop_count;
        if (s->frames) s->status = SMP_PLAYING;
        pthread_mutex_unlock(&g_mx);
    }
    RETV(1);
}
/* AIL_stop_sample halts it where it is, for AIL_resume_sample to go on from
 * there: that is how the game pauses every sound and brings them back. */
static void a_stop_sample(void) {
    msample *s = smp_of(A32(0), NULL);
    if (s) { pthread_mutex_lock(&g_mx); if (s->status == SMP_PLAYING) s->status = SMP_STOPPED; pthread_mutex_unlock(&g_mx); }
    RETV(1);
}
/* AIL_resume_sample: a stopped one goes on; one not yet started starts where
 * it was put (the game starts a 3D sound part way in with an offset and a
 * resume). One that has played to its end stays done. */
static void a_resume_sample(void) {
    msample *s = smp_of(A32(0), NULL);
    if (s) {
        pthread_mutex_lock(&g_mx);
        if (s->status == SMP_STOPPED) s->status = SMP_PLAYING;
        else if (s->status == SMP_DONE && s->frames && s->pos < s->frames) {
            s->loops_left = s->loop_count;
            s->status = SMP_PLAYING;
        }
        pthread_mutex_unlock(&g_mx);
    }
    RETV(1);
}
/* AIL_end_sample: done, and the end-of-sample callback if it was not done
 * already. */
static void a_end_sample(void) {
    msample *s = smp_of(A32(0), NULL);
    uint32_t cb = 0;
    if (s) {
        pthread_mutex_lock(&g_mx);
        if (s->status != SMP_DONE) cb = s->eos_cb;
        s->status = SMP_DONE, s->pos = 0;
        pthread_mutex_unlock(&g_mx);
    }
    if (cb) { uint32_t a[1] = { A32(0) }; hle_call_guest(cb, 1, a); }
    RETV(1);
}
static void a_sample_status(void) {
    msample *s = smp_of(A32(0), NULL);
    RET(s ? (uint32_t)s->status : (uint32_t)SMP_DONE, 1);
}
static void a_register_EOS_callback(void) {             /* (sample, callback or 0) */
    msample *s = smp_of(A32(0), NULL);
    if (s) { pthread_mutex_lock(&g_mx); s->eos_cb = A32(1); pthread_mutex_unlock(&g_mx); }
    RETV(2);
}
/* The 3D entry points are the same sample, as Dungeon Siege uses them. */
static void a_set_3D_sample_loop_count(void)      { a_set_sample_loop_count(); }
static void a_set_3D_sample_volume(void)          { a_set_sample_volume(); }
static void a_set_3D_sample_playback_rate(void)   { a_set_sample_playback_rate(); }
static void a_3D_sample_playback_rate(void)       { a_sample_playback_rate(); }
static void a_set_3D_sample_offset(void)          { a_set_sample_position(); }
static void a_3D_sample_offset(void)              { a_sample_position(); }
static void a_start_3D_sample(void)               { a_start_sample(); }
static void a_stop_3D_sample(void)                { a_stop_sample(); }
static void a_end_3D_sample(void)                 { a_end_sample(); }
static void a_resume_3D_sample(void)              { a_resume_sample(); }
static void a_3D_sample_status(void)              { a_sample_status(); }
static void a_register_3D_EOS_callback(void)      { a_register_EOS_callback(); }
static void a_release_3D_sample_handle(void)      { a_release_sample_handle(); }
/* (object, x, y, z) in the game's space: the listener's or a sample's */
static void a_set_3D_position(void) {
    uint32_t raw[3] = { A32(1), A32(2), A32(3) };
    float v[3];
    memcpy(v, raw, sizeof v);
    if (A32(0) == H_3DLIST) {
        pthread_mutex_lock(&g_mx);
        memcpy(g_lpos, v, sizeof v);
        pthread_mutex_unlock(&g_mx);
    } else {
        msample *s = smp_of(A32(0), NULL);
        if (s) { pthread_mutex_lock(&g_mx); memcpy(s->p, v, sizeof v); pthread_mutex_unlock(&g_mx); }
    }
    RETV(4);
}
/* (sample, max, min) in Miles 6; taken whichever way round they come */
static void a_set_3D_sample_distances(void) {
    msample *s = smp_of(A32(0), NULL);
    uint32_t raw[2] = { A32(1), A32(2) };
    float a[2];
    memcpy(a, raw, sizeof a);
    if (s) {
        pthread_mutex_lock(&g_mx);
        s->max_d = a[0] > a[1] ? a[0] : a[1];
        s->min_d = a[0] > a[1] ? a[1] : a[0];
        pthread_mutex_unlock(&g_mx);
    }
    if (mss_log()) { static int n; if (n++ < 16) fprintf(stderr, "[mss] sample %08X distances %.2f, %.2f\n", A32(0), (double)a[0], (double)a[1]); }
    RETV(3);
}
static void a_set_3D_sample_effects_level(void) { RETV(2); }

/* ---- streams: a sample that runs as its own voice ---- */
static void a_open_stream(void) {                       /* (driver, name, buffer size) */
    const char *name = ASTR(1);
    for (int i = 0; i < MAX_STREAMS; i++) if (!g_str[i].used) {
        int s = alloc_sample();
        if (s < 0) RET(0, 3);
        pthread_mutex_lock(&g_mx);
        memset(&g_smp[s], 0, sizeof g_smp[s]);
        g_smp[s].used = 1;
        sample_defaults(&g_smp[s]);              /* a stream plays once, as a sample */
        pthread_mutex_unlock(&g_mx);
        if (!load_sample_named(&g_smp[s], name)) {
            pthread_mutex_lock(&g_mx);
            memset(&g_smp[s], 0, sizeof g_smp[s]);
            pthread_mutex_unlock(&g_mx);
            fprintf(stderr, "[mss] cannot open stream %s\n", name ? name : "(null)");
            RET(0, 3);
        }
        pthread_mutex_lock(&g_mx);
        g_str[i].used = 1, g_str[i].sample = s, g_str[i].cb = 0;
        g_smp[s].stream = i + 1;
        pthread_mutex_unlock(&g_mx);
        if (mss_log()) fprintf(stderr, "[mss] stream %08X: %s\n", H_STREAM + 4u * (uint32_t)i, name ? name : "(null)");
        RET(H_STREAM + 4u * (uint32_t)i, 3);
    }
    RET(0, 3);
}
static mstream *str_of(uint32_t h) {
    uint32_t k = (h - H_STREAM) >> 2;
    return h >= H_STREAM && k < MAX_STREAMS && g_str[k].used ? &g_str[k] : NULL;
}
static void a_close_stream(void) {
    mstream *t = str_of(A32(0));
    if (t) {
        msample *s = &g_smp[t->sample];
        pthread_mutex_lock(&g_mx);
        free(s->pcm);
        memset(s, 0, sizeof *s);
        t->used = 0, t->cb = 0;
        pthread_mutex_unlock(&g_mx);
    }
    RETV(1);
}
static void a_start_stream(void) {                      /* from the start */
    mstream *t = str_of(A32(0));
    if (t) {
        msample *s = &g_smp[t->sample];
        pthread_mutex_lock(&g_mx);
        s->pos = 0, s->loops_left = s->loop_count;
        if (s->frames) s->status = SMP_PLAYING;
        pthread_mutex_unlock(&g_mx);
    }
    if (mss_log()) fprintf(stderr, "[mss] stream %08X start (loop count %d)\n", A32(0), t ? g_smp[t->sample].loop_count : -1);
    RETV(1);
}
static void a_pause_stream(void) {                      /* (stream, onoff) */
    mstream *t = str_of(A32(0));
    if (t) {
        msample *s = &g_smp[t->sample];
        pthread_mutex_lock(&g_mx);
        if (A32(1)) { if (s->status == SMP_PLAYING) s->status = SMP_STOPPED; }
        else if (s->status == SMP_STOPPED) s->status = SMP_PLAYING;
        pthread_mutex_unlock(&g_mx);
    }
    RETV(2);
}
static void a_set_stream_loop_count(void) {             /* (stream, count): 0 forever */
    mstream *t = str_of(A32(0));
    int32_t n = (int32_t)A32(1);
    if (t) {
        msample *s = &g_smp[t->sample];
        pthread_mutex_lock(&g_mx);
        s->loop_count = s->loops_left = n > 0 ? n : 0;
        pthread_mutex_unlock(&g_mx);
    }
    if (mss_log()) fprintf(stderr, "[mss] stream %08X loop count %d\n", A32(0), (int)n);
    RETV(2);
}
static void a_set_stream_volume(void) {
    mstream *t = str_of(A32(0));
    if (t) { msample *s = &g_smp[t->sample];
        uint32_t v = A32(1);
        s->volume = (int)(v > 127 ? 127 : v), s->gain = (float)s->volume / 127.0f; }
    RETV(2);
}
static void a_stream_volume(void) {
    mstream *t = str_of(A32(0));
    RET(t ? (uint32_t)g_smp[t->sample].volume : 0u, 1);
}
static void a_stream_status(void) {
    mstream *t = str_of(A32(0));
    RET(t ? (uint32_t)g_smp[t->sample].status : (uint32_t)SMP_DONE, 1);
}
/* the end-of-stream callback, (HSTREAM): the game queues the stream as ended
 * for its music to go on to the next piece */
static void a_register_stream_callback(void) {
    mstream *t = str_of(A32(0));
    if (t) { pthread_mutex_lock(&g_mx); t->cb = A32(1); pthread_mutex_unlock(&g_mx); }
    RETV(2);
}

/* ---- WAV info: a WAV in the caller's memory ---- */
static void a_WAV_info(void) {                          /* (data, &AILSOUNDINFO) */
    wav_t w;
    uint32_t p = A32(0), out = A32(1);
    const uint8_t *b = p ? (const uint8_t *)hle_ptr(p) : NULL;
    long n = 0;
    if (b && !memcmp(b, "RIFF", 4)) n = (long)ld32(b + 4) + 8;
    if (!p || !out || !wav_parse(b, n > 44 ? n : 0, &w)) RET(0, 2);
    uint32_t block = w.channels * (w.bits / 8);
    MEM32(out + 0) = 1;                                  /* WAVE_FORMAT_PCM */
    MEM32(out + 4) = hle_va(w.data);
    MEM32(out + 8) = w.len;
    MEM32(out + 12) = w.channels;
    MEM32(out + 16) = w.rate;
    MEM32(out + 20) = w.bits;
    MEM32(out + 24) = block ? w.len / block : 0;
    MEM32(out + 28) = block;
    MEM32(out + 32) = hle_va((const uint8_t *)hle_ptr(p));
    RET(1, 2);
}

/* ---- timers ---- */
static void a_register_timer(void) {
    for (int i = 0; i < MAX_TIMERS; i++) if (!g_tim[i].used) {
        memset(&g_tim[i], 0, sizeof g_tim[i]);
        g_tim[i].used = 1, g_tim[i].proc = A32(0), g_tim[i].period = 10000;
        RET(H_TIMER + 4u * (uint32_t)i, 1);
    }
    RET(0, 1);
}
static mtimer *tim_of(uint32_t h) {
    uint32_t k = (h - H_TIMER) >> 2;
    return h >= H_TIMER && k < MAX_TIMERS && g_tim[k].used ? &g_tim[k] : NULL;
}
static void a_start_timer(void) {
    mtimer *t = tim_of(A32(0));
    if (t && !t->killed && !t->thread) {
        t->killed = 0;
        if (pthread_create(&t->thread, NULL, timer_main, t) == 0) pthread_detach(t->thread);
    }
    RETV(1);
}
static void a_set_timer_period(void) {
    mtimer *t = tim_of(A32(0));
    if (t) t->period = A32(1);
    RETV(2);
}
static void a_set_timer_user(void) {
    mtimer *t = tim_of(A32(0));
    if (t) t->user = A32(1);
    RETV(2);
}
static void a_release_timer_handle(void) {
    mtimer *t = tim_of(A32(0));
    if (t) {
        t->killed = 1;
        if (t->thread && !pthread_equal(t->thread, pthread_self()))
            while (t->inflight) { hle_block_begin(); usleep(200); hle_block_end(); }
        memset(t, 0, sizeof *t);
    }
    RETV(1);
}

const win32hle_shim win32hle_mss6[] = {
    { "_AIL_startup@0", a_startup }, { "_AIL_shutdown@0", a_shutdown },
    { "_AIL_set_redist_directory@4", a_set_redist_directory },
    { "_AIL_set_file_callbacks@16", a_set_file_callbacks },
    { "_AIL_last_error@0", a_last_error },
    { "_AIL_get_preference@4", a_get_preference }, { "_AIL_set_preference@8", a_set_preference },

    { "_AIL_open_digital_driver@16", a_open_digital_driver },
    { "_AIL_set_digital_master_volume@8", a_set_digital_master_volume },

    { "_AIL_enumerate_3D_providers@12", a_enumerate_3D_providers },
    { "_AIL_open_3D_provider@4", a_open_3D_provider }, { "_AIL_close_3D_provider@4", a_close_3D_provider },
    { "_AIL_open_3D_listener@4", a_open_3D_listener }, { "_AIL_close_3D_listener@4", a_close_3D_listener },
    { "_AIL_set_3D_room_type@8", a_set_3D_room_type },
    { "_AIL_set_3D_orientation@28", a_set_3D_orientation },

    { "_AIL_allocate_sample_handle@4", a_allocate_sample_handle },
    { "_AIL_allocate_3D_sample_handle@4", a_allocate_3D_sample_handle },
    { "_AIL_release_sample_handle@4", a_release_sample_handle },
    { "_AIL_release_3D_sample_handle@4", a_release_3D_sample_handle },
    { "_AIL_init_sample@4", a_init_sample },
    { "_AIL_set_sample_file@12", a_set_sample_file }, { "_AIL_set_3D_sample_file@8", a_set_3D_sample_file },
    { "_AIL_set_sample_loop_count@8", a_set_sample_loop_count }, { "_AIL_set_3D_sample_loop_count@8", a_set_3D_sample_loop_count },
    { "_AIL_set_sample_volume@8", a_set_sample_volume }, { "_AIL_set_3D_sample_volume@8", a_set_3D_sample_volume },
    { "_AIL_set_sample_playback_rate@8", a_set_sample_playback_rate },
    { "_AIL_set_3D_sample_playback_rate@8", a_set_3D_sample_playback_rate },
    { "_AIL_sample_playback_rate@4", a_sample_playback_rate }, { "_AIL_3D_sample_playback_rate@4", a_3D_sample_playback_rate },
    { "_AIL_set_sample_position@8", a_set_sample_position }, { "_AIL_set_3D_sample_offset@8", a_set_3D_sample_offset },
    { "_AIL_sample_position@4", a_sample_position }, { "_AIL_3D_sample_offset@4", a_3D_sample_offset },
    { "_AIL_sample_ms_position@12", a_sample_ms_position }, { "_AIL_3D_sample_length@4", a_3D_sample_length },
    { "_AIL_3D_sample_volume@4", a_3D_sample_volume },
    { "_AIL_start_sample@4", a_start_sample }, { "_AIL_start_3D_sample@4", a_start_3D_sample },
    { "_AIL_stop_sample@4", a_stop_sample }, { "_AIL_stop_3D_sample@4", a_stop_3D_sample },
    { "_AIL_end_sample@4", a_end_sample }, { "_AIL_end_3D_sample@4", a_end_3D_sample },
    { "_AIL_resume_sample@4", a_resume_sample }, { "_AIL_resume_3D_sample@4", a_resume_3D_sample },
    { "_AIL_sample_status@4", a_sample_status }, { "_AIL_3D_sample_status@4", a_3D_sample_status },
    { "_AIL_register_EOS_callback@8", a_register_EOS_callback },
    { "_AIL_register_3D_EOS_callback@8", a_register_3D_EOS_callback },

    { "_AIL_set_3D_position@16", a_set_3D_position },
    { "_AIL_set_3D_sample_distances@12", a_set_3D_sample_distances },
    { "_AIL_set_3D_sample_effects_level@8", a_set_3D_sample_effects_level },

    { "_AIL_open_stream@12", a_open_stream }, { "_AIL_close_stream@4", a_close_stream },
    { "_AIL_start_stream@4", a_start_stream }, { "_AIL_pause_stream@8", a_pause_stream },
    { "_AIL_set_stream_loop_count@8", a_set_stream_loop_count },
    { "_AIL_set_stream_volume@8", a_set_stream_volume }, { "_AIL_stream_volume@4", a_stream_volume },
    { "_AIL_stream_status@4", a_stream_status }, { "_AIL_register_stream_callback@8", a_register_stream_callback },

    { "_AIL_WAV_info@8", a_WAV_info },

    { "_AIL_register_timer@4", a_register_timer }, { "_AIL_start_timer@4", a_start_timer },
    { "_AIL_set_timer_period@8", a_set_timer_period }, { "_AIL_set_timer_user@8", a_set_timer_user },
    { "_AIL_release_timer_handle@4", a_release_timer_handle },
    { 0, 0 }
};
