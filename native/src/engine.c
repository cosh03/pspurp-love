/* PSPURP LÖVE native PSP engine: GPU sprites (tiled textures), polygons, TTF text, input, fs, zlib. */
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspctrl.h>
#include <psppower.h>
#include <pspsysmem.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pspmath.h>
#include <malloc.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <zlib.h>
#include "lua.h"
#include "lauxlib.h"
#include "pspurp_remote.h"
#include "pspurp_controls.h"

/* LOAD_PROF builds (load profiling, not shipped): until game_loaded every native function and a few inner steps
   are timed; the loadprof= lines at game_loaded show where the load went. */
#ifdef LOAD_PROF
enum { LP_GC, LP_TEXFREE, LP_OPEN, LP_READ, LP_DECODE, LP_SCAN, LP_TEX, LP_BAKE, LP_BAKEUSERS, LP_FLUSH, LP_GDRAW, LP_CHECK, LP_HDR, LP_CLOSE, LP_N };
static const char *lp_names[LP_N] = { "load_gc", "tex_free", "img_open", "img_read", "img_decode", "img_scan", "img_tex", "bake", "bake_users", "flush", "gdraw", "gc_check", "img_hdr", "img_close" };
static unsigned long long lp_us[LP_N]; static unsigned lp_n[LP_N]; static int lp_done;
#define LP_T0 unsigned lp_t0 = sceKernelGetSystemTimeLow()
#define LP_ADD(k) do { lp_us[k] += sceKernelGetSystemTimeLow() - lp_t0; lp_n[k]++; } while (0)
#define LP_RESTART lp_t0 = sceKernelGetSystemTimeLow()
#else
#define LP_T0
#define LP_ADD(k)
#define LP_RESTART
#endif

/* Image decoding scratch arena. A PNG decode needs a few large short-lived blocks (the file, the zlib output, the
   RGBA image: ~9 MB for a 1000x1000 image) while the texture tiles it produces live on. Taken from the libc heap
   one after another, the long-lived tiles land between the freed temporaries and the heap fragments until no
   4 MB block is left with 38 MB free (DUD, 600 images). The temporaries come from one block instead, kept between
   loads (a bump allocator, reset after each image) and freed once frames run without loads. */
#include <stddef.h>
static unsigned char *scr_base; static size_t scr_size, scr_top, scr_last;   /* scr_last: offset of the newest block */
static int scr_idle_frames;
static size_t scr_failed;   /* size of the last decode allocation the heap refused */
#define SCR_HDR 16
static void *scr_malloc(size_t n) {
    size_t at = (scr_top + 15) & ~(size_t)15;
    if (scr_base && at + SCR_HDR + n <= scr_size) {
        *(size_t *)(scr_base + at) = n;
        scr_last = at; scr_top = at + SCR_HDR + n;
        return scr_base + at + SCR_HDR;
    }
    unsigned char *p = malloc(n + SCR_HDR);   /* arena full or none: the heap, same header */
    if (!p) { scr_failed = n; return NULL; }
    *(size_t *)p = n;
    return p + SCR_HDR;
}
static int scr_owns(void *p) { return scr_base && (unsigned char *)p >= scr_base && (unsigned char *)p < scr_base + scr_size; }
static void scr_free(void *p) {
    if (!p) return;
    unsigned char *b = (unsigned char *)p - SCR_HDR;
    if (scr_owns(p)) { if ((size_t)(b - scr_base) == scr_last) scr_top = scr_last; return; }
    free(b);
}
static void *scr_realloc(void *p, size_t n) {
    if (!p) return scr_malloc(n);
    unsigned char *b = (unsigned char *)p - SCR_HDR;
    size_t old = *(size_t *)b;
    if (scr_owns(p) && (size_t)(b - scr_base) == scr_last && scr_last + SCR_HDR + n <= scr_size) {   /* newest: grow in place */
        *(size_t *)b = n; scr_top = scr_last + SCR_HDR + n; return p;
    }
    void *q = scr_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, old < n ? old : n);
    scr_free(p);
    return q;
}
static void scr_reset(void) { scr_top = scr_last = 0; }
/* make room for a decode of `need` bytes: an arena at least that big (one malloc while the heap still has the room) */
/* At least 12 MB the first time (a 1000x1000 RGBA decode fits), taken while the heap is still whole; a bigger one
   is taken before the old one is given back, so a refusal keeps the arena that worked so far. */
static size_t scr_need;   /* the last decode's estimate: an arena smaller than it means a failure is memory */
static void scr_reserve(size_t need) {
    scr_idle_frames = 0;
    scr_reset();
    scr_need = need;
    if (scr_size >= need) return;
    need = (need + 0xFFFF) & ~(size_t)0xFFFF;
    size_t want = need < (12u << 20) ? (12u << 20) : need;
    unsigned char *nb = malloc(want);
    if (!nb && want > need) nb = malloc(want = need);
    if (!nb) return;
    free(scr_base); scr_base = nb; scr_size = want;
}
/* out of memory (main.c psp_note_oom): the decode arena goes back to the heap when no decode is using it */
void engine_oom_release(void) { if (scr_base && scr_top == 0) { free(scr_base); scr_base = NULL; scr_size = 0; scr_reset(); } }
static void scr_frame(void) {   /* per presented frame: give the arena back after ~2 s without image loads */
    if (scr_base && ++scr_idle_frames > 120) { free(scr_base); scr_base = NULL; scr_size = 0; scr_reset(); }
}
#define STBI_MALLOC(sz) scr_malloc(sz)
#define STBI_REALLOC(p, sz) scr_realloc(p, sz)
#define STBI_FREE(p) scr_free(p)
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG   /* games ship .jpg backgrounds too (LÖVE reads both) */
#define STBI_NO_STDIO
/* stb keeps its failure reason in a thread-local; the PSP toolchain's TLS is emulated and the reason read back as
   NULL ("decode failed: (null)"): a plain global is enough, images decode on the main thread only */
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"
#include "lastrun.h"
#include "cardfile.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#define SCR_W 480
#define SCR_H 272
#define TILE_MAX 512
#define GU_LIST_WORDS (1024 * 1024)

static void trace(const char *what);
static unsigned int __attribute__((aligned(64))) gu_list[GU_LIST_WORDS];
/* The GE reads the display list (commands and the vertices sceGuGetMemory hands out) straight from RAM while the
   CPU is still appending to it (GU_DIRECT). Through the cached address, the newest commands and vertices can still
   sit in the data cache when the GE reaches them, and the GE runs whatever an older frame left at those offsets:
   old screens drawn again on hardware (PPSSPP has no cache). Write the list through the uncached alias instead. */
#define GU_LIST ((unsigned int *)((uintptr_t)gu_list | 0x40000000u))

/* ---------------------------------------------------------------- textures */
/* fmt: 0 = RGBA8888, 1 = 8-bit indices + CLUT (256 entries), 2 = 4-bit indices + CLUT (16 entries), 3 = RGB565
   (opaque), 4 = RGBA5551 (alpha 0 or 255 only), 5 = RGBA4444. Pixel-art sheets almost always have <= 256 colours, so
   they are stored paletted (4x / 8x less RAM, and less texture bandwidth); big full-colour pictures are 16-bit where
   that shows no banding (tex_16bit). Images in RAM are stored swizzled (swz: 16-byte x 8-row blocks, the layout the
   GE's texture cache reads fastest); canvases and glyph pages are not. */
#define FMT_IDX(f) ((f) == 1 || (f) == 2)
#define FMT_BPP16(f) ((f) >= 3)
/* byte offset of byte column xb, row y in a swizzled texture whose rows are rb bytes (a multiple of 16) */
#define SWZ(rb, xb, y) ((size_t)((y) >> 3) * ((rb) >> 4) * 128 + (size_t)((xb) >> 4) * 128 + ((y) & 7) * 16 + ((xb) & 15))
typedef struct { int x0, y0, w, h, pw, ph; uint32_t *px; int fmt; const uint32_t *clut; int bw; int swz; } Tile;   /* bw: row stride in pixels when it differs from pw (canvases), else 0; swz: stored swizzled (atlas pages) */
#define TBW(k) ((k)->bw ? (k)->bw : (k)->pw)
typedef struct { int w, h, ntx, nty, linear; Tile *tiles; uint32_t *clut; size_t bytes; unsigned vram_off; float ds; struct RecList *rec;
                 float mag_cur, mag_last; int mag_frame, mag_stable, resamples; } Tex;   /* canvases: mag_* = the scale it was last shown at (final pixels per canvas pixel), see note_canvas_draw */
   /* w,h: the size the game sees; ds: stored texels per game pixel (1, or 0.5 / 0.25 for a big image stored smaller, see image_load) */   /* vram_off != 0: canvas (pixels live in VRAM) */
static size_t tex_bytes_total = 0;
static size_t font_bytes_total = 0;   /* glyph pages + glyph tables + font files */
static int use_palette = 1;          /* native.palette(false) stores everything as RGBA8888 (A/B and fallback) */   /* live texture RAM (pixels + palettes), for telemetry */

static void flush_batch(void);
static unsigned prof_tex_n, prof_tex_bytes, prof_wb_bytes;
static unsigned prof_aud_us, prof_aud_n, prof_tsleep_us, prof_io_us;   /* this frame: love.audio, love.timer.sleep, file I/O */   /* profiler stats window: textures made, their bytes, glyph-page writebacks */
static const uint32_t *bound_px; static const uint32_t *bound_clut;
static int pow2ge(int n) { int p = 8; while (p < n) p <<= 1; return p; }

/* ---- VRAM pool for canvases: what is left after the two 480x272 RGBA screen buffers (0x000000-0x110000) */
#define VRAM_BASE 0x04000000u
#define VRAM_POOL_START 0x110000u
#define VRAM_POOL_END 0x200000u
#define CANVAS_STRIDE 512
typedef struct { unsigned off, size; int used; } VBlock;
static VBlock vblk[32]; static int nvblk = 0;
static unsigned vram_alloc(unsigned size) {
    if (!nvblk) { vblk[0].off = VRAM_POOL_START; vblk[0].size = VRAM_POOL_END - VRAM_POOL_START; vblk[0].used = 0; nvblk = 1; }
    size = (size + 2047) & ~2047u;
    for (int i = 0; i < nvblk; i++) if (!vblk[i].used && vblk[i].size >= size) {
        if (vblk[i].size > size && nvblk < 32) {
            memmove(&vblk[i + 2], &vblk[i + 1], (nvblk - i - 1) * sizeof(VBlock)); nvblk++;
            vblk[i + 1].off = vblk[i].off + size; vblk[i + 1].size = vblk[i].size - size; vblk[i + 1].used = 0;
            vblk[i].size = size;
        }
        vblk[i].used = 1; return vblk[i].off;
    }
    return 0;
}
static void vram_free(unsigned off) {
    for (int i = 0; i < nvblk; i++) if (vblk[i].off == off && vblk[i].used) {
        vblk[i].used = 0;
        if (i + 1 < nvblk && !vblk[i + 1].used) { vblk[i].size += vblk[i + 1].size; memmove(&vblk[i + 1], &vblk[i + 2], (nvblk - i - 2) * sizeof(VBlock)); nvblk--; }
        if (i > 0 && !vblk[i - 1].used) { vblk[i - 1].size += vblk[i].size; memmove(&vblk[i], &vblk[i + 1], (nvblk - i - 1) * sizeof(VBlock)); nvblk--; }
        return;
    }
}
static Tex *cur_target = NULL;     /* canvas being drawn to (NULL = screen) */
static unsigned screen_draw_off = 0;   /* offset of the screen buffer currently drawn to (toggles on swap) */
static int suppress_draw = 0;      /* a canvas that could not get VRAM: drop draws instead of corrupting the screen */

static void rec_free(Tex *t);
static int rec_uses(const void *p);
static int orphan_keep(void *p, int refs, size_t bytes);
static void rec_purge(const void *p);
/* pixels (or a palette) a recorded canvas still replays outlive their texture: kept until the last record using them
   goes (DUD: imageLoad draws a picture into a canvas and drops the picture; with the canvas recorded, the replay
   drew freed memory: a rectangle of noise where the menu's Play button is). Within a budget (orphan_keep): past it,
   the records that use them are dropped instead (that part of the canvas is transparent, never noise). */
static int rec_bake_users(const void *p);
static void px_release(void *p, size_t bytes) {
    if (!p) return;
    int n = rec_uses(p);
    if (n) n = rec_bake_users(p);   /* the recorded canvases drawing from p become RAM textures (rec_bake) */
    if (n && !orphan_keep(p, n, bytes)) { rec_purge(p); n = 0; }
    if (!n) free(p);
}
static void tex_free(Tex *t) {
    if (t && t->rec) { rec_free(t); return; }
    if (!t || !t->tiles) return;
    flush_batch();                       /* pending draws may still point at these pixels */
    bound_px = NULL; bound_clut = NULL;
    if (t->vram_off) {
        if (cur_target == t) cur_target = NULL;
        /* a recorded canvas drawing from this VRAM canvas: those records go (VRAM is reused at once; drawing it
           later would show whatever comes next there) */
        if (rec_uses(t->tiles[0].px)) rec_purge(t->tiles[0].px);
        vram_free(t->vram_off); t->vram_off = 0;
    }
    else for (int i = 0; i < t->ntx * t->nty; i++) px_release(t->tiles[i].px, t->bytes / (t->ntx * t->nty));
    free(t->tiles); t->tiles = NULL;
    px_release(t->clut, 1024); t->clut = NULL;
    tex_bytes_total -= t->bytes; t->bytes = 0;
}
static int tex_gc(lua_State *L) { LP_T0; tex_free((Tex *)luaL_checkudata(L, 1, "lovepsp.tex")); LP_ADD(LP_TEXFREE); return 0; }
/* native.tex_free(tex): give a texture's memory back now (atlas pages leaving the LRU, after the frame's GE work) */
static int l_tex_free(lua_State *L) { tex_free((Tex *)luaL_checkudata(L, 1, "lovepsp.tex")); return 0; }

static int gc_texture_on = 0;   /* engine_flags.txt gc_texture=1 (native.gc_texture) */
static int l_gc_texture(lua_State *L) { gc_texture_on = lua_toboolean(L, 1); return 0; }
/* Pushes a Tex built from w*h RGBA8888 pixels (img stays the caller's); returns 0 and pushes nothing on out of memory. */
/* A full-colour picture of at least 128x128 goes to 16 bits a texel (half the RAM and texture bandwidth) unless that
   would band: its gentle gradients (neighbours differing by less than the 16-bit step, where 8-bit art is smooth and
   16-bit shows steps) are counted, and over 4% of the opaque pixel pairs keeps RGBA8888. Opaque: RGB565 (step 8);
   alpha only 0 / 255: RGBA5551; soft alpha: RGBA4444 (step 16, and 16 alpha levels: its alpha gradients count too).
   Returns the fmt. */
static unsigned tex16_n[3];   /* telemetry: pictures stored 565 / 5551 / 4444 */
static int tex16_force;       /* rec_bake short of memory: 16-bit whatever the gradients (8888 bakes regardless of memory ran the PSP heap dry while DUD loads) */
static int tex_16bit(const uint32_t *px, int w, int h) {
    if ((size_t)w * h < 128 * 128 && !tex16_force) return 0;
    int soft = 0, holes = 0;
    size_t np = (size_t)w * h;
    for (size_t i = 0; i < np; i++) {
        unsigned a = px[i] >> 24;
        if (a != 255) { if (a) soft = 1; holes = 1; if (soft) break; }
    }
    int fmt = !holes ? 3 : !soft ? 4 : 5;
    int step = fmt == 5 ? 16 : 8;
    size_t pairs = 0, gentle = 0;
    for (int y = 0; y < h; y += 2) {   /* every other row: plenty for a fraction */
        const uint32_t *r = px + (size_t)y * w;
        for (int x = 0; x + 1 < w; x++) {
            uint32_t c = r[x], d = r[x + 1];
            /* 565 / 5551: opaque neighbours; 4444: any visible ones, alpha counted too (soft shadows and glows) */
            if (fmt != 5 ? ((c >> 24) < 255 || (d >> 24) < 255) : ((c >> 24) == 0 || (d >> 24) == 0)) continue;
            pairs++;
            int m = 0;
            for (int sh = 0; sh < (fmt == 5 ? 32 : 24); sh += 8) {
                int e = (int)((c >> sh) & 255) - (int)((d >> sh) & 255); if (e < 0) e = -e;
                if (e > m) m = e;
            }
            if (m > 0 && m < step) gentle++;
        }
    }
    if (pairs && gentle * 25 > pairs && !tex16_force) return 0;
    tex16_n[fmt - 3]++;
    return fmt;
}
/* the texture for an RGBA picture: into a new Lua userdata (tin NULL, pushed) or into tin (a baked canvas, C only) */
static int tex_build(lua_State *L, Tex *tin, unsigned char *img, int w, int h) {
    int ud = tin == NULL;
    /* count distinct colours (alpha-0 pixels all count as one) to pick RGBA8888 / T8 / T4 */
    uint32_t pal[256]; int npal = 0, paletted = 1;
    {
        static uint32_t hk[1024]; static short hv[1024];
        memset(hv, -1, sizeof hv);
        size_t np = (size_t)w * h; uint32_t *px32 = (uint32_t *)img;
        for (size_t i = 0; i < np && paletted; i++) {
            uint32_t c = px32[i]; if ((c >> 24) == 0) c = 0;
            unsigned hsh = (c * 2654435761u) >> 22;
            for (;;) {
                if (hv[hsh] < 0) { if (npal == 256) { paletted = 0; break; } hk[hsh] = c; hv[hsh] = (short)npal; pal[npal++] = c; break; }
                if (hk[hsh] == c) break;
                hsh = (hsh + 1) & 1023;
            }
        }
    }
    int fmt = (!paletted || !use_palette) ? 0 : npal <= 16 ? 2 : 1;
    if (fmt == 0 && use_palette) fmt = tex_16bit((const uint32_t *)img, w, h);
    Tex *t = ud ? lua_newuserdata(L, sizeof(Tex)) : tin;
    memset(t, 0, sizeof *t);
    if (ud) { luaL_getmetatable(L, "lovepsp.tex"); lua_setmetatable(L, -2); }
    t->w = w; t->h = h; t->ds = 1;
    t->ntx = (w + TILE_MAX - 1) / TILE_MAX; t->nty = (h + TILE_MAX - 1) / TILE_MAX;
    t->tiles = calloc(t->ntx * t->nty, sizeof(Tile));
    t->linear = 0;
    if (!t->tiles) { if (ud) lua_pop(L, 1); return 0; }   /* out of memory: the caller stores it smaller or reports */
    if (FMT_IDX(fmt)) {
        t->clut = memalign(16, 256 * 4);
        if (!t->clut) { tex_free(t); if (ud) lua_pop(L, 1); return 0; }
        memset(t->clut, 0, 256 * 4);
        memcpy(t->clut, pal, npal * 4);
        sceKernelDcacheWritebackRange(t->clut, 256 * 4);
        t->bytes += 256 * 4;
    }
    /* lookup colour -> index for the conversion pass */
    static uint32_t ck[1024]; static short cv[1024];
    if (FMT_IDX(fmt)) {
        memset(cv, -1, sizeof cv);
        for (int i = 0; i < npal; i++) { unsigned hsh = (pal[i] * 2654435761u) >> 22; while (cv[hsh] >= 0) hsh = (hsh + 1) & 1023; ck[hsh] = pal[i]; cv[hsh] = (short)i; }
    }
    for (int ty = 0; ty < t->nty; ty++) for (int tx = 0; tx < t->ntx; tx++) {
        Tile *k = &t->tiles[ty * t->ntx + tx];
        k->x0 = tx * TILE_MAX; k->y0 = ty * TILE_MAX;
        k->w = (w - k->x0 < TILE_MAX) ? w - k->x0 : TILE_MAX;
        k->h = (h - k->y0 < TILE_MAX) ? h - k->y0 : TILE_MAX;
        k->fmt = fmt; k->clut = t->clut;
        k->pw = pow2ge(k->w); k->ph = pow2ge(k->h);
        if (fmt == 1 && k->pw < 16) k->pw = 16;     /* texture rows must be 16-byte aligned */
        if (fmt == 2 && k->pw < 32) k->pw = 32;
        if (FMT_BPP16(fmt) && k->pw < 8) k->pw = 8;
        size_t rb = fmt == 0 ? (size_t)k->pw * 4 : fmt == 1 ? (size_t)k->pw : fmt == 2 ? (size_t)k->pw / 2 : (size_t)k->pw * 2;
        size_t bytes = rb * k->ph;   /* ph >= 8 (pow2ge): whole 8-row blocks */
        k->px = memalign(16, bytes);
        if (!k->px) { tex_free(t); if (ud) lua_pop(L, 1); return 0; }
        memset(k->px, 0, bytes);
        t->bytes += bytes;
        k->swz = 1;
        unsigned char *dst = (unsigned char *)k->px;
        for (int y = 0; y < k->h; y++) {
            const uint32_t *src = (uint32_t *)img + (size_t)(k->y0 + y) * w + k->x0;
            if (fmt == 0) {
                for (int x = 0; x < k->w; x += 4) {   /* 16 bytes = 4 pixels, never across a block */
                    int n = k->w - x < 4 ? k->w - x : 4;
                    memcpy(dst + SWZ(rb, (size_t)x * 4, y), src + x, (size_t)n * 4);
                }
            } else if (FMT_BPP16(fmt)) {
                for (int x = 0; x < k->w; x++) {
                    uint32_t c = src[x];
                    unsigned r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255, a = c >> 24;
                    unsigned v;
                    if (fmt == 3) v = ((r * 31 + 127) / 255) | ((g * 63 + 127) / 255) << 5 | ((b * 31 + 127) / 255) << 11;
                    else if (fmt == 4) v = a < 128 ? 0 : ((r * 31 + 127) / 255) | ((g * 31 + 127) / 255) << 5 | ((b * 31 + 127) / 255) << 10 | 0x8000;
                    else if (!tex16_force) v = a == 0 ? 0 : ((r * 15 + 127) / 255) | ((g * 15 + 127) / 255) << 4 | ((b * 15 + 127) / 255) << 8 | ((a * 15 + 127) / 255) << 12;
                    else {   /* baked canvas: ordered dither on the colour, so flat colours keep their average (29 grey is not 34);
                                alpha rounded (dithered, a faint shadow became a dotted rectangle: DUD's logo) */
                        static const unsigned char bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
                        unsigned t = (bayer[(y & 3) * 4 + (x & 3)] * 255 + 128) / 16;
                        #define DQ(c) (((c) * 15 + t) / 255 > 15 ? 15 : ((c) * 15 + t) / 255)
                        v = a == 0 ? 0 : DQ(r) | DQ(g) << 4 | DQ(b) << 8 | ((a * 15 + 127) / 255) << 12;
                        #undef DQ
                    }
                    uint16_t v16 = (uint16_t)v;
                    memcpy(dst + SWZ(rb, (size_t)x * 2, y), &v16, 2);
                }
            } else {
                for (int x = 0; x < k->w; x++) {
                    uint32_t c = src[x]; if ((c >> 24) == 0) c = 0;
                    unsigned hsh = (c * 2654435761u) >> 22;
                    while (ck[hsh] != c) hsh = (hsh + 1) & 1023;
                    int idx = cv[hsh];
                    if (fmt == 1) dst[SWZ(rb, (size_t)x, y)] = (unsigned char)idx;
                    else { unsigned char *b = &dst[SWZ(rb, (size_t)x / 2, y)]; *b |= (x & 1) ? (idx << 4) : idx; }
                }
            }
        }
        sceKernelDcacheWritebackRange(k->px, bytes);
    }
    prof_tex_n++; prof_tex_bytes += t->bytes;
    tex_bytes_total += t->bytes;
    /* Lua only counts its own heap: tell the collector about the texture memory so images a game drops (one per
       action in some games) are collected before the textures fill the heap */
    if (ud && gc_texture_on) lua_gc(L, LUA_GCSTEP, (int)(t->bytes >> 10));
    return 1;
}
static int tex_from_rgba(lua_State *L, unsigned char *img, int w, int h) { return tex_build(L, NULL, img, w, h); }


/* Frame profiler (engine flag "profile"): boot.lua's default loop marks the frame phases with native.prof_mark(i)
   (0 start, 1 events, 2 update, 3 draw, 4 present, 5 end) and calls native.prof_frame(lua_kb_drop, lua_kb) once per
   frame. Loads inside the frame (images, fonts, sounds) add their time to the counters below. A frame over 50 ms is
   logged to native_log.txt with its split; every 600 frames an average line. Costs nothing while the flag is off. */
unsigned prof_audio_us, prof_img_us, prof_font_us, prof_loads;
char prof_last_load[80];
static unsigned long long prof_t[6], prof_prev_end, prof_win_t0;
static unsigned long long prof_sum[6];
static unsigned prof_n, prof_worst_us, prof_spikes, prof_frame_no;
/* draw-call telemetry (always counted, a few adds): API draw calls (draw / text / mesh / shapes) and GE draw arrays
   per frame, summed into the profiler window; sizes how much a Lua-side sprite batch would save */
static unsigned prof_calls, prof_flushes;
static unsigned long long prof_calls_sum, prof_flushes_sum, prof_gc_sum;
/* stats window (lastrun.log stats= line, native.prof_stats): where a frame's time goes on hardware. Timed with
   sceKernelGetSystemTimeLow at a handful of points per frame; nothing is written until the stats line. */
static unsigned prof_flush_us, prof_sync_us, prof_vbl_us;   /* this frame: building/sending GE batches, sceGuSync, vblank */
static unsigned long long st_sum[5], st_flush, st_sync, st_vbl, st_calls, st_ge, st_total, st_loads_us;
static unsigned st_n, st_worst, st_worst_phase, st_t0;
static unsigned st_worst_api, st_worst_gc, st_worst_load, st_worst_calls, frame_gc_mark;   /* inside the worst frame */
/* thread run time (sceKernelReferThreadRunStatus runClocks): the main thread's own time in a frame (the worst
   frame's run vs wall shows a main thread that was not running: blocked or pre-empted), and every thread's per
   window */
static SceUID main_tid = -1;
static unsigned st_worst_run, frame_run_mark;
static unsigned thread_run_us(SceUID id) {
    if (id < 0) return 0;
    SceKernelThreadRunStatus st; memset(&st, 0, sizeof st); st.size = sizeof st;
    if (sceKernelReferThreadRunStatus(id, &st) < 0) return 0;
    return st.runClocks.low;
}
static int prof_on;            /* profile=1 (native.prof_frame was called): API calls are timed */
static unsigned prof_api_us;   /* this frame: time inside our draw / state API (C side, see api_timed) */
static unsigned long long st_api;
unsigned psp_gc_us;            /* Lua's incremental GC (luaC_step / full collections), lgc.c in the PSP Lua patch */
extern volatile unsigned audio_busy_us;   /* mixer thread: mixing + stream decoding (audio.c) */
extern volatile unsigned audio_prefetched, audio_prefetch_us;
extern unsigned audio_main_loads, audio_main_us, audio_async_loads;   /* sounds decoded ahead by the prefetch thread */
static void prof_note_load(unsigned *acc, unsigned t0, const char *what) {
    *acc += sceKernelGetSystemTimeLow() - t0; prof_loads++;
    snprintf(prof_last_load, sizeof prof_last_load, "%s", what);
}
static int l_prof_mark(lua_State *L) {
    int i = (int)luaL_checkinteger(L, 1);
    if (i >= 0 && i < 6) prof_t[i] = sceKernelGetSystemTimeWide();
    return 0;
}
void psp_native_logf(const char *fmt, ...);
/* Spike lines are kept in memory and written with the 600-frame summary: a file append per slow frame (open, write,
   close on the Memory Stick) cost tens of ms on hardware, made the next frame slow too and showed up as "loop" time
   (Disposable on a PSP Street: 28 fps without the profiler, 11 fps with it). */
/* Log writes while the game runs go through a writer thread below the main thread: on a PSP an append to the
   Memory Stick took ~110 ms (every stats window's worst frame, "loop"), and the main thread must not wait for it.
   The thread runs while the main thread waits for the GE or the vblank. psp_leave flushes what is left. */
#define LOGQ 128
typedef struct { const char *path; char *data; int n; } LogMsg;
static LogMsg logq[LOGQ]; static int logq_n;
static SceUID log_sema = -1, log_thread = -1;
static char native_log_path[300];
#define LOG_MAX (256 * 1024)   /* a card log never grows past this: a write allocates its whole extent first */
static void log_write_now(const char *path, const char *d, int n) {
    /* one writer per file at a time (PSP FAT corrupts the card with two handles on one file, HW 2026-12-04):
       lastrun.log through lastrun.c's own lock, every other log through the shared card-log lock */
    if (!strcmp(path, lr_file())) { lr_append(d, n); return; }
    if (!lr_io_lock()) return;   /* busy for 1 s: the lines are dropped, never written unlocked */
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    if (fd >= 0) {
        int size = sceIoLseek32(fd, 0, PSP_SEEK_END);
        if (size >= 0 && size + n <= LOG_MAX) sceIoWrite(fd, d, n);
        sceIoClose(fd);
    }
    lr_io_unlock();
}
static LogMsg log_take(void) {
    LogMsg m = {0, 0, 0};
    int f = sceKernelCpuSuspendIntr();
    if (logq_n) { m = logq[0]; memmove(logq, logq + 1, (size_t)(--logq_n) * sizeof logq[0]); }
    sceKernelCpuResumeIntr(f);
    return m;
}
/* Writes are batched: woken by a line, the thread waits 5 s and then writes everything queued, one open / write /
   close per file. Each Memory Stick write also wakes the kernel's own driver work, which pre-empts the main thread
   (hardware hitch lines showed the log thread running in the hitched frames). */
