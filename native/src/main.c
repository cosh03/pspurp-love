/* LÖVE native PSP host. Boots Lua 5.1 and runs the wrapper's boot.lua.
 *
 * Two layouts (launch protocol: the pspurp-launcher repository, DESIGN.md section 2; player files: tools/stage-player.sh):
 *   standalone  EBOOT + wrapper + game/ in one folder, started from the XMB: cwd = the EBOOT folder (as before).
 *   shared      the PSPURP launcher starts players/love/EBOOT.PBP with argv[1] = the game folder and argv[2] = the
 *               EBOOT to return to ("none"/missing = XMB). cwd = the game folder, so game/, save/, psp.ini,
 *               psp_config.lua, manifest.lua and the logs resolve as in a standalone folder; the wrapper Lua is
 *               loaded from the EBOOT folder (global PSP_PLAYER_DIR). Quitting chain-loads argv[2]. */
#include <pspkernel.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspgum.h>
#include <pspctrl.h>
#include <pspsdk.h>
#include <psppower.h>
#include <pspge.h>
#include "psp_exec.h"
#include "lastrun.h"
#include "cardfile.h"
#include "pspurp_remote.h"
#include <malloc.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#define AL_TAG 0xA11C0DE5u   /* memalign blocks: see al_malloc */
#include <unistd.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

/* Module name: the PSPURP HOME-menu plugin finds the LÖVE player by it (it also accepts the old name "Balatro"). */
PSP_MODULE_INFO("PSPURP LOVE", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-1024);
PSP_HEAP_THRESHOLD_SIZE_KB(3072);   /* this PSPSDK ignores a negative heap size: the heap is the largest free block minus
                                     * this threshold (default 512 KB). 3 MB stay outside it: thread stacks, audio and the
                                     * PSPURP HOME menu's 272 KB overlay (without it HOME fell through to the XMB dialog) */
#include <pspgu.h>

int luaopen_bit(lua_State *L);
void psp_fatal(const char *msg) __attribute__((noreturn));
void psp_leave(const char *reason) __attribute__((noreturn));
#ifndef LOVE_PSP_VERSION
#define LOVE_PSP_VERSION "dev"
#endif

static FILE *logf_ = NULL;
/* crash forensics: append + close on every step so the line survives a hard power-off; the free kernel memory
 * (total and largest block, in KB) shows memory pressure before a hardware-only crash */
static void step(const char *m) {
    int locked = lr_io_lock();   /* native_log.txt: shared card-log lock (1 s, else lastrun.log gets the step) */
    FILE *f = locked ? fopen("native_log.txt", "a") : NULL;
    if (locked && !f) lr_io_unlock();
    if (f) {
        fprintf(f, "step %s [free %dKB max %dKB]\n", m, sceKernelTotalFreeMemSize() / 1024, sceKernelMaxFreeMemSize() / 1024);
        fclose(f);
        lr_io_unlock();
    } else {   /* no file could be opened (or the log was busy for 1 s): lastrun.log writes need no FILE and no heap */
        static char b[360];
        snprintf(b, sizeof b, "%s (native_log.txt: errno %d)", m, errno);
        lr_line("step", b);
    }
}
static int l_step(lua_State *L) { step(luaL_checkstring(L, 1)); return 0; }
void engine_gu_init(void);
void engine_gu_stop(void);
int luaopen_native(lua_State *L);
#ifdef LOVE_PSP_PHYSICS   /* make PHYSICS=1: the physics player */
int luaopen_love_physics(lua_State *L);
void psp_cxx_freeres(void);   /* src/physics: LÖVE 11.5 love.physics over Box2D 2.3.2 */
#endif

