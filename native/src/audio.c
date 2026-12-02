/* Audio for the native PSP backend: a software mixer on its own thread, feeding one sceAudio channel.
 *
 * Sources are MP3 only, decoded on the Media Engine through sceAudiocodec (docs/adr/002-psp-native-audio-format.md).
 * A source is decoded whole at load ("static": it holds no file and no decoder afterwards) unless it is too large, or
 * asked to stream and longer than STREAM_MIN. A stream holds nothing until it plays: play opens its file and a
 * decoder (at most MAX_STREAMS at once, the rest stay silent), and the mixer gives both back when it stops or pauses.
 * Each source plays as its own voice: pitch by linear resampling, volume, looping, pause, seek. Up to MAX_VOICES play at once.
 *
 * Thread model: Lua calls change plain 32-bit fields of a source (atomic on the PSP) and the voice list under
 * a short interrupt-suspend section. The mixer thread owns playback positions and the decoders, and is the only
 * place a source is freed: __gc parks it on a graveyard list that the mixer empties between blocks.
 */
#include <pspkernel.h>
#include <pspaudio.h>
#include <pspthreadman.h>
#include <pspsdk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <malloc.h>
#include <psputility.h>
#include <pspaudiocodec.h>
#include <pspiofilemgr.h>
#include <unistd.h>
#include <strings.h>
#include <sys/stat.h>
#include "mix.h"
#include "lua.h"
#include "lauxlib.h"

#define OUT_RATE    44100
#define BLOCK       1024          /* frames per output block: 23 ms */
#define MAX_VOICES  24
#define STATIC_MAX  (3 * 1024 * 1024 / 2)   /* bytes of decoded PCM above which a file streams (~9 s) */
#define STREAM_MIN  (1024 * 1024)       /* a file asked to stream but this small (~6 s) is decoded whole instead */
#ifndef MAX_STREAMS
#define MAX_STREAMS 4             /* streams open at once: each holds a file and a Media Engine decoder while it plays */
#endif
#define SBUF_FRAMES 2048
#define MP3_FRAME_MAX 1472        /* the longest Layer III frame is 1441 bytes; a multiple of the 64-byte cache line */
#define MP3_PCM     4608          /* one decoded frame: 1152 stereo frames of 16 bits */
/* The codec context is 65 words (260 bytes) that the firmware reads and writes in full; PPSSPP touches only the
 * first ~11. It is allocated with room to spare and a canary tail so a firmware write past it shows in the log. */
#define MP3_CTX_WORDS 65
#define MP3_CTX_SPAN  320         /* the 65 words rounded up to the 64-byte cache line: zeroed, written back */
#define MP3_CTX     512           /* allocation: span + canary words */
#define CTX_CANARY  0x5AFE5AFEu

enum { ST_STOPPED = 0, ST_PLAYING = 1, ST_PAUSED = 2 };

typedef struct Pcm {
    int refs;
    int16_t *data;
    long frames;
    int rate, channels;
} Pcm;

/* One MP3 file with its sceAudiocodec context and buffers. The decoder always returns 16-bit stereo, a mono file
 * included. */
typedef struct Mp3 {
    FILE *fp;
    const char *path;              /* to reopen the file after a sleep / wake (the old handle is dead) */
    unsigned long *ctx;            /* codec context, see PPSSPP's SceAudiocodecCodec for the layout */
    unsigned char *in;             /* the frame being decoded */
    int16_t *pcm;                  /* its output */
    int ctx_ready;                 /* the Media Engine memory is held */
    int rate, channels;
    long maxout;                   /* frames per decoded block: 1152, or 576 for MPEG-2 rates */
    long frames;                   /* blocks in the file, from the Xing/Info tag or the bit rate */
    long start, end, pos, fpos;    /* file offsets: first audio frame, end of audio, next frame, where fp is */
} Mp3;

/* A streamed source holds nothing while it is not playing: play opens the file and a decoder (at most MAX_STREAMS
 * at once), and the mixer closes both when it stops or pauses. Static sources hold only their decoded PCM. */
typedef struct Src {
    Pcm *pcm;                      /* static: whole decoded file */
    int is_stream;
    Mp3 m;
    volatile int m_open;           /* stream: file + decoder held */
    volatile int closing;          /* stream: the mixer is closing them */
    char path[256];
    int rate, channels;
    long maxout;                   /* stream: frames per MP3 block, from the probe */
    long total_frames;

    volatile int state;
    volatile int vol;              /* 0..256 */
    volatile int step;             /* source frames per output frame, 16.16 */
    volatile int loop;
    volatile long seek_to;         /* frame to jump to, or -1 */
    volatile int dead;
    volatile int pending;          /* being loaded by the sound thread: silent until its sound (or stream) is ready */
    int want_stream;               /* newSource(..., "stream") */
    volatile int open_req;         /* stream: the sound thread opens its file and decoder (play never waits) */
    volatile int opening, gc_pending;
    int read_fails;                /* stream: failed reads in a row before its end (retried, see stream_ensure) */   /* the sound thread is opening it; collected meanwhile (freed after) */
    double pitch;                  /* the pitch asked for (step is derived from it and the rate) */

    /* playback position, owned by the mixer */
    uint64_t pos;                  /* 16.16 frame index into the whole source, for static and streamed alike */

    int gen;                       /* psp_power_gen when the stream's file was (re)opened */
    int16_t *sbuf;                 /* stream window, SBUF_FRAMES stereo frames; only open streams have one */
    long sbase;                    /* absolute frame index of sbuf[0] */
    int sfill;                     /* valid frames in sbuf */
    int eof;
} Src;

/* Resource counters, shown in native_log.txt per sound so a hardware-only hang can be placed. */
static volatile int n_files = 0;          /* MP3 files open now */
static volatile int n_ctx = 0;            /* codec contexts holding Media Engine memory */
static volatile int n_streams = 0;        /* open streams (<= MAX_STREAMS) */
static volatile int n_streams_peak = 0;
static volatile int n_sources = 0;        /* live sources */
static volatile long pcm_kb = 0;          /* decoded PCM held by static sources */
long audio_pcm_kb(void) { return pcm_kb; }
long audio_cache_kb(void);
static volatile int ctx_overrun = 0;      /* the firmware wrote past the 65-word context (canary) */
static volatile int ctx_hiword = 0;       /* highest context word the firmware set (diagnostic) */
static volatile int mixer_close_fail = 0; /* mixer-side errors since the last report */

static Src *voices[MAX_VOICES];
static int nvoices = 0;
static Src *graveyard[64];
static int ngrave = 0;
static volatile int master = 256;
static volatile int started = 0;
static SceUID mixer_thread = -1;
static volatile int mixer_ch = -1;   /* the mixer's sceAudio channel (released by audio_watch on a restart) */

/* ------------------------------------------------------------------ decoding */
/* ---- MP3 on the Media Engine, one frame per sceAudiocodecDecode call. sceMp3 would do the stream parsing but it
 * has 2 handles; a codec context has no count limit, only the Media Engine memory each one holds. The file is cut into frames
 * here and the decoder keeps its own state (bit reservoir, overlap) between calls. */
static char mp3_why[96];           /* the step that failed last, for the message a source gives */
static int mp3_state = 0;          /* 0 untried, 1 ready, -1 the module did not load */
static SceUID codec_sema = -1;     /* one sceAudiocodec call at a time: the main thread decodes static sounds while
                                      the mixer thread decodes streams */

static int mp3_boot(void) {
    if (mp3_state) return mp3_state > 0;
    mp3_state = -1;
    int r = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    if (r < 0) { snprintf(mp3_why, sizeof mp3_why, "loading avcodec: %08x", (unsigned)r); return 0; }
    codec_sema = sceKernelCreateSema("codec", 0, 1, 1, NULL);
    mp3_state = 1;
    return 1;
}

/* The lock waits 2 s at most: a codec call that never returns is logged and its source goes silent, nothing hangs
 * behind it. */
static int codec_lock(void) {
    if (codec_sema < 0) return 1;
    SceUInt timeout = 2000000;
    if (sceKernelWaitSema(codec_sema, 1, &timeout) < 0) { snprintf(mp3_why, sizeof mp3_why, "the decoder is busy (lock timeout)"); return 0; }
    return 1;
}
static void codec_unlock(void) { if (codec_sema >= 0) sceKernelSignalSema(codec_sema, 1); }

#ifdef PSP_AUDIO_MIMIC_HW
/* Emulator test build: the hardware hangs in the 9th sceAudiocodecGetEDRAM while 8 MP3 decoders are held (two games,
 * same count); PPSSPP has no such limit. This build blocks the same way so the emulator reproduces it. */
#define MIMIC_EDRAM_DECODERS 8
static void mimic_hw_getedram(void) { if (n_ctx >= MIMIC_EDRAM_DECODERS) for (;;) sceKernelSleepThread(); }
#else
#define mimic_hw_getedram() ((void)0)
#endif

static void ctx_check(unsigned long *ctx) {
    sceKernelDcacheInvalidateRange(ctx, MP3_CTX);
    for (int i = MP3_CTX_SPAN / 4; i < MP3_CTX / 4; i++) if (ctx[i] != CTX_CANARY) { ctx_overrun++; break; }
    for (int i = MP3_CTX_WORDS - 1; i > ctx_hiword; i--) if (ctx[i]) { ctx_hiword = i; break; }
}