static int log_main(SceSize a, void *p) {
    (void)a; (void)p;
    for (;;) {
        if (sceKernelWaitSema(log_sema, 1, NULL) < 0) break;
        sceKernelDelayThread(5000000);
        static char buf[16384];
        for (;;) {
            LogMsg m = log_take();
            if (!m.data) break;
            int n = 0; const char *path = m.path;
            for (;;) {   /* coalesce consecutive lines for the same file */
                if (n + m.n <= (int)sizeof buf) { memcpy(buf + n, m.data, (size_t)m.n); n += m.n; free(m.data); }
                else { if (n) log_write_now(path, buf, n); n = 0; log_write_now(m.path, m.data, m.n); free(m.data); }
                int f = sceKernelCpuSuspendIntr();
                int same = logq_n && logq[0].path == path;
                sceKernelCpuResumeIntr(f);
                if (!same) break;
                m = log_take();
                if (!m.data) break;
            }
            if (n) log_write_now(path, buf, n);
        }
        while (sceKernelPollSema(log_sema, 1) >= 0) {}   /* the lines just written woke it too */
    }
    return 0;
}
static void log_defer(const char *path, const char *d, int n) {
    if (n <= 0) return;
    if (log_thread < 0) {
        log_sema = sceKernelCreateSema("logq", 0, 0, LOGQ + 8, NULL);
        log_thread = sceKernelCreateThread("logwriter", log_main, 0x30, 0x2000, 0, NULL);
        if (log_thread >= 0) sceKernelStartThread(log_thread, 0, NULL);
    }
    char *c = malloc((size_t)n);
    int queued = 0;
    if (c && log_thread >= 0) {
        memcpy(c, d, (size_t)n);
        int f = sceKernelCpuSuspendIntr();
        if (logq_n < LOGQ) { logq[logq_n].path = path; logq[logq_n].data = c; logq[logq_n].n = n; logq_n++; queued = 1; }
        sceKernelCpuResumeIntr(f);
    }
    if (queued) sceKernelSignalSema(log_sema, 1);
    else if (log_thread >= 0) { static int dropped; dropped++; free(c); }   /* full: dropped, never a write on the caller */
    else { free(c); log_write_now(path, d, n); }
}
void engine_log_flush(void) {   /* psp_leave: what the writer thread has not written yet, now */
    for (LogMsg m = log_take(); m.data; m = log_take()) { log_write_now(m.path, m.data, m.n); free(m.data); }
}
static const char *native_log(void) {
    if (!native_log_path[0]) {
        char cwd[240]; if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        size_t c = strlen(cwd);
        snprintf(native_log_path, sizeof native_log_path, "%s%snative_log.txt", cwd, c && cwd[c - 1] != '/' ? "/" : "");
    }
    return native_log_path;
}
static char spike_buf[12288]; static size_t spike_len; static unsigned spike_dropped;
static void spike_flush(void) {
    if (!spike_len && !spike_dropped) return;
    if (spike_dropped) {
        int room = (int)(sizeof spike_buf - spike_len);
        int k = room > 0 ? snprintf(spike_buf + spike_len, room, "(%u more spike lines dropped)\n", spike_dropped) : 0;
        if (k > 0 && k < room) spike_len += (size_t)k;
    }
    log_defer(native_log(), spike_buf, (int)spike_len);
    spike_len = 0; spike_dropped = 0;
}
void engine_prof_flush(void) { spike_flush(); engine_log_flush(); }
static int l_prof_frame(lua_State *L) {
    int gc_drop = (int)luaL_optnumber(L, 1, 0), lua_kb = (int)luaL_optnumber(L, 2, 0);
    unsigned seg[5];
    for (int i = 0; i < 5; i++) seg[i] = (unsigned)(prof_t[i + 1] - prof_t[i]);
    unsigned total = prof_prev_end ? (unsigned)(prof_t[5] - prof_prev_end) : (unsigned)(prof_t[5] - prof_t[0]);
    unsigned between = prof_prev_end ? (unsigned)(prof_t[0] - prof_prev_end) : 0;   /* the caller's own loop work */
    prof_prev_end = prof_t[5];
    prof_frame_no++;
    if (prof_frame_no > 2) {
        for (int i = 0; i < 5; i++) prof_sum[i] += seg[i];
        prof_sum[5] += total; prof_n++;
        prof_calls_sum += prof_calls; prof_flushes_sum += prof_flushes; prof_gc_sum += gc_drop > 0 ? (unsigned)gc_drop : 0;
        if (total > prof_worst_us) prof_worst_us = total;
        if (total > 50000) {
            prof_spikes++;
            int room = (int)(sizeof spike_buf - spike_len);
            int n = room > 200 ? snprintf(spike_buf + spike_len, room, "spike frame %u %ums: events %u update %u draw %u present %u sleep %u loop %u | gc_drop %dKB lua %dKB | loads %u (audio %ums img %ums font %ums) last=%s\n",
                prof_frame_no, total / 1000, seg[0] / 1000, seg[1] / 1000, seg[2] / 1000, seg[3] / 1000, seg[4] / 1000, between / 1000,
                gc_drop, lua_kb, prof_loads, prof_audio_us / 1000, prof_img_us / 1000, prof_font_us / 1000, prof_loads ? prof_last_load : "-") : -1;
            if (n > 0 && n < room) spike_len += (size_t)n; else spike_dropped++;
        }
    }
    prof_on = 1;
    if (main_tid < 0) { main_tid = sceKernelGetThreadId(); frame_run_mark = thread_run_us(main_tid); }
    unsigned run_now = thread_run_us(main_tid), frame_run = run_now - frame_run_mark;
    frame_run_mark = run_now;
    /* the other threads' run time in this frame (for event=hitch) */
    unsigned thr_frame[3] = {0, 0, 0};
    {
        int audio_thread_ids(SceUID *ids, int max);
        static unsigned thr_mark[3]; SceUID ids[3]; int k = audio_thread_ids(ids, 2); ids[k++] = log_thread;
        for (int i = 0; i < k; i++) { unsigned r = thread_run_us(ids[i]); thr_frame[i] = r - thr_mark[i]; thr_mark[i] = r; }
    }
    if (prof_frame_no > 2) {
        st_api += prof_api_us;
        for (int i = 0; i < 5; i++) st_sum[i] += seg[i];
        st_flush += prof_flush_us; st_sync += prof_sync_us; st_vbl += prof_vbl_us;
        st_calls += prof_calls; st_ge += prof_flushes; st_total += total; st_n++;
        st_loads_us += prof_audio_us + prof_img_us + prof_font_us;
        unsigned fgc = psp_gc_us - frame_gc_mark;
        /* event=hitch: a frame over 80 ms, written at once (through the writer thread) so even a short session shows
           where the time went; at most one a second, 100 in all */
        if (total > 80000) {
            static unsigned hitches, last_hitch;
            unsigned nowt = lr_tenths();
            if (hitches < 100 && (hitches == 0 || nowt - last_hitch >= 10)) {
                hitches++; last_hitch = nowt;
                char hb[400];
                int hn = snprintf(hb, sizeof hb, "event=hitch t=%u.%u ms=%u main_ran=%u threads_ms=mix:%u,snd:%u,log:%u ev=%u upd=%u draw=%u api=%u gc=%u loads=%u pres=%u gesync=%u vbl=%u sleep=%u loop=%u calls=%u aud=%u aud_calls=%u tsleep=%u io=%u\n",
                    nowt / 10, nowt % 10, total / 1000, frame_run / 1000, thr_frame[0] / 1000, thr_frame[1] / 1000, thr_frame[2] / 1000,
                    seg[0] / 1000, seg[1] / 1000, seg[2] / 1000, prof_api_us / 1000, fgc / 1000,
                    (prof_audio_us + prof_img_us + prof_font_us) / 1000, seg[3] / 1000, prof_sync_us / 1000, prof_vbl_us / 1000,
                    seg[4] / 1000, between / 1000, prof_calls, prof_aud_us / 1000, prof_aud_n, prof_tsleep_us / 1000, prof_io_us / 1000);
                if (hn > 0 && hn < (int)sizeof hb) log_defer(lr_file(), hb, hn);
            }
        }
        if (total > st_worst) {   /* its longest phase: events / update / draw / present (GE sync, vblank) / sleep / loop */
            st_worst = total;
            st_worst_api = prof_api_us; st_worst_gc = fgc; st_worst_calls = prof_calls; st_worst_run = frame_run;
            st_worst_load = prof_audio_us + prof_img_us + prof_font_us;
            unsigned best = between; st_worst_phase = 5;
            for (int i = 0; i < 5; i++) if (seg[i] > best) { best = seg[i]; st_worst_phase = i; }
            if (st_worst_phase == 3) st_worst_phase = prof_sync_us >= prof_vbl_us ? (prof_sync_us > seg[3] / 2 ? 6 : 3) : (prof_vbl_us > seg[3] / 2 ? 7 : 3);
            if ((st_worst_phase == 1 || st_worst_phase == 2) && prof_audio_us + prof_img_us + prof_font_us > best / 2) st_worst_phase = 8;
        }
    }
    prof_flush_us = prof_sync_us = prof_vbl_us = prof_api_us = 0;
    prof_aud_us = prof_aud_n = prof_tsleep_us = prof_io_us = 0;
    frame_gc_mark = psp_gc_us;
    prof_audio_us = prof_img_us = prof_font_us = prof_loads = 0;
    prof_calls = prof_flushes = 0;
    if (!prof_win_t0) prof_win_t0 = prof_t[5];
    /* a summary every 600 frames or 10 s (a slow game still gets lines in a short run) */
    if (prof_n >= 600 || (prof_n >= 20 && prof_t[5] - prof_win_t0 >= 10000000ull)) {
        spike_flush();
        unsigned avg = (unsigned)(prof_sum[5] / prof_n);
        char pl[400]; int pn = snprintf(pl, sizeof pl, "prof %u frames: avg %u.%ums (%u.%u fps) events %u update %u draw %u present %u sleep %u (us) worst %ums spikes>50ms %u calls %u ge %u gc_kb %u tex_kb %u",
            prof_n, avg / 1000, (avg % 1000) / 100, avg ? 1000000 / avg : 0, avg ? (10000000 / avg) % 10 : 0,
            (unsigned)(prof_sum[0] / prof_n), (unsigned)(prof_sum[1] / prof_n), (unsigned)(prof_sum[2] / prof_n), (unsigned)(prof_sum[3] / prof_n), (unsigned)(prof_sum[4] / prof_n),
            prof_worst_us / 1000, prof_spikes, (unsigned)(prof_calls_sum / prof_n), (unsigned)(prof_flushes_sum / prof_n),
            (unsigned)(prof_gc_sum / prof_n), (unsigned)(tex_bytes_total >> 10));
        if (pn > 0 && pn < (int)sizeof pl - 1) { pl[pn++] = '\n'; log_defer(native_log(), pl, pn); }
        memset(prof_sum, 0, sizeof prof_sum); prof_n = 0; prof_worst_us = 0; prof_spikes = 0;
        prof_calls_sum = prof_flushes_sum = prof_gc_sum = 0; prof_win_t0 = prof_t[5];
    }
    return 0;
}

/* native.prof_stats() -> "k=v ..." for the stats= line: averages per frame (ms) since the last call, then resets.
   ev/upd/draw/pres/sleep: the main loop's phases (draw = the game's love.draw plus our draw API; pres = present);
   flush: building and sending GE batches (inside draw and pres); gesync: waiting for the GE to finish the frame;
   vbl: vblank wait; gc: Lua GC steps (inside the phases); loads: image/font/sound loads; audio: the mixer thread's
   work as % of wall time; calls/ge: draw calls and GE batches per frame; tex: textures made (count, KB) in the window,
   wb: glyph-page cache writebacks (KB); worst: the worst frame and its longest phase. */
static int l_prof_stats(lua_State *L) {
    static const char *names[] = {"events", "update", "draw", "present", "sleep", "loop", "gesync", "vblank", "load"};
    unsigned now = sceKernelGetSystemTimeLow();
    unsigned wall = st_t0 ? now - st_t0 : 0;
    unsigned n = st_n ? st_n : 1;
    unsigned audio = audio_busy_us; audio_busy_us = 0;
    /* run time of each of our threads in this window (ms): main, audio mixer, sound loader, log writer, watchdogs */
    char thr[120];
    {
        int audio_thread_ids(SceUID *ids, int max);   /* audio.c: mixer, sound thread */
        SceUID ids[6]; const char *nm[6] = {"main", "mix", "snd", "log", 0, 0}; int k = 0;
        ids[k++] = main_tid; k += audio_thread_ids(ids + k, 2); ids[k++] = log_thread;
        static unsigned last[6];
        int o = 0;
        for (int i = 0; i < k && i < 4; i++) {
            unsigned r = thread_run_us(ids[i]);
            o += snprintf(thr + o, sizeof thr - o, "%s%s:%u", i ? "," : "", nm[i], (r - last[i]) / 1000);
            last[i] = r;
        }
        if (!o) strcpy(thr, "-");
    }
    #define MS(x) (unsigned)((x) / n / 1000), (unsigned)((x) / n % 1000 / 100)
    char b[640];
    snprintf(b, sizeof b, "ev=%u.%u upd=%u.%u draw=%u.%u api=%u.%u api_us_call=%u pres=%u.%u sleep=%u.%u flush=%u.%u gesync=%u.%u vbl=%u.%u gc=%u.%u loads=%u.%u "
        "font_kb=%u audio_pct=%u snd_load=%u/%ums snd_async=%u snd_pf=%u/%ums calls=%u ge=%u tex=%u/%uKB wb=%uKB worst=%ums:%s(main_ran=%ums,api=%ums,gc=%ums,loads=%ums,calls=%u) threads_ms=%s",
        MS(st_sum[0]), MS(st_sum[1]), MS(st_sum[2]), MS(st_api), st_calls ? (unsigned)(st_api / st_calls) : 0, MS(st_sum[3]), MS(st_sum[4]), MS(st_flush), MS(st_sync), MS(st_vbl),
        MS((unsigned long long)psp_gc_us), MS(st_loads_us),
        (unsigned)(font_bytes_total >> 10), wall ? (unsigned)((unsigned long long)audio * 100 / wall) : 0,
        audio_main_loads, audio_main_us / 1000, audio_async_loads, audio_prefetched, audio_prefetch_us / 1000,
        (unsigned)(st_calls / n), (unsigned)(st_ge / n), prof_tex_n, prof_tex_bytes >> 10, prof_wb_bytes >> 10,
        st_worst / 1000, st_n ? names[st_worst_phase] : "-", st_worst_run / 1000, st_worst_api / 1000, st_worst_gc / 1000, st_worst_load / 1000, st_worst_calls, thr);
    #undef MS
    lua_pushstring(L, b);
    memset(st_sum, 0, sizeof st_sum); st_api = 0; st_flush = st_sync = st_vbl = st_calls = st_ge = st_total = st_loads_us = 0;
    st_n = 0; st_worst = 0; st_worst_phase = 0; psp_gc_us = 0; frame_gc_mark = 0; audio_prefetched = audio_prefetch_us = 0; audio_main_loads = audio_main_us = audio_async_loads = 0; prof_tex_n = prof_tex_bytes = prof_wb_bytes = 0; st_t0 = now;
    return 1;
}

/* Memory breakdown (lastrun.log memory= every 10 s during the first minute, and with every oom=): textures, fonts,
   decoded sounds and the sound cache, Lua, VRAM canvases, the decode arena, the free heap and its largest block. */
long audio_pcm_kb(void); long audio_cache_kb(void); size_t psp_lua_bytes(void); unsigned lr_heap_kb_value(void);
static unsigned load_gc_n;
static unsigned bake_n, bake_coarser, bake_refused; static size_t bake_bytes;   /* recorded canvases baked (rec_bake): made / made coarser for memory / refused, bytes made */
void engine_mem_line(char *b, size_t n) {
    unsigned vram = 0;
    for (int i = 0; i < nvblk; i++) if (vblk[i].used) vram += vblk[i].size;
    struct mallinfo mi = mallinfo();
    long freek = (long)lr_heap_kb_value() - (long)(mi.uordblks >> 10);
    size_t lo = 0, hi = (size_t)(freek > 0 ? freek : 0) * 1024 + 65536;   /* largest block: a few trial mallocs */
    for (int i = 0; i < 12 && hi - lo > 16384; i++) {
        size_t mid = (lo + hi) / 2; void *p = malloc(mid);
        if (p) { free(p); lo = mid; } else hi = mid;
    }
    snprintf(b, n, "tex_kb=%u font_kb=%u pcm_kb=%ld sndcache_kb=%ld lua_kb=%u vram_canvas_kb=%u arena_kb=%u heap_free_kb=%ld largest_kb=%u tex16=%u/%u/%u bakes=%u/%u/%u/%uKB load_gc=%u",
             (unsigned)(tex_bytes_total >> 10), (unsigned)(font_bytes_total >> 10), audio_pcm_kb(), audio_cache_kb(),
             (unsigned)(psp_lua_bytes() >> 10), vram >> 10, (unsigned)(scr_size >> 10), freek, (unsigned)(lo >> 10), tex16_n[0], tex16_n[1], tex16_n[2], bake_n, bake_coarser, bake_refused, (unsigned)(bake_bytes >> 10), load_gc_n);
}
void engine_mem_tick(void) {   /* from loads and frames: a memory= line every 10 s for the first minute */
    static unsigned next = 100;
    unsigned t = lr_tenths();
    if (t < next || next > 600) return;
    next = t + 100;
    char b[256]; engine_mem_line(b, sizeof b);
    lr_line("memory", b);
}

int psp_open_files(void);
/* read() until n bytes or the end; a short read that is not the end (a stalled card read) is retried a few times */
static size_t read_full(int fd, void *dst, size_t n) {
    size_t got = 0; int stalls = 0;
    while (got < n) {
        int r = read(fd, (char *)dst + got, n - got);
        if (r > 0) { got += (size_t)r; stalls = 0; continue; }
        if (r == 0 || ++stalls > 3) break;
        sceKernelDelayThread(2000);
    }
    return got;
}
static int l_image_load_(lua_State *L);
static int l_image_load(lua_State *L) {
    engine_mem_tick();
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = l_image_load_(L);
    prof_note_load(&prof_img_us, t0, luaL_checkstring(L, 1));
    return r;
}
/* Virtual screen scale (native.view), declared with the graphics state below */
static float view_scale_for_images(void);
/* An image much bigger than it can ever appear on the PSP's screen is stored smaller: on a virtual screen of scale s
   (an 1600x900 game at 0.3), a side over 512 pixels (more than one texture tile) is halved while the stored image
   still has at least one texel per screen pixel (stored scale >= s). The game still sees the full size (getWidth,
   quads, meshes): only the texels per game pixel (Tex.ds) change. Paletted art (<= 256 colours) keeps its colours
   (nearest), anything else is box-filtered. A 1000x1000 RGBA image: 4 MB -> 1 MB of texture memory. */
static int image_colours_le256(const uint32_t *px, size_t np) {
    static uint32_t hk[1024]; static short hv[1024];
    memset(hv, -1, sizeof hv);
    int n = 0;
    for (size_t i = 0; i < np; i++) {
        uint32_t c = px[i]; if ((c >> 24) == 0) c = 0;
        unsigned h = (c * 2654435761u) >> 22;
        for (;;) {
            if (hv[h] < 0) { if (n == 256) return 0; hk[h] = c; hv[h] = (short)n++; break; }
            if (hk[h] == c) break;
            h = (h + 1) & 1023;
        }
    }
    return 1;
}
static void image_halve(unsigned char *img, int w, int h, int nearest) {   /* in place: (w+1)/2 x (h+1)/2 */
    int nw = (w + 1) / 2, nh = (h + 1) / 2;
    uint32_t *p = (uint32_t *)img;
    for (int y = 0; y < nh; y++) {
        int y0 = 2 * y, y1 = (2 * y + 1 < h) ? 2 * y + 1 : 2 * y;
        for (int x = 0; x < nw; x++) {
            int x0 = 2 * x, x1 = (2 * x + 1 < w) ? 2 * x + 1 : 2 * x;
            uint32_t a = p[(size_t)y0 * w + x0];
            if (!nearest) {
                uint32_t b = p[(size_t)y0 * w + x1], c = p[(size_t)y1 * w + x0], d = p[(size_t)y1 * w + x1];
                uint32_t r = 0;
                for (int sh = 0; sh < 32; sh += 8)
                    r |= ((((a >> sh) & 255) + ((b >> sh) & 255) + ((c >> sh) & 255) + ((d >> sh) & 255) + 2) >> 2) << sh;
                a = r;
            }
            p[(size_t)y * nw + x] = a;   /* row y of the output never overtakes the rows 2y.. it reads */
        }
    }
}
#ifdef PSP_MEMDEBUG
static int probe_sizes(void) { static const unsigned sz[] = { 4096, 65536, 300000, 599092, 1200000, 4000000, 16000000 }; int bits = 0; for (int i = 0; i < 7; i++) { void *p = malloc(sz[i]); if (p) { free(p); bits |= 1 << i; } } return bits; }
static int largest_block_kb(void) { size_t lo = 0, hi = 48u << 20; while (hi - lo > 16384) { size_t m = (lo + hi) / 2; void *p = malloc(m); if (p) { free(p); lo = m; } else hi = m; } return (int)(lo / 1024); }
#endif
/* Lua only counts its own heap, so pictures a game drops while it loads (DUD: each one drawn into a canvas, then
   dropped) wait for a collection that its small Lua heap never triggers, and the C heap runs dry (an oom=, or a
   failed malloc inside newlib's fopen: a bus error). Short of heap before a load, a full collection frees them;
   again only after another 2 MB of textures, so a game that really keeps everything is not collected per image. */
#define LOAD_GC_FLOOR (10l << 20)
static void image_load_gc(lua_State *L) {
    static size_t tex_at_last;
    long freeb = (long)lr_heap_kb_value() * 1024 - (long)mallinfo().uordblks;
    static unsigned t_last;   /* and at most one a second: a full collection with its finalizers (canvas bakes) took ~2.5 s in DUD */
    if (freeb >= LOAD_GC_FLOOR || (load_gc_n && tex_bytes_total < tex_at_last + (2u << 20))) return;
    if (load_gc_n && sceKernelGetSystemTimeLow() - t_last < 1000000u && freeb >= (4l << 20)) return;   /* nearly dry: collect regardless */
    LP_T0;
    lua_gc(L, LUA_GCCOLLECT, 0);
    LP_ADD(LP_GC);
    t_last = sceKernelGetSystemTimeLow();
    load_gc_n++;
    tex_at_last = tex_bytes_total;
    if (load_gc_n <= 3) lr_printf("note", "low heap before an image load (%ld KB): full collection, textures now %u KB", freeb >> 10, (unsigned)(tex_bytes_total >> 10));
}
static int l_image_load_(lua_State *L) { trace("imgload");
    size_t len; const char *path = luaL_checkstring(L, 1);
    LP_T0;
    image_load_gc(L);
    LP_ADD(LP_CHECK); LP_RESTART;
    /* plain open / lseek / read, not stdio: newlib's fopen and every fseek fstat the file, and the PSP's fstat is
       a stat by name (a FAT path walk, ~15 ms on a PSP card): four of them per picture cost DUD 21 s of its load */
    int fd = open(path, O_RDONLY);
    LP_ADD(LP_OPEN); LP_RESTART;
    if (fd < 0) { int e = errno; lua_pushnil(L); lua_pushfstring(L, "cannot open %s: %s (errno %d, %d files open)", path, strerror(e), e, psp_open_files()); return 2; }
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0 || lseek(fd, 0, SEEK_SET) != 0) { close(fd); lua_pushnil(L); lua_pushfstring(L, "cannot read %s (seek)", path); return 2; }
    len = (size_t)end;
    int w, h, n;
    static unsigned char jb[65536];   /* the first bytes: the header (and a JPEG's SOFn), copied into the buffer after */
    size_t got = read_full(fd, jb, len < sizeof jb ? len : 33);
    {   /* the header first: the arena is sized for the whole decode (file + zlib output + image + slack) */
        const unsigned char *hd = jb; size_t hn = got;
        static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
        if (hn == 33 && !memcmp(hd, sig, 8) && !memcmp(hd + 12, "IHDR", 4)) {   /* PNG: IHDR is the first chunk */
            w = (hd[16] << 24) | (hd[17] << 16) | (hd[18] << 8) | hd[19];
            h = (hd[20] << 24) | (hd[21] << 16) | (hd[22] << 8) | hd[23];
            /* file + compressed copy + zlib output (<= 8 bytes a pixel) + RGBA image + a format conversion */
            if (w > 0 && h > 0 && w <= 8192 && h <= 8192) scr_reserve(len * 2 + (size_t)w * h * 13 + (size_t)h * 8 + 128 * 1024);
            else scr_reserve(len * 2 + 128 * 1024);
        } else if (hn >= 4 && hd[0] == 0xFF && hd[1] == 0xD8) {   /* JPEG: the size is in the first SOFn marker */
            got += read_full(fd, jb + got, (len < sizeof jb ? len : sizeof jb) - got);
            size_t jn = got;
            int jw = 0, jh = 0;
            for (size_t i = 2; i + 9 < jn; ) {
                if (jb[i] != 0xFF) { i++; continue; }
                unsigned m = jb[i + 1];
                if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                    jh = (jb[i + 5] << 8) | jb[i + 6]; jw = (jb[i + 7] << 8) | jb[i + 8]; break;
                }
                if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7) || m == 0xFF) { i += 2; continue; }
                i += 2 + ((jb[i + 2] << 8) | jb[i + 3]);
            }
            /* file + RGBA image + component planes / progressive coefficients (about 6 bytes a pixel) */
            if (jw > 0 && jh > 0 && jw <= 8192 && jh <= 8192) scr_reserve(len * 2 + (size_t)jw * jh * 12 + 256 * 1024);
            else scr_reserve(len * 2 + 128 * 1024);
        } else scr_reserve(len * 2 + 128 * 1024);
    }
    LP_ADD(LP_HDR); LP_RESTART;
    unsigned char *buf = scr_malloc(len);
    if (!buf) { close(fd); lua_pushnil(L); lua_pushfstring(L, "out of memory reading the file (%d KB)", (int)(len / 1024)); return 2; }
    memcpy(buf, jb, got);
    if (got + read_full(fd, buf + got, len - got) != len) { close(fd); scr_free(buf); scr_reset(); lua_pushnil(L); lua_pushstring(L, "read error"); return 2; }
    LP_ADD(LP_READ); LP_RESTART;
    close(fd);
    LP_ADD(LP_CLOSE); LP_RESTART;
    if (stbi_info_from_memory(buf, (int)len, &w, &h, &n) == 0) {
        const char *why = stbi_failure_reason();
        scr_free(buf); scr_reset(); lua_pushnil(L); lua_pushfstring(L, "not an image this player can read (PNG or JPEG; %s)", why ? why : "unknown"); return 2;
    }
    unsigned char dbg_hd[4]; memcpy(dbg_hd, buf, 4);
    unsigned char *img = stbi_load_from_memory(buf, (int)len, &w, &h, &n, 4);
    if (!img) memcpy(dbg_hd, buf, 4);
    scr_free(buf);
    LP_ADD(LP_DECODE); LP_RESTART;
    if (!img) {
        scr_reset();
        const char *why = stbi_failure_reason();
        lua_pushnil(L);
        if ((why && (!strcmp(why, "outofmem") || !strcmp(why, "unknown image type"))) || scr_size < scr_need)   /* stb's zlib leaves the reason unset when its output block is refused */
        {   long audio_pcm_kb(void);
            lua_pushfstring(L, "out of memory decoding a %dx%d image (needs about %d KB; in use: textures %d KB, fonts %d KB, sounds %d KB, Lua %d KB"
#ifdef PSP_MEMDEBUG
                            ", malloc in use %d KB, free in heap %d KB, largest block %d KB, arena %d KB, failed alloc %d, probe %d"
#endif
                            ")", w, h, (int)((size_t)w * h * 8 / 1024), (int)(tex_bytes_total / 1024), (int)(font_bytes_total / 1024), (int)audio_pcm_kb(), lua_gc(L, LUA_GCCOUNT, 0)
#ifdef PSP_MEMDEBUG
                            , (int)(mallinfo().uordblks / 1024), (int)(mallinfo().fordblks / 1024), largest_block_kb(), (int)(scr_size / 1024), (int)scr_failed, probe_sizes()
#endif
                            ); }
        else lua_pushfstring(L, "decode failed: %s (file %d bytes, header %d %d %d %d, arena %d KB)", why ? why : "unknown", (int)len, dbg_hd[0], dbg_hd[1], dbg_hd[2], dbg_hd[3], (int)(scr_size / 1024));
        return 2;
    }
    int sw = w, sh = h; float ds = 1;
    /* stored smaller at import (psp_imgsizes.lua): the game sees the original size, ds = stored texels per pixel */
    int ow = (int)luaL_optinteger(L, 2, 0), oh = (int)luaL_optinteger(L, 3, 0);
    if (ow > 0 && oh > 0 && (ow != w || oh != h)) ds = (float)w / ow; else { ow = w; oh = h; }
    {
        float vs = view_scale_for_images();
        int nearest = vs <= 0.5f + 1e-4f ? image_colours_le256((const uint32_t *)img, (size_t)sw * sh) : 1;
        /* halve: a side over one tile, or a full-colour image over 128 px (RGBA8888 padded to powers of two: a
           341x341 one takes 1 MB, 256 KB halved); paletted art under one tile is small already and stays sharp */
        while (ds * 0.5f >= vs - 1e-4f && ((sw > TILE_MAX || sh > TILE_MAX) || (!nearest && (sw > 128 || sh > 128)))) {
            image_halve(img, sw, sh, nearest);
            sw = (sw + 1) / 2; sh = (sh + 1) / 2; ds *= 0.5f;
        }
    }
    LP_ADD(LP_SCAN); LP_RESTART;
    int ok = tex_from_rgba(L, img, sw, sh);
    LP_ADD(LP_TEX);
    for (int tries = 0; !ok && tries < 2 && (sw > 64 || sh > 64); tries++) {   /* no room: store it smaller still */
        image_halve(img, sw, sh, image_colours_le256((const uint32_t *)img, (size_t)sw * sh));
        sw = (sw + 1) / 2; sh = (sh + 1) / 2; ds *= 0.5f;
        ok = tex_from_rgba(L, img, sw, sh);
        if (ok) lr_printf("note", "low memory: %dx%d image stored at %dx%d", w, h, sw, sh);
    }
    if (!ok) {
        stbi_image_free(img); scr_reset(); lua_pushnil(L);
        lua_pushfstring(L, "out of memory for the texture of a %dx%d image", w, h); return 2;
    }
    stbi_image_free(img); scr_reset();
    if (ds != 1) { Tex *t = lua_touserdata(L, -1); t->w = ow; t->h = oh; t->ds = ds; }
    lua_pushinteger(L, ow); lua_pushinteger(L, oh);
    return 3;
}
static int l_image_from_rgba(lua_State *L) {
    int w = (int)luaL_checknumber(L, 1), h = (int)luaL_checknumber(L, 2);
    size_t len; const char *str = luaL_checklstring(L, 3, &len);
    if (w < 1 || h < 1 || len != (size_t)w * h * 4) { lua_pushnil(L); lua_pushstring(L, "bad size"); return 2; }
    unsigned char *img = malloc(len);
    if (!img) { lua_pushnil(L); lua_pushstring(L, "out of memory"); return 2; }
    memcpy(img, str, len);
    int ok = tex_from_rgba(L, img, w, h);
    free(img);
    if (!ok) { lua_pushnil(L); lua_pushstring(L, "out of memory"); return 2; }
    return 1;
}

/* ImageData pixels in C (native.pix_*): 4 bytes a pixel in one block. Kept as two Lua numbers a pixel they took
   ~32 bytes each: Whalelord's ImageData work (mapPixel on 800x800 pictures, palm-tree shadows) grew Lua to 31 MB and
   ran out of memory on the PSP. */