static char own_eboot[256], own_dir[256], game_dir[256], ret_eboot[256];
volatile int psp_home_requested = 0;
volatile int psp_combo_quit = 0;          /* L + R + Start held (quit thread): leave to the launcher */
static volatile int quitting = 0;
void audio_shutdown(void);
static void log_line(const char *m) {   /* native_log.txt: shared card-log lock, dropped if busy for 1 s */
    if (!lr_io_lock()) return;
    FILE *f = fopen("native_log.txt", "a");
    if (f) { fprintf(f, "%s\n", m); fclose(f); }
    lr_io_unlock();
}
/* A formatted native_log.txt line from the main thread (audio load forensics); no float printf. */
void psp_native_logf(const char *fmt, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!lr_io_lock()) return;   /* also called from the sound prefetch thread */
    FILE *f = fopen("native_log.txt", "a");
    if (f) { fprintf(f, "%s [free %dKB max %dKB]\n", buf, sceKernelTotalFreeMemSize() / 1024, sceKernelMaxFreeMemSize() / 1024); fclose(f); }
    lr_io_unlock();
}

static void *oom_reserve;
static int oom_logged;
static unsigned psp_heap_kb(void) { return lr_heap_kb_value(); }
static unsigned psp_user_mem_kb(void) { return lr_heap_kb_value() + (unsigned)sceKernelTotalFreeMemSize() / 1024; }

/* Leave the game: the ONE exit path of the player. Writes the end of lastrun.log, stops audio, then chain-loads
 * the return EBOOT (the PSPURP launcher, which gets argv[1] = "pspurp-return=<reason>") or goes back to the XMB.
 * "home" always goes to the XMB. Runs once: a second caller (HOME watchdog vs main loop) parks.
 * reason: quit | error | home | oom */
void psp_leave(const char *reason) {
    int intr = sceKernelCpuSuspendIntr();
    int already = quitting;
    quitting = 1;
    sceKernelCpuResumeIntr(intr);
    if (already) { for (;;) sceKernelSleepThread(); }
    if (!reason) reason = "quit";
    { void engine_prof_flush(void); engine_prof_flush(); }
    /* HOME -> "Quit game? Yes" goes to the XMB like every PSP game (exit=home + leave=xmb, sceKernelExitGame). It
     * never chain-loads the launcher: the system stays in its exiting state after a HOME quit, so a chain-loaded
     * launcher would get the leftover request and hang on "Please wait" at its own HOME. */
    if (!strcmp(reason, "home") && !psp_home_requested && psp_combo_quit) reason = "quit";   /* L+R+Start, not HOME */
    if (psp_home_requested || !strcmp(reason, "home")) lr_home_exit_game();
    if (oom_logged && !strcmp(reason, "error")) reason = "oom";
    card_write_retry(1);   /* a save deferred by the card-write safety gets one more chance */
    if (card_write_pending()) lr_printf("error", "%d card write(s) still deferred at exit (asleep or low memory)", card_write_pending());
    lr_exit(reason);
    lr_line("leave_step", "audio");
    audio_shutdown();
    lr_line("leave_step", "files");
    {   /* hand every file handle back first: a chain-load needs some (stat, the prx, the EBOOT) */
        int psp_open_files(void), psp_close_all_files(void);
        static char m[80];
        int open_now = psp_open_files();
        int closed = psp_close_all_files();
        snprintf(m, sizeof m, "files=%d closed=%d", open_now, closed);
        lr_line("leave_files", m);
    }
    if (ret_eboot[0]) {
        static char tag[48];
        snprintf(tag, sizeof tag, "pspurp-return=%s", reason);
        const char *argv[2] = { ret_eboot, tag };
        log_line("quit: returning to the launcher");
        lr_line("leave_step", "chain-load");
        lr_leave(ret_eboot);
        psp_exec_eboot(ret_eboot, argv, 2, own_eboot, log_line);
        log_line("quit: chain-load failed, exiting to the XMB");
        lr_line("note", "chain-load failed");
    }
    lr_leave(NULL);
    sceKernelExitGame();
    for (;;) sceKernelSleepThread();
}
void psp_quit(void) { psp_leave(psp_home_requested ? "home" : "quit"); }

