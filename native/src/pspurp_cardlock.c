/* PSPURP shared card-write lock for the players (2026-12-05, "lost free space" hunt). Canonical copy: pspurp-menu
 * shared/pspurp_cardlock.{c,h}; each player repo carries an unchanged copy.
 *
 * The PSPURP HOME menu plugin exports one card lock (library PspurpCard, user syscalls; pspurp-menu src/cardio.c).
 * It holds it while it is open and through a sleep, and takes it before it suspends a game's threads, so no thread
 * is stopped inside the Memory Stick driver (a write broken off there left all the card's free space in one
 * orphaned cluster chain: HW 2026-12-04/05). The launcher and pspurp-link take it for every write; with this file
 * every player does too:
 *  - pcl_lock / pcl_unlock around the player's own whole-file writes (saves, config, logs), from one thread;
 *  - built with -DPCL_WRAP and linked with
 *      -Wl,--wrap=sceIoOpen,--wrap=sceIoClose,--wrap=sceIoWrite,--wrap=sceIoRemove,--wrap=sceIoRename,--wrap=sceIoMkdir,--wrap=sceIoRmdir
 *    every Memory Stick write call of the program (libc's and C++ streams' too) takes it per call, and an open for
 *    writing (and remove / rename / mkdir / rmdir) is refused below PCL_USER_FLOOR_KB of free user memory. A write
 *    or close on a file that is already open is never refused for memory (no half-written file).
 * The library is a weak import: without the plugin (PPSSPP, not installed) a local recursive lock is used.
 * While the menu is open or the PSP goes to sleep a writer waits (the game is paused then anyway) instead of
 * failing, so a save is not lost because HOME was pressed. */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <pspsysmem.h>
#include <string.h>
#include "pspurp_cardlock.h"

int pcl_cwLock(int ms);
void pcl_cwUnlock(void);
int pcl_cwState(int coop);

#define PCL_STUB(name) \
	"	.globl " #name "\n	.type " #name ", @function\n	.ent " #name ", 0\n" #name ":\n" \
	"	jr $ra\n	nop\n	.end " #name "\n	.size " #name ", .-" #name "\n"
/* weak import (0x40090000) of PspurpCard: Lock 0xECEBE5EA, Unlock 0xE660E958, State 0xAE40D396 */
__asm__(
	"	.set push\n"
	"	.pushsection .rodata.sceResident, \"a\"\n	.word 0\n"
	"__pclstub_modulestr:\n	.asciz \"PspurpCard\"\n	.align 2\n	.popsection\n"
	"	.pushsection .lib.stub, \"a\", @progbits\n"
	"	.word __pclstub_modulestr\n	.word 0x40090000\n	.word 0x00030005\n"
	"	.word __pclstub_idtable\n	.word __pclstub_text\n	.popsection\n"
	"	.pushsection .rodata.sceNid, \"a\"\n__pclstub_idtable:\n"
	"	.word 0xECEBE5EA\n	.word 0xE660E958\n	.word 0xAE40D396\n	.popsection\n"
	"	.pushsection .sceStub.text, \"ax\", @progbits\n__pclstub_text:\n	.set noreorder\n"
	PCL_STUB(pcl_cwLock) PCL_STUB(pcl_cwUnlock) PCL_STUB(pcl_cwState)
	"	.popsection\n	.set pop\n");

/* a stub the loader resolved: a j to the export, or a syscall that is not the "unresolved" one */
static int stub_linked(void *fn) {
	volatile const unsigned *w = (const unsigned *)fn;
	unsigned a = w[0], b = w[1];
	if ((a >> 26) == 2) return 1;
	if ((b & 0xFC00003F) == 0x0000000C) {
		unsigned code = (b >> 6) & 0xFFFFF;
		return code != 0x15 && code != 0 && code != 0xFFFFF;
	}
	return 0;
}
static int linked = -1;
int pcl_linked(void) {
	if (linked < 0) linked = stub_linked((void *)pcl_cwLock) && stub_linked((void *)pcl_cwUnlock) && stub_linked((void *)pcl_cwState);
	return linked;
}
int pcl_state(void) { return pcl_linked() ? pcl_cwState(0) : 0; }

static unsigned ms_now(void) { return sceKernelGetSystemTimeLow() / 1000; }

/* the local fallback: recursive per thread */
static SceUID lsema = -1;
static volatile SceUID lowner;
static volatile int ldepth;
static int local_lock(int ms) {
	SceUID me = sceKernelGetThreadId();
	if (lowner == me) { ldepth++; return 1; }
	if (lsema < 0) {   /* first use: created once (a race here only makes a second, unused sema) */
		SceUID s = sceKernelCreateSema("pspurp cardlock", 0, 1, 1, NULL);
		if (lsema < 0) lsema = s;
	}
	int r;
	if (ms == 0) r = sceKernelPollSema(lsema, 1);
	else if (ms < 0) r = sceKernelWaitSema(lsema, 1, NULL);
	else { SceUInt to = (SceUInt)ms * 1000; r = sceKernelWaitSema(lsema, 1, &to); }
	if (r < 0) return 0;
	lowner = me; ldepth = 1;
	return 1;
}
static void local_unlock(void) {
	if (lowner != sceKernelGetThreadId() || ldepth <= 0) return;
	if (--ldepth == 0) { lowner = 0; sceKernelSignalSema(lsema, 1); }
}