typedef struct { int w, h; unsigned char px[]; } Pix;
static Pix *pix_check(lua_State *L, int i) { return luaL_checkudata(L, i, "lovepsp.pix"); }
static Pix *pix_alloc(lua_State *L, int w, int h) {
    if (w < 0 || h < 0 || (size_t)w * h > 16u * 1024 * 1024) luaL_error(L, "ImageData too large");
    Pix *p = lua_newuserdata(L, sizeof(Pix) + (size_t)w * h * 4);
    p->w = w; p->h = h;
    luaL_getmetatable(L, "lovepsp.pix"); lua_setmetatable(L, -2);
    return p;
}
static uint32_t tex_texel(const Tex *t, int x, int y);
/* pix_new(w, h [, rgba string | tex]) */
static int l_pix_new(lua_State *L) {
    int w = (int)luaL_checkinteger(L, 1), h = (int)luaL_checkinteger(L, 2);
    Pix *p = pix_alloc(L, w, h);
    size_t n = (size_t)w * h * 4;
    if (lua_type(L, 3) == LUA_TSTRING) {
        size_t sl; const char *str = lua_tolstring(L, 3, &sl);
        memcpy(p->px, str, sl < n ? sl : n); if (sl < n) memset(p->px + sl, 0, n - sl);
    } else if (lua_isuserdata(L, 3)) {
        Tex *t = luaL_checkudata(L, 3, "lovepsp.tex");
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            uint32_t c = tex_texel(t, x, y);
            memcpy(p->px + ((size_t)y * w + x) * 4, &c, 4);
        }
    } else memset(p->px, 0, n);
    return 1;
}
#define C255(v) ((unsigned char)((v) <= 0 ? 0 : (v) >= 1 ? 255 : (int)((v) * 255.0f + 0.5f)))
static int l_pix_get(lua_State *L) {
    Pix *p = pix_check(L, 1); int x = (int)luaL_checknumber(L, 2), y = (int)luaL_checknumber(L, 3);
    if (x < 0 || y < 0 || x >= p->w || y >= p->h) return luaL_error(L, "Attempt to get out-of-range pixel (%d, %d)", x, y);
    const unsigned char *c = p->px + ((size_t)y * p->w + x) * 4;
    for (int i = 0; i < 4; i++) lua_pushnumber(L, c[i] / 255.0f);
    return 4;
}
static int l_pix_set(lua_State *L) {
    Pix *p = pix_check(L, 1); int x = (int)luaL_checknumber(L, 2), y = (int)luaL_checknumber(L, 3);
    if (x < 0 || y < 0 || x >= p->w || y >= p->h) return luaL_error(L, "Attempt to set out-of-range pixel (%d, %d)", x, y);
    unsigned char *c = p->px + ((size_t)y * p->w + x) * 4;
    c[0] = C255(luaL_optnumber(L, 4, 0)); c[1] = C255(luaL_optnumber(L, 5, 0)); c[2] = C255(luaL_optnumber(L, 6, 0)); c[3] = C255(luaL_optnumber(L, 7, 1));
    return 0;
}
/* pix_map(p, fn, sx, sy, sw, sh): fn(x, y, r, g, b, a) -> r, g, b, a for each pixel */
static int l_pix_map(lua_State *L) {
    Pix *p = pix_check(L, 1); luaL_checktype(L, 2, LUA_TFUNCTION);
    int sx = (int)luaL_optinteger(L, 3, 0), sy = (int)luaL_optinteger(L, 4, 0);
    int sw = (int)luaL_optinteger(L, 5, p->w - sx), sh = (int)luaL_optinteger(L, 6, p->h - sy);
    for (int y = sy; y < sy + sh && y < p->h; y++) for (int x = sx; x < sx + sw && x < p->w; x++) {
        if (x < 0 || y < 0) continue;
        unsigned char *c = p->px + ((size_t)y * p->w + x) * 4;
        lua_pushvalue(L, 2); lua_pushinteger(L, x); lua_pushinteger(L, y);
        for (int i = 0; i < 4; i++) lua_pushnumber(L, c[i] / 255.0f);
        lua_call(L, 6, 4);
        c[0] = C255(lua_tonumber(L, -4)); c[1] = C255(lua_tonumber(L, -3)); c[2] = C255(lua_tonumber(L, -2));
        c[3] = lua_isnil(L, -1) ? 255 : C255(lua_tonumber(L, -1));
        lua_pop(L, 4);
    }
    return 0;
}
static int l_pix_string(lua_State *L) { Pix *p = pix_check(L, 1); lua_pushlstring(L, (const char *)p->px, (size_t)p->w * p->h * 4); return 1; }
static int l_pix_clone(lua_State *L) {
    Pix *p = pix_check(L, 1); Pix *q = pix_alloc(L, p->w, p->h);
    memcpy(q->px, p->px, (size_t)p->w * p->h * 4); return 1;
}
/* pix_paste(dst, src, dx, dy, sx, sy, sw, sh) */
static int l_pix_paste(lua_State *L) {
    Pix *d = pix_check(L, 1), *s = pix_check(L, 2);
    int dx = (int)luaL_checkinteger(L, 3), dy = (int)luaL_checkinteger(L, 4), sx = (int)luaL_optinteger(L, 5, 0), sy = (int)luaL_optinteger(L, 6, 0);
    int sw = (int)luaL_optinteger(L, 7, s->w - sx), sh = (int)luaL_optinteger(L, 8, s->h - sy);
    for (int y = 0; y < sh; y++) {
        int ty = dy + y, fy = sy + y;
        if (ty < 0 || ty >= d->h || fy < 0 || fy >= s->h) continue;
        for (int x = 0; x < sw; x++) {
            int tx = dx + x, fx = sx + x;
            if (tx < 0 || tx >= d->w || fx < 0 || fx >= s->w) continue;
            memcpy(d->px + ((size_t)ty * d->w + tx) * 4, s->px + ((size_t)fy * s->w + fx) * 4, 4);
        }
    }
    return 0;
}
/* one texel of a RAM tile as RGBA8888 (any fmt, swizzled or not) */
static uint32_t tile_texel(const Tile *k, int lx, int ly) {
    const unsigned char *b = (const unsigned char *)k->px;
    size_t rb = k->fmt == 0 ? (size_t)TBW(k) * 4 : k->fmt == 1 ? (size_t)TBW(k) : k->fmt == 2 ? (size_t)k->pw / 2 : (size_t)TBW(k) * 2;
    #define AT(xb) (k->swz ? b[SWZ(rb, (xb), ly)] : b[(size_t)ly * rb + (xb)])
    if (k->fmt == 0) { uint32_t c; size_t o = k->swz ? SWZ(rb, (size_t)lx * 4, ly) : (size_t)ly * rb + (size_t)lx * 4; memcpy(&c, b + o, 4); return c; }
    if (k->fmt == 1) return k->clut[AT((size_t)lx)];
    if (k->fmt == 2) { unsigned char v = AT((size_t)lx / 2); return k->clut[(lx & 1) ? (v >> 4) : (v & 15)]; }
    unsigned v = AT((size_t)lx * 2) | (unsigned)AT((size_t)lx * 2 + 1) << 8;
    #undef AT
    unsigned r, g, bl, a;
    if (k->fmt == 3) { r = (v & 31) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; bl = (v >> 11) * 255 / 31; a = 255; }
    else if (k->fmt == 4) { r = (v & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; bl = ((v >> 10) & 31) * 255 / 31; a = (v >> 15) ? 255 : 0; }
    else { r = (v & 15) * 17; g = ((v >> 4) & 15) * 17; bl = ((v >> 8) & 15) * 17; a = (v >> 12) * 17; }
    return r | g << 8 | bl << 16 | a << 24;
}
static uint32_t tex_texel(const Tex *t, int x, int y) {
    if (!t->tiles || t->vram_off || x < 0 || y < 0 || x >= t->w || y >= t->h) return 0;
    if (t->ds != 1) { x = (int)(x * t->ds); y = (int)(y * t->ds); }
    const Tile *k = &t->tiles[(y / TILE_MAX) * t->ntx + (x / TILE_MAX)];
    int lx = x - k->x0, ly = y - k->y0;
    if (lx >= k->w) lx = k->w - 1;
    if (ly >= k->h) ly = k->h - 1;
    return tile_texel(k, lx, ly);
}
static int l_tex_pixel(lua_State *L) {
    Tex *t = luaL_checkudata(L, 1, "lovepsp.tex");
    int x = (int)luaL_checknumber(L, 2), y = (int)luaL_checknumber(L, 3);
    if (!t->tiles || t->vram_off || x < 0 || y < 0 || x >= t->w || y >= t->h) return luaL_error(L, "tex_pixel: out of range or not CPU readable");
    if (t->ds != 1) { x = (int)(x * t->ds); y = (int)(y * t->ds); }
    const Tile *k = &t->tiles[(y / TILE_MAX) * t->ntx + (x / TILE_MAX)];
    int lx = x - k->x0, ly = y - k->y0;
    uint32_t c;
    c = tile_texel(k, lx, ly);
    lua_pushinteger(L, c & 255); lua_pushinteger(L, (c >> 8) & 255); lua_pushinteger(L, (c >> 16) & 255); lua_pushinteger(L, c >> 24);
    return 4;
}
static int l_tex_filter(lua_State *L) {
    Tex *t = luaL_checkudata(L, 1, "lovepsp.tex"); t->linear = lua_toboolean(L, 2); return 0;
}

/* ------------------------------------------------------------------ drawing */
typedef struct { float u, v; unsigned int color; float x, y, z; } VertT;
typedef struct { unsigned int color; float x, y, z; } VertC;

static int bound_linear = -1;
static int tex_mode_on = 0;

static unsigned pack_color(lua_State *L, int i) {
    float r = luaL_checknumber(L, i), g = luaL_checknumber(L, i + 1), b = luaL_checknumber(L, i + 2), a = luaL_optnumber(L, i + 3, 1);
    #define C8(v) ((unsigned)((v) < 0 ? 0 : (v) > 1 ? 255 : (v) * 255.0f + 0.5f))
    return (C8(a) << 24) | (C8(b) << 16) | (C8(g) << 8) | C8(r);
}
/* Shader fallback (native.shade): the GE has no programmable stage, so the Lua side recognises a few trivial pixel
   shaders and the draws are changed to match. 1 = solid: rgb = the draw colour (or a fixed colour), alpha =
   texel alpha * colour alpha (silhouettes, hit flashes, tints): texture function BLEND with the env colour = the
   colour. 2 = grey: luminance mixed in by shade_amt; exact on paletted textures (a grey copy of the palette) and
   on untextured draws, other textures draw unshaded. */
static int shade_mode, shade_fixed; static unsigned shade_rgb; static float shade_amt = 1;
static inline unsigned grey_px(unsigned c, float amt) {
    float r = c & 255, g = c >> 8 & 255, b = c >> 16 & 255;
    float y = 0.299f * r + 0.587f * g + 0.114f * b;
    unsigned R = (unsigned)(r + (y - r) * amt + 0.5f), G = (unsigned)(g + (y - g) * amt + 0.5f), B = (unsigned)(b + (y - b) * amt + 0.5f);
    return (c & 0xFF000000u) | (B > 255 ? 255 : B) << 16 | (G > 255 ? 255 : G) << 8 | (R > 255 ? 255 : R);
}
static void load_clut(const Tile *k) {
    int n = k->fmt == 1 ? 256 : 16;
    if (shade_mode == 2 && shade_amt > 0) {   /* a grey copy in list memory (16-byte aligned), read by this draw only */
        uintptr_t p = ((uintptr_t)sceGuGetMemory(n * 4 + 16) + 15) & ~(uintptr_t)15;
        uint32_t *g = (uint32_t *)p;
        for (int i = 0; i < n; i++) g[i] = grey_px(k->clut[i], shade_amt);
        sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0); sceGuClutLoad(n / 8, g); bound_clut = NULL;
        return;
    }
    if (bound_clut != k->clut) { sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0); sceGuClutLoad(n / 8, k->clut); bound_clut = k->clut; }
}
static void bind_tile(const Tile *k, int linear) {
    if (!tex_mode_on) { sceGuEnable(GU_TEXTURE_2D); tex_mode_on = 1; }
    if (bound_px != k->px) {
        if (FMT_IDX(k->fmt)) {
            load_clut(k);
            sceGuTexMode(k->fmt == 1 ? GU_PSM_T8 : GU_PSM_T4, 0, 0, k->swz);
        } else sceGuTexMode(k->fmt == 3 ? GU_PSM_5650 : k->fmt == 4 ? GU_PSM_5551 : k->fmt == 5 ? GU_PSM_4444 : GU_PSM_8888, 0, 0, k->swz);
        sceGuTexImage(0, k->pw, k->ph, TBW(k), k->px);
        sceGuTexFlush();
        bound_px = k->px;
    }
    if (bound_linear != linear) {
        sceGuTexFilter(linear ? GU_LINEAR : GU_NEAREST, linear ? GU_LINEAR : GU_NEAREST);
        bound_linear = linear;
    }
}
/* ---- draw batching: consecutive quads/polygons with the same texture (or untextured) go out as one
   GU_TRIANGLES draw. Vertices are written straight into display-list memory (sceGuGetMemory). Order is kept:
   any change of kind/texture/filter, scissor, blend, clear or frame end flushes first. */
#define BATCH_CHUNK 1536
static VertT *bt = NULL; static int nbt = 0, bt_cap = 0;    /* textured: draw start, count, free verts from start */
static VertC *bc = NULL; static int nbc = 0, bc_cap = 0;    /* untextured */
static Tile bt_tile; static int bt_linear = -1;
static void poly_begin(void) { if (tex_mode_on) { sceGuDisable(GU_TEXTURE_2D); tex_mode_on = 0; } }
/* Flips are latched for the next vsync by default (no tearing); a long frame then waits for that vsync
 * before drawing into the old buffer (wait_flip) instead of tearing. -DPSP_SWAP_IMMEDIATE restores the old
 * immediate flip (a long frame tears once). Before 2026-12-01 immediate was the default: tearing on HW. */
#ifndef PSP_SWAP_IMMEDIATE
#define PSP_SWAP_VSYNC 1
#endif
#ifdef PSP_SWAP_VSYNC
/* PSP_SWAP_VSYNC build: the flip is latched for the next vsync, so the buffer this frame draws into stays on
   screen until then; the first draw of a frame waits for that vsync if it has not happened yet. */
static unsigned swap_vcount; static int swap_pending;
static void wait_flip(void) {
    if (swap_pending) { if (sceDisplayGetVcount() == swap_vcount) sceDisplayWaitVblankStart(); swap_pending = 0; }
}
#else
#define wait_flip() ((void)0)
#endif
static int rec_flush(void);
static void *junk_buf;
/* Alpha inside VRAM canvases. The GE keeps a pixel's alpha in the stencil bits and writes it only through the
   stencil op, never from the blend: with the one op "replace with 0xFF" every fragment drawn into a canvas made its
   pixel opaque, the transparent texels of a sprite, a glyph's box, the see-through middle of a vignette included,
   and the canvas then covered what was under it on screen as black. A draw into a canvas now goes out as a colour
   pass that leaves alpha alone, then alpha passes with the colour masked: each keeps the fragments whose alpha is
   above a level (alpha test) and raises the pixel's alpha to that level where it is lower (stencil GREATER), so the
   canvas gets max(its alpha, the source's alpha) in 8 steps, close to LÖVE's src + dst * (1 - src). */
static int cur_blend;   /* defined with the recorded canvases below */
static int view_mode;   /* see l_view_mode */
static const unsigned char canvas_alpha_lv[8][2] = { {0, 32}, {32, 64}, {64, 96}, {96, 128}, {128, 160}, {160, 192}, {192, 224}, {224, 255} };   /* {above, becomes} */
/* love.graphics.stencil / setStencilTest. On the GE the stencil buffer IS the framebuffer's alpha byte. The screen's
   alpha is never shown, so there the stencil gets all 8 bits; a canvas needs its alpha, so there the stencil lives in
   the 2 low alpha bits (an opaque pixel stays 252..255). Nothing changes for a game until its first stencil() call
   (st_used): from then on ordinary draws leave the stencil bits alone (pixel mask) and clears zero them. */
static int st_used, st_write, st_op = GU_REPLACE, st_val = 1, st_func = -1, st_ref;
static unsigned st_mask(void) { return cur_target ? 0x03u : 0xFFu; }
static unsigned st_prot(void) { return st_used ? st_mask() << 24 : 0; }   /* pixel mask bits: 1 = not written */
static void st_apply(void) {
    unsigned m = st_mask();
    if (st_write) {   /* drawing the stencil: colour and the rest of alpha masked, stencil op on every fragment */
        sceGuPixelMask(0x00FFFFFFu | ((~m & 0xFFu) << 24));
        sceGuStencilFunc(GU_ALWAYS, st_val & m, m); sceGuStencilOp(GU_KEEP, GU_KEEP, st_op);
    } else if (st_func >= 0) {
        sceGuPixelMask(st_prot());
        sceGuStencilFunc(st_func, st_ref & m, m); sceGuStencilOp(GU_KEEP, GU_KEEP, GU_KEEP);
    } else {
        sceGuPixelMask(st_prot());
        sceGuStencilFunc(GU_ALWAYS, 0xFF, 0xFF); sceGuStencilOp(GU_KEEP, GU_KEEP, GU_REPLACE);
    }
}
static void canvas_draw_array(int prim, int vtype, int n, const void *v) {
    sceGuStencilOp(GU_KEEP, GU_KEEP, GU_KEEP);
    sceGuDrawArray(prim, vtype, n, 0, v);
    sceGuPixelMask(0x00FFFFFF | st_prot());               /* colour kept, alpha (stencil) writable */
    sceGuEnable(GU_ALPHA_TEST);
    sceGuStencilOp(GU_KEEP, GU_KEEP, GU_REPLACE);
    /* Full-res: 8 steps of 32; the faster view modes 4 steps of 64 (every other level: half the extra GE passes) */
    for (int i = view_mode == 3 ? 0 : 1; i < 8; i += view_mode == 3 ? 1 : 2) {
        sceGuAlphaFunc(GU_GREATER, canvas_alpha_lv[i][0], 0xFF);
        sceGuStencilFunc(GU_GREATER, canvas_alpha_lv[i][1], 0xFF);   /* passes where ref > the pixel's alpha */
        sceGuDrawArray(prim, vtype, n, 0, v);
    }
    sceGuDisable(GU_ALPHA_TEST);
    st_apply();
}
static inline void draw_array(int prim, int vtype, int n, const void *v) {
    /* while a stencil is drawn or tested the GE's one stencil function is taken: no alpha passes (a canvas then
       keeps its alpha where such draws land) */
    if (cur_target && !cur_target->rec && cur_blend >= 0 && !st_write && st_func < 0) {
        if (!(vtype & GU_TEXTURE_32BITF)) {   /* plain colours: opaque ones (the usual fill) need no alpha passes */
            const VertC *c = v; int opaque = 1;
            for (int i = 0; i < n && opaque; i++) opaque = (c[i].color >> 24) == 255;
            if (opaque) { sceGuDrawArray(prim, vtype, n, 0, v); return; }
        }
        canvas_draw_array(prim, vtype, n, v);
    } else sceGuDrawArray(prim, vtype, n, 0, v);
}
/* solid shade: texture function BLEND gives rgb = colour * (1 - texel) + env * texel = the colour when env = the
   colour, alpha = colour alpha * texel alpha. One env colour per run of vertices with the same rgb. */
static void shade_solid_draw(VertT *v, int n) {
    if (shade_fixed) for (int i = 0; i < n; i++) v[i].color = (v[i].color & 0xFF000000u) | shade_rgb;
    sceGuTexFunc(GU_TFX_BLEND, GU_TCC_RGBA);
    for (int s = 0; s < n; ) {
        unsigned rgb = v[s].color & 0xFFFFFFu;
        int e = s + 3;   /* whole triangles */
        while (e < n && (v[e].color & 0xFFFFFFu) == rgb && (v[e + 1].color & 0xFFFFFFu) == rgb && (v[e + 2].color & 0xFFFFFFu) == rgb) e += 3;
        if (e > n) e = n;
        sceGuTexEnvColor(rgb);
        draw_array(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, e - s, v + s);
        s = e;
    }
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
}
static void flush_batch_(void);
static void flush_batch(void) { LP_T0; flush_batch_(); LP_ADD(LP_FLUSH); }
static void flush_batch_(void) {
    wait_flip();
    if (junk_buf && (void *)bt == junk_buf) { nbt = 0; bt = NULL; bt_cap = 0; }
    if (junk_buf && (void *)bc == junk_buf) { nbc = 0; bc = NULL; bc_cap = 0; }
    if (rec_flush()) return;
    if (!nbt && !nbc) return;
    unsigned t0 = sceKernelGetSystemTimeLow();
    if (nbt) {
        bind_tile(&bt_tile, bt_linear); prof_flushes++;
        if (shade_mode == 1) shade_solid_draw(bt, nbt);
        else draw_array(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, nbt, bt);
        bt += nbt; bt_cap -= nbt; nbt = 0;
    }
    if (nbc) {
        poly_begin(); prof_flushes++;
        if (shade_mode == 1 && shade_fixed) for (int i = 0; i < nbc; i++) bc[i].color = (bc[i].color & 0xFF000000u) | shade_rgb;
        else if (shade_mode == 2 && shade_amt > 0) for (int i = 0; i < nbc; i++) bc[i].color = grey_px(bc[i].color, shade_amt);
        draw_array(GU_TRIANGLES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, nbc, bc);
        bc += nbc; bc_cap -= nbc; nbc = 0;
    }
    prof_flush_us += sceKernelGetSystemTimeLow() - t0;
}
/* room left in the display list for n more bytes (with a margin for the frame's commands): a frame that would run
   past it drops the draw instead of writing over whatever follows the list in RAM */
static int list_dropped;
static size_t junk_size;   /* where vertices go once the list is full (never drawn) */
static void *junk_reserve(size_t bytes) {
    if (bytes > junk_size) { void *p = realloc(junk_buf, bytes); if (p) { junk_buf = p; junk_size = bytes; } }
    return junk_buf;
}
static int list_room(unsigned bytes) {
    if ((unsigned)sceGuCheckList() + bytes + 65536u <= GU_LIST_WORDS * 4u) return 1;
    list_dropped++; return 0;
}
static void batch_reset(void) { bt = NULL; nbt = bt_cap = 0; bc = NULL; nbc = bc_cap = 0; }
/* returns space for n textured vertices of tile k; the caller fills them and then does nbt += n */
static VertT *tex_reserve(const Tile *k, int linear, int n) {
    if (nbc) flush_batch();
    if (nbt && (bt_tile.px != k->px || bt_linear != linear)) flush_batch();
    if (nbt + n > bt_cap) {
        flush_batch();
        int cap = n > BATCH_CHUNK ? n : BATCH_CHUNK;
        if (!list_room(cap * sizeof(VertT))) { nbt = 0; bt = junk_reserve(cap * sizeof(VertT)); bt_cap = cap; bt_tile = *k; bt_linear = linear; return bt; }
        bt = sceGuGetMemory(cap * sizeof(VertT)); bt_cap = cap;
    }
    bt_tile = *k; bt_linear = linear;
    return bt + nbt;
}
static VertC *col_reserve(int n) {
    if (nbt) flush_batch();
    if (nbc + n > bc_cap) {
        flush_batch();
        int cap = n > BATCH_CHUNK ? n : BATCH_CHUNK;
        if (!list_room(cap * sizeof(VertC))) { nbc = 0; bc = junk_reserve(cap * sizeof(VertC)); bc_cap = cap; return bc; }
        bc = sceGuGetMemory(cap * sizeof(VertC)); bc_cap = cap;
    }
    return bc + nbc;
}
/* min / max without a libm call per use (hot in the quad paths) */
#define FMIN(a, b) ((a) < (b) ? (a) : (b))
#define FMAX(a, b) ((a) > (b) ? (a) : (b))
static int sc_x, sc_y, sc_w, sc_h;   /* the GE scissor last set (screen pixels), see set_scissor */
/* quad of tile region [ix0,ix1)x[iy0,iy1) in tile-pixel coords; local coords lx,ly offset from region origin. */
static void emit_quad(const Tile *k, int linear, float ix0, float iy0, float ix1, float iy1,
                      float lx0, float ly0, float lx1, float ly1, const float *m, unsigned col) {
    /* GU_TRANSFORM_2D (through mode): UVs are in texels, not normalized */
    float xs[4] = {lx0, lx1, lx0, lx1}, ys[4] = {ly0, ly0, ly1, ly1};
    float us[4] = {ix0, ix1, ix0, ix1}, vs[4] = {iy0, iy0, iy1, iy1};
    VertT q[4];
    for (int i = 0; i < 4; i++) {
        q[i].u = us[i]; q[i].v = vs[i]; q[i].color = col;
        q[i].x = m[0] * xs[i] + m[2] * ys[i] + m[4];
        q[i].y = m[1] * xs[i] + m[3] * ys[i] + m[5];
        q[i].z = 0;
    }
    /* wholly outside the scissor rectangle (the screen, the canvas or the game's scissor): no pixel would be
       drawn, so skip it (a whole tile map in one SpriteBatch costs only its visible part in list memory and GE) */
    float x0 = FMIN(FMIN(q[0].x, q[1].x), FMIN(q[2].x, q[3].x)), x1 = FMAX(FMAX(q[0].x, q[1].x), FMAX(q[2].x, q[3].x));
    float y0 = FMIN(FMIN(q[0].y, q[1].y), FMIN(q[2].y, q[3].y)), y1 = FMAX(FMAX(q[0].y, q[1].y), FMAX(q[2].y, q[3].y));
    if (x1 <= sc_x || y1 <= sc_y || x0 >= sc_x + sc_w || y0 >= sc_y + sc_h) return;
    VertT *v = tex_reserve(k, linear, 6);
    v[0] = q[0]; v[1] = q[1]; v[2] = q[2]; v[3] = q[1]; v[4] = q[3]; v[5] = q[2];
    nbt += 6;
}
static void getm(lua_State *L, int i, float *m) { for (int k = 0; k < 6; k++) m[k] = (float)luaL_checknumber(L, i + k); }

/* ---------------------------------------------------------- graphics state (matrix stack, colour) */
static float M[6] = {1, 0, 0, 1, 0, 0};
static float stk[64][6]; static int sp = 0;
static float cur_r = 1, cur_g = 1, cur_b = 1, cur_a = 1;
/* Virtual screen (native.view): a game made for a fixed window larger than 480x272 draws in its own coordinates and
   everything that lands on the SCREEN (not a canvas) is scaled by view_s and moved by (view_x, view_y), letterboxed
   inside the view rectangle. The transform stack (M) stays the game's own, so canvases and get_matrix are unchanged. */
static int view_on = 0;
static float view_s = 1, view_x = 0, view_y = 0;
static int view_rx = 0, view_ry = 0, view_rw = 480, view_rh = 272;
static float view_scale_for_images(void) { return view_on ? view_s : 1.0f; }
static int sc_x = 0, sc_y = 0, sc_w = 480, sc_h = 272;
static void set_scissor(int x, int y, int w, int h) { sc_x = x; sc_y = y; sc_w = w; sc_h = h; sceGuScissor(x, y, w, h); }
/* e = the matrix vertices go through: M, then the view when drawing to the screen */
static inline const float *eff_matrix(float *e) {
    if (cur_target) {   /* a VRAM canvas kept at its display size (ds texels per canvas pixel, see canvas_resample) */
        if (cur_target->rec || cur_target->ds == 1) return M;
        float d = cur_target->ds;
        for (int k = 0; k < 6; k++) e[k] = M[k] * d;
        return e;
    }
    if (!view_on) return M;
    e[0] = M[0] * view_s; e[1] = M[1] * view_s; e[2] = M[2] * view_s; e[3] = M[3] * view_s;
    e[4] = M[4] * view_s + view_x; e[5] = M[5] * view_s + view_y;
    return e;
}
static void target_scissor(void) {
    if (cur_target) set_scissor(0, 0, cur_target->rec ? cur_target->w : cur_target->tiles[0].w, cur_target->rec ? cur_target->h : cur_target->tiles[0].h);
    else if (view_on) set_scissor(view_rx, view_ry, view_rw, view_rh);
    else set_scissor(0, 0, SCR_W, SCR_H);
}

/* ---------------------------------------------------------------- recorded canvases
   A canvas that cannot live in VRAM (wider or taller than 512, or the pool is used up; 960x540 render targets are
   common) keeps the draws made into it instead of pixels: each batch (vertices in canvas coordinates, texture, filter,
   blend mode) is copied out of the display list when it is flushed. Drawing the canvas replays the batches through
   the current transform and colour, clipped to the canvas rectangle, into whatever is the target then (the screen, a
   VRAM canvas, or another recorded canvas). Replaying into another recorded canvas shares the vertex buffers and only
   composes the transform, colour and clip, so a chain "draw into A, A into B scaled, B onto the screen" transforms
   each vertex once. clear() empties the record (an opaque colour becomes one rectangle); drawing a canvas that starts
   with an opaque clear over everything another recorded canvas holds replaces that canvas's record (it would be
   hidden), so canvases the game draws into every frame without clearing do not grow. The picture matches a real
   canvas at full resolution; the game's scissor inside a recorded canvas only culls whole quads. */