/* memalign through plain malloc (the raw pointer and a tag sit just below the aligned block): newlib's memalign
 * splits a leader and a trailer off every block, and with ~600 texture tiles that way the heap refused a 600 KB
 * request with 39 MB free (DUD's load). Linked with -Wl,--wrap=memalign,--wrap=free. */
void __real_free(void *p);
void __wrap_free(void *p) {
    if (p && ((uintptr_t)p & 7) == 0 && ((unsigned *)p)[-1] == AL_TAG) { ((unsigned *)p)[-1] = 0; __real_free(((void **)p)[-2]); }
    else __real_free(p);
}
void *__wrap_memalign(size_t al, size_t n) {
    if (al < 8) al = 8;
    unsigned char *raw = malloc(n + al + 8);
    if (!raw) return NULL;
    uintptr_t a = ((uintptr_t)raw + 8 + al - 1) & ~(uintptr_t)(al - 1);
    ((void **)a)[-2] = raw; ((unsigned *)a)[-1] = AL_TAG;
    return (void *)a;
}

/* libc exit() / abort() (Lua's os.exit, a library assert, main returning) must not go straight to the XMB:
 * linked with -Wl,--wrap=exit,--wrap=abort */
void __wrap_exit(int code) {
    (void)code;
    lr_line("note", "exit() called");
    psp_leave(psp_home_requested ? "home" : "quit");
}
void __wrap_abort(void) { psp_fatal("abort() called (an assertion or a fatal library error)"); }

/* Fatal error screen in the built-in debug font, drawn straight into VRAM: needs no heap, no font and no Lua.
 * The message is written to lastrun.log first. Any button (after 1 s), HOME -> Yes or 60 s: leave. */
void psp_fatal(const char *msg) {
    static int in_fatal;
    if (in_fatal++) psp_leave("error");
    { void engine_log_flush(void); engine_log_flush(); }   /* queued print / event lines before the error screen */
    if (!msg || !*msg) msg = "Error (details in lastrun.log)";
    if (!lr_has_error()) lr_line("error", msg);
    engine_gu_stop();
    pspDebugScreenInitEx((void *)0x44000000, PSP_DISPLAY_PIXEL_FORMAT_8888, 1);
    pspDebugScreenSetBackColor(0xFF000066);
    pspDebugScreenSetTextColor(0xFFFFFFFF);
    pspDebugScreenClear();
    pspDebugScreenSetXY(0, 1);
    pspDebugScreenPrintf(" The game stopped with an error:\n\n ");
    int col = 0, rows = 0;
    for (const char *c = msg; *c && rows < 27; c++) {
        if (*c == '\r') continue;
        if (*c == '\n' || col >= 58) {
            pspDebugScreenPrintf("\n ");
            col = 0; rows++;
            if (*c == '\n') continue;
        }
        pspDebugScreenPrintf("%c", *c == '\t' ? ' ' : *c);
        col++;
    }
    pspDebugScreenSetXY(0, 32);
    pspDebugScreenPrintf(" Details in lastrun.log.   Press any button to leave.");
    sceCtrlSetSamplingCycle(0);
    SceCtrlData pad;
    for (int i = 0; i < 3600; i++) {
        sceDisplayWaitVblankStart();
        if (psp_home_requested) psp_leave("home");
        if (i > 60) {
            sceCtrlPeekBufferPositive(&pad, 1);
            pspurp_remote_apply(&pad);
            if (pad.Buttons & 0xF3F9) break;
        }
    }
    psp_leave("error");
}

/* a Lua panic (an error outside any protected call) would call exit(): show it instead */
static int lua_panic_cb(lua_State *L) {
    static char buf[600];
    const char *m = lua_tostring(L, -1);
    snprintf(buf, sizeof buf, "Lua panic: %s", m ? m : "?");
    psp_fatal(buf);
}

/* Lua allocator with an out-of-memory reserve: the first failure frees 384 KB held since boot (so the error
 * screen, love.quit and the logs still work), retries, and is logged as oom= in lastrun.log */