static void ctx_reset(unsigned long *ctx) {
    memset(ctx, 0, MP3_CTX_SPAN);
    for (int i = MP3_CTX_SPAN / 4; i < MP3_CTX / 4; i++) ctx[i] = CTX_CANARY;
    ctx[5] = 1;                                       /* inited */
    sceKernelDcacheWritebackInvalidateRange(ctx, MP3_CTX);
}

/* Gets the Media Engine memory and initialises the decoder; 0 (and mp3_why) on failure, nothing held then. */
static int mp3_codec_open(Mp3 *m) {
    if (!codec_lock()) return 0;
    ctx_reset(m->ctx);
    int r = sceAudiocodecCheckNeedMem(m->ctx, PSP_CODEC_MP3);
    if (r < 0) { codec_unlock(); snprintf(mp3_why, sizeof mp3_why, "sceAudiocodecCheckNeedMem: %08x", (unsigned)r); return 0; }
    mimic_hw_getedram();
    r = sceAudiocodecGetEDRAM(m->ctx, PSP_CODEC_MP3);
    if (r < 0) { codec_unlock(); snprintf(mp3_why, sizeof mp3_why, "sceAudiocodecGetEDRAM: %08x (decoders held %d)", (unsigned)r, n_ctx); return 0; }
    m->ctx_ready = 1; n_ctx++;
    m->ctx[10] = 0x5A1;                               /* largest frame, the decoder's upper bound for the input */
    sceKernelDcacheWritebackInvalidateRange(m->ctx, MP3_CTX_SPAN);
    r = sceAudiocodecInit(m->ctx, PSP_CODEC_MP3);
    codec_unlock();
    if (r < 0) { snprintf(mp3_why, sizeof mp3_why, "sceAudiocodecInit: %08x", (unsigned)r); return 0; }
    return 1;
}

static void mp3_codec_close(Mp3 *m) {
    if (!m->ctx_ready) return;
    int locked = codec_lock();
    sceAudiocodecReleaseEDRAM(m->ctx);
    if (locked) codec_unlock();
    ctx_check(m->ctx);
    m->ctx_ready = 0; n_ctx--;
}

static FILE *mp3_fopen(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) n_files++;
    return f;
}
static void mp3_fclose(Mp3 *m) { if (m->fp) { fclose(m->fp); m->fp = NULL; n_files--; } }

extern volatile int psp_power_suspended, psp_power_gen;

/* After a sleep / wake the FILE is dead (reads fail): open the file again; fpos = -1 makes the next read seek to
 * m->pos. Memory Stick access can take a moment to come back, so a few tries, 50 ms apart; never more. */
volatile int audio_stream_reopens = 0;    /* logged in lastrun.log by the main loop (power_poll_log) */
static int mp3_reopen(Mp3 *m) {
    if (!m->path) return 0;
    audio_stream_reopens++;
    mp3_fclose(m);
    for (int i = 0; i < 20; i++) {
        m->fp = mp3_fopen(m->path);
        if (m->fp) { m->fpos = -1; return 1; }
        sceKernelDelayThread(50000);
    }
    return 0;
}

/* The Media Engine may lose a decoder's state over a sleep: initialise the context again (a new one if it must). */
static int mp3_reinit(Mp3 *m) {
    if (!m->ctx) return 0;
    if (m->ctx_ready) {
        int ok = 0;
        if (codec_lock()) { ok = sceAudiocodecInit(m->ctx, PSP_CODEC_MP3) >= 0; codec_unlock(); }
        if (ok) return 1;
        mp3_codec_close(m);
    }
    return mp3_codec_open(m);
}

static void mp3_close(Mp3 *m) {
    mp3_codec_close(m);
    mp3_fclose(m);
    free(m->ctx); free(m->in); free(m->pcm);
    memset(m, 0, sizeof *m);
}

/* Layer III frame header at h: returns the frame length in bytes (0 when it is not a usable header) and fills in the
 * stream parameters. */
static int mp3_header(const unsigned char *h, int *rate, int *channels, int *spf) {
    static const int br1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
    static const int br2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
    static const int sr[3] = { 44100, 48000, 32000 };
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return 0;
    int ver = (h[1] >> 3) & 3, layer = (h[1] >> 1) & 3, bi = h[2] >> 4, si = (h[2] >> 2) & 3;
    if (ver == 1 || layer != 1 || bi == 0 || bi == 15 || si == 3) return 0;
    int r = sr[si] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
    int kbps = ver == 3 ? br1[bi] : br2[bi];
    int len = (ver == 3 ? 144 : 72) * kbps * 1000 / r + ((h[2] >> 1) & 1);
    if (rate) *rate = r;
    if (channels) *channels = ((h[3] >> 6) & 3) == 3 ? 1 : 2;
    if (spf) *spf = ver == 3 ? 1152 : 576;
    return len;
}

/* Positions the file at the next frame and loads it into m->in; returns its length, 0 at the end of the stream. */
/* A read that fails (a handle that died in a sleep) reopens the file once and tries again, then gives up: the
 * caller sees the end of the stream, never an endless retry. */
static int mp3_read_frame(Mp3 *m) {
    int reopened = 0;
    for (int skipped = 0; m->pos + 4 <= m->end && skipped < 8192; skipped++) {
        unsigned char h[4];
        int len;
        if (!m->fp) { if (reopened++ || !mp3_reopen(m)) return 0; }
        if (m->fpos != m->pos) {
            if (fseek(m->fp, m->pos, SEEK_SET)) { m->fpos = -1; if (reopened++ || !mp3_reopen(m)) return 0; skipped--; continue; }
            m->fpos = m->pos;
        }
        if (fread(h, 1, 4, m->fp) != 4) { m->fpos = -1; if (reopened++ || !mp3_reopen(m)) return 0; skipped--; continue; }
        len = mp3_header(h, NULL, NULL, NULL);
        if (len > 4 && len <= MP3_FRAME_MAX && m->pos + len <= m->end) {
            memcpy(m->in, h, 4);
            if (fread(m->in + 4, 1, (size_t)(len - 4), m->fp) != (size_t)(len - 4)) {
                m->fpos = -1; if (reopened++ || !mp3_reopen(m)) return 0; skipped--; continue;
            }
            m->pos += len; m->fpos = m->pos;
            return len;
        }
        m->pos++; m->fpos = -1;                       /* not a frame here: look at the next byte */
    }
    return 0;
}

/* Skips the frames before `block` without decoding them. */
static void mp3_skip_to(Mp3 *m, long block) {
    m->pos = m->start; m->fpos = -1;
    if (!m->fp) return;
    for (long i = 0; i < block; i++) {
        unsigned char h[4];
        if (fseek(m->fp, m->pos, SEEK_SET) || fread(h, 1, 4, m->fp) != 4) break;
        int len = mp3_header(h, NULL, NULL, NULL);
        if (len <= 4) break;
        m->pos += len;
    }
    m->fpos = -1;
}

/* Decodes the next frame; returns its stereo frames (valid until the next call), 0 at the end of the file. */
static long mp3_next(Mp3 *m, const int16_t **out) {
    for (int tries = 0; tries < 16; tries++) {
        int len = mp3_read_frame(m);
        if (!len) return 0;
        m->ctx[6] = (unsigned long)m->in;
        m->ctx[7] = (unsigned long)len;               /* the input size: older emulators read it from here */
        m->ctx[8] = (unsigned long)m->pcm;
        m->ctx[9] = MP3_PCM;                          /* and the room for the output */
        sceKernelDcacheWritebackInvalidateRange(m->in, MP3_FRAME_MAX);
        sceKernelDcacheWritebackInvalidateRange(m->ctx, MP3_CTX_SPAN);
        if (!codec_lock()) return 0;
        int r = sceAudiocodecDecode(m->ctx, PSP_CODEC_MP3);
            codec_unlock();
        sceKernelDcacheWritebackInvalidateRange(m->ctx, MP3_CTX_SPAN);
        sceKernelDcacheWritebackInvalidateRange(m->pcm, MP3_PCM);
        if (r < 0 || (int)m->ctx[9] <= 0) continue;     /* a frame that does not decode is skipped */
        *out = m->pcm;
        /* word 9 is the output in bytes (the firmware, PPSSPP 1.21+); PPSSPP 1.20 and older put the sample count
           there, which for a whole frame equals maxout exactly, never a byte count of a full frame */
        long n = (long)m->ctx[9];
        return n == m->maxout ? n : n / 4;
    }
    return 0;
}

/* Makes the next mp3_next return block `block`. The two frames before it are decoded and dropped so the decoder's
 * bit reservoir and overlap are warm. */
static int mp3_seek_block(Mp3 *m, long block) {
    long pre = block < 2 ? block : 2;
    const int16_t *dump;
    mp3_skip_to(m, block - pre);
    for (long i = 0; i < pre; i++) if (!mp3_next(m, &dump)) break;
    return 1;
}