#define REC_MAX_VERTS 32768
static inline void mat_mul(const float *A, const float *B, float *o);
typedef struct { int refs, n, textured; float bx0, by0, bx1, by1; void *v; } VBuf;   /* immutable once made */
typedef struct { VBuf *b; Tile tile; int linear, blend; float m[6]; unsigned col; float cx0, cy0, cx1, cy1; } Rec;  /* c*: clip, target coords */
typedef struct RecList { Rec *r; int n, cap; int verts; int warned; float bx0, by0, bx1, by1; int w, h, frame; Tex *baked; } RecList;   /* baked: the RAM texture its records were rendered into (rec_bake) */   /* b*: bounding box of what is recorded; frame: the last frame drawn into */
static int frame_no;
static int cur_blend = 0;   /* the blend mode last set (native.blend; -1 = no blending, a recorded clear) */
static void apply_blend(int m) {
    if (m < 0) { sceGuDisable(GU_BLEND); return; }
    sceGuEnable(GU_BLEND);
    if (m == 1) sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_FIX, 0, 0xFFFFFFFF);
    else if (m == 2) sceGuBlendFunc(GU_ADD, GU_DST_COLOR, GU_FIX, 0, 0);
    else if (m == 3) sceGuBlendFunc(GU_REVERSE_SUBTRACT, GU_SRC_ALPHA, GU_FIX, 0, 0xFFFFFFFF);   /* LÖVE subtract: dst - src * a */
    else if (m == 4) sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_COLOR, 0, 0);          /* LÖVE screen */
    else sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
}
static void vbuf_unref(VBuf *b) { if (b && --b->refs == 0) { free(b->v); free(b); } }
/* live recorded canvases, and the pixel buffers kept for them after their texture went (px_release) */
static RecList **rec_live; static int rec_nlive, rec_live_cap;
typedef struct { void *p; int refs; size_t bytes; } Orphan;
static Orphan *orphans; static int norphans, orphans_cap;
static size_t orphan_bytes;
#define ORPHAN_BUDGET (4u << 20)   /* bytes of pixels kept for recorded canvases after their textures went (and 8 MB of heap left) */
static int rec_uses(const void *p) {
    int n = 0;
    for (int j = 0; j < rec_nlive; j++) {
        const RecList *l = rec_live[j];
        for (int i = 0; i < l->n; i++) n += (l->r[i].tile.px == p) + ((const void *)l->r[i].tile.clut == p);
    }
    return n;
}
static int orphan_keep(void *p, int refs, size_t bytes) {
    unsigned lr_heap_kb_value(void);
    if (orphan_bytes + bytes > ORPHAN_BUDGET) return 0;
    /* and only while the heap keeps 8 MB free (DUD loads to the last few MB) */
    if ((long)lr_heap_kb_value() * 1024 - (long)mallinfo().uordblks < (long)(8u << 20)) return 0;
    if (norphans == orphans_cap) {
        int cap = orphans_cap ? orphans_cap * 2 : 16;
        Orphan *o = realloc(orphans, cap * sizeof(Orphan));
        if (!o) return 0;
        orphans = o; orphans_cap = cap;
    }
    orphans[norphans].p = p; orphans[norphans].refs = refs; orphans[norphans].bytes = bytes; norphans++;
    orphan_bytes += bytes;
    return 1;
}
static void orphan_drop1(const void *p) {
    if (!p) return;
    for (int i = 0; i < norphans; i++) if (orphans[i].p == p) {
        if (--orphans[i].refs <= 0) { free(orphans[i].p); orphan_bytes -= orphans[i].bytes; orphans[i] = orphans[--norphans]; }
        return;
    }
}
static void rec_drop(Rec *r);
/* every record that draws from p leaves its canvas (p is about to be freed) */
static void rec_purge(const void *p) {
    for (int j = 0; j < rec_nlive; j++) {
        RecList *l = rec_live[j];
        int o = 0;
        for (int i = 0; i < l->n; i++) {
            if (l->r[i].tile.px == p || (const void *)l->r[i].tile.clut == p) { l->verts -= l->r[i].b->n; rec_drop(&l->r[i]); }
            else l->r[o++] = l->r[i];
        }
        l->n = o;
    }
}
/* a record leaves its canvas: what it kept alive may go */
static void rec_drop(Rec *r) {
    vbuf_unref(r->b);
    if (norphans) { orphan_drop1(r->tile.px); orphan_drop1(r->tile.clut); }
}
static void rec_reset(RecList *l) {
    for (int i = 0; i < l->n; i++) rec_drop(&l->r[i]);
    if (l->baked) { Tex *b = l->baked; l->baked = NULL; l->n = 0; tex_free(b); free(b); }
    l->n = 0; l->verts = 0;
    l->bx0 = l->by0 = 1e9f; l->bx1 = l->by1 = -1e9f;
}
static void rec_free(Tex *t) {
    flush_batch();
    if (cur_target == t) cur_target = NULL;
    rec_reset(t->rec);
    for (int j = 0; j < rec_nlive; j++) if (rec_live[j] == t->rec) { rec_live[j] = rec_live[--rec_nlive]; break; }
    free(t->rec->r); free(t->rec); t->rec = NULL;
}
static void bbox_of(const float *m, float x0, float y0, float x1, float y1, float *o) {
    float xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1};
    o[0] = o[1] = 1e9f; o[2] = o[3] = -1e9f;
    for (int i = 0; i < 4; i++) {
        float X = m[0] * xs[i] + m[2] * ys[i] + m[4], Y = m[1] * xs[i] + m[3] * ys[i] + m[5];
        o[0] = FMIN(o[0], X); o[1] = FMIN(o[1], Y); o[2] = FMAX(o[2], X); o[3] = FMAX(o[3], Y);
    }
}
/* append a record (takes one reference to b) */
static void rec_push(RecList *l, VBuf *b, const Tile *k, int linear, int blend, const float *m, unsigned col, const float *clip) {
    /* the first draw of a frame into a canvas the game did not clear, covering all of it: the game repaints the
       canvas every frame (it never clears it), and what was recorded before is hidden; without this such a canvas
       would grow by a frame's draws every frame */
    if (l->frame != frame_no) {
        l->frame = frame_no;
        if (l->n) {
            float bb[4]; bbox_of(m, b->bx0, b->by0, b->bx1, b->by1, bb);
            if (bb[0] <= 0 && bb[1] <= 0 && bb[2] >= l->w && bb[3] >= l->h
                && clip[0] <= 0 && clip[1] <= 0 && clip[2] >= l->w && clip[3] >= l->h) rec_reset(l);
        }
    }
    /* a canvas the game never clears: the oldest draws go first (the newest are on top) */
    int drop = 0;
    while (drop < l->n && l->verts + b->n > REC_MAX_VERTS) { l->verts -= l->r[drop].b->n; rec_drop(&l->r[drop]); drop++; }
    if (drop) {
        memmove(l->r, l->r + drop, (l->n - drop) * sizeof(Rec)); l->n -= drop;
        if (!l->warned) { l->warned = 1; psp_native_logf("recorded canvas over %d vertices: oldest draws dropped", REC_MAX_VERTS); }
    }
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        Rec *r = realloc(l->r, cap * sizeof(Rec));
        if (!r) { vbuf_unref(b); return; }
        l->r = r; l->cap = cap;
    }
    Rec *r = &l->r[l->n++];
    r->b = b; r->linear = linear; r->blend = blend; r->col = col;
    if (k) r->tile = *k; else memset(&r->tile, 0, sizeof r->tile);
    if (k && norphans)   /* copied from another recorded canvas: one more record keeps those pixels */
        for (int i = 0; i < norphans; i++) if (orphans[i].p == k->px || orphans[i].p == (const void *)k->clut) orphans[i].refs++;
    memcpy(r->m, m, sizeof r->m);
    float bb[4]; bbox_of(m, b->bx0, b->by0, b->bx1, b->by1, bb);
    r->cx0 = clip[0]; r->cy0 = clip[1]; r->cx1 = clip[2]; r->cy1 = clip[3];
    bb[0] = FMAX(bb[0], clip[0]); bb[1] = FMAX(bb[1], clip[1]); bb[2] = FMIN(bb[2], clip[2]); bb[3] = FMIN(bb[3], clip[3]);
    l->bx0 = FMIN(l->bx0, bb[0]); l->by0 = FMIN(l->by0, bb[1]); l->bx1 = FMAX(l->bx1, bb[2]); l->by1 = FMAX(l->by1, bb[3]);
    l->verts += b->n;
}
static const float ID6[6] = {1, 0, 0, 1, 0, 0};
/* A recorded canvas whose source pictures are going away is rendered on the CPU into a RAM texture (at the texel
   density its sources had, at most 512 px a side) and keeps one record that draws that texture. DUD draws each
   menu picture into a canvas too big for VRAM (750x750, recorded) and drops the picture: the replay drew freed
   memory, a rectangle of noise. Triangles with affine texture coordinates (the engine's only primitive), nearest
   sampling, LÖVE's alpha / add / multiply / replace blending. Returns 0 (left as it was) for records it cannot read
   on the CPU: drawn from a VRAM canvas, or too much work. */
static int vram_ptr(const void *p) { uintptr_t a = (uintptr_t)p & 0x1FFFFFFFu; return a >= 0x04000000u && a < 0x04200000u; }
static inline unsigned col_mul(unsigned a, unsigned b);
static inline float mat_scale(const float *m);
static void rec_push(RecList *l, VBuf *b, const Tile *k, int linear, int blend, const float *m, unsigned col, const float *clip);
#define BAKE_RESERVE (3l << 20)   /* heap a bake leaves free (fonts, Lua, sounds still need room) */
#define BAKE_ROOMY (12l << 20)   /* heap left over an RGBA8888 bake for it to be allowed (else 16-bit) */
static int rec_bake_(RecList *l);
static int rec_bake(RecList *l) { LP_T0; int r = rec_bake_(l); LP_ADD(LP_BAKE); return r; }
static int rec_bake_(RecList *l) {
    if (!l->n) return 1;
    int W = l->w, H = l->h;
    float dens = 0; double work = 0;
    for (int i = 0; i < l->n; i++) {
        const Rec *r = &l->r[i];
        if (r->b->textured && (!r->tile.px || vram_ptr(r->tile.px))) return 0;
        work += r->b->n;
        if (!r->b->textured) continue;
        const VertT *v = r->b->v;
        float sc = mat_scale(r->m);
        for (int k = 0; k + 2 < r->b->n; k += 3) {
            float axy = fabsf((v[k+1].x - v[k].x) * (v[k+2].y - v[k].y) - (v[k+2].x - v[k].x) * (v[k+1].y - v[k].y)) * sc * sc;
            float auv = fabsf((v[k+1].u - v[k].u) * (v[k+2].v - v[k].v) - (v[k+2].u - v[k].u) * (v[k+1].v - v[k].v));
            if (axy > 4 && auv > 0) { float d = sqrtf(auv / axy); if (d > dens) dens = d; }
        }
    }
    /* only what the records cover (DUD: a picture fitted into a square canvas leaves bands empty) */
    int ox = (int)floorf(FMAX(l->bx0, 0)), oy = (int)floorf(FMAX(l->by0, 0));
    int RW = (int)ceilf(FMIN(l->bx1, (float)W)) - ox, RH = (int)ceilf(FMIN(l->by1, (float)H)) - oy;
    if (RW < 1 || RH < 1) {   /* nothing visible recorded: the canvas is empty */
        int frame = l->frame; rec_reset(l); l->frame = frame; return 1;
    }
    float s = dens > 0 ? dens : 0.25f;
    if (s > 1) s = 1;
    /* no finer than one texel per screen pixel on a virtual screen (the rule images are stored by) */
    float vs = view_scale_for_images();
    if (s > vs) s = vs;
    if (s < 1.0f / 16) s = 1.0f / 16;
    if (s * RW > 512) s = 512.0f / RW;
    if (s * RH > 512) s = 512.0f / RH;
    int bw, bh;
    /* memory: the 32-bit work buffer plus the texture (16-bit, padded to powers of two) must leave BAKE_RESERVE of
       heap, else the bake is made coarser (a full heap broke the next allocation: a glyph page, a memory fault) */
    for (;;) {
        bw = (int)ceilf(RW * s - 0.01f); bh = (int)ceilf(RH * s - 0.01f);
        if (bw < 1) bw = 1;
        if (bh < 1) bh = 1;
        size_t need = (size_t)bw * bh * 4 + (size_t)pow2ge(bw) * pow2ge(bh) * 2;
        long freeb = (long)lr_heap_kb_value() * 1024 - (long)mallinfo().uordblks;
        if ((long)need + BAKE_RESERVE <= freeb) break;
        if (s <= 1.0f / 16 + 1e-6f) { bake_refused++; return 0; }
        s *= 0.5f; if (s < 1.0f / 16) s = 1.0f / 16;
        bake_coarser++;
    }
    if (work * bw * bh > 4e8) return 0;
    uint32_t *buf = calloc((size_t)bw * bh, 4);
    if (!buf) return 0;
    for (int i = 0; i < l->n; i++) {
        const Rec *r = &l->r[i];
        float cx0 = 0, cy0 = 0, cx1 = bw, cy1 = bh;
        if (r->cx0 > -1e8f) { cx0 = FMAX(cx0, (r->cx0 - ox) * s); cy0 = FMAX(cy0, (r->cy0 - oy) * s); cx1 = FMIN(cx1, (r->cx1 - ox) * s); cy1 = FMIN(cy1, (r->cy1 - oy) * s); }
        int tex = r->b->textured, n = r->b->n;
        for (int k = 0; k + 2 < n; k += 3) {
            float X[3], Y[3], U[3] = {0}, V[3] = {0}; unsigned C[3];
            for (int j = 0; j < 3; j++) {
                float x, y; unsigned c;
                if (tex) { const VertT *q = &((const VertT *)r->b->v)[k + j]; x = q->x; y = q->y; U[j] = q->u; V[j] = q->v; c = q->color; }
                else { const VertC *q = &((const VertC *)r->b->v)[k + j]; x = q->x; y = q->y; c = q->color; }
                X[j] = (r->m[0] * x + r->m[2] * y + r->m[4] - ox) * s; Y[j] = (r->m[1] * x + r->m[3] * y + r->m[5] - oy) * s;
                C[j] = col_mul(c, r->col);
            }
            float den = (Y[1] - Y[2]) * (X[0] - X[2]) + (X[2] - X[1]) * (Y[0] - Y[2]);
            if (fabsf(den) < 1e-6f) continue;
            int x0 = (int)floorf(FMAX(FMIN(X[0], FMIN(X[1], X[2])), cx0)), x1 = (int)ceilf(FMIN(FMAX(X[0], FMAX(X[1], X[2])), cx1));
            int y0 = (int)floorf(FMAX(FMIN(Y[0], FMIN(Y[1], Y[2])), cy0)), y1 = (int)ceilf(FMIN(FMAX(Y[0], FMAX(Y[1], Y[2])), cy1));
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > bw) x1 = bw;
            if (y1 > bh) y1 = bh;
            int flat = C[0] == C[1] && C[1] == C[2];
            for (int py = y0; py < y1; py++) for (int px = x0; px < x1; px++) {
                float fx = px + 0.5f, fy = py + 0.5f;
                if (fx < cx0 || fx >= cx1 || fy < cy0 || fy >= cy1) continue;
                float a = ((Y[1] - Y[2]) * (fx - X[2]) + (X[2] - X[1]) * (fy - Y[2])) / den;
                float b = ((Y[2] - Y[0]) * (fx - X[2]) + (X[0] - X[2]) * (fy - Y[2])) / den;
                float c = 1 - a - b;
                if (a < -1e-4f || b < -1e-4f || c < -1e-4f) continue;
                unsigned vc = C[0];
                if (!flat) {
                    unsigned o = 0;
                    for (int sh = 0; sh < 32; sh += 8) {
                        float t = a * ((C[0] >> sh) & 255) + b * ((C[1] >> sh) & 255) + c * ((C[2] >> sh) & 255);
                        o |= (unsigned)(t < 0 ? 0 : t > 255 ? 255 : t + 0.5f) << sh;
                    }
                    vc = o;
                }
                unsigned src = vc;
                if (tex) {
                    int iu = (int)floorf(a * U[0] + b * U[1] + c * U[2]), iv = (int)floorf(a * V[0] + b * V[1] + c * V[2]);
                    if (iu < 0) iu = 0;
                    if (iv < 0) iv = 0;
                    if (iu >= r->tile.w) iu = r->tile.w - 1;
                    if (iv >= r->tile.h) iv = r->tile.h - 1;
                    src = col_mul(tile_texel(&r->tile, iu, iv), vc);
                }
                uint32_t *d = &buf[(size_t)py * bw + px], dst = *d;
                unsigned sa = src >> 24, da = dst >> 24, o = 0;
                if (r->blend < 0) o = src;
                else if (r->blend == 2) o = col_mul(src, dst);
                else for (int sh = 0; sh < 24; sh += 8) {
                    unsigned sc8 = (src >> sh) & 255, dc8 = (dst >> sh) & 255;
                    int v8 = r->blend == 1 ? (int)(dc8 + sc8 * sa / 255)
                           : r->blend == 3 ? (int)dc8 - (int)(sc8 * sa / 255)
                           : r->blend == 4 ? (int)(sc8 * sa / 255 + dc8 * (255 - sc8) / 255)
                           : (int)((sc8 * sa + dc8 * (255 - sa)) / 255);
                    o |= (unsigned)(v8 > 255 ? 255 : v8 < 0 ? 0 : v8) << sh;
                }
                if (r->blend == 0 || r->blend == 1 || r->blend == 4) o |= (sa + da * (255 - sa) / 255) << 24;
                else if (r->blend == 3) o |= (unsigned)da << 24;
                *d = o;
            }
        }
    }
    Tex *bt = calloc(1, sizeof(Tex));
    /* with room to spare the bake follows the picture rules (RGBA8888 where 16-bit would band: DUD's logo sits on a
       grey that 4444 cannot hold, dithered it showed as a dotted rectangle); short of memory, 16-bit always */
    {
        long freeb = (long)lr_heap_kb_value() * 1024 - (long)mallinfo().uordblks;
        tex16_force = freeb - (long)pow2ge(bw) * pow2ge(bh) * 4 < BAKE_ROOMY;
    }
    int ok = bt && tex_build(NULL, bt, (unsigned char *)buf, bw, bh);
    tex16_force = 0;
    free(buf);
    if (!ok) { free(bt); return 0; }
    VBuf *vb = malloc(sizeof(VBuf));
    VertT *v = vb ? malloc(6 * sizeof(VertT)) : NULL;
    if (!v) { free(vb); tex_free(bt); free(bt); return 0; }
    float X0 = ox, Y0 = oy, X1 = ox + RW, Y1 = oy + RH;
    float qx[6] = {X0, X1, X1, X0, X1, X0}, qy[6] = {Y0, Y0, Y1, Y0, Y1, Y1};
    float qu[6] = {0, (float)bw, (float)bw, 0, (float)bw, 0}, qv[6] = {0, 0, (float)bh, 0, (float)bh, (float)bh};
    for (int j = 0; j < 6; j++) { v[j].x = qx[j]; v[j].y = qy[j]; v[j].z = 0; v[j].u = qu[j]; v[j].v = qv[j]; v[j].color = 0xFFFFFFFFu; }
    vb->v = v; vb->refs = 1; vb->n = 6; vb->textured = 1; vb->bx0 = X0; vb->by0 = Y0; vb->bx1 = X1; vb->by1 = Y1;
    int frame = l->frame;
    rec_reset(l);
    l->baked = bt;
    float clip[4] = {-1e9f, -1e9f, 1e9f, 1e9f};
    rec_push(l, vb, &bt->tiles[0], s < 0.99f, 0, ID6, 0xFFFFFFFFu, clip);
    l->frame = frame;
    bake_n++; bake_bytes += bt->bytes;
    return 1;
}
static int rec_bake_users_(const void *p);
static int rec_bake_users(const void *p) { LP_T0; int r = rec_bake_users_(p); LP_ADD(LP_BAKEUSERS); return r; }
static int rec_bake_users_(const void *p) {
    for (int j = 0; j < rec_nlive; j++) {
        RecList *l = rec_live[j];
        int uses = 0;
        for (int i = 0; i < l->n && !uses; i++) uses = l->r[i].tile.px == p || (const void *)l->r[i].tile.clut == p;
        if (uses) rec_bake(l);
    }
    return rec_uses(p);
}
static void rec_add(RecList *l, int textured, const Tile *k, int linear, int blend, const void *v, int n) {
    if (n <= 0 || n > REC_MAX_VERTS) return;
    VBuf *b = malloc(sizeof(VBuf));
    size_t sz = (size_t)n * (textured ? sizeof(VertT) : sizeof(VertC));
    if (!b || !(b->v = malloc(sz))) { free(b); return; }
    memcpy(b->v, v, sz);
    b->refs = 1; b->n = n; b->textured = textured;
    b->bx0 = b->by0 = 1e9f; b->bx1 = b->by1 = -1e9f;
    for (int i = 0; i < n; i++) {
        float x = textured ? ((const VertT *)b->v)[i].x : ((const VertC *)b->v)[i].x, y = textured ? ((const VertT *)b->v)[i].y : ((const VertC *)b->v)[i].y;
        b->bx0 = FMIN(b->bx0, x); b->by0 = FMIN(b->by0, y); b->bx1 = FMAX(b->bx1, x); b->by1 = FMAX(b->by1, y);
    }
    float clip[4] = {-1e9f, -1e9f, 1e9f, 1e9f};
    rec_push(l, b, k, linear, blend, ID6, 0xFFFFFFFFu, clip);
}
/* flush_batch while the target is a recorded canvas: the pending vertices go to its record. 1 when it took them. */
static int rec_flush(void) {
    if (!cur_target || !cur_target->rec) return 0;
    if (nbt) { rec_add(cur_target->rec, 1, &bt_tile, bt_linear, cur_blend, bt, nbt); bt += nbt; bt_cap -= nbt; nbt = 0; }
    if (nbc) { rec_add(cur_target->rec, 0, NULL, 0, cur_blend, bc, nbc); bc += nbc; bc_cap -= nbc; nbc = 0; }
    return 1;
}
static inline unsigned col_mul(unsigned a, unsigned b) {
    if (b == 0xFFFFFFFFu) return a;
    if (a == 0xFFFFFFFFu) return b;
    unsigned o = 0;
    for (int s = 0; s < 32; s += 8) o |= ((((a >> s) & 255) * ((b >> s) & 255) + 127) / 255) << s;
    return o;
}
/* draw recorded canvas t: region (qx,qy,qw,qh) of it through m, colour col */
static void rec_draw(Tex *t, float qx, float qy, float qw, float qh, const float *m, unsigned col) {
    prof_calls++;
    if (suppress_draw || t == cur_target) return;
    RecList *l = t->rec;
    if (!l->n) return;
    int outer = cur_blend;   /* the mode the canvas itself is drawn with */
    float x0 = FMAX(qx, 0), y0 = FMAX(qy, 0), x1 = FMIN(qx + qw, t->w), y1 = FMIN(qy + qh, t->h);
    if (x1 <= x0 || y1 <= y0) return;
    /* canvas coordinates -> region-local (the quad's origin at 0,0) -> m */
    float tm[6] = {m[0], m[1], m[2], m[3], m[4] - (m[0] * qx + m[2] * qy), m[5] - (m[1] * qx + m[3] * qy)};
    /* the clip: the drawn region of the canvas, transformed (its bounding box), inside the current scissor */
    float cb[4]; bbox_of(tm, x0, y0, x1, y1, cb);
    cb[0] = FMAX(cb[0], sc_x); cb[1] = FMAX(cb[1], sc_y); cb[2] = FMIN(cb[2], sc_x + sc_w); cb[3] = FMIN(cb[3], sc_y + sc_h);
    if (cb[2] <= cb[0] || cb[3] <= cb[1]) return;
    flush_batch();
    if (cur_target && cur_target->rec) {   /* into another recorded canvas: share the buffers, compose the rest */
        RecList *d = cur_target->rec;
        const Rec *r0 = &l->r[0];
        if (d->n && (col >> 24) == 255 && r0->blend < 0 && !r0->b->textured && r0->col == 0xFFFFFFFFu) {
            /* starts with an opaque clear: does it hide everything d holds (inside d's canvas)? */
            float f[6], bb[4]; mat_mul(tm, r0->m, f);
            if (f[1] == 0 && f[2] == 0) {
                bbox_of(f, r0->b->bx0, r0->b->by0, r0->b->bx1, r0->b->by1, bb);
                bb[0] = FMAX(bb[0], cb[0]); bb[1] = FMAX(bb[1], cb[1]); bb[2] = FMIN(bb[2], cb[2]); bb[3] = FMIN(bb[3], cb[3]);
                float dx0 = FMAX(d->bx0, 0), dy0 = FMAX(d->by0, 0), dx1 = FMIN(d->bx1, cur_target->w), dy1 = FMIN(d->by1, cur_target->h);
                if (bb[0] <= dx0 && bb[1] <= dy0 && bb[2] >= dx1 && bb[3] >= dy1) rec_reset(d);
            }
        }
        int n = l->n;
        for (int i = 0; i < n; i++) {
            const Rec *r = &l->r[i];
            float f[6], c[4]; mat_mul(tm, r->m, f);
            int rb = r->blend < 0 && (col >> 24) != 255 ? 0 : r->blend;
            if (outer > 0 && rb <= 0) rb = outer;   /* drawn add / subtract / ...: its alpha records take that mode */
            if (r->cx0 > -1e8f) {   /* the record's own clip, carried into d's coordinates */
                bbox_of(tm, r->cx0, r->cy0, r->cx1, r->cy1, c);
                c[0] = FMAX(c[0], cb[0]); c[1] = FMAX(c[1], cb[1]); c[2] = FMIN(c[2], cb[2]); c[3] = FMIN(c[3], cb[3]);
                if (c[2] <= c[0] || c[3] <= c[1]) continue;
            } else { c[0] = cb[0]; c[1] = cb[1]; c[2] = cb[2]; c[3] = cb[3]; }
            r->b->refs++;
            rec_push(d, r->b, &r->tile, r->linear, rb, f, col_mul(r->col, col), c);
        }
        return;
    }
    /* into the screen or a VRAM canvas: transform the vertices once */
    int ox = sc_x, oy = sc_y, ow = sc_w, oh = sc_h, oblend = cur_blend;
    int lx0 = -1, ly0 = -1, lx1 = -1, ly1 = -1;   /* the scissor this replay set last */
    for (int i = 0; i < l->n; i++) {
        const Rec *r = &l->r[i];
        float f[6], c[4]; mat_mul(tm, r->m, f);
        if (r->cx0 > -1e8f) {
            bbox_of(tm, r->cx0, r->cy0, r->cx1, r->cy1, c);
            c[0] = FMAX(c[0], cb[0]); c[1] = FMAX(c[1], cb[1]); c[2] = FMIN(c[2], cb[2]); c[3] = FMIN(c[3], cb[3]);
        } else { c[0] = cb[0]; c[1] = cb[1]; c[2] = cb[2]; c[3] = cb[3]; }
        int ix0 = (int)floorf(c[0] + 0.5f), iy0 = (int)floorf(c[1] + 0.5f), ix1 = (int)floorf(c[2] + 0.5f), iy1 = (int)floorf(c[3] + 0.5f);
        if (ix1 <= ix0 || iy1 <= iy0) continue;
        int rb = r->blend < 0 && (col >> 24) != 255 ? 0 : r->blend;   /* a recorded clear under a see-through colour blends */
        if (outer > 0 && rb <= 0) rb = outer;   /* the canvas drawn add / subtract / ... (DUD's subtracted drop shadow of its scene) */
        if (rb != cur_blend) { flush_batch(); cur_blend = rb; apply_blend(rb); }
        if (ix0 != lx0 || iy0 != ly0 || ix1 != lx1 || iy1 != ly1) {
            flush_batch(); set_scissor(ix0, iy0, ix1 - ix0, iy1 - iy0); lx0 = ix0; ly0 = iy0; lx1 = ix1; ly1 = iy1;
        }
        unsigned rc = col_mul(r->col, col);
        int n = r->b->n;
        if (r->b->textured) {
            VertT *v = tex_reserve(&r->tile, r->linear, n);
            const VertT *s = r->b->v;
            for (int k = 0; k < n; k++) {
                v[k].u = s[k].u; v[k].v = s[k].v; v[k].z = 0; v[k].color = col_mul(s[k].color, rc);
                v[k].x = f[0] * s[k].x + f[2] * s[k].y + f[4]; v[k].y = f[1] * s[k].x + f[3] * s[k].y + f[5];
            }
            nbt += n;
        } else {
            VertC *v = col_reserve(n);
            const VertC *s = r->b->v;
            for (int k = 0; k < n; k++) {
                v[k].z = 0; v[k].color = col_mul(s[k].color, rc);
                v[k].x = f[0] * s[k].x + f[2] * s[k].y + f[4]; v[k].y = f[1] * s[k].x + f[3] * s[k].y + f[5];
            }
            nbc += n;
        }
    }
    flush_batch();
    if (cur_blend != oblend) { cur_blend = oblend; apply_blend(oblend); }
    if (lx0 != -1) set_scissor(ox, oy, ow, oh);
}
/* native.canvas_rec(w, h) -> tex: a recorded canvas (any size) */
static int l_canvas_rec(lua_State *L) {
    int w = (int)luaL_checknumber(L, 1), h = (int)luaL_checknumber(L, 2);
    if (w < 1 || h < 1 || w > 8192 || h > 8192) { lua_pushnil(L); lua_pushstring(L, "canvas size must be 1..8192"); return 2; }
    Tex *t = lua_newuserdata(L, sizeof(Tex)); memset(t, 0, sizeof *t);
    luaL_getmetatable(L, "lovepsp.tex"); lua_setmetatable(L, -2);
    if (rec_nlive == rec_live_cap) {
        int cap = rec_live_cap ? rec_live_cap * 2 : 32;
        RecList **a = realloc(rec_live, cap * sizeof *a);
        if (!a) return luaL_error(L, "out of memory");
        rec_live = a; rec_live_cap = cap;
    }
    t->w = w; t->h = h; t->ds = 1; t->rec = calloc(1, sizeof(RecList));
    if (!t->rec) return luaL_error(L, "out of memory");
    rec_reset(t->rec);
    t->rec->w = w; t->rec->h = h; t->rec->frame = -1;
    rec_live[rec_nlive++] = t->rec;
    return 1;
}


/* ---------------------------------------------------------------- canvas display scale
   How big a canvas finally appears decides how finely what is drawn into it should be rasterised. Every draw of a
   canvas notes its scale: screen pixels (or texels of the VRAM canvas it lands in) per canvas pixel, and for a draw
   into a recorded canvas that canvas's own display scale on top, so a chain "A drawn at 1 into B, B at 3 into C,
   C at 1 onto a 0.5 virtual screen" gives A 1.5. The largest scale of a frame counts; the frame before is what the
   next frame uses (mag_last). Fonts rasterise their glyphs at that final size (l_font_draw), and a VRAM canvas shown
   at a fractional magnification moves to a texture of its display size when it is next cleared (canvas_resample):
   a 320x180 UI canvas shown at 1.5x then holds 480x270 texels, so its text and sprites land 1:1 on screen pixels
   instead of nearest-upscaling unevenly (every other row doubled, small glyphs mangled). */
/* View mode (native.view_mode, chosen per game with Select+L): 0 Nearest (fill), 1 Sharp (fill), 2 Pixel-perfect,
   3 Full-res. The first three draw at the game's own resolution: canvases keep their size and glyphs are never
   rasterised larger than the font's size (a 16 px font shown at 1.5x is 16 px glyphs scaled, as in LÖVE); Sharp
   filters linearly wherever something is magnified by a fraction (1.5x), Pixel-perfect has the Lua side pick a
   view scale that makes the main canvas whole-number. Full-res stores canvases shown at a fractional scale at their
   display size and rasterises glyphs at their final size: the crispest text, more fill and glyph work. */
static int view_mode = 0;
static float dom_mag_cur, dom_mag_last, dom_area_cur; static int dom_frame = -1;   /* the canvas covering most of the screen */
static float rec_scale(const Tex *t);
static inline int sharp_linear(float mag) {
    if (view_mode != 1 || mag < 1.05f) return 0;
    float f = mag - floorf(mag + 0.5f);
    return f > 0.04f || f < -0.04f;
}
static float rec_scale(const Tex *t) {   /* display scale of a recorded canvas (its draws replay through it) */
    if (t->mag_last > 0) return t->mag_last;
    if (t->mag_cur > 0) return t->mag_cur;
    return view_on ? view_s : 1;
}
/* final pixels per unit of the current target's coordinates (after M: the screen's view, a canvas's ds, ...) */
static float target_final_scale(void) {
    if (!cur_target) return 1;
    if (cur_target->rec) return rec_scale(cur_target);
    return 1;   /* a VRAM canvas: its texels are what text is drawn into (ds is in the matrix already) */
}
static inline float mat_scale(const float *m) {
    float a = m[0] * m[0] + m[1] * m[1], b = m[2] * m[2] + m[3] * m[3];
    return sqrtf(a > b ? a : b);
}
/* t (a canvas) is drawn through m (canvas pixels -> current target coordinates, view/ds included) */
static void note_canvas_draw(Tex *t, const float *m) {
    if (!t->vram_off && !t->rec) return;
    float s = mat_scale(m) * target_final_scale();
    if (t->mag_frame != frame_no) {
        if (t->mag_cur > 0) {
            float d = t->mag_cur - t->mag_last;
            t->mag_stable = (t->mag_frame == frame_no - 1 && d < 0.01f * t->mag_cur && d > -0.01f * t->mag_cur) ? t->mag_stable + 1 : 0;
            t->mag_last = t->mag_cur;
        }
        t->mag_cur = 0; t->mag_frame = frame_no;
    }
    if (s > t->mag_cur) t->mag_cur = s;
    if (dom_frame != frame_no) { dom_mag_last = dom_mag_cur; dom_mag_cur = 0; dom_area_cur = 0; dom_frame = frame_no; }
    float area = t->w * s * t->h * s;
    if (area > 480.0f * 272.0f) area = 480.0f * 272.0f;
    if (area > dom_area_cur * 1.01f) { dom_area_cur = area; dom_mag_cur = s; }
}
/* native.view_mode([m]) -> m; native.dominant_mag() -> the final scale of the canvas that covered most of the screen
   last frame (0: no canvas) */
static int l_view_mode(lua_State *L) {
    if (!lua_isnoneornil(L, 1)) { flush_batch(); view_mode = (int)luaL_checkinteger(L, 1) & 3; }
    lua_pushinteger(L, view_mode); return 1;
}
static int l_dominant_mag(lua_State *L) { lua_pushnumber(L, dom_frame >= frame_no - 1 ? dom_mag_last : 0); return 1; }
/* a VRAM canvas re-made at k texels per canvas pixel (its contents are being cleared anyway) */
static void canvas_resample(Tex *t, float k) {
    flush_batch();
    vram_free(t->vram_off); t->vram_off = 0;
    int sw = (int)ceilf(t->w * k - 0.01f), sh = (int)ceilf(t->h * k - 0.01f);
    if (sw > CANVAS_STRIDE || sh > 512) { k = 1; sw = t->w; sh = t->h; }
    unsigned off = vram_alloc((unsigned)((sw + 63) & ~63) * (sh + 1) * 4);
    if (!off) { k = 1; sw = t->w; sh = t->h; off = vram_alloc((unsigned)((sw + 63) & ~63) * (sh + 1) * 4); t->resamples = 99; }
    if (!off) {   /* not expected (the block just freed fits): the canvas draws nothing from now on */
        psp_native_logf("canvas %dx%d lost its VRAM while resizing", t->w, t->h);
        free(t->tiles); t->tiles = NULL; bound_px = NULL;
        if (cur_target == t) { cur_target = NULL; sceGuDrawBufferList(GU_PSM_8888, (void *)(uintptr_t)screen_draw_off, 512); suppress_draw = 1; target_scissor(); if (st_used) st_apply(); }
        return;
    }
    Tile *tl = &t->tiles[0];
    memset((void *)(0x44000000u + off), 0, (size_t)((sw + 63) & ~63) * (sh + 1) * 4);   /* transparent, like a new canvas */
    t->vram_off = off; t->ds = k;
    tl->w = sw; tl->h = sh; tl->pw = pow2ge(sw); tl->ph = pow2ge(sh); tl->bw = (sw + 63) & ~63;
    tl->px = (uint32_t *)(VRAM_BASE + off);
    bound_px = NULL;
    if (cur_target == t) { sceGuDrawBufferList(GU_PSM_8888, (void *)(uintptr_t)off, tl->bw); target_scissor(); }
    psp_native_logf("canvas %dx%d shown at %.3f: stored %dx%d", t->w, t->h, t->mag_last, sw, sh);
}
static void canvas_maybe_resample(Tex *t) {
    if (!t->vram_off || t->rec || t->mag_stable < 2 || t->resamples >= 8) return;
    float want = view_mode == 3 ? t->mag_last : 1, k = 1;
    float frac = want - floorf(want + 0.5f);
    /* a whole-number magnification samples evenly from the plain canvas; only fractional ones above 1 need texels */
    if (want > 1.1f && (frac > 0.03f || frac < -0.03f)) {
        k = want;
        if (k > (float)CANVAS_STRIDE / t->w) k = (float)CANVAS_STRIDE / t->w;
        if (k > 512.0f / t->h) k = 512.0f / t->h;
        if (k < 1.1f) k = 1;
    }
    if (fabsf(k - t->ds) < 0.02f) return;
    t->resamples++;
    canvas_resample(t, k);
}