void audio_cache_release(void);
void engine_oom_release(void); void engine_mem_line(char *b, size_t n);
static size_t lua_bytes;                          /* the Lua heap, counted by the allocator (no lua_gc call inside it) */
size_t psp_lua_bytes(void) { return lua_bytes; }
void psp_note_oom(const char *what) {
    if (oom_logged < 4) {                         /* what held the memory, before anything is freed */
        static char b[256]; engine_mem_line(b, sizeof b);
        lr_line("oom", what); lr_line("oom_memory", b);
    }
    oom_logged++;
    audio_cache_release();                        /* cached sounds no source uses */
    engine_oom_release();                         /* the image decode arena when idle */
    if (oom_reserve) { free(oom_reserve); oom_reserve = NULL; }
}
static void *lua_alloc_cb(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud; (void)osize;
    if (nsize == 0) { free(ptr); lua_bytes -= osize; return NULL; }
    void *p = realloc(ptr, nsize);
    if (!p) {
        static char m[80];
        snprintf(m, sizeof m, "lua allocation of %u bytes failed", (unsigned)nsize);
        psp_note_oom(m);
        p = realloc(ptr, nsize);
    }
    if (p) lua_bytes += nsize - (ptr ? osize : 0);
    return p;
}

/* HOME -> "Quit game? Yes": the callback only raises the flag and returns. The main loop sees native.home() and
 * leaves cleanly (love.quit, then native.exit -> psp_leave("home") -> XMB); if it has not within 3 s (stuck in a
 * long load), the watchdog thread leaves from there (also to the XMB). */
static SceUID home_sema = -1;
static int exit_cb(int a1, int a2, void *c) {
    psp_home_requested = 1;
    if (home_sema >= 0) sceKernelSignalSema(home_sema, 1);
    return 0;
}
/* Sleep / wake (power switch). After a resume every ms0: file handle is dead: a stream that keeps reading it fails,
 * and the mixer must not spin on that (it outranks the main thread). The callback only raises flags; the mixer
 * (audio.c) goes quiet while suspended and reopens its streams after the resume; the main loop logs both events
 * (native.home polls power_poll_log, which owns lastrun.log writes). */
volatile int psp_power_suspended = 0;      /* between SUSPENDING/STANDBY and RESUME_COMPLETE */
volatile int psp_power_gen = 0;            /* +1 per completed resume: open files from before it are stale */
static volatile int power_suspends = 0, power_logged_s = 0, power_logged_r = 0;
static volatile unsigned power_flags[8]; static volatile int power_nflags = 0, power_logged_f = 0;
static int power_cb(int unknown, int flags, void *arg) {
    (void)unknown; (void)arg;
    power_flags[power_nflags++ & 7] = (unsigned)flags;
    /* card-write safety (HW 2026-12-04: a card write across a suspend + wake lost the card's whole free space):
     * lr_suspend takes the card locks (3 s for a write in flight), syncs and keeps them while asleep; they come
     * back 500 ms after the resume */
    if (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) {
        if (!psp_power_suspended) power_suspends++;
        psp_power_suspended = 1;
        lr_suspend(1);
    }
    if (flags & PSP_POWER_CB_RESUME_COMPLETE) {
        lr_suspend(0);
        psp_power_gen++;
        psp_power_suspended = 0;
    }
    return 0;
}
/* the test build's debug combo runs the same path as a real sleep: suspend (and break the open file handles the
 * way a resume does), then resume */