int pcl_lock(int ms) {
	if (!pcl_linked()) return local_lock(ms);
	unsigned t0 = ms_now();
	int slept = 0;
	for (;;) {
		if (pcl_cwLock(ms == 0 ? 0 : 250)) {
			if (slept) sceKernelDelayThread(500000);   /* the Memory Stick settles after a wake */
			return 1;
		}
		if (ms == 0) return 0;
		int st = pcl_cwState(0);
		if (st & 3) { slept |= st & 2; t0 = ms_now(); continue; }   /* menu open / sleeping: wait it out */
		if (ms > 0 && (int)(ms_now() - t0) >= ms) return 0;
	}
}
void pcl_unlock(void) {
	if (pcl_linked()) pcl_cwUnlock();
	else local_unlock();
}

unsigned pcl_user_free_kb(void) { return (unsigned)sceKernelTotalFreeMemSize() / 1024; }
int pcl_mem_ok(void) { return pcl_user_free_kb() >= PCL_USER_FLOOR_KB; }

volatile unsigned pcl_refused_mem, pcl_refused_busy;

#ifdef PCL_WRAP
/* ---- every card write call of the program (linked with --wrap) ---- */
#define PCL_WAIT_MS 3000
SceUID __real_sceIoOpen(const char *file, int flags, SceMode mode);
int __real_sceIoClose(SceUID fd);
int __real_sceIoWrite(SceUID fd, const void *data, SceSize size);
int __real_sceIoRemove(const char *file);
int __real_sceIoRename(const char *oldname, const char *newname);
int __real_sceIoMkdir(const char *dir, SceMode mode);
int __real_sceIoRmdir(const char *path);

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int starts(const char *p, const char *w) { while (*w) if (lc(*p++) != *w++) return 0; return 1; }
static int is_card(const char *p) {
	return p && !starts(p, "host") && !starts(p, "flash") && !starts(p, "disc") && !starts(p, "umd") && !starts(p, "tty");
}
#define NFD 32
static volatile SceUID wfd[NFD];
static void fd_add(SceUID fd) { for (int i = 0; i < NFD; i++) if (!wfd[i]) { wfd[i] = fd; return; } }
static int fd_has(SceUID fd) { if (fd <= 0) return 0; for (int i = 0; i < NFD; i++) if (wfd[i] == fd) return 1; return 0; }
static void fd_del(SceUID fd) { for (int i = 0; i < NFD; i++) if (wfd[i] == fd) wfd[i] = 0; }

static int begin(int mem) {
	if (mem && !pcl_mem_ok()) { pcl_refused_mem++; return (int)0x80020190u; }   /* SCE_KERNEL_ERROR_NO_MEMORY */
	if (!pcl_lock(PCL_WAIT_MS)) { pcl_refused_busy++; return (int)0x80010010u; } /* EBUSY */
	return 0;
}
SceUID __wrap_sceIoOpen(const char *file, int flags, SceMode mode) {
	if (!is_card(file) || !(flags & (PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC | PSP_O_APPEND)))
		return __real_sceIoOpen(file, flags, mode);
	int e = begin(1);
	if (e) return e;
	SceUID fd = __real_sceIoOpen(file, flags, mode);
	if (fd > 0) fd_add(fd);
	pcl_unlock();
	return fd;
}
int __wrap_sceIoWrite(SceUID fd, const void *data, SceSize size) {
	if (!fd_has(fd)) return __real_sceIoWrite(fd, data, size);
	int e = begin(0);
	if (e) return e;
	int r = __real_sceIoWrite(fd, data, size);
	pcl_unlock();
	return r;
}
int __wrap_sceIoClose(SceUID fd) {
	if (!fd_has(fd)) return __real_sceIoClose(fd);
	int got = pcl_lock(PCL_WAIT_MS);   /* a close must happen: done even without the lock */
	int r = __real_sceIoClose(fd);
	fd_del(fd);
	if (got) pcl_unlock();
	return r;
}
#define PCL_GUARD(call) do { if (!is_card(a)) return call; int e = begin(1); if (e) return e; int r = call; pcl_unlock(); return r; } while (0)
int __wrap_sceIoRemove(const char *a) { PCL_GUARD(__real_sceIoRemove(a)); }
int __wrap_sceIoRename(const char *a, const char *b) { PCL_GUARD(__real_sceIoRename(a, b)); }
int __wrap_sceIoMkdir(const char *a, SceMode m) { PCL_GUARD(__real_sceIoMkdir(a, m)); }
int __wrap_sceIoRmdir(const char *a) { PCL_GUARD(__real_sceIoRmdir(a)); }
#endif