static unsigned pack4(float r, float g, float b, float a) {
    #define C8X(v) ((unsigned)((v) < 0 ? 0 : (v) > 1 ? 255 : (v) * 255.0f + 0.5f))
    return (C8X(a) << 24) | (C8X(b) << 16) | (C8X(g) << 8) | C8X(r);
}
/* setColor(r,g,b[,a]) or setColor({r,g,b[,a]}) (one C call, no Lua-side table traffic) */
static int l_set_color(lua_State *L) {
    if (lua_istable(L, 1)) {
        lua_rawgeti(L, 1, 1); lua_rawgeti(L, 1, 2); lua_rawgeti(L, 1, 3); lua_rawgeti(L, 1, 4);
        cur_r = luaL_checknumber(L, -4); cur_g = luaL_checknumber(L, -3); cur_b = luaL_checknumber(L, -2);
        cur_a = lua_isnil(L, -1) ? 1.0f : (float)luaL_checknumber(L, -1);
        return 0;
    }
    cur_r = luaL_checknumber(L, 1); cur_g = luaL_checknumber(L, 2); cur_b = luaL_checknumber(L, 3); cur_a = luaL_optnumber(L, 4, 1);
    return 0;
}
static int l_get_color(lua_State *L) {
    lua_pushnumber(L, cur_r); lua_pushnumber(L, cur_g); lua_pushnumber(L, cur_b); lua_pushnumber(L, cur_a);
    return 4;
}
static int l_push(lua_State *L) { (void)L; if (sp < 64) memcpy(stk[sp++], M, sizeof M); return 0; }
static int l_pop(lua_State *L) { (void)L; if (sp > 0) memcpy(M, stk[--sp], sizeof M); return 0; }
static int l_stack_depth(lua_State *L) { lua_pushinteger(L, sp); return 1; }
/* love.graphics.push / pop in C (native.pushk_make(save, restore) -> push, pop): a plain push or pop is one C call;
   push("all") marks its level and calls save(depth) (Lua keeps the colour, font, canvas, ...), the pop of a marked
   level calls restore(depth). The marks live next to the matrix stack, so they follow origin / reset_stack. */
static unsigned char stk_all[64];
static int l_pushk_body(lua_State *L);
static int l_pushk(lua_State *L) {
    if (!prof_on) return l_pushk_body(L);
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = l_pushk_body(L);
    prof_api_us += sceKernelGetSystemTimeLow() - t0;
    return r;
}
static int l_pushk_body(lua_State *L) {
    if (sp >= 64) return 0;
    int all = lua_type(L, 1) == LUA_TSTRING && !strcmp(lua_tostring(L, 1), "all");
    memcpy(stk[sp], M, sizeof M); stk_all[sp] = (unsigned char)all; sp++;
    if (all) { lua_pushvalue(L, lua_upvalueindex(1)); lua_pushinteger(L, sp); lua_call(L, 1, 0); }
    return 0;
}
static int l_popk_body(lua_State *L);
static int l_popk(lua_State *L) {
    if (!prof_on) return l_popk_body(L);
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = l_popk_body(L);
    prof_api_us += sceKernelGetSystemTimeLow() - t0;
    return r;
}
static int l_popk_body(lua_State *L) {
    if (sp <= 0) return 0;
    int d = sp, all = stk_all[sp - 1];
    memcpy(M, stk[--sp], sizeof M);
    if (all) { lua_pushvalue(L, lua_upvalueindex(1)); lua_pushinteger(L, d); lua_call(L, 1, 0); }
    return 0;
}
static int l_pushk_make(lua_State *L) {
    luaL_checktype(L, 1, LUA_TFUNCTION); luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_pushvalue(L, 1); lua_pushcclosure(L, l_pushk, 1);
    lua_pushvalue(L, 2); lua_pushcclosure(L, l_popk, 1);
    return 2;
}
static int l_origin(lua_State *L) { (void)L; M[0] = 1; M[1] = 0; M[2] = 0; M[3] = 1; M[4] = 0; M[5] = 0; return 0; }
static int l_reset_stack(lua_State *L) { sp = 0; return l_origin(L); }
static int l_translate(lua_State *L) {
    float tx = luaL_checknumber(L, 1), ty = luaL_checknumber(L, 2);
    M[4] += M[0] * tx + M[2] * ty; M[5] += M[1] * tx + M[3] * ty; return 0;
}
static int l_scale(lua_State *L) {
    float sx = luaL_checknumber(L, 1), sy = luaL_optnumber(L, 2, sx);
    M[0] *= sx; M[1] *= sx; M[2] *= sy; M[3] *= sy; return 0;
}
static int l_rotate(lua_State *L) {
    float r = luaL_checknumber(L, 1), c = vfpu_cosf(r), s = vfpu_sinf(r);
    float a = M[0], b = M[1], cc = M[2], d = M[3];
    M[0] = a * c + cc * s; M[1] = b * c + d * s; M[2] = -a * s + cc * c; M[3] = -b * s + d * c; return 0;
}
/* shear(kx, ky): M = M * [1 kx; ky 1], LOVE's love.graphics.shear. */
static int l_shear(lua_State *L) {
    float kx = luaL_optnumber(L, 1, 0), ky = luaL_optnumber(L, 2, 0);
    float a = M[0], b = M[1], c = M[2], d = M[3];
    M[0] = a + c * ky; M[1] = b + d * ky; M[2] = a * kx + c; M[3] = b * kx + d; return 0;
}
/* get_matrix() -> a, b, c, d, e, f: a point (x, y) maps to (a*x + c*y + e, b*x + d*y + f). */
static int l_get_matrix(lua_State *L) {
    for (int k = 0; k < 6; k++) lua_pushnumber(L, M[k]);
    return 6;
}
/* set_matrix(a, b, c, d, e, f): replaces the top matrix (love.graphics.replaceTransform). */
static int l_set_matrix(lua_State *L) { getm(L, 1, M); return 0; }
/* mul_matrix(a, b, c, d, e, f): M = M * T (love.graphics.applyTransform). */
static int l_mul_matrix(lua_State *L) {
    float t[6]; getm(L, 1, t);
    float a = M[0], b = M[1], c = M[2], d = M[3];
    float e = M[0] * t[4] + M[2] * t[5] + M[4], f = M[1] * t[4] + M[3] * t[5] + M[5];
    M[0] = a * t[0] + c * t[1]; M[1] = b * t[0] + d * t[1];
    M[2] = a * t[2] + c * t[3]; M[3] = b * t[2] + d * t[3];
    M[4] = e; M[5] = f; return 0;
}
/* native.prep_draw(S, tx, ty, r, ox, oy, sc): push; scale(S); translate(tx,ty); rotate(r) if r~=0; translate(ox,oy); scale(sc).
   Balatro's prep_draw in one call. */
void eng_prep_draw(float S, float tx, float ty, float r, float ox, float oy, float sc) {
    if (sp < 64) memcpy(stk[sp++], M, sizeof M);
    M[0] *= S; M[1] *= S; M[2] *= S; M[3] *= S;
    M[4] += M[0] * tx + M[2] * ty; M[5] += M[1] * tx + M[3] * ty;
    if (r != 0) {
        float c = vfpu_cosf(r), s = vfpu_sinf(r), a = M[0], b = M[1], cc = M[2], d = M[3];
        M[0] = a * c + cc * s; M[1] = b * c + d * s; M[2] = -a * s + cc * c; M[3] = -b * s + d * c;
    }
    M[4] += M[0] * ox + M[2] * oy; M[5] += M[1] * ox + M[3] * oy;
    M[0] *= sc; M[1] *= sc; M[2] *= sc; M[3] *= sc;
}
static int l_prep_draw(lua_State *L) {
    eng_prep_draw((float)lua_tonumber(L, 1), (float)lua_tonumber(L, 2), (float)lua_tonumber(L, 3), (float)lua_tonumber(L, 4),
                  (float)lua_tonumber(L, 5), (float)lua_tonumber(L, 6), (float)lua_tonumber(L, 7));
    return 0;
}
/* Node:translate_container's three calls: translate(a, b); rotate(r); translate(c, d). */
void eng_translate_container(float a, float b, float r, float c, float d) {
    M[4] += M[0] * a + M[2] * b; M[5] += M[1] * a + M[3] * b;
    float cr = vfpu_cosf(r), sr = vfpu_sinf(r);
    float m0 = M[0], m1 = M[1], m2 = M[2], m3 = M[3];
    M[0] = m0 * cr + m2 * sr; M[1] = m1 * cr + m3 * sr; M[2] = -m0 * sr + m2 * cr; M[3] = -m1 * sr + m3 * cr;
    M[4] += M[0] * c + M[2] * d; M[5] += M[1] * c + M[3] * d;
}
/* o = M * T(x,y) R(r) S(sx,sy) T(-ox,-oy) */
static void compose(float x, float y, float r, float sx, float sy, float ox, float oy, float *o) {
    float la, lb, lc, ld;
    if (r != 0) { float c = vfpu_cosf(r), s = vfpu_sinf(r); la = c * sx; lb = s * sx; lc = -s * sy; ld = c * sy; }
    else { la = sx; lb = 0; lc = 0; ld = sy; }
    float le = x - (la * ox + lc * oy), lf = y - (lb * ox + ld * oy);
    o[0] = M[0] * la + M[2] * lb; o[1] = M[1] * la + M[3] * lb;
    o[2] = M[0] * lc + M[2] * ld; o[3] = M[1] * lc + M[3] * ld;
    o[4] = M[0] * le + M[2] * lf + M[4]; o[5] = M[1] * le + M[3] * lf + M[5];
    if (view_on && !cur_target) {
        for (int k = 0; k < 6; k++) o[k] *= view_s;
        o[4] += view_x; o[5] += view_y;
    } else if (cur_target && !cur_target->rec && cur_target->ds != 1) {
        for (int k = 0; k < 6; k++) o[k] *= cur_target->ds;
    }
}
static void compose_args(lua_State *L, int i, float *o) {
    float x = luaL_optnumber(L, i, 0), y = luaL_optnumber(L, i + 1, 0), r = luaL_optnumber(L, i + 2, 0);
    float sx = luaL_optnumber(L, i + 3, 1), sy = luaL_optnumber(L, i + 4, sx);
    float ox = luaL_optnumber(L, i + 5, 0), oy = luaL_optnumber(L, i + 6, 0);
    compose(x, y, r, sx, sy, ox, oy, o);
}

static void emit_region(const Tex *t, float sx, float sy, float sw, float sh, const float *mm, unsigned col);
/* native.draw(tex, qx,qy,qw,qh, [x,y,r,sx,sy,ox,oy]) with current matrix+colour */
static int l_draw(lua_State *L) {
    prof_calls++;
    if (suppress_draw) return 0;
    Tex *t = luaL_checkudata(L, 1, "lovepsp.tex");
    float sx = luaL_checknumber(L, 2), sy = luaL_checknumber(L, 3), sw = luaL_checknumber(L, 4), sh = luaL_checknumber(L, 5);
    float m[6]; compose_args(L, 6, m);
    note_canvas_draw(t, m);
    if (t->rec) { prof_calls--; rec_draw(t, sx, sy, sw, sh, m, pack4(cur_r, cur_g, cur_b, cur_a)); return 0; }
    if (!t->tiles) return 0;
    emit_region(t, sx, sy, sw, sh, m, pack4(cur_r, cur_g, cur_b, cur_a));
    return 0;
}

/* native.fill_poly(points): convex polygon, points = flat {x1,y1,...} in local coords */
static int l_fill_poly(lua_State *L) {
    prof_calls++;
    if (suppress_draw) return 0;
    luaL_checktype(L, 1, LUA_TTABLE);
    unsigned col = pack4(cur_r, cur_g, cur_b, cur_a);
    int n = (int)lua_objlen(L, 1) / 2;
    if (n < 3) return 0;
    VertC *v = col_reserve((n - 2) * 3);
    VertC first, prev, cur;
    float em[6]; const float *E = eff_matrix(em);
    for (int i = 0; i < n; i++) {
        lua_rawgeti(L, 1, 2 * i + 1); lua_rawgeti(L, 1, 2 * i + 2);
        float x = lua_tonumber(L, -2), y = lua_tonumber(L, -1); lua_pop(L, 2);
        cur.x = E[0] * x + E[2] * y + E[4]; cur.y = E[1] * x + E[3] * y + E[5]; cur.z = 0; cur.color = col;
        if (i == 0) first = cur;
        else if (i >= 2) { *v++ = first; *v++ = prev; *v++ = cur; }
        prev = cur;
    }
    nbc += (n - 2) * 3;
    return 0;
}
static void quad4(const float *px, const float *py) {
    prof_calls++;
    if (suppress_draw) return;
    unsigned col = pack4(cur_r, cur_g, cur_b, cur_a);
    VertC *v = col_reserve(6), q[4];
    float em[6]; const float *E = eff_matrix(em);
    for (int i = 0; i < 4; i++) {
        q[i].x = E[0] * px[i] + E[2] * py[i] + E[4]; q[i].y = E[1] * px[i] + E[3] * py[i] + E[5]; q[i].z = 0; q[i].color = col;
    }
    v[0] = q[0]; v[1] = q[1]; v[2] = q[2]; v[3] = q[0]; v[4] = q[2]; v[5] = q[3];
    nbc += 6;
}
static int l_fill_rect(lua_State *L) {
    float x = luaL_checknumber(L, 1), y = luaL_checknumber(L, 2), w = luaL_checknumber(L, 3), h = luaL_checknumber(L, 4);
    float px[4] = {x, x + w, x + w, x}, py[4] = {y, y, y + h, y + h};
    quad4(px, py); return 0;
}
/* native.draw_mesh(tex|nil, flat, mode, map|nil, first, last): LOVE's Mesh. `flat` holds 8 numbers per vertex
   (x, y, u, v, r, g, b, a; u and v in 0..1, colour in 0..1), `mode` is 1 fan, 2 strip, 3 triangles. `map` is an
   optional 1-based vertex map; first..last (1-based) picks the entries drawn. The vertex colour is multiplied by the
   current colour. A texture drawn here must be a single tile (up to 512x512); a larger one is not drawn. */
static int l_draw_mesh(lua_State *L) {
    prof_calls++;
    if (suppress_draw) return 0;
    Tex *t = lua_isnil(L, 1) ? NULL : luaL_checkudata(L, 1, "lovepsp.tex");
    luaL_checktype(L, 2, LUA_TTABLE);
    int mode = (int)luaL_checkinteger(L, 3);
    int has_map = lua_istable(L, 4);
    int nverts = (int)(lua_objlen(L, 2) / 8);
    int first = (int)luaL_optinteger(L, 5, 1), last = (int)luaL_optinteger(L, 6, has_map ? (int)lua_objlen(L, 4) : nverts);
    int n = last - first + 1;
    if (n < 3 || (t && (!t->tiles || t->ntx != 1 || t->nty != 1))) return 0;
    if (n > 65535) n = 65535;
    VertT *pv = malloc((size_t)n * sizeof(VertT));
    if (!pv) return 0;
    float cr = cur_r, cg = cur_g, cb = cur_b, ca = cur_a;
    float tw = t ? (float)t->w * t->ds : 1, th = t ? (float)t->h * t->ds : 1;
    int used = 0;
    float em[6]; const float *E = eff_matrix(em);
    for (int i = 0; i < n; i++) {
        int vi = first + i;
        if (has_map) { lua_rawgeti(L, 4, vi); vi = (int)lua_tointeger(L, -1); lua_pop(L, 1); }
        if (vi < 1 || vi > nverts) continue;
        int base = (vi - 1) * 8;
        float f[8];
        for (int k = 0; k < 8; k++) { lua_rawgeti(L, 2, base + k + 1); f[k] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
        VertT *q = &pv[used++];
        q->x = E[0] * f[0] + E[2] * f[1] + E[4]; q->y = E[1] * f[0] + E[3] * f[1] + E[5]; q->z = 0;
        q->u = f[2] * tw; q->v = f[3] * th;
        q->color = pack4(f[4] * cr, f[5] * cg, f[6] * cb, f[7] * ca);
    }
    int ntri = 0;
    if (used >= 3) ntri = (mode == 3) ? used / 3 : used - 2;
    if (ntri > 0) {
        if (t) {
            VertT *v = tex_reserve(&t->tiles[0], t->linear, ntri * 3);
            for (int i = 0; i < ntri; i++) {
                if (mode == 3) { v[3 * i] = pv[3 * i]; v[3 * i + 1] = pv[3 * i + 1]; v[3 * i + 2] = pv[3 * i + 2]; }
                else if (mode == 2) { v[3 * i] = pv[i]; v[3 * i + 1] = pv[i + 1]; v[3 * i + 2] = pv[i + 2]; }
                else { v[3 * i] = pv[0]; v[3 * i + 1] = pv[i + 1]; v[3 * i + 2] = pv[i + 2]; }
            }
            nbt += ntri * 3;
        } else {
            VertC *v = col_reserve(ntri * 3);
            for (int i = 0; i < ntri; i++) {
                int a, b, c;
                if (mode == 3) { a = 3 * i; b = 3 * i + 1; c = 3 * i + 2; } else if (mode == 2) { a = i; b = i + 1; c = i + 2; } else { a = 0; b = i + 1; c = i + 2; }
                v[3 * i].x = pv[a].x; v[3 * i].y = pv[a].y; v[3 * i].z = 0; v[3 * i].color = pv[a].color;
                v[3 * i + 1].x = pv[b].x; v[3 * i + 1].y = pv[b].y; v[3 * i + 1].z = 0; v[3 * i + 1].color = pv[b].color;
                v[3 * i + 2].x = pv[c].x; v[3 * i + 2].y = pv[c].y; v[3 * i + 2].z = 0; v[3 * i + 2].color = pv[c].color;
            }
            nbc += ntri * 3;
        }
    }
    free(pv);
    return 0;
}
static int l_line(lua_State *L) {
    prof_calls++;
    float x1 = luaL_checknumber(L, 1), y1 = luaL_checknumber(L, 2), x2 = luaL_checknumber(L, 3), y2 = luaL_checknumber(L, 4), lw = luaL_checknumber(L, 5);
    float dx = x2 - x1, dy = y2 - y1, len = sqrtf(dx * dx + dy * dy);
    if (len == 0) return 0;
    float nx = -dy / len * lw / 2, ny = dx / len * lw / 2;
    float px[4] = {x1 + nx, x2 + nx, x2 - nx, x1 - nx}, py[4] = {y1 + ny, y2 + ny, y2 - ny, y1 - ny};
    quad4(px, py); return 0;
}

int engine_frames(void) { return frame_no; }
const char *volatile engine_last_trace = "start";   /* the last engine call the main thread entered (stall reports) */
volatile int engine_frame_count = 0;                      /* frames presented */
static void trace(const char *what) {
    engine_last_trace = what;
    if (frame_no < 0 || frame_no > -1) return; /* tracing disabled; set a frame window to enable */
    FILE *f = fopen("native_trace.txt", frame_no == 591 && what[0] == 'b' ? "w" : "a");
    if (!f) return;
    fprintf(f, "%d %s %llu\n", frame_no, what, (unsigned long long)sceKernelGetSystemTimeWide());
    fclose(f);
}
static int gu_list_open;
/* the fatal error screen takes over the display: close a frame still being built and let the GE finish */
void engine_gu_stop(void) {
    if (gu_list_open) { gu_list_open = 0; sceGuFinish(); }
    sceGuSync(0, 0);
}
static int l_begin(lua_State *L) {
    (void)L;

    trace("begin");
    gu_list_open = 1;
    sceGuStart(GU_DIRECT, GU_LIST);
    batch_reset();
    cur_target = NULL; suppress_draw = 0;
    bound_px = NULL; bound_clut = NULL; bound_linear = -1; tex_mode_on = 0;
    sceGuDisable(GU_TEXTURE_2D);   /* the GPU keeps the enable bit across frames: make it match tex_mode_on */
    target_scissor();
    if (st_used) st_apply();
    return 0;
}
/* native.canvas_new(w,h) -> tex | nil (no VRAM). RGBA8888, stride 512, usable as a texture with native.draw. */
static int l_canvas_new(lua_State *L) {
    int w = (int)luaL_checknumber(L, 1), h = (int)luaL_checknumber(L, 2);
    if (w < 1 || h < 1 || w > CANVAS_STRIDE || h > 512) { lua_pushnil(L); lua_pushstring(L, "canvas size must be 1..512"); return 2; }
    /* Only the rows and the 64-pixel-aligned width the canvas uses take VRAM (a 320x176 canvas: 225 KB, not 512x256x4 =
       512 KB), so the usual low-res "render to a canvas, draw it scaled" setups (two or three canvases) all fit. The
       texture still claims power-of-two dimensions; draws never sample past w x h (one spare row for bilinear). */
    int ph = pow2ge(h), bw = (w + 63) & ~63;
    unsigned off = vram_alloc((unsigned)bw * (h + 1) * 4);
    if (!off) { lua_pushnil(L); lua_pushstring(L, "out of VRAM"); return 2; }
    Tex *t = lua_newuserdata(L, sizeof(Tex)); memset(t, 0, sizeof *t);
    luaL_getmetatable(L, "lovepsp.tex"); lua_setmetatable(L, -2);
    t->w = w; t->h = h; t->ds = 1; t->ntx = t->nty = 1; t->linear = 0; t->vram_off = off;
    t->tiles = calloc(1, sizeof(Tile));
    Tile *k = &t->tiles[0];
    k->w = w; k->h = h; k->pw = pow2ge(w); k->ph = ph; k->bw = bw; k->px = (uint32_t *)(VRAM_BASE + off);
    /* LÖVE: a new canvas is transparent. VRAM keeps whatever was there (DUD's menu panel showed old pixels). */
    memset((void *)(0x44000000u + off), 0, (size_t)bw * (h + 1) * 4);
    return 1;
}
/* native.canvas_set(tex|nil): redirect drawing to a canvas, or back to the screen */
static int l_canvas_set(lua_State *L) {
    flush_batch();
    Tex *t = lua_isnoneornil(L, 1) ? NULL : (Tex *)luaL_checkudata(L, 1, "lovepsp.tex");
    if (t && !t->vram_off && !t->rec) t = NULL;
    cur_target = t;
    if (t && t->rec) { target_scissor(); return 0; }   /* nothing reaches the GE while recording */
    if (t) sceGuDrawBufferList(GU_PSM_8888, (void *)(uintptr_t)t->vram_off, t->tiles[0].bw);
    else sceGuDrawBufferList(GU_PSM_8888, (void *)(uintptr_t)screen_draw_off, 512);
    target_scissor();
    if (st_used) st_apply();
    bound_px = NULL;                      /* the canvas just rendered must be re-flushed in the texture cache */
    return 0;
}
/* native.canvas_pixel(tex, x, y) -> r,g,b,a (0..255): CPU read of canvas VRAM (uncached mirror). Only valid after the
   frame's GE work finished, i.e. after end_frame (love.graphics.present). Debug / ImageData:getPixel. */
static int l_canvas_pixel(lua_State *L) {
    Tex *t = (Tex *)luaL_checkudata(L, 1, "lovepsp.tex");
    int x = (int)luaL_checknumber(L, 2), y = (int)luaL_checknumber(L, 3);
    if (!t->vram_off || x < 0 || y < 0 || x >= t->w || y >= t->h) return 0;
    if (t->ds != 1) { x = (int)(x * t->ds); y = (int)(y * t->ds); }
    uint32_t c = *(volatile uint32_t *)(0x44000000u + t->vram_off + ((unsigned)y * t->tiles[0].bw + x) * 4);
    lua_pushinteger(L, c & 255); lua_pushinteger(L, c >> 8 & 255); lua_pushinteger(L, c >> 16 & 255); lua_pushinteger(L, c >> 24);
    return 4;
}
static int l_suppress(lua_State *L) { flush_batch(); suppress_draw = lua_toboolean(L, 1); return 0; }

static int l_clear(lua_State *L) { trace("clear");
    flush_batch();   /* also waits for a pending flip (PSP_SWAP_VSYNC) */
    if (cur_target && cur_target->rec) {   /* recorded canvas: forget its draws; an opaque colour is one rectangle */
        unsigned col = pack_color(L, 1);
        rec_reset(cur_target->rec);
        cur_target->rec->frame = frame_no;   /* cleared this frame: its first draw is not a repaint */
        if (col >> 24) {
            VertC v[6]; float w = (float)cur_target->w, h = (float)cur_target->h;
            float xs[6] = {0, w, w, 0, w, 0}, ys[6] = {0, 0, h, 0, h, h};
            for (int i = 0; i < 6; i++) { v[i].x = xs[i]; v[i].y = ys[i]; v[i].z = 0; v[i].color = col; }
            rec_add(cur_target->rec, 0, NULL, 0, -1, v, 6);
        }
        return 0;
    }
    if (cur_target) {   /* sceGuClear always clears 480x272: overwrite the canvas with a no-blend rect instead */
        unsigned col = pack_color(L, 1);
        canvas_maybe_resample(cur_target);   /* cleared: its pixels can move to a texture of its display size */
        if (!cur_target) return 0;
        VertC *v = sceGuGetMemory(4 * sizeof(VertC));
        float w = (float)cur_target->tiles[0].w, h = (float)cur_target->tiles[0].h;
        float xs[4] = {0, w, w, 0}, ys[4] = {0, 0, h, h};
        for (int i = 0; i < 4; i++) { v[i].x = xs[i]; v[i].y = ys[i]; v[i].z = 0; v[i].color = col; }
        poly_begin(); sceGuDisable(GU_BLEND);
        sceGuPixelMask(0); sceGuStencilOp(GU_KEEP, GU_KEEP, GU_REPLACE);
        sceGuStencilFunc(GU_ALWAYS, (col >> 24) & ~st_prot() >> 24, 0xFF);   /* stencil/alpha := requested alpha (stencil bits 0) */
        sceGuDrawArray(GU_TRIANGLE_FAN, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 4, 0, v);
        st_apply();
        sceGuEnable(GU_BLEND);
        return 0;
    }
    if (view_on) {   /* letterbox: the bars black, the view rectangle in the colour asked for */
        unsigned col = pack_color(L, 1);
        int ox = sc_x, oy = sc_y, ow = sc_w, oh = sc_h;
        sceGuScissor(0, 0, SCR_W, SCR_H);
        sceGuClearColor(0xFF000000);
        if (st_used) { sceGuPixelMask(0); sceGuClearStencil(0); sceGuClear(GU_COLOR_BUFFER_BIT | GU_STENCIL_BUFFER_BIT); st_apply(); }
        else sceGuClear(GU_COLOR_BUFFER_BIT);
        VertC *v = sceGuGetMemory(4 * sizeof(VertC));
        float x0 = (float)view_rx, y0 = (float)view_ry, x1 = (float)(view_rx + view_rw), y1 = (float)(view_ry + view_rh);
        float xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1};
        for (int i = 0; i < 4; i++) { v[i].x = xs[i]; v[i].y = ys[i]; v[i].z = 0; v[i].color = col | 0xFF000000u; }
        poly_begin(); sceGuDisable(GU_BLEND);
        sceGuDrawArray(GU_TRIANGLE_FAN, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 4, 0, v);
        sceGuEnable(GU_BLEND);
        set_scissor(ox, oy, ow, oh);
        return 0;
    }
    sceGuClearColor(pack_color(L, 1));
    if (st_used) { sceGuPixelMask(0); sceGuClearStencil(0); sceGuClear(GU_COLOR_BUFFER_BIT | GU_STENCIL_BUFFER_BIT); st_apply(); }
    else sceGuClear(GU_COLOR_BUFFER_BIT);
    return 0;
}
static int l_end(lua_State *L) {
    trace("finish");
    flush_batch();
    if (cur_target) { cur_target = NULL; sceGuDrawBufferList(GU_PSM_8888, (void *)(uintptr_t)screen_draw_off, 512); target_scissor(); }
    if (cur_blend < 0) { cur_blend = 0; apply_blend(0); }
    if (list_dropped) {   /* noted at most every 10 s */
        static unsigned long long last_note;
        unsigned long long now = sceKernelGetSystemTimeWide();
        if (now - last_note > 10000000ull) { psp_native_logf("display list full: %d draws dropped (frame %d)", list_dropped, frame_no); last_note = now; }
        list_dropped = 0;
    }
    unsigned ts0 = sceKernelGetSystemTimeLow();
    sceGuFinish(); trace("sync");
    gu_list_open = 0;
    sceGuSync(0, 0);
    unsigned ts1 = sceKernelGetSystemTimeLow(); prof_sync_us += ts1 - ts0;
    trace("vblank");   /* also marks "GE finished the frame" for a stall report */
    /* Wait for vblank only when the frame was shorter than one: the previous swap is then still
       pending. A longer frame has already passed a vblank, so waiting again only adds ~8 ms. */
    static unsigned long long last_swap = 0;
#ifndef PSP_SWAP_VSYNC
    if (lua_toboolean(L, 1) && sceKernelGetSystemTimeWide() - last_swap < 16700) sceDisplayWaitVblankStart();
#else
    wait_flip();   /* at most one flip in flight: the previous one must have happened before this swap */
#endif
    prof_vbl_us += sceKernelGetSystemTimeLow() - ts1;
    trace("swap");
    sceGuSwapBuffers();
    screen_draw_off = screen_draw_off ? 0 : 0x88000;
    last_swap = sceKernelGetSystemTimeWide();
#ifdef PSP_SWAP_VSYNC
    swap_vcount = sceDisplayGetVcount(); swap_pending = 1;
#endif
    frame_no++; engine_frame_count = frame_no;
    engine_mem_tick();
    { void audio_watch(void); audio_watch(); }
    scr_frame();
    return 0;
}
/* native.screen_rgba() -> 480*272*4 bytes (R, G, B, 255): the frame end_frame finished last, read from the uncached
   VRAM mirror. The swap has made that buffer the displayed one, so the display driver names it. */
