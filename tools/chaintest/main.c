/* chaintest: a stand-in for the PSPURP launcher, to test the launch protocol (DESIGN.md section 2) in PPSSPP or
 * on a PSP. Reads chaintest.txt next to this EBOOT:
 *     eboot=ms0:/PSP/GAME/PSPURP/players/love/EBOOT.PBP     what to start (also its argv[0])
 *     arg=ms0:/PSP/GAME/PSPURP/games/spectral-slash          argv[1..] (one line each, optional)
 *     return=self                                           appended last: self (default) = this EBOOT, none, or a path
 * Every start (also the return from the game) appends a line to chaintest.log and bumps the entry counter on
 * screen. Cross = start the game, Circle = exit to the XMB. */
#include <pspkernel.h>
#include <pspdebug.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <stdio.h>
#include <string.h>
#include "../../native/src/psp_exec.h"

PSP_MODULE_INFO("chaintest", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
PSP_HEAP_SIZE_KB(256);

static char dir[256], eboot[256], args[8][256], ret[256], logp[300], msg[512];
static int nargs;

static void trim(char *s) {
	char *e = s + strlen(s);
	while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
}
static void log_line(const char *m) {
	FILE *f = fopen(logp, "a");
	if (f) { fprintf(f, "%s\n", m); fclose(f); }
	pspDebugScreenPrintf("  %s\n", m);
}

int main(int argc, char **argv) {
	char line[300], path[300];
	snprintf(dir, sizeof dir, "%s", argc > 0 ? argv[0] : "");
	char *s = strrchr(dir, '/'); if (s) *s = 0;
	snprintf(logp, sizeof logp, "%s/chaintest.log", dir);
	pspDebugScreenInit();
	pspDebugScreenClear();
	/* entry counter = lines already in the log that start with "entry" */
	int entries = 1;
	FILE *f = fopen(logp, "r");
	if (f) { while (fgets(line, sizeof line, f)) if (!strncmp(line, "entry", 5)) entries++; fclose(f); }
	pspDebugScreenPrintf("\n  chaintest - entry #%d (argc=%d)\n\n", entries, argc);
	snprintf(msg, sizeof msg, "entry %d argc=%d argv0=%s", entries, argc, argc > 0 ? argv[0] : "");
	log_line(msg);
	snprintf(ret, sizeof ret, "self");
	snprintf(path, sizeof path, "%s/chaintest.txt", dir);
	if ((f = fopen(path, "r"))) {
		while (fgets(line, sizeof line, f)) {
			trim(line);
			char *eq = strchr(line, '=');
			if (!eq || line[0] == '#') continue;
			*eq = 0;
			if (!strcmp(line, "eboot")) snprintf(eboot, sizeof eboot, "%s", eq + 1);
			else if (!strcmp(line, "arg") && nargs < 7) snprintf(args[nargs++], 256, "%s", eq + 1);
			else if (!strcmp(line, "return")) snprintf(ret, sizeof ret, "%s", eq + 1);
		}
		fclose(f);
	} else log_line("chaintest.txt missing");
	if (!strcmp(ret, "self")) snprintf(ret, sizeof ret, "%s", argc > 0 ? argv[0] : "");
	pspDebugScreenPrintf("\n  start: %s\n", eboot);
	for (int i = 0; i < nargs; i++) pspDebugScreenPrintf("  arg:   %s\n", args[i]);
	pspDebugScreenPrintf("  return: %s\n\n  CROSS = start    CIRCLE = exit\n", ret);
	sceCtrlSetSamplingCycle(0);
	sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);
	SceCtrlData pad;
	unsigned old = 0xFFFFFFFF;
	for (;;) {
		sceCtrlReadBufferPositive(&pad, 1);
		unsigned pressed = pad.Buttons & ~old;
		old = pad.Buttons;
		if (pressed & PSP_CTRL_CIRCLE) break;
		if (pressed & PSP_CTRL_CROSS) {
			const char *av[10];
			int n = 0;
			av[n++] = eboot;
			for (int i = 0; i < nargs; i++) av[n++] = args[i];
			if (ret[0]) av[n++] = ret;
			snprintf(msg, sizeof msg, "launch %s (%d args)", eboot, n);
			log_line(msg);
			psp_exec_eboot(eboot, av, n, argc > 0 ? argv[0] : "", log_line);
		}
		sceDisplayWaitVblankStart();
	}
	sceKernelExitGame();
	return 0;
}
