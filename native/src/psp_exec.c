/* Chain-loading another EBOOT (the PSPURP launch protocol, pspurp-launcher/DESIGN.md section 2).
 *
 * kernel_functions.prx (RetroArch 1.21.0's, GPL) is loaded into the kernel partition and its exitspawn_kernel()
 * runs sceKernelLoadExecVSHMs2(file, {args, argp, key "game"}) in kernel mode. The prx is looked up next to our
 * own EBOOT, then in the folder of the target EBOOT, then in ms0:/PSP/GAME/RetroArch/. Fallback: user-mode
 * sceKernelLoadExec (works on some CFWs). Same code as fake08-psp/platform/psp/source/psp_exec.c. */
#include <pspkernel.h>
#include <pspmodulemgr.h>
#include <psploadexec.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "psp_exec.h"

void exitspawn_kernel(const char *fileName, SceSize args, void *argp);

/* import stub for it (what psp-build-exports -s would generate), inline so no extra assembler file is needed */
__asm__(
	"	.set push\n"
	"	.pushsection .rodata.sceResident, \"a\"\n"
	"	.word 0\n"
	"__stub_modulestr_kernel_functions:\n"
	"	.asciz \"kernel_functions\"\n"
	"	.align 2\n"
	"	.popsection\n"
	"	.pushsection .lib.stub, \"a\", @progbits\n"
	"	.word __stub_modulestr_kernel_functions\n"
	"	.word 0x40090000\n"
	"	.word 0x00010005\n"
	"	.word __stub_idtable_kernel_functions\n"
	"	.word __stub_text_kernel_functions\n"
	"	.popsection\n"
	"	.pushsection .rodata.sceNid, \"a\"\n"
	"__stub_idtable_kernel_functions:\n"
	"	.word 0xC2E1F88E\n"
	"	.popsection\n"
	"	.pushsection .sceStub.text, \"ax\", @progbits\n"
	"__stub_text_kernel_functions:\n"
	"	.set noreorder\n"
	"	.globl exitspawn_kernel\n"
	"	.type exitspawn_kernel, @function\n"
	"	.ent exitspawn_kernel, 0\n"
	"exitspawn_kernel:\n"
	"	jr $ra\n"
	"	nop\n"
	"	.end exitspawn_kernel\n"
	"	.size exitspawn_kernel, .-exitspawn_kernel\n"
	"	.popsection\n"
	"	.set pop\n");

/* libc stat, not sceIoGetstat (a direct IoFileMgrForUser call would split that library's import stubs) */
int psp_exists(const char *p) {
	struct stat st;
	return p && *p && stat(p, &st) == 0;
}

static int load_prx(const char *prx) {
	SceKernelLMOption opt;
	memset(&opt, 0, sizeof opt);
	opt.size = sizeof opt;
	opt.mpidtext = opt.mpiddata = 1; /* kernel partition */
	opt.access = 1;
	int id = sceKernelLoadModule(prx, 0, &opt);
	if (id >= 0) {
		int st = 0;
		id = sceKernelStartModule(id, (int)strlen(prx) + 1, (void *)prx, &st, NULL);
	}
	return id;
}

/* "ms0:/a/b/EBOOT.PBP" -> "ms0:/a/b/kernel_functions.prx" */
static void prx_beside(char *out, int n, const char *file) {
	snprintf(out, n, "%s", file ? file : "");
	char *s = strrchr(out, '/');
	if (s) snprintf(s + 1, n - (int)(s + 1 - out), "kernel_functions.prx");
	else out[0] = 0;
}

int psp_exec_eboot(const char *eboot, const char *const *argv, int argc, const char *own_eboot,
                   void (*log)(const char *)) {
	static char argp[1024], prx[256], msg[400];
	int len = 0;
	if (!eboot || !*eboot) return -1;
	if (!psp_exists(eboot) && log) {   /* stat can fail for other reasons than a missing file (no free handles): try anyway */
		snprintf(msg, sizeof msg, "exec: stat %s failed (errno %d); trying anyway", eboot, errno);
		log(msg);
	}
	for (int i = 0; i < argc; i++) {
		int l = (int)strlen(argv[i]) + 1;
		if (len + l > (int)sizeof argp) break;
		memcpy(argp + len, argv[i], l);
		len += l;
	}
	const char *cands[3];
	static char c0[256], c1[256];
	prx_beside(c0, sizeof c0, own_eboot);
	prx_beside(c1, sizeof c1, eboot);
	cands[0] = c0; cands[1] = c1; cands[2] = "ms0:/PSP/GAME/RetroArch/kernel_functions.prx";
	/* two rounds: a prx that stat finds first; then every candidate even when stat fails, after a short pause */
	for (int round = 0; round < 2; round++) {
		for (int i = 0; i < 3; i++) {
			if (!cands[i][0] || (round == 0 && !psp_exists(cands[i]))) continue;
			snprintf(prx, sizeof prx, "%s", cands[i]);
			int r = load_prx(prx);
			if (log) { snprintf(msg, sizeof msg, "exec: %s via %s (load %08X, round %d)", eboot, prx, (unsigned)r, round); log(msg); }
			if (r >= 0) exitspawn_kernel(eboot, len, argp);
		}
		if (round == 0) sceKernelDelayThread(200000);
	}
	if (log) { snprintf(msg, sizeof msg, "exec: no kernel_functions.prx worked; trying sceKernelLoadExec %s", eboot); log(msg); }
	/* fallback (works on some CFWs from user mode) */
	struct SceKernelLoadExecParam p;
	memset(&p, 0, sizeof p);
	p.size = sizeof p;
	p.args = len;
	p.argp = argp;
	int r = sceKernelLoadExec(eboot, &p);
	if (log) { snprintf(msg, sizeof msg, "exec: sceKernelLoadExec failed %08X", (unsigned)r); log(msg); }
	return -2;
}