static int l_screen_rgba(lua_State *L) {
    void *top = NULL; int bw = 0, fmt = 0;
    if (sceDisplayGetFrameBuf(&top, &bw, &fmt, PSP_DISPLAY_SETBUF_NEXTFRAME) != 0 || !top || bw < SCR_W) { lua_pushnil(L); return 1; }
    const volatile uint32_t *src = (const volatile uint32_t *)(((uintptr_t)top & 0x1FFFFFFFu) | 0x40000000u);
    luaL_Buffer b; luaL_buffinit(L, &b);
    uint32_t row[480];
    for (int y = 0; y < 272; y++) {
        for (int x = 0; x < 480; x++) row[x] = src[y * bw + x] | 0xFF000000u;
        luaL_addlstring(&b, (const char *)row, sizeof row);
    }
    luaL_pushresult(&b);
    return 1;
}
static int l_scissor(lua_State *L) { trace("scissor");
    flush_batch();
    if (lua_isnoneornil(L, 1)) { target_scissor(); return 0; }
    int x = (int)luaL_checknumber(L, 1), y = (int)luaL_checknumber(L, 2), w = (int)luaL_checknumber(L, 3), h = (int)luaL_checknumber(L, 4);
    if (view_on && !cur_target) {   /* game coordinates -> screen, kept inside the view rectangle */
        float fx0 = x * view_s + view_x, fy0 = y * view_s + view_y;
        float fx1 = (x + w) * view_s + view_x, fy1 = (y + h) * view_s + view_y;
        int x0 = (int)floorf(fx0 + 0.5f), y0 = (int)floorf(fy0 + 0.5f), x1 = (int)floorf(fx1 + 0.5f), y1 = (int)floorf(fy1 + 0.5f);
        if (x0 < view_rx) x0 = view_rx; if (y0 < view_ry) y0 = view_ry;
        if (x1 > view_rx + view_rw) x1 = view_rx + view_rw; if (y1 > view_ry + view_rh) y1 = view_ry + view_rh;
        x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    } else if (cur_target && !cur_target->rec && cur_target->ds != 1) {   /* canvas kept at display size */
        float d = cur_target->ds;
        int x0 = (int)floorf(x * d + 0.5f), y0 = (int)floorf(y * d + 0.5f), x1 = (int)floorf((x + w) * d + 0.5f), y1 = (int)floorf((y + h) * d + 0.5f);
        x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    }
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (w < 0) w = 0; if (h < 0) h = 0;
    set_scissor(x, y, w, h);
    return 0;
}
/* native.view(s, x, y, rx, ry, rw, rh): the virtual screen (see view_on); native.view() turns it off */
static int l_view(lua_State *L) {
    flush_batch();
    if (lua_isnoneornil(L, 1)) { view_on = 0; view_s = 1; view_x = view_y = 0; }
    else {
        view_on = 1; view_s = luaL_checknumber(L, 1); view_x = luaL_checknumber(L, 2); view_y = luaL_checknumber(L, 3);
        view_rx = (int)luaL_checknumber(L, 4); view_ry = (int)luaL_checknumber(L, 5);
        view_rw = (int)luaL_checknumber(L, 6); view_rh = (int)luaL_checknumber(L, 7);
    }
    target_scissor();
    return 0;
}
/* native.stencil_begin(op, value, keepvalues): what is drawn until stencil_end writes only the stencil
   (op: 0 replace, 1 increment, 2 decrement, 3 incrementwrap, 4 decrementwrap, 5 invert); without keepvalues
   the stencil of the target (inside the scissor) is set to 0 first, as LÖVE does. A recorded canvas has no GE
   target: its stencil draws are dropped. */
static int st_suppressed;
static int l_stencil_begin(lua_State *L) {
    flush_batch();
    static const int ops[6] = { GU_REPLACE, GU_INCR, GU_DECR, GU_INCR, GU_DECR, GU_INVERT };
    int op = (int)luaL_optinteger(L, 1, 0);
    st_op = ops[op < 0 || op > 5 ? 0 : op]; st_val = (int)luaL_optinteger(L, 2, 1); st_val &= 0xFF;
    if (cur_target && cur_target->rec) { st_suppressed = !suppress_draw; suppress_draw = 1; return 0; }
    st_used = 1;
    if (!lua_toboolean(L, 3)) {
        unsigned m = st_mask();
        float w = cur_target ? (float)cur_target->tiles[0].w : (float)SCR_W, h = cur_target ? (float)cur_target->tiles[0].h : (float)SCR_H;
        VertC *v = sceGuGetMemory(4 * sizeof(VertC));
        float xs[4] = {0, w, w, 0}, ys[4] = {0, 0, h, h};
        for (int i = 0; i < 4; i++) { v[i].x = xs[i]; v[i].y = ys[i]; v[i].z = 0; v[i].color = 0; }
        poly_begin();
        sceGuPixelMask(~(m << 24)); sceGuStencilFunc(GU_ALWAYS, 0, m); sceGuStencilOp(GU_REPLACE, GU_REPLACE, GU_REPLACE);
        sceGuDrawArray(GU_TRIANGLE_FAN, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 4, 0, v);
    }
    st_write = 1; st_apply();
    return 0;
}
static int l_stencil_end(lua_State *L) {
    (void)L; flush_batch();
    if (st_suppressed) { suppress_draw = 0; st_suppressed = 0; }
    st_write = 0; st_apply();
    return 0;
}
/* native.stencil_test([func, value]): func is the GE compare of value against the pixel's stencil (the Lua side
   turns LÖVE's "pixel compared to value" round); none = off */
static int l_stencil_test(lua_State *L) {
    flush_batch();
    if (lua_isnoneornil(L, 1)) st_func = -1;
    else { st_func = (int)luaL_checkinteger(L, 1); st_ref = (int)luaL_optinteger(L, 2, 0) & 0xFF; }
    if (st_used || st_func >= 0) { st_used = 1; st_apply(); }
    return 0;
}
/* native.shade(mode, amount, r, g, b): 0 off, 1 solid (r, g, b given: that colour, else the draw colour), 2 grey */
static int l_shade(lua_State *L) {
    flush_batch();
    shade_mode = (int)luaL_optinteger(L, 1, 0);
    shade_amt = (float)luaL_optnumber(L, 2, 1);
    shade_fixed = !lua_isnoneornil(L, 3);
    if (shade_fixed) shade_rgb = pack_color(L, 3) & 0xFFFFFFu;
    bound_px = NULL; bound_clut = NULL;   /* the next bind loads the palette again (grey copy or the real one) */
    return 0;
}
static int l_blend(lua_State *L) { trace("blend");
    flush_batch();
    int m = (int)luaL_checkinteger(L, 1);
    cur_blend = m >= 1 && m <= 4 ? m : 0;
    if (!(cur_target && cur_target->rec)) apply_blend(cur_blend);
    return 0;
}



/* ---------------------------------------------------------------- draw fast paths (draw-call cost)
   love.graphics.draw for Images, Canvases, Quads and SpriteBatches runs in one C call (native.gdraw_make), with
   no Lua wrapper in between; a native SpriteBatch keeps its sprites in C and draws them all in one call; circles,
   ellipses and outlined rectangles build their geometry here. Draw order, colour, blend mode, scissor, canvases,
   the transform stack and the virtual screen behave as in the general paths (everything still goes through
   emit_quad / col_reserve and the same batching). */
static inline float optnum(lua_State *L, int i, float def) {
    int t = lua_type(L, i);
    if (t == LUA_TNUMBER) return (float)lua_tonumber(L, i);
    if (t <= 0) return def;   /* none or nil */
    return (float)luaL_checknumber(L, i);
}
/* the transform args at i..i+8: x, y, r, sx, sy, ox, oy, kx, ky (LÖVE: T(x,y) R(r) S(sx,sy) K(kx,ky) T(-ox,-oy)) */
static void local_args(lua_State *L, int i, float *o) {
    float x = optnum(L, i, 0), y = optnum(L, i + 1, 0), r = optnum(L, i + 2, 0);
    float sx = optnum(L, i + 3, 1), sy = optnum(L, i + 4, sx);
    float ox = optnum(L, i + 5, 0), oy = optnum(L, i + 6, 0), kx = optnum(L, i + 7, 0), ky = optnum(L, i + 8, 0);
    float c = 1, s = 0;
    if (r != 0) { c = vfpu_cosf(r); s = vfpu_sinf(r); }
    o[0] = c * sx - s * sy * ky; o[1] = s * sx + c * sy * ky;
    o[2] = c * sx * kx - s * sy; o[3] = s * sx * kx + c * sy;
    o[4] = x - (o[0] * ox + o[2] * oy); o[5] = y - (o[1] * ox + o[3] * oy);
}
static inline void mat_mul(const float *A, const float *B, float *o) {   /* o = A * B */
    o[0] = A[0] * B[0] + A[2] * B[1]; o[1] = A[1] * B[0] + A[3] * B[1];
    o[2] = A[0] * B[2] + A[2] * B[3]; o[3] = A[1] * B[2] + A[3] * B[3];
    o[4] = A[0] * B[4] + A[2] * B[5] + A[4]; o[5] = A[1] * B[4] + A[3] * B[5] + A[5];
}
/* quad (qx,qy,qw,qh) of a texture in game pixels, through matrix m (local -> screen) */
static void emit_region(const Tex *t, float sx, float sy, float sw, float sh, const float *mm, unsigned col) {
    float m[6] = {mm[0], mm[1], mm[2], mm[3], mm[4], mm[5]};
    int lin = t->linear || (view_mode == 1 && sharp_linear(mat_scale(mm) / t->ds * target_final_scale()));
    if (t->ds != 1) {   /* stored smaller: the quad in texels, and one texel covers 1/ds game pixels */
        float d = t->ds, inv = 1.0f / d;
        sx *= d; sy *= d; sw *= d; sh *= d;
        m[0] *= inv; m[1] *= inv; m[2] *= inv; m[3] *= inv;
    }
    if (t->ntx == 1 && t->nty == 1) {
        const Tile *k = &t->tiles[0];
        float ix0 = FMAX(sx, 0), iy0 = FMAX(sy, 0), ix1 = FMIN(sx + sw, k->w), iy1 = FMIN(sy + sh, k->h);
        if (ix1 > ix0 && iy1 > iy0) emit_quad(k, lin, ix0, iy0, ix1, iy1, ix0 - sx, iy0 - sy, ix1 - sx, iy1 - sy, m, col);
        return;
    }
    for (int ty = 0; ty < t->nty; ty++) for (int tx = 0; tx < t->ntx; tx++) {
        const Tile *k = &t->tiles[ty * t->ntx + tx];
        float ix0 = FMAX(sx, k->x0), iy0 = FMAX(sy, k->y0);
        float ix1 = FMIN(sx + sw, k->x0 + k->w), iy1 = FMIN(sy + sh, k->y0 + k->h);
        if (ix1 <= ix0 || iy1 <= iy0) continue;
        emit_quad(k, lin, ix0 - k->x0, iy0 - k->y0, ix1 - k->x0, iy1 - k->y0,
                  ix0 - sx, iy0 - sy, ix1 - sx, iy1 - sy, m, col);
    }
}

/* ---- native SpriteBatch: sprites = quad + local matrix + colour (RGBA8, white = none), drawn in one call */
typedef struct { float qx, qy, qw, qh; float m[6]; unsigned col; float bb[4]; } Spr;   /* bb: its box in batch space */
/* sprites are culled against the scissor in chunks of SB_CHUNK (their joint box, built when the batch is drawn after a
   change), so a whole tile map in one batch costs about its visible part; the order of the sprites is kept */