void psp_power_simulate(int phase) {
    if (phase == 0) power_cb(0, PSP_POWER_CB_SUSPENDING, NULL);
    else power_cb(0, PSP_POWER_CB_RESUME_COMPLETE, NULL);
}
extern volatile int audio_stream_reopens;
void power_poll_log(void) {
    static int logged_reopens = 0;
    card_write_retry(0);   /* every frame: memory floor poll + saves deferred by the card-write safety (cardfile.c) */
    while (power_logged_f < power_nflags && power_nflags - power_logged_f <= 8) { lr_printf("power", "callback flags=%08x", power_flags[power_logged_f & 7]); power_logged_f++; }
    power_logged_f = power_nflags;
    if (audio_stream_reopens != logged_reopens) { logged_reopens = audio_stream_reopens; lr_printf("power", "stream files reopened=%d", logged_reopens); }
    while (power_logged_s < power_suspends) { power_logged_s++; lr_printf("power", "suspend n=%d t=%u.%u", power_logged_s, lr_tenths() / 10, lr_tenths() % 10); }
    while (power_logged_r < psp_power_gen) { power_logged_r++; lr_printf("power", "resume n=%d t=%u.%u", power_logged_r, lr_tenths() / 10, lr_tenths() % 10); }
}
/* A main thread that never gets back to the loop (a frame stuck in the GE, an endless Lua loop, a load that takes
 * minutes) must not keep the player from leaving: the GE is stopped (a hung display list keeps the system's exit
 * waiting on "Please wait" forever), then psp_leave runs from this thread. */
extern const char *volatile engine_last_trace;
extern volatile int engine_frame_count;
static void leave_from_watchdog(const char *why, const char *reason) {
    lr_printf("note", "%s: the game did not leave within 3 s (main thread at %s, frame %d)", why, engine_last_trace, engine_frame_count);
    PspGeBreakParam bp;
    sceGeBreak(1, &bp);
    psp_leave(reason);
}
/* L + R + Start (held 1 s) quits to the launcher; the HOME watchdog thread also writes the stall notes. No polling thread of
 * its own: the audio mixer (which keeps running while a frame takes seconds) and native.home() in the main loop call
 * psp_watch_tick / psp_request_combo_quit, and this thread sleeps on the semaphore until one of them signals. */