/* Bytes of an ID3v2 tag at the start of the file, 0 when there is none. */
static long id3_size(FILE *f) {
    unsigned char h[10];
    fseek(f, 0, SEEK_SET);
    if (fread(h, 1, 10, f) != 10 || memcmp(h, "ID3", 3)) return 0;
    long n = ((long)(h[6] & 0x7F) << 21) | ((long)(h[7] & 0x7F) << 14) | ((long)(h[8] & 0x7F) << 7) | (h[9] & 0x7F);
    return 10 + n + ((h[5] & 0x10) ? 10 : 0);
}

/* Opens the file and finds its first audio frame and length. With `codec`, also takes a Media Engine decoder;
 * without, only the file is read (a probe), and mp3_close releases it at once. */
static int mp3_open_fp(Mp3 *m, const char *path, FILE *fp, int codec);
static int mp3_open(Mp3 *m, const char *path, int codec) { return mp3_open_fp(m, path, NULL, codec); }
/* fp: an open FILE to use (counted in n_files by the caller), or NULL to open path */
static int mp3_open_fp(Mp3 *m, const char *path, FILE *fp, int codec) {
    memset(m, 0, sizeof *m);
    if (!mp3_boot()) { if (fp) { fclose(fp); n_files--; } return 0; }
    m->path = path;
    m->fp = fp ? fp : mp3_fopen(path);
    if (!m->fp) { snprintf(mp3_why, sizeof mp3_why, "cannot open the file (files open %d)", n_files); return 0; }
    long start = id3_size(m->fp);
    fseek(m->fp, 0, SEEK_END);
    long end = ftell(m->fp);
    if (end >= 128) {                                 /* an ID3v1 tag ends the file */
        char tag[3];
        fseek(m->fp, end - 128, SEEK_SET);
        if (fread(tag, 1, 3, m->fp) == 3 && !memcmp(tag, "TAG", 3)) end -= 128;
    }
    m->ctx = memalign(64, MP3_CTX);
    m->in = memalign(64, MP3_FRAME_MAX);
    m->pcm = memalign(64, MP3_PCM);
    if (end <= start || !m->ctx || !m->in || !m->pcm) { snprintf(mp3_why, sizeof mp3_why, "empty file or out of memory"); mp3_close(m); return 0; }
    m->start = start; m->end = end; m->pos = start; m->fpos = -1;

    int len = mp3_read_frame(m);
    int spf = 0;
    if (!len || !mp3_header(m->in, &m->rate, &m->channels, &spf)) { snprintf(mp3_why, sizeof mp3_why, "no MP3 frame found"); mp3_close(m); return 0; }
    m->maxout = spf;
    m->frames = 0;
    {   /* the first frame of an encoder's file is often a tag (Xing or Info) holding the frame count, not audio */
        int n = len < 64 ? len : 64;
        for (int i = 4; i + 12 <= n; i++) {
            if (!memcmp(m->in + i, "Xing", 4) || !memcmp(m->in + i, "Info", 4)) {
                unsigned long flags = ((unsigned long)m->in[i + 4] << 24) | (m->in[i + 5] << 16) | (m->in[i + 6] << 8) | m->in[i + 7];
                if (flags & 1) m->frames = (long)(((unsigned long)m->in[i + 8] << 24) | (m->in[i + 9] << 16) | (m->in[i + 10] << 8) | m->in[i + 11]);
                m->start = m->pos;                    /* audio starts after the tag frame */
                break;
            }
        }
        if (m->start == start) m->pos = start;        /* the first frame is audio: decode it too */
    }
    if (m->frames <= 0) m->frames = (m->end - m->start) / len;   /* constant bit rate estimate */
    m->pos = m->start; m->fpos = -1;
    if (codec && !mp3_codec_open(m)) { mp3_close(m); return 0; }
    return 1;
}

/* Decodes a whole MP3 file and closes it; returns NULL when it is too large or there is no room (too_big: the
 * caller then streams it), or on an error (mp3_why). The output is stereo. */
/* The whole file is read with one fread and parsed from memory (fmemopen): frame by frame from the Memory Stick
 * (two small reads per 26 ms frame) made a 1 s sound take ~150 ms to load on hardware, a frame drop on the first
 * jump / hit / explosion of a game. Files up to 512 KB; a larger one is read from the card as before. */
#define STATIC_FILE_MAX (512 * 1024)
static int16_t *read_mp3_static(const char *path, long max_bytes, long *frames, int *rate, int *channels, int *too_big) {
    Mp3 m;
    *too_big = 0;
    unsigned char *file = NULL;
    FILE *mf = NULL;
    {
        FILE *f = fopen(path, "rb");
        if (f) {
            long n = -1;
            if (!fseek(f, 0, SEEK_END)) n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0 && n <= STATIC_FILE_MAX && (file = malloc((size_t)n)) != NULL) {
                if (fread(file, 1, (size_t)n, f) == (size_t)n) mf = fmemopen(file, (size_t)n, "rb");
                if (!mf) { free(file); file = NULL; }
            }
            fclose(f);
        }
    }
    if (mf) n_files++;
    int opened = mp3_open_fp(&m, path, mf, 0);
    if (!opened) { free(file); return NULL; }
    m.path = NULL;                                    /* never reopen a memory file from the card */
    long est = m.frames * m.maxout;
    if (est * 4 > max_bytes) { *too_big = 1; mp3_close(&m); free(file); return NULL; }
    long cap = (est > 0 ? est : 65536) + 2 * m.maxout, got = 0;
    int16_t *out = malloc((size_t)cap * 4);
    if (!out) { *too_big = 1; mp3_close(&m); free(file); return NULL; }   /* no room to decode it whole: stream it instead */
    if (!mp3_codec_open(&m)) { free(out); mp3_close(&m); free(file); return NULL; }
    for (;;) {
        const int16_t *blk = NULL;
        long fr = mp3_next(&m, &blk);
        if (fr <= 0) break;
        if (got + fr > cap) {
            if ((got + fr) * 4 > max_bytes) { free(out); out = NULL; *too_big = 1; break; }
            cap = (got + fr) * 2;
            if (cap * 4 > max_bytes) cap = max_bytes / 4;
            int16_t *grown = realloc(out, (size_t)cap * 4);
            if (!grown) { free(out); out = NULL; *too_big = 1; break; }   /* no room to decode it whole: stream */
            out = grown;
        }
        memcpy(out + got * 2, blk, (size_t)fr * 4);
        got += fr;
    }
    *frames = got; *rate = m.rate; *channels = m.channels;
    mp3_close(&m);
    free(file);
    if (out && got <= 0) { free(out); out = NULL; snprintf(mp3_why, sizeof mp3_why, "no frame decoded"); }
    if (out && got < cap) { int16_t *fit = realloc(out, (size_t)got * 4); if (fit) out = fit; }
    return out;
}

/* A short sound the app decoded at import (card copy: <name>.pcm next to <name>.mp3): "PCM1", rate, channels,
 * frames (u32 LE), then 16-bit stereo frames. Reading it is one file read, no Media Engine work. */
static int16_t *read_pcm_file(const char *mp3path, long max_bytes, long *frames, int *rate, int *channels) {
    char p[260]; size_t n = strlen(mp3path);
    if (n < 4 || n >= sizeof p) return NULL;
    memcpy(p, mp3path, n - 4); strcpy(p + n - 4, ".pcm");
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    uint32_t h[4];
    int16_t *d = NULL;
    if (fread(h, 4, 4, f) == 4 && !memcmp(h, "PCM1", 4) && h[1] >= 8000 && h[1] <= 48000 && h[3] > 0
        && (long)h[3] * 4 <= max_bytes && (d = malloc((size_t)h[3] * 4)) != NULL) {
        if (fread(d, 4, h[3], f) != h[3]) { free(d); d = NULL; }
        else { *frames = (long)h[3]; *rate = (int)h[1]; *channels = h[2] == 1 ? 1 : 2; }
    }
    fclose(f);
    return d;
}
/* Decoded sound has a budget: a third of the heap, at most 12 MB (Whalelord decoded 126 sounds, 38 MB, at boot and
 * ran out of memory for its Lua). A sound that does not fit what is left streams instead. */
unsigned lr_heap_kb_value(void);
static long pcm_budget_kb(void) {
    long b = (long)lr_heap_kb_value() / 3;
    if (b <= 0 || b > 12 * 1024) b = 12 * 1024;
    return b;
}
static int16_t *load_sound(const char *path, long max_bytes, long *frames, int *rate, int *channels, int *too_big) {
    *too_big = 0;
    long left = (pcm_budget_kb() - pcm_kb) * 1024;
    if (left < max_bytes) max_bytes = left;
    if (max_bytes <= 0) { *too_big = 1; return NULL; }
    int16_t *d = read_pcm_file(path, max_bytes, frames, rate, channels);
    if (!d) d = read_mp3_static(path, max_bytes, frames, rate, channels, too_big);
    if (d) pcm_kb += *frames * 4 / 1024;
    return d;
}

/* A stream's rate and length, read from the file, which is closed again: nothing is held until it plays. */
static int stream_probe(Src *s) {
    Mp3 m;
    if (!mp3_open(&m, s->path, 0)) return 0;
    s->rate = m.rate; s->channels = m.channels; s->maxout = m.maxout;
    s->total_frames = m.frames * m.maxout;
    mp3_close(&m);
    return 1;
}