#define SB_CHUNK 32
typedef struct { Spr *s; int n, cap; unsigned col; int r0, rn; float *cb; int ncb, dirty; } SBatch;   /* col: the colour add() records; r0/rn: draw range (rn < 0: all) */
static int sb_gc(lua_State *L) { SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb"); free(b->s); free(b->cb); b->s = NULL; b->cb = NULL; b->n = b->cap = b->ncb = 0; return 0; }
static void spr_box(Spr *p) {
    float xs[4] = {0, p->qw, p->qw, 0}, ys[4] = {0, 0, p->qh, p->qh};
    p->bb[0] = p->bb[1] = 1e30f; p->bb[2] = p->bb[3] = -1e30f;
    for (int i = 0; i < 4; i++) {
        float X = p->m[0] * xs[i] + p->m[2] * ys[i] + p->m[4], Y = p->m[1] * xs[i] + p->m[3] * ys[i] + p->m[5];
        p->bb[0] = FMIN(p->bb[0], X); p->bb[1] = FMIN(p->bb[1], Y); p->bb[2] = FMAX(p->bb[2], X); p->bb[3] = FMAX(p->bb[3], Y);
    }
}
static int sb_reserve(SBatch *b, int n) {
    if (n <= b->cap) return 1;
    int cap = b->cap ? b->cap : 16;
    while (cap < n) cap *= 2;
    Spr *s = realloc(b->s, (size_t)cap * sizeof(Spr));
    if (!s) return 0;
    b->s = s; b->cap = cap; return 1;
}
/* native.sb_new([size]) -> sb */
static int l_sb_new(lua_State *L) {
    int cap = (int)luaL_optinteger(L, 1, 0);
    SBatch *b = lua_newuserdata(L, sizeof(SBatch)); memset(b, 0, sizeof *b);
    b->col = 0xFFFFFFFFu; b->rn = -1;
    luaL_getmetatable(L, "lovepsp.sb"); lua_setmetatable(L, -2);
    if (cap > 0 && cap < 1000000) sb_reserve(b, cap);
    return 1;
}
/* the slot for id (1-based; 0 = append) or NULL; *out_id = its index */
static Spr *sb_slot(lua_State *L, SBatch *b, int id, int *out_id) {
    if (id == 0) {
        if (!sb_reserve(b, b->n + 1)) luaL_error(L, "SpriteBatch: out of memory");
        *out_id = ++b->n; return &b->s[b->n - 1];
    }
    if (id < 1 || id > b->n) return NULL;
    *out_id = id; return &b->s[id - 1];
}
/* native.sb_add(sb, id, qx, qy, qw, qh, x, y, r, sx, sy, ox, oy, kx, ky) -> id   (id 0 = add) */
static int l_sb_add(lua_State *L) {
    SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb");
    int id;
    Spr *p = sb_slot(L, b, (int)luaL_checkinteger(L, 2), &id);
    if (!p) return 0;
    p->qx = luaL_checknumber(L, 3); p->qy = luaL_checknumber(L, 4); p->qw = luaL_checknumber(L, 5); p->qh = luaL_checknumber(L, 6);
    local_args(L, 7, p->m);
    p->col = b->col; spr_box(p); b->dirty = 1;
    lua_pushinteger(L, id); return 1;
}
/* native.sb_addm(sb, id, qx, qy, qw, qh, a, b, c, d, e, f) -> id   (a love.math Transform) */
static int l_sb_addm(lua_State *L) {
    SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb");
    int id;
    Spr *p = sb_slot(L, b, (int)luaL_checkinteger(L, 2), &id);
    if (!p) return 0;
    p->qx = luaL_checknumber(L, 3); p->qy = luaL_checknumber(L, 4); p->qw = luaL_checknumber(L, 5); p->qh = luaL_checknumber(L, 6);
    getm(L, 7, p->m);
    p->col = b->col; spr_box(p); b->dirty = 1;
    lua_pushinteger(L, id); return 1;
}
static int l_sb_clear(lua_State *L) { SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb"); b->n = 0; b->dirty = 1; return 0; }
static int l_sb_count(lua_State *L) { SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb"); lua_pushinteger(L, b->n); lua_pushinteger(L, b->cap); return 2; }
static int l_sb_reserve(lua_State *L) { SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb"); int n = (int)luaL_checkinteger(L, 2); if (n > 0 && n < 1000000) sb_reserve(b, n); return 0; }
/* native.sb_color(sb, r, g, b, a) (0..1) or sb_color(sb): the colour later add/set calls record */
static int l_sb_color(lua_State *L) {
    SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb");
    b->col = lua_isnoneornil(L, 2) ? 0xFFFFFFFFu : pack4(luaL_checknumber(L, 2), luaL_checknumber(L, 3), luaL_checknumber(L, 4), optnum(L, 5, 1));
    return 0;
}
/* native.sb_range(sb, start, count) (1-based) or sb_range(sb): the sprites draw() draws */
static int l_sb_range(lua_State *L) {
    SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb");
    if (lua_isnoneornil(L, 2)) { b->r0 = 0; b->rn = -1; return 0; }
    int s = (int)luaL_checkinteger(L, 2), n = (int)luaL_checkinteger(L, 3);
    if (s < 1 || n < 1) return luaL_error(L, "invalid draw range");
    b->r0 = s - 1; b->rn = n;
    return 0;
}
static void sb_draw(SBatch *b, const Tex *t, const float *local) {
    prof_calls++;
    if (suppress_draw || !t || !t->tiles || !b->n) return;
    float em[6], o[6];
    mat_mul(eff_matrix(em), local, o);
    unsigned base = pack4(cur_r, cur_g, cur_b, cur_a);
    int i0 = b->r0, i1 = b->n;
    if (b->rn >= 0 && i0 + b->rn < i1) i1 = i0 + b->rn;
    unsigned lastc = 0xFFFFFFFFu, lastp = base;
    if (b->dirty) {   /* chunk boxes */
        int nc = (b->n + SB_CHUNK - 1) / SB_CHUNK;
        float *cb = realloc(b->cb, (size_t)(nc ? nc : 1) * 4 * sizeof(float));
        if (cb) {
            b->cb = cb; b->ncb = nc;
            for (int c = 0; c < nc; c++) {
                float *q = &cb[c * 4]; q[0] = q[1] = 1e30f; q[2] = q[3] = -1e30f;
                int e = (c + 1) * SB_CHUNK < b->n ? (c + 1) * SB_CHUNK : b->n;
                for (int i = c * SB_CHUNK; i < e; i++) {
                    const float *bb = b->s[i].bb;
                    q[0] = FMIN(q[0], bb[0]); q[1] = FMIN(q[1], bb[1]); q[2] = FMAX(q[2], bb[2]); q[3] = FMAX(q[3], bb[3]);
                }
            }
            b->dirty = 0;
        }
    }
    /* the scissor rectangle in batch space when the batch is drawn unrotated (else no culling here; emit_quad still
       drops quads outside it) */
    int cull = !b->dirty && o[1] == 0 && o[2] == 0 && o[0] != 0 && o[3] != 0;
    float vx0 = 0, vy0 = 0, vx1 = 0, vy1 = 0;
    if (cull) {
        float ax = (sc_x - o[4]) / o[0], bx = (sc_x + sc_w - o[4]) / o[0], ay = (sc_y - o[5]) / o[3], by = (sc_y + sc_h - o[5]) / o[3];
        vx0 = FMIN(ax, bx); vx1 = FMAX(ax, bx); vy0 = FMIN(ay, by); vy1 = FMAX(ay, by);
    }
    for (int i = i0; i < i1; i++) {
        if (cull) {
            if ((i % SB_CHUNK) == 0 || i == i0) {
                const float *q = &b->cb[(i / SB_CHUNK) * 4];
                if (q[2] <= vx0 || q[0] >= vx1 || q[3] <= vy0 || q[1] >= vy1) { i = (i / SB_CHUNK + 1) * SB_CHUNK - 1; continue; }
            }
            const float *bb = b->s[i].bb;
            if (bb[2] <= vx0 || bb[0] >= vx1 || bb[3] <= vy0 || bb[1] >= vy1) continue;
        }
        const Spr *p = &b->s[i];
        unsigned col = base;
        if (p->col != 0xFFFFFFFFu) {
            if (p->col != lastc) {
                lastc = p->col;
                lastp = pack4(cur_r * (p->col & 255) / 255.0f, cur_g * (p->col >> 8 & 255) / 255.0f,
                              cur_b * (p->col >> 16 & 255) / 255.0f, cur_a * (p->col >> 24) / 255.0f);
            }
            col = lastp;
        }
        float m[6]; mat_mul(o, p->m, m);
        emit_region(t, p->qx, p->qy, p->qw, p->qh, m, col);
    }
}
/* native.sb_draw(sb, tex, x, y, r, sx, sy, ox, oy, kx, ky) */
static int l_sb_draw(lua_State *L) {
    SBatch *b = luaL_checkudata(L, 1, "lovepsp.sb");
    const Tex *t = lua_isnil(L, 2) ? NULL : luaL_checkudata(L, 2, "lovepsp.tex");
    float l[6]; local_args(L, 3, l);
    sb_draw(b, t, l);
    return 0;
}

/* ---- love.graphics.draw in C: native.gdraw_make(fallback, Image, Canvas, Quad, SpriteBatch) -> draw.
   Images and Canvases (with or without a Quad) and native SpriteBatches are drawn here; anything else (Text,
   Mesh, particle systems, a love.math Transform argument, ...) goes to the Lua fallback with the same arguments. */
enum { GD_SLOW = 1, GD_IMAGE, GD_CANVAS, GD_QUAD, GD_SB, GD_K_NULL, GD_K_TEX, GD_K_SF, GD_K_LINEAR, GD_K_W, GD_K_H,
       GD_K_X, GD_K_Y, GD_K_N, GD_K_IMAGE, GD_NUP = GD_K_IMAGE };
static const char *const gd_keys[] = { "_null", "_tex", "_sf", "linear", "w", "h", "x", "y", "_n", "_image" };
#define GD_UP(i) lua_upvalueindex(i)
static inline void gd_get(lua_State *L, int tbl, int key) { lua_pushvalue(L, GD_UP(key)); lua_rawget(L, tbl); }
static inline float gd_num(lua_State *L, int tbl, int key) { gd_get(L, tbl, key); float v = (float)lua_tonumber(L, -1); lua_pop(L, 1); return v; }
/* the texture of an Image / Canvas table at idx (NULL: draws nothing); applies a shared texture's filter */
static Tex *gd_tex(lua_State *L, int idx) {
    gd_get(L, idx, GD_K_NULL); int null = lua_toboolean(L, -1); lua_pop(L, 1);
    if (null) return NULL;
    gd_get(L, idx, GD_K_TEX); Tex *t = lua_touserdata(L, -1); lua_pop(L, 1);
    if (!t) return NULL;
    gd_get(L, idx, GD_K_SF); int sf = lua_toboolean(L, -1); lua_pop(L, 1);
    if (sf) { gd_get(L, idx, GD_K_LINEAR); t->linear = lua_toboolean(L, -1); lua_pop(L, 1); }
    return t;
}
static int l_gdraw_body(lua_State *L);
static int l_gdraw_(lua_State *L);
static int l_gdraw(lua_State *L) { LP_T0; int r = l_gdraw_(L); LP_ADD(LP_GDRAW); return r; }
static int l_gdraw_(lua_State *L) {
    if (!prof_on) return l_gdraw_body(L);
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = l_gdraw_body(L);
    prof_api_us += sceKernelGetSystemTimeLow() - t0;
    return r;
}
static int l_gdraw_body(lua_State *L) {
    int top = lua_gettop(L);
    if (lua_type(L, 1) != LUA_TTABLE || !lua_getmetatable(L, 1)) goto slow;
    int kind = lua_rawequal(L, -1, GD_UP(GD_IMAGE)) || lua_rawequal(L, -1, GD_UP(GD_CANVAS)) ? 1 : lua_rawequal(L, -1, GD_UP(GD_SB)) ? 2 : 0;
    lua_pop(L, 1);
    if (!kind) goto slow;
    int a = 2;   /* first transform argument */
    float qx = 0, qy = 0, qw = 0, qh = 0; int quad = 0;
    if (lua_type(L, 2) == LUA_TTABLE) {
        if (kind != 1 || !lua_getmetatable(L, 2)) goto slow;
        int isq = lua_rawequal(L, -1, GD_UP(GD_QUAD)); lua_pop(L, 1);
        if (!isq) goto slow;                                        /* a Transform */
        if (lua_type(L, 3) == LUA_TTABLE) goto slow;                /* draw(img, quad, transform) */
        qx = gd_num(L, 2, GD_K_X); qy = gd_num(L, 2, GD_K_Y); qw = gd_num(L, 2, GD_K_W); qh = gd_num(L, 2, GD_K_H);
        quad = 1; a = 3;
    }
    if (kind == 1) {
        prof_calls++;
        if (suppress_draw) return 0;
        Tex *t = gd_tex(L, 1);
        if (!t || (!t->tiles && !t->rec)) return 0;
        if (!quad) { qw = gd_num(L, 1, GD_K_W); qh = gd_num(L, 1, GD_K_H); }
        float l[6], em[6], m[6]; local_args(L, a, l);
        mat_mul(eff_matrix(em), l, m);
        note_canvas_draw(t, m);
        if (t->rec) { prof_calls--; rec_draw(t, qx, qy, qw, qh, m, pack4(cur_r, cur_g, cur_b, cur_a)); return 0; }
        emit_region(t, qx, qy, qw, qh, m, pack4(cur_r, cur_g, cur_b, cur_a));
        return 0;
    }
    /* SpriteBatch table: _n = the C batch, _image = its Image / Canvas */
    gd_get(L, 1, GD_K_N); SBatch *b = lua_touserdata(L, -1); lua_pop(L, 1);   /* set only by the native newSpriteBatch */
    if (!b) goto slow;
    gd_get(L, 1, GD_K_IMAGE);
    int ii = lua_gettop(L);
    Tex *t = lua_type(L, ii) == LUA_TTABLE ? gd_tex(L, ii) : NULL;
    lua_pop(L, 1);
    if (!t) { prof_calls++; return 0; }
    float l[6]; local_args(L, 2, l);
    sb_draw(b, t, l);
    return 0;
slow:
    lua_pushvalue(L, GD_UP(GD_SLOW));
    lua_insert(L, 1);
    lua_call(L, top, LUA_MULTRET);
    return lua_gettop(L);
}
static int l_gdraw_make(lua_State *L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_settop(L, 5);
    for (int i = 0; i < 10; i++) lua_pushstring(L, gd_keys[i]);
    lua_pushcclosure(L, l_gdraw, GD_NUP);
    return 1;
}

/* ---- shapes in C (the same geometry the Lua versions built: a fan for fills, one line quad per edge) */
static void line_quad(float x1, float y1, float x2, float y2, float lw) {
    float dx = x2 - x1, dy = y2 - y1, len = sqrtf(dx * dx + dy * dy);
    if (len == 0) return;
    float nx = -dy / len * lw / 2, ny = dx / len * lw / 2;
    float px[4] = {x1 + nx, x2 + nx, x2 - nx, x1 - nx}, py[4] = {y1 + ny, y2 + ny, y2 - ny, y1 - ny};
    quad4(px, py);
}
/* native.rect_line(x, y, w, h, lw) */
/* love.graphics.rectangle in C (native.rect_make(fallback)): "fill" / "line" without rounded corners; anything else
   goes to the Lua fallback. The line width is mirrored here by native.line_width. */
static float api_linew = 1;
static int l_line_width(lua_State *L) { api_linew = (float)luaL_checknumber(L, 1); return 0; }
static void line_quad(float x1, float y1, float x2, float y2, float lw);
static int l_rectk_body(lua_State *L);
static int l_rectk(lua_State *L) {
    if (!prof_on) return l_rectk_body(L);
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = l_rectk_body(L);
    prof_api_us += sceKernelGetSystemTimeLow() - t0;
    return r;
}
static int l_rectk_body(lua_State *L) {
    size_t n; const char *mode = lua_tolstring(L, 1, &n);
    int t6 = lua_type(L, 6);
    if (mode && (t6 <= 0 || (t6 == LUA_TNUMBER && lua_tonumber(L, 6) <= 0)) && lua_type(L, 2) == LUA_TNUMBER && lua_type(L, 3) == LUA_TNUMBER
        && lua_type(L, 4) == LUA_TNUMBER && lua_type(L, 5) == LUA_TNUMBER) {
        float x = lua_tonumber(L, 2), y = lua_tonumber(L, 3), w = lua_tonumber(L, 4), h = lua_tonumber(L, 5);
        if (n == 4 && !memcmp(mode, "fill", 4)) {
            float px[4] = {x, x + w, x + w, x}, py[4] = {y, y, y + h, y + h};
            quad4(px, py); return 0;
        }
        if (n == 4 && !memcmp(mode, "line", 4)) {
            float lw = api_linew;
            line_quad(x, y, x + w, y, lw); line_quad(x + w, y, x + w, y + h, lw);
            line_quad(x + w, y + h, x, y + h, lw); line_quad(x, y + h, x, y, lw);
            return 0;
        }
    }
    int top = lua_gettop(L);
    lua_pushvalue(L, lua_upvalueindex(1)); lua_insert(L, 1);
    lua_call(L, top, 0);
    return 0;
}
static int l_rect_make(lua_State *L) { luaL_checktype(L, 1, LUA_TFUNCTION); lua_pushvalue(L, 1); lua_pushcclosure(L, l_rectk, 1); return 1; }
static int l_rect_line(lua_State *L) {
    float x = luaL_checknumber(L, 1), y = luaL_checknumber(L, 2), w = luaL_checknumber(L, 3), h = luaL_checknumber(L, 4), lw = luaL_checknumber(L, 5);
    line_quad(x, y, x + w, y, lw); line_quad(x + w, y, x + w, y + h, lw);
    line_quad(x + w, y + h, x, y + h, lw); line_quad(x, y + h, x, y, lw);
    return 0;
}
/* native.ellipse(fill, x, y, rx, ry, segs, lw): points at angle 2*pi*i/segs, filled as a fan or outlined */
static int l_ellipse(lua_State *L) {
    int fill = lua_toboolean(L, 1);
    float x = luaL_checknumber(L, 2), y = luaL_checknumber(L, 3), rx = luaL_checknumber(L, 4), ry = optnum(L, 5, rx);
    int segs = (int)optnum(L, 6, 24); float lw = optnum(L, 7, 1);
    if (segs < 3) { if (fill) { prof_calls++; return 0; } if (segs < 1) return 0; }
    if (segs > 1024) segs = 1024;
    if (fill) {
        prof_calls++;
        if (suppress_draw) return 0;
        unsigned col = pack4(cur_r, cur_g, cur_b, cur_a);
        VertC *v = col_reserve((segs - 2) * 3);
        float em[6]; const float *E = eff_matrix(em);
        VertC first, prev, cur;
        for (int i = 0; i < segs; i++) {
            float a = 6.28318530718f * i / segs, px = x + vfpu_cosf(a) * rx, py = y + vfpu_sinf(a) * ry;
            cur.x = E[0] * px + E[2] * py + E[4]; cur.y = E[1] * px + E[3] * py + E[5]; cur.z = 0; cur.color = col;
            if (i == 0) first = cur;
            else if (i >= 2) { *v++ = first; *v++ = prev; *v++ = cur; }
            prev = cur;
        }
        nbc += (segs - 2) * 3;
        return 0;
    }
    float px0 = x + rx, py0 = y, lx = px0, ly = py0;
    for (int i = 1; i <= segs; i++) {
        float nx, ny;
        if (i == segs) { nx = px0; ny = py0; }
        else { float a = 6.28318530718f * i / segs; nx = x + vfpu_cosf(a) * rx; ny = y + vfpu_sinf(a) * ry; }
        line_quad(lx, ly, nx, ny, lw); lx = nx; ly = ny;
    }
    return 0;
}
/* native.set_color255(r, g, b[, a]) or ({r, g, b[, a]}): colours in 0-255 (LÖVE 0.10 games), clamped; a non-number
   is 0, alpha defaults to 255 */
static float c255(lua_State *L, int i, float def) {
    if (lua_isnoneornil(L, i) || (lua_isboolean(L, i) && !lua_toboolean(L, i))) return def;
    float v = (float)lua_tonumber(L, i) / 255.0f;
    return v < 0 ? 0 : v > 1 ? 1 : v;
}
static int l_set_color255(lua_State *L) {
    if (lua_istable(L, 1)) {
        lua_rawgeti(L, 1, 1); lua_rawgeti(L, 1, 2); lua_rawgeti(L, 1, 3); lua_rawgeti(L, 1, 4);
        cur_r = c255(L, -4, 0); cur_g = c255(L, -3, 0); cur_b = c255(L, -2, 0); cur_a = c255(L, -1, 1);
        return 0;
    }
    cur_r = c255(L, 1, 0); cur_g = c255(L, 2, 0); cur_b = c255(L, 3, 0); cur_a = c255(L, 4, 1);
    return 0;
}

/* -------------------------------------------------------------------- fonts */
#define GLYPH_START 256
typedef struct { int cp; int has; float xoff, yoff, w, h, adv; int page; float u0, v0, u1, v1; } Glyph;
typedef struct { Tile tile; int cx, cy, rowh; } Page;
typedef struct Font {
    unsigned char *data; stbtt_fontinfo info; size_t bytes;
    float lscale, rscale, ratio, ascent, descent, lineh;
    Page *pages; int npages; Glyph *glyphs;
    int linear;   /* texture filter for the glyph pages (LÖVE: the default filter when the font was made) */
    int kern_none;                                   /* the font has no kerning tables at all */
    struct { int a, b; float v; } kc[256];           /* kerning pair cache (stbtt looks pairs up in the font) */
    float size, rsize;                               /* LÖVE size; the pixel size the glyphs are rasterised at */
    int autoraster;                                  /* glyphs follow the size the text appears at (font_variant) */
    struct Font *var[3]; int nvar;                   /* the same font rasterised at other sizes (share data/info) */
    int psz, nhash, nglyph;                                  /* glyph page side (256 for small glyphs, else 512); hash slots */
} Font;

static void font_file_put(unsigned char *d);
static void font_free_pages(Font *f) {
    for (int i = 0; i < f->npages; i++) free(f->pages[i].tile.px);
    free(f->pages); free(f->glyphs); f->pages = NULL; f->glyphs = NULL; f->npages = 0;
    font_bytes_total -= f->bytes; f->bytes = 0;
}
static int font_gc(lua_State *L) {
    Font *f = luaL_checkudata(L, 1, "lovepsp.font");
    for (int i = 0; i < f->nvar; i++) { font_free_pages(f->var[i]); free(f->var[i]); }
    f->nvar = 0;
    for (int i = 0; i < f->npages; i++) free(f->pages[i].tile.px);
    free(f->pages); free(f->glyphs); font_file_put(f->data); f->pages = NULL; f->glyphs = NULL; f->data = NULL;
    font_bytes_total -= f->bytes; f->bytes = 0;
    return 0;
}
static int l_font_load_(lua_State *L);
static int l_font_load(lua_State *L) {
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = l_font_load_(L);
    prof_note_load(&prof_font_us, t0, luaL_checkstring(L, 1));
    return r;
}
/* TTF files are read once and shared by every size of the font (DUD makes ~25 fonts from 5 files) */
typedef struct { char path[200]; unsigned char *data; long len; int refs; } FontFile;
static FontFile font_files[16];
static unsigned char *font_file_get(const char *path, long *len) {
    for (int i = 0; i < 16; i++) if (font_files[i].refs && !strcmp(font_files[i].path, path)) { font_files[i].refs++; *len = font_files[i].len; return font_files[i].data; }
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    unsigned char *d = n > 0 ? malloc(n) : NULL;
    if (!d || fread(d, 1, n, fp) != (size_t)n) { fclose(fp); free(d); return NULL; }
    fclose(fp);
    *len = n;
    for (int i = 0; i < 16; i++) if (!font_files[i].refs && strlen(path) < sizeof font_files[i].path) {
        strcpy(font_files[i].path, path); font_files[i].data = d; font_files[i].len = n; font_files[i].refs = 1;
        font_bytes_total += n;
        return d;
    }
    return d;   /* table full: owned by the one font (font_file_put frees an unknown block) */
}
static void font_file_put(unsigned char *d) {
    if (!d) return;
    for (int i = 0; i < 16; i++) if (font_files[i].refs && font_files[i].data == d) {
        if (--font_files[i].refs == 0) { font_bytes_total -= font_files[i].len; free(d); font_files[i].data = NULL; }
        return;
    }
    free(d);
}
static int l_font_load_(lua_State *L) { trace("fontload");
    const char *path = luaL_checkstring(L, 1);
    float size = luaL_checknumber(L, 2), rsize = luaL_optnumber(L, 3, size);
    int linear = lua_isnoneornil(L, 4) ? 1 : lua_toboolean(L, 4);
    long len = 0;
    unsigned char *data = font_file_get(path, &len);
    if (!data) { lua_pushnil(L); lua_pushfstring(L, "cannot read %s", path); return 2; }
    Font *f = lua_newuserdata(L, sizeof(Font)); memset(f, 0, sizeof *f);
    luaL_getmetatable(L, "lovepsp.font"); lua_setmetatable(L, -2);
    f->data = data;
    if (!stbtt_InitFont(&f->info, f->data, stbtt_GetFontOffsetForIndex(f->data, 0))) { lua_pushnil(L); lua_pushstring(L, "bad font"); return 2; }
    f->kern_none = !f->info.kern && !f->info.gpos;
    /* LÖVE sizes a TrueType font by its em (FreeType FT_Set_Pixel_Sizes), not by ascent - descent, and rounds the
       metrics like FreeType: ascent up, descent down, line height to nearest. ScaleForPixelHeight made fonts
       whose ascent - descent is smaller than the em (monogram: 810 of 1024) 26% too large. */
    f->lscale = stbtt_ScaleForMappingEmToPixels(&f->info, size);
    f->rscale = stbtt_ScaleForMappingEmToPixels(&f->info, rsize);
    f->ratio = f->lscale / f->rscale;
    int a, d, g; stbtt_GetFontVMetrics(&f->info, &a, &d, &g);
    f->ascent = ceilf(a * f->lscale); f->descent = floorf(d * f->lscale); f->lineh = floorf((a - d + g) * f->lscale + 0.5f);
    f->glyphs = calloc(GLYPH_START, sizeof(Glyph)); f->nhash = GLYPH_START;
    f->psz = rsize <= 20 ? 256 : TILE_MAX;   /* a 256x256 page holds ~150 glyphs of up to 20 px: 256 KB, not 1 MB */
    f->bytes += GLYPH_START * sizeof(Glyph); font_bytes_total += GLYPH_START * sizeof(Glyph);
    f->linear = linear;
    f->size = size; f->rsize = rsize; f->autoraster = lua_isnoneornil(L, 5) ? 1 : lua_toboolean(L, 5);
    lua_pushnumber(L, f->ascent); lua_pushnumber(L, f->descent); lua_pushnumber(L, f->lineh);
    return 4;
}
/* Glyph pages are 8-bit coverage through a palette of white at alpha 0..255 (T8 + CLUT): a quarter of the memory
   and texture bandwidth of RGBA, the same picture. */
static uint32_t glyph_clut[256] __attribute__((aligned(64)));
static Page *font_new_page(Font *f) {
    if (!glyph_clut[255]) {
        for (int i = 0; i < 256; i++) glyph_clut[i] = ((uint32_t)i << 24) | 0x00FFFFFF;
        sceKernelDcacheWritebackRange(glyph_clut, sizeof glyph_clut);
    }
    /* out of memory: NULL (font_glyph skips that character this time and tries again on the next draw) */
    int z = f->psz;
    void *px = memalign(64, (size_t)z * z);
    if (!px) return NULL;
    Page *pages = realloc(f->pages, (f->npages + 1) * sizeof(Page));
    if (!pages) { free(px); return NULL; }
    f->pages = pages;
    Page *p = &f->pages[f->npages++]; memset(p, 0, sizeof *p);
    p->tile.pw = p->tile.ph = z; p->tile.w = p->tile.h = z;
    p->tile.fmt = 1; p->tile.clut = glyph_clut; p->tile.swz = 0;   /* glyphs are written into it as they come */
    p->tile.px = px;
    memset(p->tile.px, 0, (size_t)z * z);
    sceKernelDcacheWritebackRange(p->tile.px, (size_t)z * z);   /* once per page: the GE sees zeros around glyphs */
    font_bytes_total += z * z; f->bytes += z * z;
    p->cx = p->cy = 1; p->rowh = 0;
    return p;
}
/* the glyph table starts small and doubles at 3/4 full (a font with ~100 glyphs: 256 slots, 12 KB, not 4096) */
static void font_grow(Font *f) {
    unsigned nh = (unsigned)f->nhash * 2;
    Glyph *ng = calloc(nh, sizeof(Glyph));
    if (!ng) return;
    for (int i = 0; i < f->nhash; i++) if (f->glyphs[i].has) {
        unsigned h = ((unsigned)f->glyphs[i].cp * 2654435761u) % nh;
        while (ng[h].has) h = (h + 1) % nh;
        ng[h] = f->glyphs[i];
    }
    font_bytes_total += (nh - f->nhash) * sizeof(Glyph); f->bytes += (nh - f->nhash) * sizeof(Glyph);
    free(f->glyphs); f->glyphs = ng; f->nhash = (int)nh;
}
static Glyph *font_glyph(Font *f, int cp) {
    if (f->nglyph * 4 >= f->nhash * 3) font_grow(f);
    unsigned nh = (unsigned)f->nhash, z = (unsigned)f->psz;
    unsigned h = ((unsigned)cp * 2654435761u) % nh;
    for (unsigned probe = 0; probe < nh; probe++, h = (h + 1) % nh) {
        Glyph *g = &f->glyphs[h];
        if (g->has && g->cp == cp) return g;
        if (!g->has) {
            g->has = 1; g->cp = cp; f->nglyph++;
            int adv, lsb; stbtt_GetCodepointHMetrics(&f->info, cp, &adv, &lsb);
            g->adv = floorf(adv * f->lscale + 0.5f);   /* whole pixels, as FreeType's hinted advances in LÖVE */
            int x0, y0, x1, y1; stbtt_GetCodepointBitmapBox(&f->info, cp, f->rscale, f->rscale, &x0, &y0, &x1, &y1);
            int bw = x1 - x0, bh = y1 - y0;
            g->page = -1;
            if (bw > 0 && bh > 0 && bw + 2 > (int)z && z < TILE_MAX && f->npages == 0) f->psz = z = TILE_MAX;   /* a glyph too big for a small page */
            if (bw > 0 && bh > 0 && bw + 2 <= (int)z && bh + 2 <= (int)z) {
                Page *p = f->npages ? &f->pages[f->npages - 1] : font_new_page(f);
                if (p && p->cx + bw + 1 > (int)z) { p->cx = 1; p->cy += p->rowh + 1; p->rowh = 0; }
                if (p && p->cy + bh + 1 > (int)z) { p = font_new_page(f); }
                if (!p) { g->has = 0; f->nglyph--; return NULL; }   /* no room for its picture: tried again next time */
                unsigned char *pg = (unsigned char *)p->tile.px;
                stbtt_MakeCodepointBitmap(&f->info, pg + (size_t)p->cy * z + p->cx, bw, bh, (int)z, f->rscale, f->rscale, cp);
                /* only the glyph's own rectangle leaves the data cache (the whole page per glyph cost ~ms on hardware) */
                for (int y = 0; y < bh; y++) sceKernelDcacheWritebackRange(pg + (size_t)(p->cy + y) * z + p->cx, (size_t)bw);
                prof_wb_bytes += (unsigned)bh * bw;
                g->page = f->npages - 1;
                g->u0 = (float)p->cx; g->v0 = (float)p->cy; g->u1 = (float)(p->cx + bw); g->v1 = (float)(p->cy + bh);
                g->xoff = x0 * f->ratio; g->yoff = y0 * f->ratio; g->w = bw * f->ratio; g->h = bh * f->ratio;
                p->cx += bw + 1; if (bh > p->rowh) p->rowh = bh;
            }
            return g;
        }
    }
    return NULL;
}
static int utf8_next(const unsigned char **s) {
    const unsigned char *p = *s; int c = *p++;
    if (c < 0x80) { *s = p; return c; }
    int n = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : 1; int cp = c & (0x3F >> n);
    while (n-- && (*p & 0xC0) == 0x80) cp = (cp << 6) | (*p++ & 0x3F);
    *s = p; return cp;
}
/* kerning of the pair (a, b): stbtt searches the kern / GPOS tables on every call (most of a print's cost), so
   pairs are cached per font (direct-mapped, 256 entries) */
static float kern_adv(Font *f, int a, int b) {
    if (!a || f->kern_none) return 0;
    unsigned h = ((unsigned)a * 31u + (unsigned)b * 2654435761u) >> 24;
    if (f->kc[h].a == a && f->kc[h].b == b) return f->kc[h].v;
    float v = stbtt_GetCodepointKernAdvance(&f->info, a, b) * f->lscale;
    f->kc[h].a = a; f->kc[h].b = b; f->kc[h].v = v;
    return v;
}

static int l_font_width(lua_State *L) { trace("fwidth");
    Font *f = luaL_checkudata(L, 1, "lovepsp.font");
    const unsigned char *s = (const unsigned char *)luaL_checkstring(L, 2);
    float w = 0, best = 0; int prev = 0;
    while (*s) {
        int cp = utf8_next(&s);
        if (cp == '\n') { if (w > best) best = w; w = 0; prev = 0; continue; }
        Glyph *g = font_glyph(f, cp); if (!g) continue;
        w += g->adv + kern_adv(f, prev, cp); prev = cp;
    }
    lua_pushnumber(L, w > best ? w : best);
    return 1;
}
static int l_font_has(lua_State *L) {
    Font *f = luaL_checkudata(L, 1, "lovepsp.font");
    const unsigned char *s = (const unsigned char *)luaL_checkstring(L, 2);
    while (*s) { int cp = utf8_next(&s); if (!stbtt_FindGlyphIndex(&f->info, cp)) { lua_pushboolean(L, 0); return 1; } }
    lua_pushboolean(L, 1); return 1;
}
/* native.font_draw(font, str, x,y,r,sx,sy,ox,oy, lx,ly, [cr,cg,cb,ca]) ; origin = top-left of the text line.
   lx,ly offset the pen in local space; cr..ca multiply the current colour (coloured text). */
static int l_font_filter(lua_State *L) {
    Font *f = luaL_checkudata(L, 1, "lovepsp.font");
    f->linear = lua_toboolean(L, 2);
    for (int i = 0; i < f->nvar; i++) f->var[i]->linear = f->linear;
    return 0;
}
/* The glyphs for text that appears at s screen pixels per unit (the drawing matrix and the display scale of the
   canvas it goes into, see note_canvas_draw). Rasterised at the size the text appears at, a glyph lands 1:1 on screen
   pixels: no rows or columns dropped when it shows smaller (an 800x600 game's text on 480x272, a UI canvas inside a
   virtual screen) and none doubled unevenly at a fractional magnification (16 px text in a 320x180 canvas shown at
   1.5x). A whole-number magnification keeps the glyphs at the font's size, scaled up evenly as LÖVE would. Scales
   snap to a short ladder and a font keeps at most three other rasterisations, so animated text sizes cost nothing. */
static Font *font_variant(Font *f, float s) {
    if (!f->autoraster || !(s > 0)) return f;
    static const float ladder[] = {0.25f, 0.3333f, 0.5f, 0.6667f, 0.75f, 1, 1.25f, 1.5f, 1.75f, 2, 2.5f, 3, 3.5f, 4, 5, 6, 8};
    float q = 1, best = 1e9f;
    for (unsigned i = 0; i < sizeof ladder / sizeof ladder[0]; i++) {
        float d = fabsf(logf(s / ladder[i]));
        if (d < best) { best = d; q = ladder[i]; }
    }
    if (q >= 1 && q == floorf(q)) q = 1;
    if (view_mode != 3 && q > 1) q = 1;   /* the game's own resolution: glyphs at the font's size, scaled up */
    float rs = f->size * q;
    if (rs > 40) rs = 40;
    if (rs < 1) rs = 1;
    if (fabsf(rs - f->rsize) <= 0.02f * f->rsize) return f;
    Font *near = f; float nd = fabsf(logf(f->rsize / rs));
    for (int i = 0; i < f->nvar; i++) {
        float d = fabsf(logf(f->var[i]->rsize / rs));
        if (d <= 0.02f) return f->var[i];
        if (d < nd) { nd = d; near = f->var[i]; }
    }
    if (f->nvar >= 3 || !f->data) return near;
    Font *v = malloc(sizeof(Font));
    if (!v) return near;
    memcpy(v, f, sizeof(Font));
    v->data = NULL; v->bytes = 0; v->pages = NULL; v->npages = 0; v->nvar = 0; v->autoraster = 0;
    v->nhash = GLYPH_START; v->nglyph = 0;
    v->glyphs = calloc(v->nhash, sizeof(Glyph));
    if (!v->glyphs) { free(v); return near; }
    v->bytes = v->nhash * sizeof(Glyph); font_bytes_total += v->bytes;
    v->psz = rs <= 20 ? 256 : TILE_MAX;
    v->rsize = rs; v->rscale = stbtt_ScaleForMappingEmToPixels(&v->info, rs); v->ratio = v->lscale / v->rscale;
    f->var[f->nvar++] = v;
    return v;
}
static int l_font_draw(lua_State *L) {
    prof_calls++;
    if (suppress_draw) return 0;
    trace("fdraw");
    Font *f = luaL_checkudata(L, 1, "lovepsp.font");
    const unsigned char *s = (const unsigned char *)luaL_checkstring(L, 2);
    float m[6]; compose_args(L, 3, m);
    float lx = luaL_optnumber(L, 10, 0), ly = luaL_optnumber(L, 11, 0);
    m[4] += m[0] * lx + m[2] * ly; m[5] += m[1] * lx + m[3] * ly;
    unsigned col = pack4(cur_r * luaL_optnumber(L, 12, 1), cur_g * luaL_optnumber(L, 13, 1), cur_b * luaL_optnumber(L, 14, 1), cur_a * luaL_optnumber(L, 15, 1));
    float ts = target_final_scale();   /* target units -> final pixels (a recorded canvas replays scaled) */
    f = font_variant(f, mat_scale(m) * ts);
    int glin = f->linear || (view_mode == 1 && sharp_linear(mat_scale(m) * ts * f->ratio));
    float pen = 0, base = f->ascent; int prev = 0;
    while (*s) {
        int cp = utf8_next(&s);
        if (cp == '\n') { pen = 0; base += f->lineh; prev = 0; continue; }
        Glyph *g = font_glyph(f, cp); if (!g) continue;
        pen += kern_adv(f, prev, cp); prev = cp;
        if (g->page >= 0) {
            VertT *v = tex_reserve(&f->pages[g->page].tile, glin, 6);
            float x0 = pen + g->xoff, y0 = base + g->yoff, x1 = x0 + g->w, y1 = y0 + g->h;
            float xs[4] = {x0, x1, x0, x1}, ys[4] = {y0, y0, y1, y1};
            float us[4] = {g->u0, g->u1, g->u0, g->u1}, vs[4] = {g->v0, g->v0, g->v1, g->v1};
            VertT q[4];
            for (int i = 0; i < 4; i++) {
                q[i].u = us[i]; q[i].v = vs[i]; q[i].color = col; q[i].z = 0;
                q[i].x = m[0] * xs[i] + m[2] * ys[i] + m[4];
                q[i].y = m[1] * xs[i] + m[3] * ys[i] + m[5];
            }
            /* whole screen pixels: under a fractional scale a glyph would otherwise start mid-pixel and nearest
               sampling would double a different row or column in every glyph */
            float sx = floorf(q[0].x * ts + 0.5f) / ts - q[0].x, sy = floorf(q[0].y * ts + 0.5f) / ts - q[0].y;
            for (int i = 0; i < 4; i++) { q[i].x += sx; q[i].y += sy; }
            v[0] = q[0]; v[1] = q[1]; v[2] = q[2]; v[3] = q[1]; v[4] = q[3]; v[5] = q[2];
            nbt += 6;
        }
        pen += g->adv;
    }
    return 0;
}

/* base64 / hex (LÖVE love.data.encode/decode); done in C: Lua gsub-based codecs need ~8x the input in garbage */
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int l_b64encode(lua_State *L) {
    size_t n; const unsigned char *s = (const unsigned char *)luaL_checklstring(L, 1, &n);
    size_t on = (n + 2) / 3 * 4; char *o = malloc(on + 1); if (!o) return luaL_error(L, "not enough memory");
    size_t j = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = s[i] << 16 | (i + 1 < n ? s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        o[j++] = B64[v >> 18 & 63]; o[j++] = B64[v >> 12 & 63];
        o[j++] = i + 1 < n ? B64[v >> 6 & 63] : '='; o[j++] = i + 2 < n ? B64[v & 63] : '=';
    }
    lua_pushlstring(L, o, on); free(o); return 1;
}
static int l_b64decode(lua_State *L) {
    size_t n; const unsigned char *s = (const unsigned char *)luaL_checklstring(L, 1, &n);
    unsigned char map[256]; memset(map, 255, sizeof map);
    for (int i = 0; i < 64; i++) map[(unsigned char)B64[i]] = (unsigned char)i;
    unsigned char *o = malloc(n / 4 * 3 + 3); if (!o) return luaL_error(L, "not enough memory");
    size_t j = 0; unsigned acc = 0; int bits = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char m = map[s[i]]; if (m == 255) continue;   /* skips '=', whitespace, junk */
        acc = acc << 6 | m; bits += 6;
        if (bits >= 8) { bits -= 8; o[j++] = (unsigned char)(acc >> bits); acc &= (1u << bits) - 1; }
    }
    lua_pushlstring(L, (const char *)o, j); free(o); return 1;
}

/* -------------------------------------------------------------------- system */
static int l_pad(lua_State *L) { trace("pad");
    SceCtrlData pad; sceCtrlPeekBufferPositive(&pad, 1);
    pspurp_remote_apply(&pad);   /* PSPURP developer mode: buttons / stick sent from the PC (press.sh, stick.sh) */
    lua_pushinteger(L, pad.Buttons);
    lua_pushnumber(L, (pad.Lx - 128) / 128.0); lua_pushnumber(L, (pad.Ly - 128) / 128.0);
    return 3;
}
static int l_time(lua_State *L) { lua_pushnumber(L, sceKernelGetSystemTimeWide() / 1000000.0); return 1; }
static int l_sleep(lua_State *L) {
    trace("sleep"); double s = luaL_checknumber(L, 1);
    if (s > 0) { unsigned t0 = sceKernelGetSystemTimeLow(); sceKernelDelayThread((SceUInt)(s * 1e6)); prof_tsleep_us += sceKernelGetSystemTimeLow() - t0; }
    return 0;
}
static int l_palette(lua_State *L) { use_palette = lua_toboolean(L, 1); return 0; }
static int l_texmem(lua_State *L) { lua_pushinteger(L, (lua_Integer)tex_bytes_total); return 1; }
/* Atlas pages (the app's card copy cuts big sprite atlases into 512x512 frame pages, love_psp.lua AtlasImage): a
   .t8z file is "T8Z1", u16 width, u16 height, u16 colours, the palette (RGBA bytes), then zlib(width x height
   palette indices). Loading one is a read and an inflate straight into the texture's own memory: no PNG decode, no
   colour counting. A loader thread below the main thread reads and inflates the pages the game will want next
   (native.page_prefetch) while the main thread waits for the GE; native.page_load takes a finished one at no cost. */
#define PG_SLOTS 12
typedef struct { char path[192]; volatile int state; uint8_t *px; uint32_t *clut; int w, h, pw, ph, bw; unsigned t_done; } PgSlot;   /* clut NULL: a 32-bit page */   /* state: 0 free, 1 queued, 2 loading, 3 done, 4 failed */
static PgSlot pg_slot[PG_SLOTS];
static SceUID pg_sema = -1, pg_lock = -1, pg_thread = -1;
/* the page's memory is only its own rows and columns (row stride bw, a multiple of 16; rows rounded up to 8 with a
   spare one for filtering): the GE's texture size is the next power of two but it never reads past the frames drawn.
   Stored swizzled (16-byte x 8-row blocks), the layout the GE's texture cache reads fastest: unswizzled pages made
   FNF's characters cost twice the GE time of the whole stage */
static int pg_read(const char *path, uint8_t **opx, uint32_t **oclut, int *ow, int *oh, int *opw, int *oph, int *obw) {
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return 0;
    uint8_t hd[10];
    if (sceIoRead(fd, hd, 10) != 10) { sceIoClose(fd); return 0; }
    /* "R32Z": a page whose 256 colours would band (smooth painted art): zlib(RGBA), no palette */
    int full = !memcmp(hd, "R32Z", 4);
    if (!full && memcmp(hd, "T8Z1", 4)) { sceIoClose(fd); return 0; }
    int w = hd[4] | hd[5] << 8, h = hd[6] | hd[7] << 8, n = full ? 0 : hd[8] | hd[9] << 8;
    if (w < 1 || h < 1 || w > TILE_MAX || h > TILE_MAX || (!full && (n < 1 || n > 256))) { sceIoClose(fd); return 0; }
    int bpp = full ? 4 : 1;
    int pw = pow2ge(w), ph = pow2ge(h), bw = full ? (w + 3) & ~3 : (w + 15) & ~15; if (pw < 16) pw = 16;
    int end = (int)sceIoLseek32(fd, 0, PSP_SEEK_END), zlen = end - 10 - n * 4;
    sceIoLseek32(fd, 10, PSP_SEEK_SET);
    uint32_t *clut = full ? NULL : memalign(16, 256 * 4);
    uint8_t *z = zlen > 0 ? malloc(zlen) : NULL;
    int hh = (h + 1 + 7) & ~7;
    size_t rowbytes = (size_t)bw * bpp, pbytes = rowbytes * hh, wbytes = (size_t)w * bpp;
    uint8_t *px = memalign(16, pbytes);
    int ok = (full || clut) && z && px;
    if (ok && clut) {
        memset(clut, 0, 256 * 4);
        ok = sceIoRead(fd, clut, n * 4) == n * 4;
    }
    if (ok) ok = sceIoRead(fd, z, zlen) == zlen;
    sceIoClose(fd);
    if (ok) {
        uint8_t *raw = malloc(wbytes * h);
        ok = raw && stbi_zlib_decode_buffer((char *)raw, (int)(wbytes * h), (const char *)z, zlen) == (int)(wbytes * h);
        if (ok) {
            memset(px, 0, pbytes);
            size_t bpr = rowbytes / 16;   /* 16-byte blocks per row of blocks (8 rows) */
            for (int y = 0; y < h; y++) {
                const uint8_t *src = raw + (size_t)y * wbytes;
                uint8_t *rowb = px + (size_t)(y >> 3) * bpr * 128 + (y & 7) * 16;
                for (size_t bx = 0; bx * 16 < wbytes; bx++) {
                    size_t m = wbytes - bx * 16 < 16 ? wbytes - bx * 16 : 16;
                    memcpy(rowb + bx * 128, src + bx * 16, m);
                }
            }
        }
        free(raw);
    }
    free(z);
    if (!ok) { free(clut); free(px); return 0; }
    if (clut) sceKernelDcacheWritebackRange(clut, 256 * 4);
    sceKernelDcacheWritebackRange(px, pbytes);
    *opx = px; *oclut = clut; *ow = w; *oh = h; *opw = pw; *oph = ph; *obw = bw;
    return 1;
}
static int pg_main(SceSize a, void *b) {
    (void)a; (void)b;
    for (;;) {
        sceKernelWaitSema(pg_sema, 1, NULL);
        for (;;) {
            PgSlot *s = NULL;
            sceKernelWaitSema(pg_lock, 1, NULL);
            for (int i = 0; i < PG_SLOTS; i++) if (pg_slot[i].state == 1) { s = &pg_slot[i]; s->state = 2; break; }
            sceKernelSignalSema(pg_lock, 1);
            if (!s) break;
            int ok = pg_read(s->path, &s->px, &s->clut, &s->w, &s->h, &s->pw, &s->ph, &s->bw);
            sceKernelWaitSema(pg_lock, 1, NULL);
            s->state = ok ? 3 : 4; s->t_done = sceKernelGetSystemTimeLow();
            sceKernelSignalSema(pg_lock, 1);
        }
    }
    return 0;
}
static void pg_start(void) {
    if (pg_thread >= 0) return;
    pg_sema = sceKernelCreateSema("pgq", 0, 0, 64, NULL);
    pg_lock = sceKernelCreateSema("pglock", 0, 1, 1, NULL);
    pg_thread = sceKernelCreateThread("pages", pg_main, 0x30, 0x8000, 0, NULL);   /* below the main thread */
    if (pg_thread >= 0) sceKernelStartThread(pg_thread, 0, NULL);
}
/* native.cwd(): the current folder (full paths for other threads) */
static int l_cwd(lua_State *L) { char b[256]; lua_pushstring(L, getcwd(b, sizeof b) ? b : ""); return 1; }
/* native.page_prefetch(path): read and inflate it on the loader thread (ignored when all slots are busy) */
static int l_page_prefetch(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    if (strlen(path) >= sizeof pg_slot[0].path) return 0;
    if (!strchr(path, ':')) { lua_pushboolean(L, 0); return 1; }   /* the loader thread has no current folder */
    pg_start();
    if (pg_thread < 0) return 0;
    int queued = 0;
    sceKernelWaitSema(pg_lock, 1, NULL);
    int fr = -1;
    for (int i = 0; i < PG_SLOTS; i++) {
        if (pg_slot[i].state && !strcmp(pg_slot[i].path, path)) { fr = -2; break; }
        if (!pg_slot[i].state && fr == -1) fr = i;
    }
    unsigned now = sceKernelGetSystemTimeLow();
    if (fr == -1)   /* all busy: a page read over 2 s ago that nobody took (a wrong guess) gives its slot up */
        for (int i = 0; i < PG_SLOTS; i++) if (pg_slot[i].state >= 3 && now - pg_slot[i].t_done > 2000000u) {
            free(pg_slot[i].px); free(pg_slot[i].clut); pg_slot[i].px = NULL; pg_slot[i].clut = NULL;
            pg_slot[i].state = 0; fr = i; break;
        }
    if (fr >= 0) { strcpy(pg_slot[fr].path, path); pg_slot[fr].state = 1; queued = 1; }
    sceKernelSignalSema(pg_lock, 1);
    if (queued) sceKernelSignalSema(pg_sema, 1);
    lua_pushboolean(L, queued);
    return 1;
}
/* native.page_load(path) -> tex, w, h | nil, err: a prefetched page when the loader has it (waits for one it is
   reading), else read here */
static int l_page_load(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    unsigned t0 = sceKernelGetSystemTimeLow();
    uint8_t *px = NULL; uint32_t *clut = NULL; int w = 0, h = 0, pw = 0, ph = 0, bw = 0, got = 0;
    for (;;) {
        int wait = 0;
        if (pg_lock >= 0) sceKernelWaitSema(pg_lock, 1, NULL);
        for (int i = 0; i < PG_SLOTS; i++) {
            PgSlot *s = &pg_slot[i];
            if (!s->state || strcmp(s->path, path)) continue;
            if (s->state == 2) { wait = 1; break; }
            if (s->state == 3) { px = s->px; clut = s->clut; w = s->w; h = s->h; pw = s->pw; ph = s->ph; bw = s->bw; got = 1; }
            s->state = 0; s->px = NULL; s->clut = NULL;   /* queued or failed: dropped, read here */
            break;
        }
        if (pg_lock >= 0) sceKernelSignalSema(pg_lock, 1);
        if (!wait) break;
        sceKernelDelayThread(1000);
    }
    if (!got && !pg_read(path, &px, &clut, &w, &h, &pw, &ph, &bw)) { lua_pushnil(L); lua_pushfstring(L, "cannot read page %s", path); return 2; }
    Tex *t = lua_newuserdata(L, sizeof(Tex));
    memset(t, 0, sizeof *t);
    luaL_getmetatable(L, "lovepsp.tex"); lua_setmetatable(L, -2);
    t->w = w; t->h = h; t->ds = 1; t->ntx = t->nty = 1;
    t->tiles = calloc(1, sizeof(Tile));
    if (!t->tiles) { free(px); free(clut); lua_pop(L, 1); lua_pushnil(L); lua_pushstring(L, "out of memory"); return 2; }
    t->clut = clut;
    Tile *k = &t->tiles[0];
    k->w = w; k->h = h; k->pw = pw; k->ph = ph; k->bw = bw; k->swz = 1; k->fmt = clut ? 1 : 0; k->clut = clut; k->px = (uint32_t *)px;
    t->bytes = (size_t)bw * ((h + 1 + 7) & ~7) * (clut ? 1 : 4) + (clut ? 256 * 4 : 0);
    tex_bytes_total += t->bytes;
    prof_note_load(&prof_img_us, t0, path);
    lua_pushinteger(L, w); lua_pushinteger(L, h); lua_pushboolean(L, got);   /* got: the loader thread had read it */
    return 4;
}
/* native.heap_free(): bytes of the game's C heap not in use (textures, sounds and Lua come from it) */
static int l_heap_free(lua_State *L) {
    struct mallinfo mi = mallinfo();
    lua_pushinteger(L, (lua_Integer)((long)lr_heap_kb_value() * 1024 - (long)mi.uordblks)); return 1;
}
static int l_mem(lua_State *L) { lua_pushinteger(L, sceKernelTotalFreeMemSize()); lua_pushinteger(L, sceKernelMaxFreeMemSize()); return 2; }
static int l_cpu(lua_State *L) { int mhz = (int)luaL_checkinteger(L, 1); scePowerSetClockFrequency(mhz, mhz, mhz / 2); return 0; }
/* native.exit(): leave the game. Started by the PSPURP launcher, this chain-loads the return EBOOT (main.c). */
void psp_quit(void);
extern volatile int psp_home_requested;
void psp_leave(const char *reason);
void psp_fatal(const char *msg);
void psp_note_oom(const char *what);
/* native.exit([reason]): reason quit (default; home after HOME -> Yes) | error | oom */
static int l_exit(lua_State *L) {
    const char *r = luaL_optstring(L, 1, NULL);
    if (r) psp_leave(r);
    psp_quit();
    return 0;
}
/* lastrun.log from Lua: native.lastrun(key, value), native.milestone(name), native.stats("fps=.. worst_ms=.."),
 * native.oom(what); native.fatal(msg) = the debug-font error screen, then leave (never returns) */
/* native.controls(game_dir): the game's controls.cfg (PSPURP controls format 1, docs in pspurp_controls.h), its
   inputs filled from its preset; nil when the game has none (the player keeps its built-in behaviour).
   {engine, preset, name, stick, mouse, act = {UP = "pad:dpup key:up", …}, mouse_act = {…}}
   The first call also starts watching for the HOME menu's live changes (stage 3): native.controls_changed() is true
   once after each, and love_psp.lua then calls native.controls(game_dir) again and re-applies it. */
static int l_controls(lua_State *L) {
    static pspurp_controls c;
    static int watching;
    int i;
    const char *dir = luaL_optstring(L, 1, ".");
    if (!watching) { watching = 1; pspurp_controls_watch(dir); }
    if (!pspurp_controls_load(&c, dir, "love")) return 0;
    lua_createtable(L, 0, 7);
    lua_pushstring(L, c.engine); lua_setfield(L, -2, "engine");
    lua_pushstring(L, c.preset); lua_setfield(L, -2, "preset");
    lua_pushstring(L, c.name); lua_setfield(L, -2, "name");
    lua_pushstring(L, c.stick); lua_setfield(L, -2, "stick");
    lua_pushstring(L, c.mouse); lua_setfield(L, -2, "mouse");
    lua_createtable(L, 0, PCTL_N);
    for (i = 0; i < PCTL_N; i++) if (c.act[i][0]) { lua_pushstring(L, c.act[i]); lua_setfield(L, -2, pspurp_ctl_names[i]); }
    lua_setfield(L, -2, "act");
    lua_createtable(L, 0, PCTL_N);
    for (i = 0; i < PCTL_N; i++) if (c.mouse_act[i][0]) { lua_pushstring(L, c.mouse_act[i]); lua_setfield(L, -2, pspurp_ctl_names[i]); }
    lua_setfield(L, -2, "mouse_act");
    return 1;
}
/* native.controls_changed(): true once after the HOME menu saved new controls (a clock read; no file I/O) */
static int l_controls_changed(lua_State *L) { lua_pushboolean(L, pspurp_controls_changed()); return 1; }
static int l_lastrun(lua_State *L) { lr_line(luaL_checkstring(L, 1), luaL_optstring(L, 2, "")); return 0; }
#ifdef LOAD_PROF
static void lp_report(void);
#endif
static int l_milestone(lua_State *L) {
    lr_milestone(luaL_checkstring(L, 1));
#ifdef LOAD_PROF
    if (!strcmp(lua_tostring(L, 1), "game_loaded")) lp_report();
#endif
    return 0;
}
/* native.event(text): an event=<text> line in lastrun.log through the writer thread (at most 200 a run) */
/* native.log_print(text [, no_newline]): the game's print / io.write output, appended to psp_log.txt by the writer
   thread (a write on the main thread cost ~85 ms on a PSP: Disposable prints on every jump). 64 KB a run. */
static int l_log_print(lua_State *L) {
    static size_t total;
    size_t n; const char *t = luaL_checklstring(L, 1, &n);
    int nl = !lua_toboolean(L, 2);
    if (total >= 64 * 1024) return 0;
    if (n > 2000) n = 2000;
    char b[2048];
    memcpy(b, t, n);
    if (nl) b[n++] = '\n';
    total += n;
    static char pl[300];
    if (!pl[0]) {
        char cwd[240]; if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        size_t c = strlen(cwd);
        snprintf(pl, sizeof pl, "%s%spsp_log.txt", cwd, c && cwd[c - 1] != '/' ? "/" : "");
    }
    log_defer(pl, b, (int)n);
    return 0;
}
/* native.prof_io(seconds): file I/O time measured by the Lua wrappers (love.filesystem, io.open) */
static int l_prof_io(lua_State *L) { prof_io_us += (unsigned)(luaL_checknumber(L, 1) * 1e6); return 0; }
/* native.power_gen() -> completed resumes since boot: a file opened before a sleep must be reopened */
static int l_power_gen(lua_State *L) { extern volatile int psp_power_gen; lua_pushinteger(L, psp_power_gen); return 1; }
static int l_event(lua_State *L) {
    static int n;
    if (n >= 200) return 0;
    n++;
    unsigned t = lr_tenths();
    char b[400]; int k = snprintf(b, sizeof b, "event=%s t=%u.%u\n", luaL_checkstring(L, 1), t / 10, t % 10);
    if (k > 0 && k < (int)sizeof b) log_defer(lr_file(), b, k);
    return 0;
}
static int l_lrstats(lua_State *L) {   /* through the writer thread (see log_defer) */
    char b[1100]; int n = lr_stats_format(b, sizeof b, luaL_checkstring(L, 1));
    if (n > 0) log_defer(lr_file(), b, n);
    return 0;
}
static int l_oom(lua_State *L) { psp_note_oom(luaL_optstring(L, 1, "out of memory")); return 0; }
static int l_fatal(lua_State *L) { psp_fatal(lua_tostring(L, 1)); return 0; }
/* native.home() -> true once HOME -> "Quit game? Yes" was chosen: the main loop leaves and native.exit() returns */
void power_poll_log(void);
void psp_power_simulate(int phase);
static int l_home(lua_State *L) {
    power_poll_log();
#ifdef PSP_SUSPEND_TEST
    {   /* test build only: L + R + Select = a sleep and wake (the power callback path), files broken like a resume */
        static int held = 0;
        SceCtrlData pad; sceCtrlPeekBufferPositive(&pad, 1);
        int combo = (pad.Buttons & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_SELECT)) == (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_SELECT);
        if (combo && !held) {
            void audio_debug_break_files(void);
            psp_power_simulate(0);
            sceKernelDelayThread(300000);
            audio_debug_break_files();
            sceKernelDelayThread(700000);
            psp_power_simulate(1);
        }
        held = combo;
        /* L + R + Square: only the file handles die (no power event): the stream must reopen on its read error */
        static int held2 = 0;
        int combo2 = (pad.Buttons & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_SQUARE)) == (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_SQUARE);
        if (combo2 && !held2) { void audio_debug_break_files(void); audio_debug_break_files(); }
        held2 = combo2;
    }
#endif
    {   /* L + R + Start leaves the same way, to the launcher (also seen by the mixer while a frame is stuck) */
        extern volatile int psp_combo_quit; void psp_request_combo_quit(void);
        const unsigned combo = PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_START;
        SceCtrlData pad; static int held = 0; static unsigned since;
        if (!psp_combo_quit && sceCtrlPeekBufferPositive(&pad, 1) > 0 && (pspurp_remote_apply(&pad), (pad.Buttons & combo) == combo)) {
            unsigned now = sceKernelGetSystemTimeLow();
            (void)now; (void)since; held = 1;
            psp_request_combo_quit();   /* the moment all three are down, as the other PSPURP players */
        } else held = 0;
        lua_pushboolean(L, psp_home_requested || psp_combo_quit); }
    return 1;
}

static int l_listdir(lua_State *L) { trace("listdir");
    DIR *d = opendir(luaL_checkstring(L, 1));
    if (!d) { lua_pushnil(L); return 1; }
    lua_newtable(L); int i = 1; struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        lua_pushstring(L, e->d_name); lua_rawseti(L, -2, i++);
    }
    closedir(d); return 1;
}
/* native.dir_sizes(dir) -> { name = size } of a folder's files (folders -1), nil when it cannot be listed. One
   directory read gives every size: a stat per file is a FAT path walk (~15 ms each on a PSP card). */
