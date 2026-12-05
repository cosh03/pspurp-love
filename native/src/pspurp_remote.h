/* PSPURP remote input for the developer "PC control" mode. MIT.
 * Canonical copy: pspurp-launcher/src/pspurp_remote.{c,h}. Copies: pspurp-menu/src, ags-psp
 * Engine/platform/psp, lovewrap-psp native/src, fake08-psp platform/psp/source, renpy-study proto/psp. Keep them
 * identical (with pspurp_home.h next to them). */
#ifndef PSPURP_REMOTE_H
#define PSPURP_REMOTE_H
#include <pspctrl.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSPURP_REMOTE_HOME 0x00010000   /* PSP_CTRL_HOME: only the menu plugin acts on it */

/* Starts the poller (apply() calls it on first use; call it again after dev.txt appears). Does nothing (no thread, no further I/O)
 * unless <home>/dev.txt exists (<dev>:/PSP/GAME/PSPURP, or the folder in <dev>:/PSP/PSPURP/home.txt: pspurp_home.h). kernel = 1 in a kernel module (the menu plugin). */
int pspurp_remote_start(int kernel);
/* ORs the remote buttons into pad->Buttons and replaces the stick while a remote press lasts. */
void pspurp_remote_apply(SceCtrlData *pad);
/* the buttons held remotely right now (0 when none) */
unsigned pspurp_remote_buttons(void);
/* a pending "launch <id>" command (once), else 0 */
int pspurp_remote_launch(char *id, int len);
/* a pending "storage open" command (once), else 0: only the launcher acts on it */
int pspurp_remote_storage(void);
/* the seq of the last "storage open" read; _seen marks one as handled already (call before start: the launcher
 * keeps the last one it acted on across boots, so a command left in host0:/pspurp-input is not run again) */
unsigned pspurp_remote_storage_seq(void);
void pspurp_remote_storage_seen(unsigned seq);
/* extra "key=value" words appended to host0:/pspurp-status (e.g. "battery=87"); "" = none */
void pspurp_remote_set_extra(const char *kv);
/* the launcher's everyday link (pspurp-link "user" mode, no dev.txt): the poller runs for "storage open" and
 * "journal ack" only (no remote buttons / launches unless dev); calls hook (on the poller thread) every pass
 * while host0: is up, for the hello / journal copies. dev = 1 also takes press / launch. */
int pspurp_remote_start_link(int dev, void (*hook)(void));
/* a pending "<seq> pending apply" (once): 1, else 0 */
int pspurp_remote_pending_apply(void);
/* a pending "<seq> journal ack <n>" (once): n, else 0 */
unsigned pspurp_remote_journal_ack(void);
/* 1 while the poller runs (developer mode with dev.txt) */
int pspurp_remote_active(void);
/* owner detection (see pspurp_remote.c): what runs (game id or "launcher") and who writes the status */
void pspurp_remote_set_game(const char *id, const char *writer);
/* where "start" / "stop (10 s idle)" lines go when lr_line (players' lastrun.log) is not linked */
void pspurp_remote_set_log(void (*fn)(const char *));
/* ms since the owner's last real input (0xFFFFFFFF = none yet) */
unsigned pspurp_remote_owner_ms(void);
/* the menu plugin: no I/O around sleep */
void pspurp_remote_pause(int paused);

#ifdef __cplusplus
}
#endif
#endif