/* Main thread, on play: the source is not in the voice list and not open, so the mixer does not touch it. */
static int stream_open(Src *s) {
    if (n_streams >= MAX_STREAMS) { snprintf(mp3_why, sizeof mp3_why, "%d streams already play (the limit)", n_streams); return 0; }
    s->sbuf = malloc(SBUF_FRAMES * 4);
    if (!s->sbuf) { snprintf(mp3_why, sizeof mp3_why, "out of memory"); return 0; }
    if (!mp3_open(&s->m, s->path, 1)) { free(s->sbuf); s->sbuf = NULL; return 0; }
    s->gen = psp_power_gen;
    s->sbase = 0; s->sfill = 0; s->eof = 0;
    int f = sceKernelCpuSuspendIntr();
    n_streams++;
    if (n_streams > n_streams_peak) n_streams_peak = n_streams;
    s->m_open = 1;
    sceKernelCpuResumeIntr(f);
    long at = s->seek_to >= 0 ? s->seek_to : (long)(s->pos >> 16);
    s->seek_to = at > 0 ? at : -1;                  /* resume where it paused; the mixer seeks the new decoder */
    return 1;
}

/* Mixer thread (or the main thread once the mixer has stopped). */
static void stream_close(Src *s) {
    if (!s->m_open) return;
    mp3_close(&s->m);
    free(s->sbuf); s->sbuf = NULL;
    s->sfill = 0; s->eof = 0;
    int f = sceKernelCpuSuspendIntr();
    n_streams--;
    s->m_open = 0;
    sceKernelCpuResumeIntr(f);
}

/* Pcm reference counts change on the main thread (new, clone, the sound cache) and the mixer (src_free) */
static void pcm_ref(Pcm *p) { int f = sceKernelCpuSuspendIntr(); p->refs++; sceKernelCpuResumeIntr(f); }
static void pcm_unref(Pcm *p) {
    int f = sceKernelCpuSuspendIntr();
    int left = --p->refs;
    sceKernelCpuResumeIntr(f);
    if (left == 0) { pcm_kb -= p->frames * 4 / 1024; free(p->data); free(p); }
}
static void src_free(Src *s) {
    if (s->pcm) pcm_unref(s->pcm);
    stream_close(s);
    free(s->sbuf);
    n_sources--;
    free(s);
}

/* ------------------------------------------------------------------ mixer */
static void rewind_src(Src *s) {
    s->pos = 0;
    if (s->is_stream) {
        if (s->m_open) mp3_seek_block(&s->m, 0);
        s->sbase = 0; s->sfill = 0; s->eof = 0;
    }
}

/* Decodes the next stretch of a streamed source as stereo frames at dst; returns the frames, 0 at the end. */
static long stream_read(Src *s, int16_t *dst) {
    const int16_t *blk = NULL;
    long fr = mp3_next(&s->m, &blk);
    if (fr > 0) memcpy(dst, blk, (size_t)fr * 4);
    return fr;
}

/* Streams: make frames [idx, idx + 1] available in sbuf; returns 0 at the end of the file. */
static int stream_ensure(Src *s, long idx) {
    for (;;) {
        if (idx + 1 < s->sbase + s->sfill) return 1;
        if (s->eof) return idx < s->sbase + s->sfill;
        /* keep the last frame so interpolation can look back, then decode forward */
        int keep = s->sfill > 0 ? 1 : 0;
        if (keep) {
            s->sbuf[0] = s->sbuf[(s->sfill - 1) * 2]; s->sbuf[1] = s->sbuf[(s->sfill - 1) * 2 + 1];
            s->sbase += s->sfill - 1;
            s->sfill = 1;
        }
        long fr = stream_read(s, s->sbuf + s->sfill * 2);
        if (fr <= 0 && s->m.pos + 4 < s->m.end && s->read_fails < 400) {
            /* a read that failed before the end of the file (the Memory Stick busy or a handle gone after a long
               stall: FNF lost its music during a PSPLink screenshot): silent for this block, retried on the next */
            s->read_fails++;
            return 2;
        }
        if (fr <= 0) { s->eof = 1; if (!keep) s->sfill = 0; continue; }
        s->read_fails = 0;
        s->sfill += (int)fr;
    }
}

/* Mixes up to `n` output frames of one source into acc (stereo int32). Returns frames produced. */
static void mix_voice(Src *s, int32_t *acc, int n) {
    if (!s->is_stream && !s->pcm) { s->state = ST_STOPPED; return; }   /* its background decode failed */
    int vol = (s->vol * master) >> 8;
    long total = s->is_stream ? s->total_frames : s->pcm->frames;
    int rewound_at = -1;               /* output frame of the last loop rewind */
    if (s->is_stream && !s->m_open) { if (!s->open_req) s->state = ST_STOPPED; return; }   /* opening: a moment */
    if (s->is_stream && s->m_open && s->gen != psp_power_gen) {   /* woke up since the file was opened */
        s->gen = psp_power_gen;
        if (!mp3_reopen(&s->m) || !mp3_reinit(&s->m)) mixer_close_fail++;
    }
    if (s->seek_to >= 0) {
        long t = s->seek_to; s->seek_to = -1;
        if (t < 0) t = 0;
        if (t >= total) t = total > 0 ? total - 1 : 0;
        if (s->is_stream) {
            long base = t;
            base = t / s->m.maxout * s->m.maxout;
            mp3_seek_block(&s->m, t / s->m.maxout);
            s->sbase = base; s->sfill = 0; s->eof = 0;
        }
        s->pos = (uint64_t)t << 16;
    }
    for (int i = 0; i < n; i++) {
        {   /* the stretch that needs no decoding and no end-of-source care is mixed in one tight loop */
            const int16_t *d; int ch; long i0, limit;
            if (s->is_stream) { d = s->sbuf; ch = 2; i0 = (long)(s->pos >> 16) - s->sbase; limit = s->sfill; }
            else { d = s->pcm->data; ch = s->pcm->channels; i0 = (long)(s->pos >> 16); limit = s->pcm->frames; }
            if (i0 >= 0 && i0 < limit) {
                long cnt = mix_run(d, ch, i0, (uint32_t)(s->pos & 0xFFFF), (uint32_t)s->step, limit - 1 - i0, vol, acc + i * 2, n - i);
                if (cnt > 0) { s->pos += (uint64_t)cnt * (uint32_t)s->step; i += (int)cnt - 1; continue; }
            }
        }
        long idx; int frac = (int)((s->pos >> 0) & 0xFFFF);
        int l0, r0, l1, r1;
        if (s->is_stream) {
            long abs_idx = (long)(s->pos >> 16);
            int rc = stream_ensure(s, abs_idx);
            if (rc == 2) return;   /* not readable this block: try again on the next */
            if (!rc) goto ended;
            idx = abs_idx - s->sbase;
            if (idx + 1 >= s->sfill) goto ended;
            l0 = s->sbuf[idx * 2]; r0 = s->sbuf[idx * 2 + 1];
            l1 = s->sbuf[idx * 2 + 2]; r1 = s->sbuf[idx * 2 + 3];
        } else {
            idx = (long)(s->pos >> 16);
            if (idx >= s->pcm->frames) goto ended;
            const int16_t *d = s->pcm->data;
            long nx = idx + 1 < s->pcm->frames ? idx + 1 : idx;
            if (s->pcm->channels == 2) {
                l0 = d[idx * 2]; r0 = d[idx * 2 + 1]; l1 = d[nx * 2]; r1 = d[nx * 2 + 1];
            } else { l0 = r0 = d[idx]; l1 = r1 = d[nx]; }
        }
        {
            int l = l0 + (((l1 - l0) * frac) >> 16), r = r0 + (((r1 - r0) * frac) >> 16);
            acc[i * 2] += (l * vol) >> 8; acc[i * 2 + 1] += (r * vol) >> 8;
        }
        s->pos += (uint64_t)s->step;
        continue;
    ended:
        if (s->loop) {
            /* ended again with nothing played since the last rewind (a file that can't be read): stop the source
               instead of rewinding forever, which would hang the mixer and everything below its priority */
            if (rewound_at == i) { s->state = ST_STOPPED; rewind_src(s); return; }
            rewound_at = i;
            rewind_src(s);
            if (total <= 0) { s->state = ST_STOPPED; return; }
            i--;                                  /* redo this output frame from the start */
            continue;
        }
        s->state = ST_STOPPED;
        rewind_src(s);
        return;
    }
}

static void drain_graveyard(void) {
    for (;;) {
        Src *s = NULL;
        int f = sceKernelCpuSuspendIntr();
        if (ngrave > 0) s = graveyard[--ngrave];
        sceKernelCpuResumeIntr(f);
        if (!s) return;
        src_free(s);
    }
}

static SceUID pf_sema = -1, pf_thread = -1;   /* sound prefetch thread, see pf_main */
static volatile int pf_quit;
static int16_t outbuf[2][BLOCK * 2] __attribute__((aligned(64)));
volatile unsigned audio_busy_us;
static volatile unsigned mixer_beat;   /* +1 per mixer block: the main loop restarts a mixer that stopped (audio_watch) */   /* the mixer thread's work (mixing, stream decoding), read by native.prof_stats */