static int l_dir_sizes(lua_State *L) { trace("dir_sizes");
    const char *path = luaL_checkstring(L, 1);
    char full[400];
    if (strchr(path, ':')) snprintf(full, sizeof full, "%s", path);
    else {   /* sceIoDopen wants a full path; libc paths are relative to the cwd */
        if (!getcwd(full, 200)) full[0] = 0;
        size_t c = strlen(full);
        snprintf(full + c, sizeof full - c, "%s%s", c && full[c - 1] != '/' ? "/" : "", path);
    }
    size_t fl = strlen(full); while (fl > 1 && full[fl - 1] == '/' && full[fl - 2] != ':') full[--fl] = 0;
    SceUID d = sceIoDopen(full);
    if (d < 0) { lua_pushnil(L); return 1; }
    static SceIoDirent e;
    lua_newtable(L);
    memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        if (strcmp(e.d_name, ".") && strcmp(e.d_name, "..")) {
            lua_pushnumber(L, FIO_S_ISDIR(e.d_stat.st_mode) ? -1 : (lua_Number)e.d_stat.st_size);
            lua_setfield(L, -2, e.d_name);
        }
        memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    return 1;
}
static int l_stat(lua_State *L) { trace("stat");
    struct stat st;
    if (stat(luaL_checkstring(L, 1), &st) != 0) { int e = errno; lua_pushnil(L); lua_pushinteger(L, e); return 2; }   /* nil, errno */
    lua_pushstring(L, S_ISDIR(st.st_mode) ? "directory" : "file");
    lua_pushnumber(L, (lua_Number)st.st_size); lua_pushnumber(L, (lua_Number)st.st_mtime);
    return 3;
}
/* native.files([names]) -> number of open libc descriptors (files, dirs, stdio) [, table of their paths].
   Read from libcglue's descriptor table (fdman.h layout); used for leak telemetry in lastrun.log. */
typedef struct { char *filename; uint8_t type; uint32_t descriptor, flags, ref_count; } PspFd;
extern PspFd *__descriptormap[];
#define PSP_FD_MAX 1024
int psp_open_files(void) { int n = 0; for (int i = 0; i < PSP_FD_MAX; i++) if (__descriptormap[i]) n++; return n; }
/* Before chain-loading: give every file / directory handle back to the kernel (descriptors 0-2 are the tty), so the
   LoadExec and the prx load that follow have handles even when a game leaked them. Returns how many it closed. */
int psp_close_all_files(void) {
    int n = 0;
    for (int i = 3; i < PSP_FD_MAX; i++) if (__descriptormap[i]) { close(i); n++; }
    return n;
}
static int l_files(lua_State *L) {
    lua_pushinteger(L, psp_open_files());
    if (!lua_toboolean(L, 1)) return 1;
    lua_newtable(L); int k = 1;
    for (int i = 0; i < PSP_FD_MAX; i++) if (__descriptormap[i]) {
        lua_pushfstring(L, "%d:%s", i, __descriptormap[i]->filename ? __descriptormap[i]->filename : "?"); lua_rawseti(L, -2, k++);
    }
    return 2;
}
/* card-write safety: mkdir / remove like any card write (not asleep, not below the memory floor, one writer) */
static int l_mkdir(lua_State *L) {
    const char *p = luaL_checkstring(L, 1);
    if (!lr_card_begin("mkdir", 3000000)) { lua_pushboolean(L, 0); return 1; }   /* a deferred save makes it later */
    int ok = mkdir(p, 0777) == 0;
    lr_card_end();
    lua_pushboolean(L, ok); return 1;
}
static int l_remove(lua_State *L) {
    const char *p = luaL_checkstring(L, 1);
    if (!lr_card_begin("remove", 3000000)) { lua_pushboolean(L, 0); return 1; }
    int ok = remove(p) == 0 || rmdir(p) == 0;
    lr_card_end();
    lua_pushboolean(L, ok); return 1;
}
/* native.card_write(path, data [, append]): a save / config file through cardfile.c (card lock, .new + rename; kept
 * in RAM and written later while the PSP sleeps or memory is below the floor). true = written or deferred. */
static const char *card_abs(const char *p, char *out, int cap) {   /* sceIo needs a full path (libc keeps its own cwd) */
    if (strchr(p, ':')) return p;
    char cwd[240]; if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    size_t c = strlen(cwd);
    snprintf(out, cap, "%s%s%s", cwd, c && cwd[c - 1] != '/' ? "/" : "", p[0] == '.' && p[1] == '/' ? p + 2 : p);
    return out;
}
static int l_card_write(lua_State *L) {
    char ab[300];
    size_t n; const char *p = card_abs(luaL_checkstring(L, 1), ab, sizeof ab), *d = luaL_checklstring(L, 2, &n);
    int app = lua_toboolean(L, 3);
    int r = app ? card_append_file(p, d, (int)n) : card_write_file(p, d, (int)n);
    lua_pushboolean(L, r >= 0); return 1;
}
/* native.card_pending(path): the deferred (not yet on the card) contents of a whole-file write, or nil */
static int l_card_pending(lua_State *L) {
    char ab[300]; int n = 0; const char *d = card_pending_data(card_abs(luaL_checkstring(L, 1), ab, sizeof ab), &n);
    if (d) lua_pushlstring(L, d, n); else lua_pushnil(L);
    return 1;
}

static void png_chunk(unsigned char **out, const char *type, const unsigned char *data, uint32_t len) {
    unsigned char *p = *out;
    p[0] = len >> 24; p[1] = len >> 16; p[2] = len >> 8; p[3] = len; memcpy(p + 4, type, 4);
    if (len) memcpy(p + 8, data, len);
    uLong c = crc32(crc32(0L, Z_NULL, 0), p + 4, len + 4);
    p[8 + len] = c >> 24; p[9 + len] = c >> 16; p[10 + len] = c >> 8; p[11 + len] = c;
    *out = p + 12 + len;
}
/* png_encode(w, h, rgba) -> PNG file bytes: 8-bit RGBA, filter 0 on every row, one IDAT */
static int l_png_encode(lua_State *L) {
    int w = (int)luaL_checknumber(L, 1), h = (int)luaL_checknumber(L, 2);
    size_t len; const char *px = luaL_checklstring(L, 3, &len);
    if (w < 1 || h < 1 || len != (size_t)w * h * 4) { lua_pushnil(L); lua_pushstring(L, "bad size"); return 2; }
    size_t rowb = (size_t)w * 4 + 1, rawn = rowb * h;
    unsigned char *raw = malloc(rawn);
    uLongf cap = compressBound(rawn);
    unsigned char *out = raw ? malloc(8 + 25 + 12 + cap + 12) : NULL;
    if (!raw || !out) { free(raw); free(out); lua_pushnil(L); lua_pushstring(L, "out of memory"); return 2; }
    for (int y = 0; y < h; y++) { raw[y * rowb] = 0; memcpy(raw + y * rowb + 1, px + (size_t)y * w * 4, (size_t)w * 4); }
    if (compress2(out + 8 + 25 + 8, &cap, raw, rawn, 6) != Z_OK) { free(raw); free(out); lua_pushnil(L); lua_pushstring(L, "deflate failed"); return 2; }
    free(raw);
    static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    memcpy(out, sig, 8);
    unsigned char ihdr[13] = { w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, 8, 6, 0, 0, 0 };
    unsigned char *p = out + 8;
    png_chunk(&p, "IHDR", ihdr, 13);
    unsigned char *idat = p;
    uint32_t dn = (uint32_t)cap;
    idat[0] = dn >> 24; idat[1] = dn >> 16; idat[2] = dn >> 8; idat[3] = dn; memcpy(idat + 4, "IDAT", 4);
    uLong c = crc32(crc32(0L, Z_NULL, 0), idat + 4, dn + 4);
    idat[8 + dn] = c >> 24; idat[9 + dn] = c >> 16; idat[10 + dn] = c >> 8; idat[11 + dn] = c;
    p = idat + 12 + dn;
    png_chunk(&p, "IEND", NULL, 0);
    lua_pushlstring(L, (char *)out, p - out); free(out);
    return 1;
}
static int l_deflate(lua_State *L) { trace("deflate");
    size_t n; const char *s = luaL_checklstring(L, 1, &n);
    uLongf cap = compressBound(n); unsigned char *out = malloc(cap);
    if (compress2(out, &cap, (const Bytef *)s, n, 6) != Z_OK) { free(out); lua_pushnil(L); return 1; }
    lua_pushlstring(L, (char *)out, cap); free(out); return 1;
}
static int l_inflate(lua_State *L) { trace("inflate");
    size_t n; const char *s = luaL_checklstring(L, 1, &n);
    z_stream z; memset(&z, 0, sizeof z);
    if (inflateInit(&z) != Z_OK) { lua_pushnil(L); return 1; }
    size_t cap = n * 4 + 1024, len = 0; unsigned char *out = malloc(cap);
    z.next_in = (Bytef *)s; z.avail_in = n; int r;
    do {
        if (len == cap) { cap *= 2; out = realloc(out, cap); }
        z.next_out = out + len; z.avail_out = cap - len;
        r = inflate(&z, Z_NO_FLUSH);
        len = cap - z.avail_out;
    } while (r == Z_OK);
    inflateEnd(&z);
    if (r != Z_STREAM_END) { free(out); lua_pushnil(L); return 1; }
    lua_pushlstring(L, (char *)out, len); free(out); return 1;
}

/* ---------------------------------------------------------------------- init */
void engine_gu_init(void) {
    /* drop any cached lines of the list so a later eviction cannot overwrite what was written uncached */
    sceKernelDcacheWritebackInvalidateAll();
    sceGuInit();
    sceGuStart(GU_DIRECT, GU_LIST);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, 512);
    sceGuDispBuffer(SCR_W, SCR_H, (void *)0x88000, 512);
    sceGuOffset(2048 - SCR_W / 2, 2048 - SCR_H / 2);
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST); sceGuDisable(GU_CULL_FACE);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    /* framebuffer alpha is the stencil buffer: without this, anything drawn into a canvas ends up with alpha 0 */
    sceGuEnable(GU_STENCIL_TEST); sceGuStencilFunc(GU_ALWAYS, 0xFF, 0xFF); sceGuStencilOp(GU_KEEP, GU_KEEP, GU_REPLACE);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuTexEnvColor(0xFFFFFFFF);
    sceGuShadeModel(GU_SMOOTH);
    sceGuFinish(); sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    /* PSP_SWAP_IMMEDIATE build (the default before 2026-12-01): flip at once. end_frame waits for vblank itself when the frame was short;
     * when it was long it swaps without waiting, and a flip latched for the next vsync would leave the old
     * buffer on screen while the next frame clears and redraws it (a whole-screen flash on hardware at 20-30
     * fps; PPSSPP at 60 fps always takes the wait path). A long frame now tears once instead. */
#ifndef PSP_SWAP_VSYNC
    guSwapBuffersBehaviour(PSP_DISPLAY_SETBUF_IMMEDIATE);
#else
    /* sceGuInit leaves the swap behaviour at 0 (PSP_DISPLAY_SETBUF_NEXTHSYNC = immediate): latch explicitly.
     * No triple buffering here: a third 512x272 RGBA buffer (557 KB) would leave 403 KB of the 960 KB VRAM
     * canvas pool (0x110000-0x200000), not even one 480x272 canvas (559 KB). */
    guSwapBuffersBehaviour(PSP_DISPLAY_SETBUF_NEXTFRAME);
#endif
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
}

static const luaL_Reg funcs[] = {
    {"image_load", l_image_load}, {"image_from_rgba", l_image_from_rgba}, {"tex_filter", l_tex_filter}, {"tex_pixel", l_tex_pixel}, {"draw", l_draw}, {"fill_poly", l_fill_poly},
    {"fill_rect", l_fill_rect}, {"draw_mesh", l_draw_mesh}, {"line", l_line}, {"b64encode", l_b64encode}, {"b64decode", l_b64decode}, {"set_color", l_set_color}, {"get_color", l_get_color}, {"push", l_push}, {"pop", l_pop},
    {"prep_draw", l_prep_draw}, {"origin", l_origin}, {"reset_stack", l_reset_stack}, {"translate", l_translate}, {"scale", l_scale}, {"rotate", l_rotate},
    {"stack_depth", l_stack_depth}, {"shear", l_shear}, {"get_matrix", l_get_matrix}, {"set_matrix", l_set_matrix}, {"mul_matrix", l_mul_matrix},
    {"begin_frame", l_begin}, {"clear", l_clear}, {"end_frame", l_end}, {"scissor", l_scissor}, {"view", l_view}, {"blend", l_blend}, {"stencil_begin", l_stencil_begin}, {"stencil_end", l_stencil_end}, {"stencil_test", l_stencil_test}, {"shade", l_shade},
    {"font_load", l_font_load}, {"font_width", l_font_width}, {"font_has", l_font_has}, {"font_draw", l_font_draw}, {"font_filter", l_font_filter},
    {"pad", l_pad}, {"time", l_time}, {"sleep", l_sleep}, {"mem", l_mem}, {"tex_mem", l_texmem}, {"canvas_new", l_canvas_new}, {"canvas_set", l_canvas_set}, {"suppress", l_suppress}, {"canvas_pixel", l_canvas_pixel}, {"palette", l_palette}, {"cpu", l_cpu}, {"exit", l_exit}, {"home", l_home}, {"lastrun", l_lastrun}, {"controls", l_controls}, {"controls_changed", l_controls_changed}, {"milestone", l_milestone}, {"stats", l_lrstats}, {"event", l_event}, {"prof_io", l_prof_io}, {"tex_free", l_tex_free}, {"heap_free", l_heap_free}, {"page_load", l_page_load}, {"page_prefetch", l_page_prefetch}, {"cwd", l_cwd}, {"power_gen", l_power_gen}, {"log_print", l_log_print}, {"prof_stats", l_prof_stats}, {"oom", l_oom}, {"fatal", l_fatal},
    {"listdir", l_listdir}, {"dir_sizes", l_dir_sizes}, {"stat", l_stat}, {"files", l_files}, {"gc_texture", l_gc_texture}, {"mkdir", l_mkdir}, {"remove", l_remove}, {"card_write", l_card_write}, {"card_pending", l_card_pending},
    {"prof_mark", l_prof_mark}, {"prof_frame", l_prof_frame},
    {"gdraw_make", l_gdraw_make}, {"canvas_rec", l_canvas_rec}, {"sb_new", l_sb_new}, {"sb_add", l_sb_add}, {"sb_addm", l_sb_addm}, {"sb_clear", l_sb_clear},
    {"sb_count", l_sb_count}, {"sb_reserve", l_sb_reserve}, {"sb_color", l_sb_color}, {"sb_range", l_sb_range}, {"sb_draw", l_sb_draw},
    {"rect_line", l_rect_line}, {"pushk_make", l_pushk_make}, {"pix_new", l_pix_new}, {"pix_get", l_pix_get}, {"pix_set", l_pix_set}, {"pix_map", l_pix_map},
    {"pix_string", l_pix_string}, {"pix_clone", l_pix_clone}, {"pix_paste", l_pix_paste}, {"view_mode", l_view_mode}, {"dominant_mag", l_dominant_mag}, {"rect_make", l_rect_make}, {"line_width", l_line_width}, {"ellipse", l_ellipse}, {"set_color255", l_set_color255},
    {"png_encode", l_png_encode}, {"screen_rgba", l_screen_rgba}, {"deflate", l_deflate}, {"inflate", l_inflate}, {NULL, NULL}
};
void audio_register(lua_State *L);
/* profile=1: the C side of the draw / state API timed per call (api= in the stats line: the part of a frame's draw
   time that is ours, next to the game's own Lua) */
static int api_timed(lua_State *L) {
    lua_CFunction f = (lua_CFunction)lua_touserdata(L, lua_upvalueindex(1));
    if (!prof_on) return f(L);
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = f(L);
    prof_api_us += sceKernelGetSystemTimeLow() - t0;
    return r;
}
/* love.audio calls timed (aud= in event=hitch): a frame blocked inside Source:play / stop / new shows here */
static int aud_timed(lua_State *L) {
    lua_CFunction f = (lua_CFunction)lua_touserdata(L, lua_upvalueindex(1));
    unsigned t0 = sceKernelGetSystemTimeLow();
    int r = f(L);
    prof_aud_us += sceKernelGetSystemTimeLow() - t0; prof_aud_n++;
    return r;
}
static void aud_time_wrap(lua_State *L) {   /* native table on top: every audio_* function */
    lua_pushnil(L);
    char names[48][24]; int n = 0;
    while (lua_next(L, -2)) {
        if (lua_type(L, -2) == LUA_TSTRING && lua_tocfunction(L, -1) && n < 48) {
            const char *k = lua_tostring(L, -2);
            if (!strncmp(k, "audio_", 6) && strlen(k) < sizeof names[0]) strcpy(names[n++], k);
        }
        lua_pop(L, 1);
    }
    for (int i = 0; i < n; i++) {
        lua_getfield(L, -1, names[i]);
        lua_CFunction f = lua_tocfunction(L, -1); lua_pop(L, 1);
        lua_pushlightuserdata(L, (void *)f); lua_pushcclosure(L, aud_timed, 1); lua_setfield(L, -2, names[i]);
    }
}
static void api_time_wrap(lua_State *L) {   /* native table on top */
    static const char *names[] = {"draw", "fill_poly", "fill_rect", "draw_mesh", "line", "set_color", "set_color255", "push", "pop",
        "translate", "scale", "rotate", "origin", "font_draw", "font_width", "rect_line", "ellipse", "sb_draw", "sb_add", "sb_addm",
        "canvas_set", "clear", "scissor", "blend", NULL};
    for (int i = 0; names[i]; i++) {
        lua_getfield(L, -1, names[i]);
        lua_CFunction f = lua_tocfunction(L, -1);
        lua_pop(L, 1);
        if (!f) continue;
        lua_pushlightuserdata(L, (void *)f);
        lua_pushcclosure(L, api_timed, 1);
        lua_setfield(L, -2, names[i]);
    }
}
#ifdef LOAD_PROF
#define LPF_MAX 400
static char lpf_name[LPF_MAX][28]; static unsigned long long lpf_us[LPF_MAX]; static unsigned lpf_n[LPF_MAX]; static int lpf_count;
static int lp_timed(lua_State *L) {
    /* upvalue 1: the function itself (it may be a closure such as api_timed, so it is called, not unwrapped) */
    int top = lua_gettop(L), i = (int)lua_tointeger(L, lua_upvalueindex(2));
    unsigned t0 = lp_done ? 0 : sceKernelGetSystemTimeLow();
    lua_pushvalue(L, lua_upvalueindex(1)); lua_insert(L, 1);
    lua_call(L, top, LUA_MULTRET);
    if (!lp_done) { lpf_us[i] += sceKernelGetSystemTimeLow() - t0; lpf_n[i]++; }
    return lua_gettop(L);
}
static void lp_wrap(lua_State *L) {   /* native table on top: every C function */
    lua_pushnil(L);
    while (lua_next(L, -2)) {
        if (lua_type(L, -2) == LUA_TSTRING && lua_tocfunction(L, -1) && lpf_count < LPF_MAX) {
            snprintf(lpf_name[lpf_count], sizeof lpf_name[0], "%s", lua_tostring(L, -2));
            lpf_count++;
        }
        lua_pop(L, 1);
    }
    for (int i = 0; i < lpf_count; i++) {
        lua_getfield(L, -1, lpf_name[i]);
        lua_pushinteger(L, i); lua_pushcclosure(L, lp_timed, 2); lua_setfield(L, -2, lpf_name[i]);
    }
}
static void lp_report(void) {
    lp_done = 1;
    char b[900]; int o = 0;
    for (int k = 0; k < LP_N; k++) o += snprintf(b + o, sizeof b - o, "%s=%u/%llums ", lp_names[k], lp_n[k], lp_us[k] / 1000);
    { SceKernelThreadRunStatus st; memset(&st, 0, sizeof st); st.size = sizeof st;
      sceKernelReferThreadRunStatus(sceKernelGetThreadId(), &st);
      o += snprintf(b + o, sizeof b - o, "lua_gc_total=%ums main_ran=%ums", psp_gc_us / 1000, st.runClocks.low / 1000); }
    lr_line("loadprof", b);
    {   /* every thread's run time so far (ms): who had the CPU while the main thread waited */
        SceUID ids[48]; int cnt = 0; o = 0;
        if (sceKernelGetThreadmanIdList(SCE_KERNEL_TMID_Thread, ids, 48, &cnt) >= 0)
            for (int i = 0; i < cnt && i < 48; i++) {
                SceKernelThreadInfo ti; memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
                if (sceKernelReferThreadStatus(ids[i], &ti) < 0) continue;
                o += snprintf(b + o, sizeof b - o, "%s(p%x)=%ums ", ti.name, ti.currentPriority, ti.runClocks.low / 1000);
                if (o > (int)sizeof b - 60) break;
            }
        lr_line("loadprof_threads", b);
    }
    unsigned long long tot = 0; for (int i = 0; i < lpf_count; i++) tot += lpf_us[i];
    for (int line = 0; line < 3; line++) {   /* the 24 costliest native functions, 8 a line */
        o = 0; if (!line) o += snprintf(b, sizeof b, "native_total=%llums ", tot / 1000);
        for (int j = 0; j < 8; j++) {
            int best = -1;
            for (int i = 0; i < lpf_count; i++) if (lpf_n[i] && (best < 0 || lpf_us[i] > lpf_us[best])) best = i;
            if (best < 0) break;
            o += snprintf(b + o, sizeof b - o, "%s=%u/%llums ", lpf_name[best], lpf_n[best], lpf_us[best] / 1000);
            lpf_n[best] = 0;
        }
        lr_line("loadprof", b);
    }
}
#endif
int luaopen_native(lua_State *L) {
    luaL_newmetatable(L, "lovepsp.tex"); lua_pushcfunction(L, tex_gc); lua_setfield(L, -2, "__gc"); lua_pop(L, 1);
    luaL_newmetatable(L, "lovepsp.font"); lua_pushcfunction(L, font_gc); lua_setfield(L, -2, "__gc"); lua_pop(L, 1);
    luaL_newmetatable(L, "lovepsp.sb"); lua_pushcfunction(L, sb_gc); lua_setfield(L, -2, "__gc"); lua_pop(L, 1);
    luaL_newmetatable(L, "lovepsp.pix"); lua_pop(L, 1);
    luaL_register(L, "native", funcs);
    api_time_wrap(L);
    audio_register(L);
    aud_time_wrap(L);
#ifdef LOAD_PROF
    lp_wrap(L);
#endif
    return 1;
}