static volatile int stall_note = 0;   /* 1 = to write, 2 = written for this stall */
void psp_request_combo_quit(void) {
    if (psp_combo_quit || psp_home_requested) return;
    psp_combo_quit = 1;
    if (home_sema >= 0) sceKernelSignalSema(home_sema, 1);
}
void psp_watch_tick(void) {   /* from the mixer thread, every audio block (~23 ms) */
    static unsigned held_since, frame_since; static int held, last_frames = -1;
    unsigned now = sceKernelGetSystemTimeLow();
    SceCtrlData pad;
    const unsigned combo = PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_START;
    if (sceCtrlPeekBufferPositive(&pad, 1) > 0 && (pspurp_remote_apply(&pad), (pad.Buttons & combo) == combo)) {
        if (!held) { held = 1; held_since = now; }
        psp_request_combo_quit();   /* at once */
    } else held = 0;
    int f = engine_frame_count;
    if (f != last_frames) { last_frames = f; frame_since = now; if (stall_note == 2) stall_note = 0; }
    else if (f > 0 && stall_note == 0 && now - frame_since > 15000000) {
        stall_note = 1;
        if (home_sema >= 0) sceKernelSignalSema(home_sema, 1);
    }
}
static int home_watchdog(SceSize args, void *argp) {
    for (;;) {
        sceKernelWaitSema(home_sema, 1, NULL);
        if (stall_note == 1) {
            stall_note = 2;
            lr_printf("stall", "no frame for 15 s (main thread at %s, frame %d)", engine_last_trace, engine_frame_count);
        }
        if (psp_home_requested || psp_combo_quit) break;
    }
    if (psp_combo_quit && !psp_home_requested) lr_line("note", "L+R+Start: quit");
    /* the main loop leaves cleanly within a frame; if not (a long load or update, or a leave that got stuck), leave
       from here: after 1.5 s for L+R+Start, 3 s for HOME */
    sceKernelDelayThread(psp_home_requested ? 3000000 : 1500000);
    if (quitting) {   /* the main thread is leaving already: give it 1.5 s more, then the hard way */
        sceKernelDelayThread(1500000);
        lr_line("note", "leave did not finish in 1.5 s: exiting to the XMB");
        sceKernelExitGame();
        for (;;) sceKernelSleepThread();
    }
    if (psp_home_requested) leave_from_watchdog("HOME", "home");
    leave_from_watchdog("L+R+Start", "quit");
    return 0;
}
static int cb_thread(SceSize args, void *argp) {
    int cb = sceKernelCreateCallback("exit", exit_cb, NULL);
    sceKernelRegisterExitCallback(cb);
    int pcb = sceKernelCreateCallback("power", power_cb, NULL);
    if (pcb >= 0) scePowerRegisterCallback(-1, pcb);
    sceKernelSleepThreadCB();
    return 0;
}
static void setup_callbacks(void) {
    home_sema = sceKernelCreateSema("home", 0, 0, 1, NULL);
    /* above the mixer (0x12): even a stuck audio thread can't keep HOME from leaving */
    int w = sceKernelCreateThread("homewd", home_watchdog, 0x11, 0x2000, THREAD_ATTR_USER, NULL);
    if (w >= 0) sceKernelStartThread(w, 0, NULL);
    int t = sceKernelCreateThread("cb", cb_thread, 0x11, 0xFA0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

int main(int argc, char *argv[]) {
    scePowerSetClockFrequency(333, 333, 166);
#ifdef LOVE_PSP_PHYSICS
    psp_cxx_freeres();   /* libstdc++'s emergency exception pool back to the heap (src/physics/common/runtime.cpp) */
#endif
    lr_measure_heap_kb();
    /* never give heap memory back with a negative sbrk (newlib trims the top after a big free): with it, a big
       decode buffer freed at the top made later mallocs fail with tens of MB free (DUD, ~600 images) */
    mallopt(M_TRIM_THRESHOLD, 0x7FFFFFFF);
    mallopt(M_TOP_PAD, 256 * 1024);
    /* The PSP's FPU traps on invalid operations (an out-of-range float-to-int conversion such as Lua's
     * lua_number2int on 2^32, NaN compares) and the trap kills the game; PPSSPP never traps. LÖVE games expect
     * IEEE results, so turn the traps off for this thread (each thread has its own FPU control word). */
    pspSdkDisableFPUExceptions();
    setup_callbacks();
    if (argc > 0 && argv[0]) {
        snprintf(own_eboot, sizeof own_eboot, "%s", argv[0]);
        snprintf(own_dir, sizeof own_dir, "%s", argv[0]);
        char *s = strrchr(own_dir, '/'); if (s) s[1] = 0; else own_dir[0] = 0;
    }
    /* shared player: argv[1] = game folder, argv[2] = return EBOOT */
    int shared = argc > 1 && argv[1] && argv[1][0] && strcmp(argv[1], "none") != 0;
    if (shared) {
        snprintf(game_dir, sizeof game_dir, "%s", argv[1]);
        size_t n = strlen(game_dir);
        while (n > 1 && game_dir[n - 1] == '/' && game_dir[n - 2] != ':') game_dir[--n] = 0;
    }
    if (argc > 2 && argv[2] && argv[2][0] && strcmp(argv[2], "none") != 0)
        snprintf(ret_eboot, sizeof ret_eboot, "%s", argv[2]);
    /* run relative to the game folder (shared) or the EBOOT folder (standalone) so game files resolve */
    int cd_ok = 1;
    if (shared) cd_ok = chdir(game_dir) == 0;
    if (!shared || !cd_ok) { if (own_dir[0]) chdir(own_dir); }
    int boot_locked = lr_io_lock();
    logf_ = boot_locked ? fopen("native_log.txt", "w") : NULL;
    if (logf_) {
        fprintf(logf_, "boot argv0=%s\n", argc > 0 ? argv[0] : "?");
        if (shared) fprintf(logf_, "game=%s%s return=%s\n", game_dir, cd_ok ? "" : " (chdir FAILED)", ret_eboot[0] ? ret_eboot : "none");
        fflush(logf_);
    }
    if (logf_) { fclose(logf_); logf_ = NULL; }
    if (boot_locked) lr_io_unlock();
    {   /* lastrun.log in the game folder (the cwd): header + memory at start */
        static char gname[128];
        snprintf(gname, sizeof gname, "%s", shared ? game_dir : own_dir);
        size_t n = strlen(gname);
        while (n && gname[n - 1] == '/') gname[--n] = 0;
        const char *b = strrchr(gname, '/');
        lr_start("lastrun.log", "love", LOVE_PSP_VERSION, b ? b + 1 : gname, shared ? game_dir : own_dir, ret_eboot);
        {   /* developer mode: the game id (its folder name) in host0:/pspurp-status */
            const char *gd = shared ? game_dir : own_dir, *sl = strrchr(gd, '/');
            pspurp_remote_set_game(sl && sl[1] ? sl + 1 : gd, "love");
        }
        lr_printf("mem", "free_kb=%u max_kb=%u total_kb=%u heap_kb=%u", (unsigned)sceKernelTotalFreeMemSize() / 1024,
                  (unsigned)sceKernelMaxFreeMemSize() / 1024, psp_user_mem_kb(), psp_heap_kb());
    }
    oom_reserve = malloc(384 * 1024);
    step("gu_init begin");
    engine_gu_init();
    step("gu_init done");
    lua_State *L = lua_newstate(lua_alloc_cb, NULL);
    if (!L) psp_fatal("out of memory while creating the Lua state");
    lua_atpanic(L, lua_panic_cb);
    step("newstate");
    luaL_openlibs(L);
    luaopen_bit(L); lua_pop(L, 1);
    luaopen_native(L);
    lua_pushcfunction(L, l_step); lua_setfield(L, -2, "step");
#ifdef LOVE_PSP_PHYSICS
    lua_pushcfunction(L, luaopen_love_physics); lua_setfield(L, -2, "physics_open");   /* love_psp.lua opens it on first use */
#endif
    lua_pop(L, 1);
    /* where the wrapper Lua lives: "" = cwd (standalone), else the player's EBOOT folder */
    lua_pushstring(L, shared ? own_dir : ""); lua_setglobal(L, "PSP_PLAYER_DIR");
    if (shared) { lua_pushstring(L, game_dir); lua_setglobal(L, "PSP_GAME_DIR"); }
    if (ret_eboot[0]) { lua_pushstring(L, ret_eboot); lua_setglobal(L, "PSP_RETURN"); }
    step("libs open; running boot.lua");

    char boot[300];
    snprintf(boot, sizeof boot, "%sboot.lua", shared ? own_dir : "");
    if (shared && !cd_ok) {
        lua_pushfstring(L, "The game folder is missing:\n%s", game_dir); lua_setglobal(L, "PSP_BOOT_ERROR");
    }
    lr_printf("mem", "after_init free_kb=%u max_kb=%u (the HOME menu overlay needs a 272 KB block)", (unsigned)sceKernelTotalFreeMemSize() / 1024, (unsigned)sceKernelMaxFreeMemSize() / 1024);
    lr_milestone("booted");
    lr_printf("cpu", "%d MHz bus %d MHz", scePowerGetCpuClockFrequency(), scePowerGetBusClockFrequency());
    if (luaL_dofile(L, boot) != 0) {
        /* boot.lua shows game errors itself: this is an error in the wrapper or in its own error screen */
        const char *err = lua_tostring(L, -1);
        if (lr_io_lock()) { FILE *f = fopen("native_log.txt", "a"); if (f) { fprintf(f, "boot.lua error: %s\n", err ? err : "?"); fclose(f); } lr_io_unlock(); }
        psp_fatal(err && *err ? err : "boot.lua failed");
    }
    /* no lua_close: finalizers could free sources the mixer still plays; leaving frees everything anyway */
    psp_quit();
    return 0;
}