static int mixer_main(SceSize args, void *argp) {
    pspSdkDisableFPUExceptions();   /* per thread: see main.c */
    int ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, BLOCK, PSP_AUDIO_FORMAT_STEREO); mixer_ch = ch;
    int cur = 0;
    static int32_t acc[BLOCK * 2];
    int seen_gen = psp_power_gen;
    while (started) {
        { void psp_watch_tick(void); psp_watch_tick(); }   /* L+R+Start and stall notes (main.c) */
        drain_graveyard();
        if (psp_power_suspended) { sceKernelDelayThread(20000); continue; }   /* asleep: no file reads, no output */
        if (seen_gen != psp_power_gen) {   /* woke up: a fresh sceAudio channel (streams reopen in mix_voice) */
            seen_gen = psp_power_gen;
            if (ch >= 0) sceAudioChRelease(ch);
            ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, BLOCK, PSP_AUDIO_FORMAT_STEREO); mixer_ch = ch;
        }
        mixer_beat++;
        unsigned busy0 = sceKernelGetSystemTimeLow();
        Src *snap[MAX_VOICES]; int n;
        int f = sceKernelCpuSuspendIntr();
        n = nvoices;
        for (int i = 0; i < n; i++) snap[i] = voices[i];
        sceKernelCpuResumeIntr(f);
        memset(acc, 0, sizeof acc);
        for (int i = 0; i < n; i++) if (snap[i]->state == ST_PLAYING && !snap[i]->dead && !snap[i]->pending) mix_voice(snap[i], acc, BLOCK);
        int16_t *o = outbuf[cur];
        for (int i = 0; i < BLOCK * 2; i++) { int v = acc[i]; o[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
        /* finished and paused voices leave the list; a stream among them gives back its file and decoder */
        Src *closing[MAX_VOICES]; int nclose = 0;
        f = sceKernelCpuSuspendIntr();
        for (int i = 0; i < nvoices; ) {
            Src *v = voices[i];
            if (v->state != ST_PLAYING) {
                voices[i] = voices[--nvoices];
                if (v->is_stream && v->m_open) { v->closing = 1; closing[nclose++] = v; }
            } else i++;
        }
        sceKernelCpuResumeIntr(f);
        for (int i = 0; i < nclose; i++) { stream_close(closing[i]); closing[i]->closing = 0; }
        audio_busy_us += sceKernelGetSystemTimeLow() - busy0;
        if (ch < 0 || sceAudioOutputBlocking(ch, PSP_AUDIO_VOLUME_MAX, o) < 0) {
            sceKernelDelayThread(23000);       /* no channel, or it failed: keep time, retry the reserve now and then */
            static int retry = 0;
            if (++retry >= 40) {
                retry = 0;
                if (ch >= 0) sceAudioChRelease(ch);
                ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, BLOCK, PSP_AUDIO_FORMAT_STEREO); mixer_ch = ch;
            }
        }
        cur ^= 1;
    }
    if (ch >= 0) sceAudioChRelease(ch);
    return 0;
}

int audio_thread_ids(SceUID *ids, int max) {   /* for the profiler: mixer, sound thread */
    int k = 0;
    if (k < max) ids[k++] = mixer_thread;
    if (k < max) ids[k++] = pf_thread;
    return k;
}
static void ensure_mixer(void) {
    if (started) return;
    started = 1;
    mixer_thread = sceKernelCreateThread("audio", mixer_main, 0x12, 0x4000, 0, NULL);
    if (mixer_thread >= 0) sceKernelStartThread(mixer_thread, 0, NULL);
    else started = 0;
}

/* Called once per frame (engine end_frame): a mixer that has not finished a block for 1.5 s while sounds play is
 * stuck (an output call that never returned after a sleep / wake or the HOME screen: FNF Rewritten lost its sound
 * there). It is terminated, its channel released, and a new mixer starts; open streams reopen their files and
 * decoders as after a resume. */
void psp_native_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void audio_watch(void) {
    static unsigned last_beat, since; static int restarts;
    if (!started || mixer_thread < 0 || psp_power_suspended) { since = 0; return; }
    unsigned now = sceKernelGetSystemTimeLow();
    if (mixer_beat != last_beat || nvoices == 0) { last_beat = mixer_beat; since = now; return; }
    if (!since) { since = now; return; }
    if (now - since < 1500000 || restarts >= 5) return;
    restarts++;
    sceKernelTerminateDeleteThread(mixer_thread);
    mixer_thread = -1; started = 0;
    if (mixer_ch >= 0) { sceAudioChRelease(mixer_ch); mixer_ch = -1; }
    psp_power_gen++;   /* streams reopen their files and decoders (mix_voice) */
    psp_native_logf("audio: the mixer stopped for 1.5 s; restarted (%d)", restarts);
    ensure_mixer();
    since = 0; last_beat = mixer_beat;
}

/* Before chain-loading another EBOOT: stop the mixer thread (it releases its sceAudio channel on the way out) so
 * nothing is still feeding the hardware when the kernel tears the game down. */
void audio_shutdown(void) {
    if (pf_thread >= 0) {
        pf_quit = 1; sceKernelSignalSema(pf_sema, 1);
        SceUInt timeout = 500000;
        if (sceKernelWaitThreadEnd(pf_thread, &timeout) >= 0) sceKernelDeleteThread(pf_thread);
        pf_thread = -1;
    }
    if (!started) return;
    started = 0;
    if (mixer_thread >= 0) {
        SceUInt timeout = 500000;
        if (sceKernelWaitThreadEnd(mixer_thread, &timeout) >= 0) sceKernelDeleteThread(mixer_thread);
        mixer_thread = -1;
    }
}

#ifdef PSP_SUSPEND_TEST
#include <unistd.h>
/* test build: kill the file handles of the playing streams the way a sleep does (the FILE stays, its fd is gone) */
void audio_debug_break_files(void) {
    int f = sceKernelCpuSuspendIntr();
    Src *snap[MAX_VOICES]; int n = nvoices;
    for (int i = 0; i < n; i++) snap[i] = voices[i];
    sceKernelCpuResumeIntr(f);
    for (int i = 0; i < n; i++) if (snap[i]->is_stream && snap[i]->m.fp) close(fileno(snap[i]->m.fp));
}
#endif

/* ------------------------------------------------------------------ Lua API */
#define SRC "psp.source"
static Src *check_src(lua_State *L, int i) {
    Src **p = luaL_checkudata(L, i, SRC);
    if (!*p) luaL_error(L, "source was released");
    return *p;
}

static void set_step(Src *s, double pitch) {
    s->pitch = pitch;
    if (pitch < 0.05) pitch = 0.05;
    if (pitch > 8) pitch = 8;
    s->step = (int)((double)s->rate / OUT_RATE * pitch * 65536.0);
    if (s->step < 1) s->step = 1;
}

static Src *new_src(void) {
    Src *s = calloc(1, sizeof(Src));
    if (!s) return NULL;
    s->vol = 256; s->seek_to = -1;
    n_sources++;
    return s;
}
static void drop_src(Src *s) { n_sources--; free(s); }

static int push_src(lua_State *L, Src *s) {
    Src **p = lua_newuserdata(L, sizeof(Src *));
    *p = s;
    luaL_getmetatable(L, SRC); lua_setmetatable(L, -2);
    return 1;
}

static int ends_with(const char *s, const char *ext) {
    size_t a = strlen(s), b = strlen(ext);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) {
        char c = s[a - b + i]; if (c >= 'A' && c <= 'Z') c += 32;
        if (c != ext[i]) return 0;
    }
    return 1;
}

void psp_note_oom(const char *what);
void psp_native_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int engine_frames(void);
static unsigned ms_since(unsigned t0) { return (sceKernelGetSystemTimeLow() - t0) / 1000; }
#define RES_FMT "files=%d dec=%d streams=%d/%d src=%d pcm=%ldKB"
#define RES_ARGS n_files, n_ctx, n_streams, MAX_STREAMS, n_sources, pcm_kb

/* Problems the mixer thread met (it never writes files) and firmware context overruns, reported by the main thread. */
static void report_pending(void) {
    static int seen_overrun = 0, seen_close = 0;
    if (ctx_overrun != seen_overrun) { seen_overrun = ctx_overrun; psp_native_logf("audio: the codec wrote past its 65-word context (%d times)", seen_overrun); }
    if (mixer_close_fail != seen_close) { seen_close = mixer_close_fail; psp_native_logf("audio: mixer errors=%d", seen_close); }
}

/* Sound cache (engine flag sound_cache, native.audio_cache(on)): a static source loaded again from the same path
 * shares the decoded sound of an earlier one instead of decoding the file again (games that call newSource for
 * every shot or jump). The cache holds one reference per sound; when the cached sounds pass CACHE_KB, the oldest
 * that no source uses any more are dropped. */
