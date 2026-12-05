/* lastrun.log writer, see lastrun.h. Same file in lovewrap-psp, fake08-psp, bitsy-psp, tic80-psp and EasyRPG Player
 * (lastrun.cpp). Every line is appended with its own sceIoOpen/Write/Close: no FILE (no heap), no handle kept open.
 * A handle held open across other handles' appends must never be closed: closing it wrote its stale size back
 * to the directory entry on hardware and cut the file (Disposable's log kept only the last 2 lines). */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>
#include <malloc.h>
#include "lastrun.h"
#include "pspurp_cardlock.h"

static char lr_path[300];
static long lr_size;
static int lr_on, lr_done, lr_err;
static unsigned long long lr_t0;
static char lr_buf[2600];
/* One writer at a time: the PSP's FAT driver is not safe for two handles on one file. HW test 2026-12-04
 * (pspurp-link/../fattest): 3 threads doing open(APPEND)/write/close on one file lost 23% of the lines and leaked
 * clusters even with clean closes; with a rename/truncate in between it leaked 200+ clusters per run, left
 * 1166 ghost directory entries, cross-linked the directory and freed a cluster of another file (launcher.log).
 * The main thread, the watchdog, the loader and the exit callback all log here, so every record is formatted
 * and written under this semaphore (a line that can't get it within 1 s is dropped, never written unlocked).
 * The file is also capped (LR_MAX): a log never grows without bound. */
#define LR_MAX (256 * 1024)
static SceUID lr_sema = -1;
static volatile int lr_susp;   /* also read by lr_io_lock below */
static int lr_lock(void) {
	if (lr_susp) return 0;   /* asleep: lr_suspend holds the lock */
	if (lr_sema < 0) return 1;
	SceUInt to = 1000000;
	return sceKernelWaitSema(lr_sema, 1, &to) >= 0;
}
static void lr_unlock(void) { if (lr_sema >= 0) sceKernelSignalSema(lr_sema, 1); }
/* The player's other card logs (native_log.txt, profiler files) share ONE lock with the same rule (1 s, else the
 * write is dropped): main thread, log writer thread, sound prefetch thread and the quit path all append to them.
 * Created before main() so no thread can race its creation. */
static SceUID lr_io_sema = -1;
__attribute__((constructor)) static void lr_io_init(void) { lr_io_sema = sceKernelCreateSema("cardlog", 0, 1, 1, NULL); }
int lr_card_ok(void);
/* + the PSPURP card lock (pspurp_cardlock.c: the HOME menu plugin's when installed) for 1 s, taken after the local one
 * and given back first by lr_io_unlock (the same thread: callers hold it around open .. close) */
int lr_io_lock(void) {
	if (!lr_card_ok()) return 0;   /* asleep / below the memory floor: the write is dropped */
	if (lr_io_sema >= 0) { SceUInt to = 1000000; if (sceKernelWaitSema(lr_io_sema, 1, &to) < 0) return 0; }
	if (lr_susp || !pcl_lock(1000)) { if (lr_io_sema >= 0) sceKernelSignalSema(lr_io_sema, 1); return 0; }
	if (lr_susp) { pcl_unlock(); if (lr_io_sema >= 0) sceKernelSignalSema(lr_io_sema, 1); return 0; }
	return 1;
}
void lr_io_unlock(void) { pcl_unlock(); if (lr_io_sema >= 0) sceKernelSignalSema(lr_io_sema, 1); }
#define LR_IO_SEMA lr_io_sema
/* ---- card-write safety (HW 2026-12-04; same rules as renpy-study proto/psp/lastrun.c) ----
 * (b) Sleep: a card write that runs across a suspend + wake left the card's whole free space as one lost cluster
 *     chain. lr_suspend(1) from the power callback takes the card locks (waits up to 3 s for a write in flight),
 *     syncs the device and KEEPS the locks while the PSP sleeps, so no log line, save or config write can start;
 *     lr_suspend(0) on PSP_POWER_CB_RESUME_COMPLETE gives them back after a 500 ms settle.
 * (c) Memory floor: with ~1 MB of user memory free (sceKernelTotalFreeMemSize) the card driver misbehaves. Below
 *     LR_MEM_FLOOR_KB nothing is written to the card: log lines go to stdout only, saves / config writes are refused
 *     by lr_card_begin and the caller keeps them dirty and retries. Each transition is printed once to stdout; the
 *     low spell is logged to the card after recovery. Free memory is read at most every 250 ms (cached flag). */
