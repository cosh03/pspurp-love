/* PSPURP remote input for the developer "PC control" mode. MIT.
 * Canonical copy: pspurp-launcher/src/pspurp_remote.{c,h}. Copies: pspurp-menu/src, ags-psp
 * Engine/platform/psp, lovewrap-psp native/src, fake08-psp platform/psp/source, renpy-study proto/psp. Keep them
 * identical (with pspurp_home.h next to them).
 *
 * Only when the stick has <home>/dev.txt (developer mode; home = PSP/GAME/PSPURP, or the folder named in
 * PSP/PSPURP/home.txt when PSPURP sits in a CAT_ category folder: pspurp_home.h, copy it along) AND PSPLink's usbhostfs is loaded
 * (host0:): a small thread reads host0:/pspurp-input at most every 50 ms (every 1 s while host0: is
 * missing; never before the USB link has been up for 1.5 s) and the code that reads the pad ORs in what it says. Callers never block on USB. The laptop
 * tools (psplink-host press.sh, stick.sh, launch.sh) write the file, one command per line:
 *     <seq> press <buttons hex> <lx|-1> <ly|-1> <ms>
 *     <seq> launch <game id>
 *     <seq> storage open          (the launcher: switch the link to USB storage; see pspurp_remote_storage)
 *     <seq> journal ack <n>       (the launcher: the PC has journal entries up to n; see pspurp_journal.h)
 *     <seq> pending apply         (the launcher: move PSP/PSPURP/pending/ into place, restart if it updated itself)
 * The launcher also runs it without dev.txt for the everyday link (pspurp_remote_start_link): then only
 * storage / journal commands count.
 * A seq not seen before starts the command; a press lasts <ms> from when the PSP first read it.
 *
 * Owner detection: apply() looks at the HARDWARE pad (before the remote buttons are ORed in). A real press or a
 * stick movement past the dead zone is the owner. The poller then rewrites host0:/pspurp-owner (at most every
 * 500 ms while the owner keeps playing), so its modification time on the PC = the owner's last input (laptop
 * clock; psplink-host/owner.sh reads it), and host0:/pspurp-status ("game=<id> remote=<0|1> owner=<0|1>
 * writer=<who>", rewritten only when it changes). "owner: start" / "owner: stop" (10 s without input) go to the
 * player's lastrun.log (lr_line, when linked) or to the hook set with pspurp_remote_set_log.
 * No libc: the menu plugin is a kernel module. */
#include "pspurp_remote.h"
#include "pspurp_home.h"
#include <pspkernel.h>
#include <pspiofilemgr.h>

#ifdef __cplusplus
extern "C" {   /* fake08 compiles this file as C++ */
#endif
int sceUsbGetState(void);   /* sceUsb (user) / sceUsb_driver (kernel): link -lpspusb or -lpspusb_driver */
void lr_line(const char *key, const char *value) __attribute__((weak));   /* players' lastrun.log */
#ifdef __cplusplus
}
#endif

static volatile int started, active, paused;
static volatile unsigned r_mask;
static volatile int r_lx = -1, r_ly = -1;
static volatile unsigned long long r_until;
static unsigned last_seq[5] = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};   /* press, launch, storage, journal, pending */
static volatile int pending_apply;
static volatile int link_user = 0;     /* started by pspurp_remote_start_link without the developer extras */
static volatile unsigned journal_ack;
static void (*link_hook)(void);
static volatile int storage_pending;
static char launch_id[48];
static volatile int launch_pending;

static unsigned long long now_us(void) { return sceKernelGetSystemTimeWide(); }

/* owner (hardware) input */
#define OWNER_IDLE_US 10000000ULL
#define OWNER_DEADZONE 40
static volatile unsigned long long owner_last;   /* last real press / stick movement, 0 = none yet */
static volatile unsigned owner_count;            /* bumps with every owner input (poller writes when it changed) */
static int owner_on;
static char game_id[48] = "", writer[24] = "", extra[48] = "";
static void (*log_hook)(const char *);
static void owner_log(const char *what) {
	if (log_hook) log_hook(what);
	else if (lr_line) lr_line("owner", what);
}
static void scopy(char *d, const char *s, int len) { int n = 0; while (s && s[n] && n < len - 1) { d[n] = s[n]; n++; } d[n] = 0; }
void pspurp_remote_set_game(const char *id, const char *who) { scopy(game_id, id, sizeof game_id); scopy(writer, who, sizeof writer); }
void pspurp_remote_set_log(void (*fn)(const char *)) { log_hook = fn; }
void pspurp_remote_set_extra(const char *kv) { scopy(extra, kv, sizeof extra); }
unsigned pspurp_remote_owner_ms(void) {
	return owner_last ? (unsigned)(now_us() - owner_last) / 1000 : 0xFFFFFFFF;
}