#define CACHE_N 96
#define CACHE_KB 6144
typedef struct { char path[200]; Pcm *pcm; int channels; } CacheEnt;
static CacheEnt cache[CACHE_N];
static int cache_n, cache_on, pf_on;
static long cache_kb;
static void cache_trim(long limit_kb) {
    for (int i = 0; i < cache_n && cache_kb > limit_kb; ) {
        if (cache[i].pcm->refs == 1) {                /* only the cache holds it */
            cache_kb -= cache[i].pcm->frames * 4 / 1024;
            pcm_unref(cache[i].pcm);
            memmove(&cache[i], &cache[i + 1], (size_t)(cache_n - i - 1) * sizeof cache[0]);
            cache_n--;
        } else i++;
    }
}
/* The cache is shared with the prefetch thread (below): cache_lock around every look-up and change. */
static SceUID cache_sema = -1;
static int cache_lock(void) {
    if (cache_sema < 0) return 1;
    SceUInt timeout = 1000000;
    return sceKernelWaitSema(cache_sema, 1, &timeout) >= 0;
}
static void cache_unlock(int got) { if (got && cache_sema >= 0) sceKernelSignalSema(cache_sema, 1); }
long audio_cache_kb(void) { return cache_kb; }
/* out of memory: give back every cached sound no source uses (main.c's allocator calls this before failing) */
void audio_cache_release(void) { int got = cache_lock(); cache_trim(0); cache_unlock(got); }
static CacheEnt *cache_find(const char *path) {
    for (int i = 0; i < cache_n; i++) if (!strcmp(cache[i].path, path)) return &cache[i];
    return NULL;
}
static void cache_add(const char *path, Pcm *pcm, int channels) {
    if (!cache_on || strlen(path) >= sizeof cache[0].path || cache_find(path)) return;
    if (cache_n == CACHE_N) { cache_trim(0); if (cache_n == CACHE_N) return; }
    CacheEnt *e = &cache[cache_n++];
    strcpy(e->path, path); e->pcm = pcm; e->channels = channels;
    pcm_ref(pcm);
    cache_kb += pcm->frames * 4 / 1024;
    if (cache_kb > CACHE_KB) cache_trim(CACHE_KB);
}
static int l_audio_cache(lua_State *L) {
    cache_on = lua_toboolean(L, 1);
    pf_on = lua_isnoneornil(L, 2) ? cache_on : lua_toboolean(L, 2);
    int got = cache_lock();
    if (!cache_on) cache_trim(0);
    cache_unlock(got);
    return 0;
}

/* Sound prefetch (with the sound cache): games load short sounds when they first play them (Disposable: a source per
 * jump1..8, step1..5, hit1..3 made on first use), and on hardware decoding even a half-second MP3 on the Media Engine
 * takes ~100 ms (file read, decoder set-up, the frames), a visible freeze at a jump. When a short sound is loaded,
 * the other short MP3 files of its directory are decoded into the cache by a low-priority thread: it runs while the
 * main thread waits for the GE or the vblank, and the game's later newSource finds them decoded. Only files up to
 * PF_FILE_MAX bytes, while the cache has room and the heap has PF_MIN_FREE free. */
#define PF_FILE_MAX (48 * 1024)   /* ~2.5 s of 160 kb/s: jumps, steps, hits, not music or long stings */
#define PF_MIN_FREE (6 * 1024 * 1024)
#define PF_Q 96
static char pf_q[PF_Q][200];
static int pf_head, pf_tail;            /* ring of queued paths (empty string = taken back by the main thread) */
static char pf_dirs[8][200]; static int pf_ndirs;
static char pf_busy[200];               /* the path the thread is decoding now */
volatile unsigned audio_prefetched, audio_prefetch_us;
unsigned audio_main_loads, audio_main_us, audio_async_loads;   /* sounds decoded by the main thread after boot (a game's frame waits) */
unsigned lr_heap_kb_value(void);
/* bytes of the C heap not in use (the game's heap is reserved up front, so the kernel's free memory says nothing) */
static long pf_heap_free(void) {
    struct mallinfo mi = mallinfo();
    return (long)lr_heap_kb_value() * 1024 - (long)mi.uordblks;
}
/* Sources whose sound the prefetch thread is decoding for them (async newSource, see l_audio_new) */
#define PF_WAIT 32
static Src *pf_wait[PF_WAIT]; static int pf_nwait;
static int pf_has_waiter(const char *path) {
    for (int i = 0; i < pf_nwait; i++) if (!strcmp(pf_wait[i]->path, path)) return 1;
    return 0;
}
/* hand pcm (NULL: the decode failed) to every source waiting for path; under cache_lock */
static void pf_attach(const char *path, Pcm *pcm, int channels) {
    for (int i = 0; i < pf_nwait; ) {
        Src *w = pf_wait[i];
        if (strcmp(w->path, path)) { i++; continue; }
        if (pcm) {
            pcm_ref(pcm);
            w->rate = pcm->rate; w->channels = channels; w->total_frames = pcm->frames;
            set_step(w, w->pitch);
            if (w->seek_to > 0 && w->seek_to >= pcm->frames) w->seek_to = -1;
            w->pcm = pcm;
        }
        w->pending = 0;
        pf_wait[i] = pf_wait[--pf_nwait];
    }
}
static void src_wait_ready(Src *s) { for (int w = 0; w < 1500 && s->pending; w++) sceKernelDelayThread(2000); }
/* streams whose play asked the sound thread to open them */
#define PF_OPEN 8
static Src *pf_open[PF_OPEN]; static int pf_nopen;
static void stream_ready_fields(Src *s, const Mp3 *m) {
    s->rate = m->rate; s->channels = m->channels; s->maxout = m->maxout; s->total_frames = m->frames * m->maxout;
    set_step(s, s->pitch);
}
/* The sound thread (low priority: it runs while the main thread waits for the GE or the vblank). In order: open a
 * stream that started playing, load a sound a game asked for (newSource returned at once, the source is silent until
 * then), prefetch a short sibling. The main thread never decodes or opens a file for a sound once the game runs. */