static void lr_tty(const char *a, const char *b, const char *c) {   /* stdout (PSPLink tty), never the card */
	char t[200]; int n = snprintf(t, sizeof t, "[lastrun] %s%s%s\n", a, b ? b : "", c ? c : "");
	if (n > 0) sceIoWrite(1, t, n < (int)sizeof t ? n : (int)sizeof t - 1);
}
void lr_tty_line(const char *a, const char *b) { lr_tty(a, b, NULL); }
static volatile int lr_susp_locked;
static char lr_dev[16] = "ms0:";
static int (*lr_gate)(void);
void lr_set_gate(int (*ok)(void)) { lr_gate = ok; }
static volatile int lr_low;
static volatile unsigned lr_low_n, lr_low_logged, lr_low_kb, lr_low_min_kb, lr_low_ms, lr_low_lines;
static volatile unsigned long long lr_mem_t, lr_low_t0;
int lr_mem_low(void) {
	unsigned long long t = sceKernelGetSystemTimeWide();
	if (lr_mem_t && t - lr_mem_t < 250000ULL) return lr_low;
	lr_mem_t = t;
	unsigned kb = (unsigned)sceKernelTotalFreeMemSize() / 1024;
	char m[32];
	if (kb < LR_MEM_FLOOR_KB) {
		if (!lr_low) {
			lr_low_kb = lr_low_min_kb = kb; lr_low_t0 = t; lr_low_lines = 0; lr_low_n++;
			snprintf(m, sizeof m, "%u", kb);
			lr_tty("mem low free_kb=", m, " (card writes stopped)");
		} else if (kb < lr_low_min_kb) lr_low_min_kb = kb;
		lr_low = 1;
	} else if (lr_low) {
		lr_low_ms = (unsigned)((t - lr_low_t0) / 1000ULL);
		lr_low = 0;
		snprintf(m, sizeof m, "%u", kb);
		lr_tty("mem ok free_kb=", m, " (card writes allowed)");
	}
	return lr_low;
}
int lr_suspended(void) { return lr_susp; }
int lr_card_ok(void) { return !lr_susp && !lr_mem_low() && (!lr_gate || lr_gate()); }
/* the card note for a finished low-memory spell (written by the next line that reaches the card) */
static int lr_low_note(char *out, int cap) {
	if (lr_low || lr_low_n == lr_low_logged) return 0;
	lr_low_logged = lr_low_n;
	return snprintf(out, cap, "mem low free_kb=%u min_kb=%u for %u ms: %u log line(s) not written, card writes deferred",
	                lr_low_kb, lr_low_min_kb, lr_low_ms, lr_low_lines);
}
static int lr_take(SceUID s, unsigned us) { SceUInt to = us; return s < 0 || sceKernelWaitSema(s, 1, &to) >= 0; }
static void lr_give(SceUID s) { if (s >= 0) sceKernelSignalSema(s, 1); }
void lr_suspend(int on) {
	if (on) {
		if (lr_susp) return;
		lr_susp = 1;
		int a = lr_take(LR_IO_SEMA, 3000000), b = lr_take(lr_sema, 3000000);
		lr_susp_locked = (a ? 1 : 0) | (b ? 2 : 0);
		if (a && b) sceIoSync(lr_dev, 0);
		lr_tty(a && b ? "suspend: card writes stopped" : "suspend: card lock busy 3 s, sleeping anyway", NULL, NULL);
	} else {
		if (!lr_susp) return;
		sceKernelDelayThread(500000);        /* the Memory Stick settles after the wake */
		int l = lr_susp_locked;
		lr_susp_locked = 0;
		lr_susp = 0;
		if (l & 2) lr_give(lr_sema);
		if (l & 1) lr_give(LR_IO_SEMA);
		lr_tty("resume: card writes allowed", NULL, NULL);
	}
}
/* A save / config write: both card locks (the logs' too: nothing else touches the card meanwhile). 0 = not now
 * (suspended, below the memory floor, or busy): keep the data dirty and retry later. Never log while holding it. */