static const char *skip_sp(const char *p) { while (*p == ' ' || *p == '\t') p++; return p; }
static const char *word(const char *p, char *out, int len) {
	int n = 0;
	p = skip_sp(p);
	while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') { if (n < len - 1) out[n++] = *p; p++; }
	out[n] = 0;
	return p;
}
static long num(const char *s, int base) {
	long v = 0;
	int neg = 0;
	if (*s == '-') { neg = 1; s++; }
	if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
	for (; *s; s++) {
		int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10
		      : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : 99;
		if (d >= base) break;
		v = v * base + d;
	}
	return neg ? -v : v;
}
static int streq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

static void parse_line(const char *p) {
	char w[48];
	p = word(p, w, sizeof w);
	if (!w[0]) return;
	unsigned seq = (unsigned)num(w, 10);
	p = word(p, w, sizeof w);
	if (streq(w, "journal")) {
		if (seq == last_seq[3]) return;
		last_seq[3] = seq;
		p = word(p, w, sizeof w);
		if (streq(w, "ack")) { word(p, w, sizeof w); journal_ack = (unsigned)num(w, 10); }
		return;
	}
	if (streq(w, "pending")) {
		if (seq == last_seq[4]) return;
		last_seq[4] = seq;
		word(p, w, sizeof w);
		if (streq(w, "apply")) pending_apply = 1;
		return;
	}
	if (link_user && !streq(w, "storage")) return;   /* the everyday link: no remote buttons / launches */
	if (streq(w, "press")) {
		if (seq == last_seq[0]) return;
		last_seq[0] = seq;
		char a[16], b[16], c[16], d[16];
		p = word(p, a, sizeof a);
		p = word(p, b, sizeof b);
		p = word(p, c, sizeof c);
		p = word(p, d, sizeof d);
		long ms = d[0] ? num(d, 10) : 120;
		if (ms < 1) ms = 1;
		if (ms > 60000) ms = 60000;
		r_mask = (unsigned)num(a, 16);
		r_lx = b[0] ? (int)num(b, 10) : -1;
		r_ly = c[0] ? (int)num(c, 10) : -1;
		r_until = now_us() + (unsigned long long)ms * 1000;
	} else if (streq(w, "launch")) {
		if (seq == last_seq[1]) return;
		last_seq[1] = seq;
		word(p, launch_id, sizeof launch_id);
		if (launch_id[0]) launch_pending = 1;
	} else if (streq(w, "storage")) {
		if (seq == last_seq[2]) return;
		last_seq[2] = seq;
		word(p, w, sizeof w);
		if (streq(w, "open")) storage_pending = 1;
	}
}

/* host0: only once PSPLink's usbhostfs has a live link: USB connection established (0x002) for 1.5 s in a
 * row. Opening host0: while PSPLink was still bringing its link up (state 0x221: cable in, not yet
 * established, e.g. right after restart-launcher.sh) powered the PSP off. */
static unsigned long long up_since;   /* 0 = link not (yet) seen up; reset by a pause (sleep: the link restarts) */
static int link_ready(void) {
	if (!(sceUsbGetState() & 0x002)) { up_since = 0; return 0; }
	if (!up_since) up_since = now_us();
	return now_us() - up_since >= 1500000;
}

static void put(const char *path, const char *text) {
	SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0666);
	if (fd < 0) return;
	int n = 0;
	while (text[n]) n++;
	sceIoWrite(fd, text, n);
	sceIoClose(fd);
}
static char *cat(char *d, const char *s) { while (*s) *d++ = *s++; *d = 0; return d; }
static char *cat_u(char *d, unsigned v) { char t[12]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) *d++ = t[--n]; *d = 0; return d; }

/* host0:/pspurp-owner on owner input (<= every 500 ms), host0:/pspurp-status when it changes */
static void status_write(void) {
	static unsigned written_count, t_owner;
	static char last_status[160];
	unsigned t = (unsigned)now_us() / 1000;   /* 32-bit: no 64-bit division in the kernel plugin */
	if (owner_count != written_count && t - t_owner >= 500) {
		char b[32];
		cat(cat_u(cat(b, "owner "), owner_count), "\n");
		put("host0:/pspurp-owner", b);
		written_count = owner_count;
		t_owner = t;
	}
	if (!game_id[0]) return;   /* the menu plugin only reports owner input; the game / launcher writes the status */
	char st[160], *p = st;
	p = cat(p, "game=");
	p = cat(p, game_id[0] ? game_id : "-");
	p = cat(p, " remote=");
	p = cat(p, r_until && now_us() < r_until ? "1" : "0");
	p = cat(p, " owner=");
	p = cat(p, owner_on ? "1" : "0");
	p = cat(p, " writer=");
	p = cat(p, writer[0] ? writer : "-");
	if (extra[0]) { p = cat(p, " "); p = cat(p, extra); }
	cat(p, "\n");
	int same = 1;
	for (int i = 0; i < (int)sizeof st && same; i++) { if (st[i] != last_status[i]) same = 0; if (!st[i]) break; }
	if (!same) {
		put("host0:/pspurp-status", st);
		for (int i = 0; i < (int)sizeof st; i++) { last_status[i] = st[i]; if (!st[i]) break; }
	}
}