static int pf_main(SceSize args, void *argp) {
    (void)args; (void)argp;
    pspSdkDisableFPUExceptions();
    while (!pf_quit) {
        if (sceKernelWaitSema(pf_sema, 1, NULL) < 0 || pf_quit) break;
        int got = cache_lock();
        if (pf_nopen) {   /* the lock is not held while the file and decoder open: the main thread never waits */
            Src *op = pf_open[0];
            memmove(pf_open, pf_open + 1, (size_t)(--pf_nopen) * sizeof pf_open[0]);
            op->opening = 1;            /* l_audio_gc leaves it to us (see pf_opening_done) */
            cache_unlock(got);
            unsigned t0 = sceKernelGetSystemTimeLow();
            if (op->open_req && !op->m_open && !op->dead) {
                if (stream_open(op)) stream_ready_fields(op, &op->m); else op->state = ST_STOPPED;
            }
            op->open_req = 0;
            got = cache_lock();
            op->opening = 0;
            int dead = op->dead && op->gc_pending;
            cache_unlock(got);
            if (dead) {   /* collected while it opened: to the graveyard now (the mixer frees it) */
                int f = sceKernelCpuSuspendIntr();
                if (ngrave < 64) graveyard[ngrave++] = op;
                sceKernelCpuResumeIntr(f);
            }
            audio_prefetch_us += sceKernelGetSystemTimeLow() - t0;
            continue;
        }
        char path[256]; int ws = 0;
        path[0] = 0;
        if (pf_nwait) { strcpy(path, pf_wait[0]->path); ws = pf_wait[0]->want_stream; }
        else if (pf_head != pf_tail) { strcpy(path, pf_q[pf_head]); pf_head = (pf_head + 1) % PF_Q; }
        CacheEnt *have = path[0] ? cache_find(path) : NULL;
        if (have) pf_attach(path, have->pcm, have->channels);
        int needed = path[0] && pf_has_waiter(path);   /* a source waits for it: load it whatever the budget */
        int skip = !path[0] || have || (!needed && (!cache_on || cache_kb > CACHE_KB * 3 / 4));
        if (!skip) strcpy(pf_busy, path);
        cache_unlock(got);
        if (skip || (!needed && (psp_power_suspended || pf_heap_free() < PF_MIN_FREE))) { pf_busy[0] = 0; continue; }
        unsigned t0 = sceKernelGetSystemTimeLow();
        long fr = 0; int rt = 0, ch = 0, too_big = 0;
        Pcm *pcm = calloc(1, sizeof(Pcm));
        int16_t *d = pcm ? load_sound(path, needed && !ws ? STATIC_MAX : STREAM_MIN, &fr, &rt, &ch, &too_big) : NULL;
        if (d) {
            pcm->data = d; pcm->frames = fr; pcm->rate = rt; pcm->channels = 2; pcm->refs = 1;
            got = cache_lock();
            cache_add(path, pcm, ch);   /* the cache's reference */
            pf_attach(path, pcm, ch);
            cache_unlock(got);
            pcm_unref(pcm);             /* ours */
            audio_prefetched++;
        } else {
            free(pcm);
            Mp3 m; int probed = needed && too_big && mp3_open(&m, path, 0);   /* long: the waiting sources stream it */
            got = cache_lock();
            for (int i = 0; i < pf_nwait; ) {
                Src *w = pf_wait[i];
                if (strcmp(w->path, path)) { i++; continue; }
                if (probed) {
                    w->is_stream = 1; stream_ready_fields(w, &m);
                    if (w->state == ST_PLAYING && pf_nopen < PF_OPEN) {   /* played already: open it next */
                        w->open_req = 1; pf_open[pf_nopen++] = w; sceKernelSignalSema(pf_sema, 1);
                    }
                }
                w->pending = 0;
                pf_wait[i] = pf_wait[--pf_nwait];
            }
            cache_unlock(got);
            if (probed) mp3_close(&m);
        }
        audio_prefetch_us += sceKernelGetSystemTimeLow() - t0;
        pf_busy[0] = 0;
    }
    return 0;
}
static int pf_start(void) {
    if (cache_sema < 0) cache_sema = sceKernelCreateSema("sndcache", 0, 1, 1, NULL);
    if (pf_sema < 0) pf_sema = sceKernelCreateSema("prefetch", 0, 0, PF_Q + PF_WAIT + PF_OPEN + 64, NULL);
    if (pf_thread < 0 && pf_sema >= 0 && cache_sema >= 0) {
        pf_thread = sceKernelCreateThread("sndprefetch", pf_main, 0x30, 0x4000, 0, NULL);   /* below the main thread */
        if (pf_thread >= 0) sceKernelStartThread(pf_thread, 0, NULL);
    }
    return pf_thread >= 0;
}
/* queue the short MP3 siblings of `path` (once per directory) */
static void pf_queue_dir(const char *path) {
    if (!cache_on || !pf_on) return;
    const char *slash = strrchr(path, '/');
    size_t dl = slash ? (size_t)(slash - path) : 0;
    if (dl + 2 >= sizeof pf_dirs[0]) return;
    char dir[200]; memcpy(dir, path, dl); dir[dl] = 0;
    for (int i = 0; i < pf_ndirs; i++) if (!strcmp(pf_dirs[i], dir)) return;
    if (pf_ndirs >= 8) return;
    strcpy(pf_dirs[pf_ndirs++], dir);
    if (!pf_start()) return;
    char full[300];
    if (!getcwd(full, 100)) full[0] = 0;   /* sceIoDopen wants a full path; libc paths are relative to the cwd */
    size_t c = strlen(full);
    snprintf(full + c, sizeof full - c, "%s%s", c && full[c - 1] != '/' ? "/" : "", dl ? dir : "");
    SceUID d = sceIoDopen(full);
    if (d < 0) { psp_native_logf("audio: prefetch cannot list %s (%08x)", full, (unsigned)d); return; }
    static SceIoDirent e;
    static struct { char name[96]; long size; } found[PF_Q];
    int nf = 0, queued = 0;
    memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        size_t n = strlen(e.d_name);
        if (nf < PF_Q && n > 4 && n < sizeof found[0].name && !strcasecmp(e.d_name + n - 4, ".mp3")
            && e.d_stat.st_size > 0 && e.d_stat.st_size <= PF_FILE_MAX && dl + 1 + n < sizeof pf_q[0]) {
            strcpy(found[nf].name, e.d_name); found[nf].size = (long)e.d_stat.st_size; nf++;
        }
        memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    /* smallest first: the short effects a game fires most come before the longer stings, within the cache budget */
    for (int i = 1; i < nf; i++) for (int j = i; j > 0 && found[j].size < found[j - 1].size; j--) {
        char t[96]; long z = found[j].size; strcpy(t, found[j].name);
        strcpy(found[j].name, found[j - 1].name); found[j].size = found[j - 1].size;
        strcpy(found[j - 1].name, t); found[j - 1].size = z;
    }
    for (int i = 0; i < nf; i++) {
        char p[200]; snprintf(p, sizeof p, "%s%s%s", dir, dl ? "/" : "", found[i].name);
        int got = cache_lock();
        int full_q = (pf_tail + 1) % PF_Q == pf_head;
        if (!full_q && strcmp(p, path) && !cache_find(p)) { strcpy(pf_q[pf_tail], p); pf_tail = (pf_tail + 1) % PF_Q; queued++; }
        cache_unlock(got);
        if (full_q) break;
    }
    if (queued) sceKernelSignalSema(pf_sema, queued);
    psp_native_logf("audio: prefetching %d short sounds of %s", queued, dl ? dir : ".");
}
/* the main thread wants `path` now: take it out of the queue; if the thread is decoding it, wait for that (it is
 * already on its way) instead of decoding it a second time */
static void pf_claim(const char *path) {
    if (pf_thread < 0) return;
    int got = cache_lock();
    for (int i = pf_head; i != pf_tail; i = (i + 1) % PF_Q) if (!strcmp(pf_q[i], path)) pf_q[i][0] = 0;
    cache_unlock(got);
    for (int w = 0; w < 1000 && !strcmp(pf_busy, path); w++) sceKernelDelayThread(2000);
}

/* audio_new(path [, stream]) -> source | nil, message
 * Every load writes two lines to native_log.txt (before: what is held; after: kind, length, time), so a load that
 * never returns on hardware shows which file and which resources were in use. */
void engine_mem_tick(void);
static int l_audio_new(lua_State *L) {
    engine_mem_tick();
    const char *path = luaL_checkstring(L, 1);
    int want_stream = lua_toboolean(L, 2);
    unsigned t0 = sceKernelGetSystemTimeLow();
    report_pending();
    if (!ends_with(path, ".mp3")) { lua_pushnil(L); lua_pushstring(L, "unsupported audio format (the native PSP backend plays .mp3; lovepsp package converts .ogg and .wav)"); return 2; }
    Src *s = new_src();
    if (!s) { lua_pushnil(L); lua_pushstring(L, "out of memory"); return 2; }
    strncpy(s->path, path, sizeof s->path - 1);
    if (cache_on && engine_frames() < 2) pf_claim(path);   /* boot loads decode here; a game frame never waits */
    int got = cache_lock();   /* NB: cache_sema exists once pf_start ran; before that the lock is a no-op */
    CacheEnt *hit = cache_on ? cache_find(path) : NULL;
    if (hit && (!want_stream || hit->pcm->frames * 4 <= STREAM_MIN)) {
        pcm_ref(hit->pcm);
        s->pcm = hit->pcm; s->rate = hit->pcm->rate; s->channels = hit->channels; s->total_frames = hit->pcm->frames;
        cache_unlock(got);
        set_step(s, 1.0);
        return push_src(L, s);
    }
    /* A short sound asked for while the game runs is decoded by the prefetch thread: newSource returns at once and
       the source is silent until its sound is ready (on hardware ~100 ms for a jump; a frame waiting that long is
       a visible freeze). getDuration / seek / clone wait for it. */
    if (cache_on && pf_on && engine_frames() >= 2 && ends_with(path, ".mp3")) {
        if (pf_nwait < PF_WAIT && pf_start()) {
            s->pending = 1; s->want_stream = want_stream; set_step(s, 1.0);
            pf_wait[pf_nwait++] = s;
            pf_head = (pf_head + PF_Q - 1) % PF_Q;   /* to the front of the queue */
            if (pf_head == pf_tail) pf_tail = (pf_tail + PF_Q - 1) % PF_Q;   /* full: the last queued sibling waits */
            strcpy(pf_q[pf_head], path);
            cache_unlock(got);
            sceKernelSignalSema(pf_sema, 1);
            audio_async_loads++;
            pf_queue_dir(path);
            return push_src(L, s);
        }
    }
    cache_unlock(got);
    /* native_log.txt lines cost a Memory Stick write each (several ms on hardware): both lines while the game boots
       (they place a hardware-only hang), afterwards only failures and slow loads */
    int boot = engine_frames() < 2;
    if (boot) psp_native_logf("audio> %s%s " RES_FMT, path, want_stream ? " (stream)" : "", RES_ARGS);
    /* Static first, also for a short file asked to stream: it then holds no file or decoder while it plays. */
    int too_big = 0;
    Pcm *pcm = calloc(1, sizeof(Pcm));
    long fr = 0; int rt = 0, ch = 0;
    int16_t *d = pcm ? load_sound(path, want_stream ? STREAM_MIN : STATIC_MAX, &fr, &rt, &ch, &too_big) : NULL;
    if (d) {
        pcm->data = d; pcm->frames = fr; pcm->rate = rt; pcm->channels = 2; pcm->refs = 1;
        s->pcm = pcm; s->rate = rt; s->channels = ch; s->total_frames = fr;
    } else {
        if (!pcm) snprintf(mp3_why, sizeof mp3_why, "out of memory");
        free(pcm);
        if (!too_big) {
            psp_native_logf("audio! %s: %s (%ums) " RES_FMT, path, mp3_why, ms_since(t0), RES_ARGS);
            drop_src(s); lua_pushnil(L); lua_pushfstring(L, "could not decode the MP3 file: %s", mp3_why); return 2;
        }
        s->is_stream = 1;
        if (!stream_probe(s)) {
            psp_native_logf("audio! %s: %s (%ums) " RES_FMT, path, mp3_why, ms_since(t0), RES_ARGS);
            if (strstr(mp3_why, "out of memory")) {
                static char m[200];
                snprintf(m, sizeof m, "audio: no memory to open %s", path);
                psp_note_oom(m);
            }
            drop_src(s); lua_pushnil(L); lua_pushfstring(L, "could not open the MP3 file: %s", mp3_why); return 2;
        }
    }
    set_step(s, 1.0);
    if (!boot) { audio_main_loads++; audio_main_us += sceKernelGetSystemTimeLow() - t0; }
    { extern unsigned prof_audio_us, prof_loads; extern char prof_last_load[80];
      prof_audio_us += sceKernelGetSystemTimeLow() - t0; prof_loads++; snprintf(prof_last_load, sizeof prof_last_load, "%s", path); }
    if (!s->is_stream) { got = cache_lock(); cache_add(path, s->pcm, s->channels); cache_unlock(got); }
    pf_queue_dir(path);   /* the short sounds next to it are likely next (see the prefetch above); a music stream
                             loaded at boot starts this before the game's first jump or step */
    if (boot || ms_since(t0) > 100) psp_native_logf("audio< %s %s %ldms-of-audio %uHz in %ums " RES_FMT, path, s->is_stream ? "stream" : "static",
                    s->rate ? (long)((long long)s->total_frames * 1000 / s->rate) : 0L, (unsigned)s->rate, ms_since(t0), RES_ARGS);
    return push_src(L, s);
}