int lr_card_begin(const char *who, unsigned timeout_us) {
	if (!lr_card_ok()) { lr_tty("card write deferred: ", who, lr_susp ? " (suspended)" : " (low memory)"); return 0; }
	if (!lr_take(LR_IO_SEMA, timeout_us)) { lr_tty("card write deferred: ", who, " (lock busy)"); return 0; }
	if (!lr_take(lr_sema, timeout_us)) { lr_give(LR_IO_SEMA); lr_tty("card write deferred: ", who, " (lock busy)"); return 0; }
	if (lr_susp) { lr_give(lr_sema); lr_give(LR_IO_SEMA); return 0; }   /* the power callback came in between */
	/* the PSPURP card lock last (the HOME menu plugin's when installed: it holds it while open and through a sleep and
	 * takes it before it suspends the game's threads); never taken in the power callback (lr_suspend) */
	if (!pcl_lock((int)(timeout_us / 1000))) { lr_give(lr_sema); lr_give(LR_IO_SEMA); lr_tty("card write deferred: ", who, " (card lock busy)"); return 0; }
	if (lr_susp) { pcl_unlock(); lr_give(lr_sema); lr_give(LR_IO_SEMA); return 0; }
	return 1;
}
void lr_card_end(void) { pcl_unlock(); lr_give(lr_sema); lr_give(LR_IO_SEMA); }

unsigned lr_tenths(void) {
	if (!lr_on) return 0;
	return (unsigned)((sceKernelGetSystemTimeWide() - lr_t0) / 100000ULL);
}

