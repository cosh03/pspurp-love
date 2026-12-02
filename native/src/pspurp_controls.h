/* PSPURP per-game controls: the shared controls.cfg / presets.cfg parser. MIT.
 * Canonical copy: pspurp-launcher/src/pspurp_controls.{c,h} (+ pspurp_controls_presets.h, generated from
 * src/controls/presets.cfg by tools/gen-controls-presets.py). Copies next to every pspurp_remote.c and in the
 * players that have no remote helper (tic80-psp, bitsy-psp, player). Keep them identical.
 * Format reference: docs/CONTROLS.md. No libc on the PSP (the menu plugin is a kernel module); compiles as C or C++.
 *
 * controls.cfg (ms0:/PSP/GAME/PSPURP/games/<id>/controls.cfg) is a flat "key = value" file:
 *     version = 1
 *     engine  = love                    love | pico8 | tic80 | ags | easyrpg | bitsy | retro
 *     preset  = love-keyboard           the preset it was made from (inputs not listed come from it)
 *     name    = LÖVE keyboard           shown in the HOME menu / launcher
 *     stick   = analog                  dpad | mouse | analog | off   (empty = the player's default)
 *     mouse   = auto                    virtual mouse at start: auto | on | off (LÖVE, AGS)
 *     CROSS   = pad:a key:space ~key:return
 *     mouse.CROSS = mouse:1             ADDED to CROSS while the virtual mouse is on
 * An input's value is up to PCTL_MAX_ACTS space-separated actions "kind:arg"; "~" in front = held only (LÖVE:
 * love.keyboard.isDown answers, no keypressed event). "none" = the button does nothing.
 * presets.cfg holds "[<preset id>]" sections with the same keys. */
#ifndef PSPURP_CONTROLS_H
#define PSPURP_CONTROLS_H

#ifdef __cplusplus
extern "C" {
#endif

enum { PCTL_UP, PCTL_DOWN, PCTL_LEFT, PCTL_RIGHT, PCTL_CROSS, PCTL_CIRCLE, PCTL_SQUARE, PCTL_TRIANGLE,
       PCTL_L, PCTL_R, PCTL_START, PCTL_SELECT, PCTL_N };
#define PCTL_ACT_LEN 96
#define PCTL_MAX_ACTS 6
#define PCTL_PRESETS_PATH "ms0:/PSP/PSPURP/controls/presets.cfg"

typedef struct {
    char engine[16], preset[40], name[64];
    char stick[12];                      /* "" = the player's default */
    char mouse[8];                       /* "" = the player's default */
    char act[PCTL_N][PCTL_ACT_LEN];      /* "" = not mapped by the file (player default); "none" = nothing */
    char mouse_act[PCTL_N][PCTL_ACT_LEN];
    int source;                          /* PCTL_SRC_* */
} pspurp_controls;
enum { PCTL_SRC_NONE, PCTL_SRC_GAME, PCTL_SRC_BUILTIN };

typedef struct { char kind[12]; char arg[40]; int quiet; } pspurp_action;

extern const char *const pspurp_ctl_names[PCTL_N];      /* "UP" … "SELECT" */
extern const char *const pspurp_ctl_glyphs[PCTL_N];     /* short labels for a button map: "Up" "X" "O" … */
extern const unsigned pspurp_ctl_masks[PCTL_N];         /* PSP_CTRL_* bits */

void pspurp_controls_clear(pspurp_controls *c);
/* Parses text into c. section NULL: the whole text as a flat file (controls.cfg); else only "[section]".
 * Returns the number of keys read (0: nothing / section missing). Later keys override earlier ones. */
int pspurp_controls_parse(pspurp_controls *c, const char *text, const char *section);
/* Fills inputs c leaves empty from preset id (looked up in presets_text, then in the built-in presets).
 * Returns 1 when the preset was found. */
int pspurp_controls_fill(pspurp_controls *c, const char *id, const char *presets_text);
/* Loads <game_dir>/controls.cfg (and its preset). Returns 1 and source = PCTL_SRC_GAME when the game has one;
 * otherwise c holds the engine's default built-in preset (source = PCTL_SRC_BUILTIN, for display only: players
 * keep their own built-in behaviour) and it returns 0. engine may be NULL (no defaults). */
int pspurp_controls_load(pspurp_controls *c, const char *game_dir, const char *engine);
/* The built-in presets text (presets.cfg format) and the default preset id of an engine (NULL if unknown). */
const char *pspurp_controls_builtin(void);
const char *pspurp_controls_default_preset(const char *engine);

/* Iterates the actions of an input value: while (pspurp_action_next(&p, &a)) … */
int pspurp_action_next(const char **cursor, pspurp_action *a);
/* 1 if the value holds an action of this kind (and arg, when arg is not NULL) */
int pspurp_action_has(const char *value, const char *kind, const char *arg);
/* Human label of one action ("Space", "Left click", "PICO-8 O") and of an input's whole value
 * ("Space / Z" — held-only actions are left out; "-" when empty or none). Returns the length. */
int pspurp_action_label(const pspurp_action *a, char *out, int len);
int pspurp_controls_label(const char *value, char *out, int len);
/* The i-th system shortcut line (reserved, not remappable) for an engine, NULL past the end. */
const char *pspurp_controls_system(const char *engine, int i);

/* ---- stage 3: writing + live apply ------------------------------------------------------------------------------
 * The HOME menu edits a game's controls in-game: it writes controls.cfg with pspurp_controls_write_file() (text to
 * "<path>.new", then remove + rename: a reader that finds only the .new file takes that one) and then calls
 * pspurp_controls_signal(), which sets the "PSPURP_CTL" event flag of the running player. No file I/O happens in
 * the players until then: they create the flag once (pspurp_controls_watch, at start) and call
 * pspurp_controls_changed() from their input code — a clock read per call, one sceKernelPollEventFlag at most once a
 * second — and reload (pspurp_controls_load + their own re-apply) when it returns 1.
 * Test builds (-DPCTL_RELOAD_SELFTEST, for PPSSPP where the menu plugin can't run): about 8 s after watch(), if
 * <game_dir>/controls.cfg.next exists, changed() writes it over controls.cfg and signals itself, like the menu. */
#define PCTL_FLAG_NAME "PSPURP_CTL"
int pspurp_controls_watch(const char *game_dir);
int pspurp_controls_changed(void);
int pspurp_controls_signal(void);    /* returns how many players' flags were set */
/* controls.cfg text for c (section NULL) or a presets.cfg "[section]" block. Returns the length, -1 if too long. */
int pspurp_controls_format(const pspurp_controls *c, const char *section, char *out, int len);
/* Writes len bytes of text to path safely (see above); returns 0 or a negative error. */
int pspurp_controls_write_file(const char *path, const char *text, int len);

/* small no-libc helpers (also handy for callers) */
int pctl_streq(const char *a, const char *b);
int pctl_strieq(const char *a, const char *b);
void pctl_copy(char *dst, const char *src, int len);

#ifdef __cplusplus
}
#endif
#endif
