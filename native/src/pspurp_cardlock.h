/* PSPURP shared card-write lock for the players (canonical copy: pspurp-menu shared/; copied as-is into each
 * player repo). See pspurp_cardlock.c. */
#ifndef PSPURP_CARDLOCK_H
#define PSPURP_CARDLOCK_H
#ifdef __cplusplus
extern "C" {
#endif

#define PCL_USER_FLOOR_KB 1024   /* below it no card write starts (HW 2026-12-04: the card broke near 1 MB) */

/* 1 = the HOME menu plugin's lock (library PspurpCard: shared with the menu, the launcher and pspurp-link) is in
 * use; 0 = a local lock (no plugin: PPSSPP, or the plugin not installed) */
int pcl_linked(void);
/* Take the lock, recursive per thread; 1 = held (call pcl_unlock from the SAME thread). ms: the longest wait while
 * the HOME menu is closed (0 = try once, < 0 = no limit). While the menu is open or a sleep is under way it keeps
 * waiting whatever ms says (the game is paused then anyway), and after a sleep it waits 500 ms more for the
 * Memory Stick to settle. Never call it from a power callback (it may wait through the sleep). */
int pcl_lock(int ms);
void pcl_unlock(void);
/* bit 0: the HOME menu is open, bit 1: a sleep / standby is under way (0 without the plugin) */
int pcl_state(void);
unsigned pcl_user_free_kb(void);
int pcl_mem_ok(void);            /* free user memory >= PCL_USER_FLOOR_KB */
/* card write calls the guard refused (PCL_WRAP builds): below the floor / lock not free in time */
extern volatile unsigned pcl_refused_mem, pcl_refused_busy;

#ifdef __cplusplus
}
#endif
#endif