static void lr_write(const char *s, int n) {   /* caller holds the lock */
	if (!lr_on || n <= 0 || lr_size + n > LR_MAX) return;
	if (!lr_card_ok()) {   /* asleep / below the memory floor: stdout only */
		if (!(lr_low_lines++ & 15)) lr_tty("card off (low memory or asleep): log line(s) not written: ", s, NULL);
		return;
	}
	if (!pcl_lock(1000)) {   /* the PSPURP card lock (HOME menu open / busy): stdout only */
		lr_tty("card lock busy: log line not written: ", s, NULL);
		return;
	}
	SceUID fd = sceIoOpen(lr_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
	if (fd >= 0) {
		sceIoLseek32(fd, 0, PSP_SEEK_END);
		sceIoWrite(fd, s, n);
		sceIoClose(fd);
	}
	pcl_unlock();
	lr_size += n;
}

static void lr_line_locked(const char *key, const char *value) {
	if (!lr_on) return;
	{ char t[200]; if (lr_low_note(t, sizeof t) > 0) lr_line_locked("warn", t); }
	if (!strcmp(key, "error")) lr_err = 1;
	int n = snprintf(lr_buf, sizeof lr_buf, "%s=", key);
	const char *v = value ? value : "";
	int budget = 2048;
	for (; *v && n < (int)sizeof lr_buf - 8 && budget > 0; v++, budget--) {
		if (*v == '\r') continue;
		if (*v == '\n') {
			if (!v[1]) break;
			lr_buf[n++] = '\n'; lr_buf[n++] = ' '; lr_buf[n++] = ' ';
		} else lr_buf[n++] = *v;
	}
	if (*v && budget <= 0) { memcpy(lr_buf + n, " ...", 4); n += 4; }
	lr_buf[n++] = '\n';
	lr_write(lr_buf, n);
}

void lr_line(const char *key, const char *value) {
	if (!lr_on || !lr_lock()) return;
	lr_line_locked(key, value);
	lr_unlock();
}

void lr_printf(const char *key, const char *fmt, ...) {
	static char tmp[1024];
	if (!lr_on || !lr_lock()) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	lr_line_locked(key, tmp);
	lr_unlock();
}

void lr_start(const char *path, const char *player, const char *version, const char *game, const char *game_dir,
              const char *ret) {
	/* sceIo needs a full path (libc keeps its own cwd): a relative path is made absolute here */
	if (!strchr(path, ':')) {
		char cwd[240];
		if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
		size_t c = strlen(cwd);
		snprintf(lr_path, sizeof lr_path, "%s%s%s", cwd, c && cwd[c - 1] != '/' ? "/" : "", path);
	} else snprintf(lr_path, sizeof lr_path, "%s", path);
	{ const char *c = strchr(lr_path, ':'); int l = c ? (int)(c - lr_path) + 1 : 0; if (l > 0 && l < (int)sizeof lr_dev) { memcpy(lr_dev, lr_path, l); lr_dev[l] = 0; } }
	lr_t0 = sceKernelGetSystemTimeWide();
	SceUID fd = sceIoOpen(lr_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd < 0) return;
	sceIoClose(fd);
	if (lr_sema < 0) lr_sema = sceKernelCreateSema("lastrun", 0, 1, 1, NULL);
	lr_on = 1; lr_size = 0; lr_done = 0;
	lr_line("lastrun", "1");
	lr_line("player", player);
	lr_line("version", version);
	lr_line("build", __DATE__ " " __TIME__);
	lr_line("game", game);
	lr_line("game_dir", game_dir);
	lr_line("return", ret && *ret ? ret : "none");
	time_t t = time(NULL);
	struct tm tm;
	gmtime_r(&t, &tm);
	lr_printf("start", "%04d-%02d-%02d %02d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
	          tm.tm_min, tm.tm_sec);
	lr_line("note", pcl_linked() ? "card lock: shared with the HOME menu" : "card lock: local (no menu plugin)");
}

void lr_milestone(const char *name) {
	unsigned t = lr_tenths();
	lr_printf("milestone", "%s t=%u.%u", name, t / 10, t % 10);
}

/* lovewrap-psp only: the stats line formatted for a writer thread (the caller appends it to lr_file()), so a game
 * frame never waits for the Memory Stick (an append took ~110 ms on a PSP: every 30 s window's worst frame). Returns
 * the length, 0 when the log is off or full. */
int lr_stats_format(char *out, int cap, const char *pairs) {
	if (!lr_on || lr_size > 16 * 1024 || cap < 32) return 0;
	unsigned t = lr_tenths();
	int n = snprintf(out, cap - 1, "stats=t=%u.%u %s", t / 10, t % 10, pairs);
	if (n < 0) return 0;
	if (n > cap - 2) n = cap - 2;
	out[n++] = '\n';
	lr_size += n;
	return n;
}
const char *lr_file(void) { return lr_path; }
/* The engine's log writer thread appends its lastrun.log lines here: lastrun.log has one lock (lr_sema) and one cap. */
void lr_append(const char *s, int n) { if (!lr_on || !lr_lock()) return; lr_write(s, n); lr_unlock(); }
void lr_stats(const char *pairs) {
	if (lr_size > 16 * 1024) return;   /* profile=1 lines are ~400 bytes */
	unsigned t = lr_tenths();
	lr_printf("stats", "t=%u.%u %s", t / 10, t % 10, pairs);
}

int lr_exited(void) { return lr_done; }
int lr_has_error(void) { return lr_err; }

void lr_exit(const char *reason) {
	if (!lr_on || lr_done) return;
	lr_done = 1;
	unsigned t = lr_tenths();
	lr_printf("exit", "%s t=%u.%u", reason, t / 10, t % 10);
}

/* HOME -> "Quit game? Yes", from the exit callback (its own thread): exit=home + leave=xmb in one write from a
 * stack buffer, then sceKernelExitGame like every PSP game. Never chain-loads the launcher (the system stays in
 * its exiting state after a HOME quit; a chain-loaded launcher would hang on "Please wait" at the next HOME). */
void lr_home_exit_game(void) {
	if (lr_on && !lr_done) {
		lr_done = 1;
		char b[64];
		unsigned t = lr_tenths();
		int n = snprintf(b, sizeof b, "exit=home t=%u.%u\nleave=xmb\n", t / 10, t % 10);
		if (lr_lock()) { lr_write(b, n); lr_unlock(); }
	}
	sceKernelExitGame();
	for (;;) sceKernelSleepThread();
}

void lr_leave(const char *target) {
	if (target && *target) lr_printf("leave", "launcher %s", target);
	else lr_line("leave", "xmb");
}

/* The libc heap is one partition block (PSP_HEAP_SIZE_KB(-n): all but n KB of the user memory at the first malloc;
 * about 23 MB on a PSP-1000, about 51 MB on a 2000/3000/Street with MEMSIZE=1). Its unused room is measured by
 * moving the break up and straight back (no memory is touched); call before any other thread runs. */
static unsigned lr_heap_kb;
unsigned lr_measure_heap_kb(void) {
	free(malloc(16));                         /* make sure the heap block exists */
	unsigned lo = 0, hi = 128u << 20;
	while (hi - lo > 4096) {
		unsigned mid = ((lo + hi) / 2) & ~15u;
		void *r = sbrk((ptrdiff_t)mid);
		if (r == (void *)-1) hi = mid;
		else { sbrk(-(ptrdiff_t)mid); lo = mid; }
	}
	struct mallinfo mi = mallinfo();
	lr_heap_kb = (unsigned)((lo + (unsigned)mi.arena) / 1024);
	return lr_heap_kb;
}
unsigned lr_heap_kb_value(void) { return lr_heap_kb; }