static int poller(SceSize args, void *argp) {
	static char buf[512];
	for (;;) {
		if (paused) { sceKernelDelayThread(200000); continue; }
		if (!link_ready()) { sceKernelDelayThread(200000); continue; }
		status_write();
		if (link_hook) link_hook();
		SceUID fd = sceIoOpen("host0:/pspurp-input", PSP_O_RDONLY, 0);
		if (fd < 0) {
			/* 0x80020321: no host0: device (PSPLink not loaded yet) */
			sceKernelDelayThread(fd == (int)0x80020321 ? 1000000 : 50000);
			continue;
		}
		int n = sceIoRead(fd, buf, sizeof buf - 1);
		sceIoClose(fd);
		if (n > 0) {
			buf[n] = 0;
			char *line = buf;
			for (char *q = buf;; q++) {
				if (*q == '\n' || *q == 0) {
					int end = *q == 0;
					*q = 0;
					parse_line(line);
					if (end) break;
					line = q + 1;
				}
			}
		}
		sceKernelDelayThread(link_user ? 250000 : 50000);
	}
	return 0;
}

int pspurp_remote_start(int kernel) {
	if (active) return 1;   /* not started yet, or started without dev.txt: (re)check */
	started = 1;
	SceIoStat st;
	int dev = 0;
	for (int i = 0; i < 2 && !dev; i++) {   /* <home>/dev.txt on ms0:, then ef0: */
		char flag[PSPURP_HOME_MAX + 16];
		pspurp_home_get(i ? "ef0:" : "ms0:", flag, PSPURP_HOME_MAX);
		int n = 0;
		while (flag[n]) n++;
		scopy(flag + n, "/dev.txt", 9);
		dev = sceIoGetstat(flag, &st) >= 0;
	}
	if (!dev) return 0;
	SceUID th = sceKernelCreateThread("pspurp remote", poller, kernel ? 0x11 : 0x18, 0x2000, kernel ? 0 : PSP_THREAD_ATTR_USER, NULL);
	if (th < 0) return 0;
	sceKernelStartThread(th, 0, NULL);
	active = 1;
	return 1;
}

int pspurp_remote_start_link(int dev, void (*hook)(void)) {
	link_hook = hook;
	if (active) { if (dev) link_user = 0; return 1; }
	started = 1;
	link_user = !dev;
	SceUID th = sceKernelCreateThread("pspurp remote", poller, 0x18, 0x2000, PSP_THREAD_ATTR_USER, NULL);
	if (th < 0) return 0;
	sceKernelStartThread(th, 0, NULL);
	active = 1;
	return 1;
}
int pspurp_remote_pending_apply(void) { int a = pending_apply; pending_apply = 0; return a; }
unsigned pspurp_remote_journal_ack(void) { unsigned a = journal_ack; journal_ack = 0; return a; }

int pspurp_remote_active(void) { return active; }
void pspurp_remote_pause(int p) { paused = p; if (p) up_since = 0; }

unsigned pspurp_remote_buttons(void) {
	if (!active || !r_mask) return 0;
	if (now_us() >= r_until) { r_mask = 0; return 0; }
	return r_mask;
}

static void owner_check(const SceCtrlData *pad) {
	unsigned long long t = now_us();
	int dx = (int)pad->Lx - 128, dy = (int)pad->Ly - 128;
	int input = (pad->Buttons & 0xF3F9) || dx > OWNER_DEADZONE || dx < -OWNER_DEADZONE || dy > OWNER_DEADZONE || dy < -OWNER_DEADZONE;
	if (input) {
		owner_last = t;
		owner_count++;
		if (!owner_on) { owner_on = 1; owner_log("start"); }
	} else if (owner_on && t - owner_last >= OWNER_IDLE_US) {
		owner_on = 0;
		owner_log("stop (10 s idle)");
	}
}

void pspurp_remote_apply(SceCtrlData *pad) {
	if (!started) pspurp_remote_start(0);
	if (!active) return;
	owner_check(pad);   /* the hardware state, before anything from the PC is added */
	if (!r_until) return;
	if (now_us() >= r_until) { r_mask = 0; r_until = 0; return; }
	pad->Buttons |= r_mask;
	if (r_lx >= 0) pad->Lx = (unsigned char)(r_lx > 255 ? 255 : r_lx);
	if (r_ly >= 0) pad->Ly = (unsigned char)(r_ly > 255 ? 255 : r_ly);
}

int pspurp_remote_storage(void) {
	if (!storage_pending) return 0;
	storage_pending = 0;
	return 1;
}
unsigned pspurp_remote_storage_seq(void) { return last_seq[2]; }
void pspurp_remote_storage_seen(unsigned seq) { last_seq[2] = seq; }

int pspurp_remote_launch(char *id, int len) {
	if (!launch_pending) return 0;
	launch_pending = 0;
	int n = 0;
	while (launch_id[n] && n < len - 1) { id[n] = launch_id[n]; n++; }
	id[n] = 0;
	return n > 0;
}