static int l_audio_gc(lua_State *L) {
    Src **p = lua_touserdata(L, 1);
    Src *s = *p;
    if (!s) return 0;
    *p = NULL;
    s->dead = 1;
    int later = 0;
    if (s->pending || s->open_req || s->opening) {
        int got = cache_lock();
        for (int i = 0; i < pf_nwait; i++) if (pf_wait[i] == s) { pf_wait[i] = pf_wait[--pf_nwait]; break; }
        for (int i = 0; i < pf_nopen; i++) if (pf_open[i] == s) { memmove(pf_open + i, pf_open + i + 1, (size_t)(pf_nopen - i - 1) * sizeof pf_open[0]); pf_nopen--; break; }
        if (s->opening) { s->gc_pending = 1; later = 1; }   /* the sound thread hands it to the graveyard */
        cache_unlock(got);
    }
    int f = sceKernelCpuSuspendIntr();
    if (later) {
        for (int i = 0; i < nvoices; i++) if (voices[i] == s) { voices[i] = voices[--nvoices]; break; }
        sceKernelCpuResumeIntr(f);
        return 0;
    }
    for (int i = 0; i < nvoices; i++) if (voices[i] == s) { voices[i] = voices[--nvoices]; break; }
    if (ngrave < 64) graveyard[ngrave++] = s; else s = NULL;
    sceKernelCpuResumeIntr(f);
    if (!s) { /* graveyard full: leak this one rather than free under the mixer */ }
    if (started == 0) drain_graveyard();
    return 0;
}

/* A stream takes its file and decoder here (at most MAX_STREAMS at once); when none is free the source stays silent
 * and play returns false. */
static int l_audio_play(lua_State *L) {
    Src *s = check_src(L, 1);
    ensure_mixer();
    if (s->state == ST_PLAYING) { lua_pushboolean(L, 1); return 1; }
    if (s->closing) { lua_pushboolean(L, 0); return 1; }   /* the mixer is giving back this stream's file: never wait
                                                              for it (the main thread must not block on the audio) */
    int f = sceKernelCpuSuspendIntr();
    int listed = 0;
    for (int i = 0; i < nvoices; i++) if (voices[i] == s) listed = 1;
    if (listed) { s->state = ST_PLAYING; sceKernelCpuResumeIntr(f); lua_pushboolean(L, 1); return 1; }
    int room = nvoices < MAX_VOICES;
    sceKernelCpuResumeIntr(f);
    if (!room) { lua_pushboolean(L, 0); return 1; }
    if (s->is_stream && !s->m_open && !s->open_req && pf_thread >= 0 && pf_nopen < PF_OPEN) {
        int got = cache_lock();
        s->open_req = 1; pf_open[pf_nopen++] = s;
        cache_unlock(got);
        sceKernelSignalSema(pf_sema, 1);
    } else if (s->is_stream && !s->m_open && !s->open_req) {
        unsigned t0 = sceKernelGetSystemTimeLow();
        if (!stream_open(s)) {
            static int logged = 0;
            if (logged++ < 16) psp_native_logf("audio! play %s: %s; silent (%ums) " RES_FMT, s->path, mp3_why, ms_since(t0), RES_ARGS);
            lua_pushboolean(L, 0); return 1;
        }
    }
    f = sceKernelCpuSuspendIntr();
    if (nvoices < MAX_VOICES) { voices[nvoices++] = s; s->state = ST_PLAYING; listed = 1; }
    sceKernelCpuResumeIntr(f);
    if (!listed && s->is_stream && !s->open_req) stream_close(s);
    lua_pushboolean(L, listed);
    return 1;
}
static int l_audio_pause(lua_State *L) { Src *s = check_src(L, 1); if (s->state == ST_PLAYING) s->state = ST_PAUSED; return 0; }
static int l_audio_stop(lua_State *L) {
    Src *s = check_src(L, 1);
    s->state = ST_STOPPED;
    s->seek_to = 0;                      /* the mixer rewinds when it next sees the source, or on the next play */
    s->pos = 0;
    return 0;
}
static int l_audio_volume(lua_State *L) {
    Src *s = check_src(L, 1);
    double v = luaL_checknumber(L, 2);
    s->vol = (int)(v < 0 ? 0 : v > 4 ? 1024 : v * 256.0);
    return 0;
}
static int l_audio_pitch(lua_State *L) { Src *s = check_src(L, 1); set_step(s, luaL_checknumber(L, 2)); return 0; }
static int l_audio_loop(lua_State *L) { Src *s = check_src(L, 1); s->loop = lua_toboolean(L, 2); return 0; }
static int l_audio_playing(lua_State *L) { lua_pushboolean(L, check_src(L, 1)->state == ST_PLAYING); return 1; }
static int l_audio_paused(lua_State *L) { lua_pushboolean(L, check_src(L, 1)->state == ST_PAUSED); return 1; }
static int l_audio_tell(lua_State *L) {
    Src *s = check_src(L, 1);
    lua_pushnumber(L, (double)(long)(s->pos >> 16) / (s->rate ? s->rate : 1));
    return 1;
}
static int l_audio_seek(lua_State *L) {
    Src *s = check_src(L, 1);
    double t = luaL_checknumber(L, 2);
    if (t > 0) src_wait_ready(s);
    s->seek_to = (long)(t * s->rate);
    return 0;
}
static int l_audio_duration(lua_State *L) {
    Src *s = check_src(L, 1);
    src_wait_ready(s);
    lua_pushnumber(L, (double)s->total_frames / (s->rate ? s->rate : 1));
    return 1;
}
static int l_audio_info(lua_State *L) {
    Src *s = check_src(L, 1);
    src_wait_ready(s);
    lua_pushinteger(L, s->rate); lua_pushinteger(L, s->channels); lua_pushboolean(L, s->is_stream);
    return 3;
}
/* A static source shares its decoded data; a streamed one opens the file again. */
static int l_audio_clone(lua_State *L) {
    Src *o = check_src(L, 1);
    src_wait_ready(o);
    Src *s = new_src();
    if (!s) { lua_pushnil(L); return 1; }
    memcpy(s->path, o->path, sizeof s->path);
    s->rate = o->rate; s->channels = o->channels; s->total_frames = o->total_frames;
    s->vol = o->vol; s->step = o->step; s->loop = o->loop;
    if (o->is_stream) { s->is_stream = 1; s->maxout = o->maxout; }   /* opens its own file when it plays */
    else { s->pcm = o->pcm; pcm_ref(s->pcm); }
    return push_src(L, s);
}
static int l_audio_master(lua_State *L) {
    if (lua_isnone(L, 1)) { lua_pushnumber(L, master / 256.0); return 1; }
    double v = luaL_checknumber(L, 1);
    master = (int)(v < 0 ? 0 : v > 1 ? 256 : v * 256.0);
    return 0;
}
static int l_audio_count(lua_State *L) { lua_pushinteger(L, nvoices); return 1; }

static const luaL_Reg audio_funcs[] = {
    {"audio_new", l_audio_new}, {"audio_play", l_audio_play}, {"audio_pause", l_audio_pause}, {"audio_stop", l_audio_stop},
    {"audio_volume", l_audio_volume}, {"audio_pitch", l_audio_pitch}, {"audio_loop", l_audio_loop},
    {"audio_is_playing", l_audio_playing}, {"audio_is_paused", l_audio_paused}, {"audio_tell", l_audio_tell},
    {"audio_seek", l_audio_seek}, {"audio_duration", l_audio_duration}, {"audio_info", l_audio_info},
    {"audio_clone", l_audio_clone}, {"audio_cache", l_audio_cache}, {"audio_master", l_audio_master}, {"audio_count", l_audio_count},
    {NULL, NULL}
};

/* Adds the audio functions to the table on top of the stack (the `native` module). */
void audio_register(lua_State *L) {
    luaL_newmetatable(L, SRC);
    lua_pushcfunction(L, l_audio_gc); lua_setfield(L, -2, "__gc");
    lua_pop(L, 1);
    for (const luaL_Reg *r = audio_funcs; r->name; r++) { lua_pushcfunction(L, r->func); lua_setfield(L, -2, r->name); }
}
