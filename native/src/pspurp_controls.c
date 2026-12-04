/* PSPURP per-game controls parser — see pspurp_controls.h. MIT. Keep the copies identical. */
#include "pspurp_controls.h"
#include "pspurp_controls_presets.h"   /* PCTL_BUILTIN_PRESETS, generated from presets.cfg */

#ifdef __PSP__
#include <pspiofilemgr.h>
#include <pspthreadman.h>
#include <psputils.h>
#else
#include <stdio.h>
#endif

#ifndef PCTL_FILE_MAX
#define PCTL_FILE_MAX 16384
#endif

const char *const pspurp_ctl_names[PCTL_N] = { "UP", "DOWN", "LEFT", "RIGHT", "CROSS", "CIRCLE", "SQUARE", "TRIANGLE",
                                               "L", "R", "START", "SELECT" };
const char *const pspurp_ctl_glyphs[PCTL_N] = { "Up", "Down", "Left", "Right", "Cross", "Circle", "Square", "Triangle",
                                                "L", "R", "Start", "Select" };
const unsigned pspurp_ctl_masks[PCTL_N] = { 0x10, 0x40, 0x80, 0x20, 0x4000, 0x2000, 0x8000, 0x1000,
                                            0x100, 0x200, 0x8, 0x1 };

/* ------------------------------------------------------------------ tiny string helpers (no libc) */
static int lc(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }
int pctl_streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
int pctl_strieq(const char *a, const char *b) { while (*a && lc(*a) == lc(*b)) { a++; b++; } return lc(*a) == lc(*b); }
void pctl_copy(char *dst, const char *src, int len) {
    int i = 0;
    if (len <= 0) return;
    while (src && src[i] && i < len - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}
static void copyn(char *dst, const char *src, int n, int len) {   /* n chars of src */
    int i = 0;
    while (i < n && i < len - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}
static int is_sp(int ch) { return ch == ' ' || ch == '\t'; }
static int append(char *out, int pos, int len, const char *s) {
    while (*s && pos < len - 1) out[pos++] = *s++;
    if (len > 0) out[pos < len ? pos : len - 1] = 0;
    return pos;
}

void pspurp_controls_clear(pspurp_controls *c) {
    char *p = (char *)c;
    unsigned i;
    for (i = 0; i < sizeof *c; i++) p[i] = 0;
}

static int input_index(const char *k, int n) {
    int i;
    for (i = 0; i < PCTL_N; i++) {
        const char *s = pspurp_ctl_names[i];
        int j = 0;
        while (j < n && s[j] && lc(k[j]) == lc(s[j])) j++;
        if (j == n && !s[j]) return i;
    }
    return -1;
}
static int key_is(const char *k, int n, const char *name) {
    int j = 0;
    while (j < n && name[j] && lc(k[j]) == lc(name[j])) j++;
    return j == n && !name[j];
}

int pspurp_controls_parse(pspurp_controls *c, const char *text, const char *section) {
    const char *p = text;
    int in = section ? 0 : 1, count = 0;
    if (!text) return 0;
    while (*p) {
        const char *ls = p, *le, *ks, *ke, *vs, *ve, *eq;
        while (*p && *p != '\n') p++;
        le = p;
        if (*p) p++;
        while (ls < le && (is_sp(*ls) || *ls == '\r')) ls++;
        while (le > ls && (is_sp(le[-1]) || le[-1] == '\r')) le--;
        if (ls == le || *ls == '#' || *ls == ';') continue;
        if (*ls == '[') {
            if (!section) { in = 0; continue; }   /* a flat file ends at the first section */
            {
                const char *s = ls + 1, *e = s;
                int j = 0;
                while (e < le && *e != ']') e++;
                while (s + j < e && section[j] && s[j] == section[j]) j++;
                in = s + j == e && !section[j];
            }
            continue;
        }
        if (!in) continue;
        eq = ls;
        while (eq < le && *eq != '=') eq++;
        if (eq == le) continue;
        ks = ls; ke = eq;
        while (ke > ks && is_sp(ke[-1])) ke--;
        vs = eq + 1; ve = le;
        while (vs < ve && is_sp(*vs)) vs++;
        {
            int n = (int)(ke - ks), vn = (int)(ve - vs), idx;
            if (key_is(ks, n, "engine")) copyn(c->engine, vs, vn, sizeof c->engine);
            else if (key_is(ks, n, "preset")) copyn(c->preset, vs, vn, sizeof c->preset);
            else if (key_is(ks, n, "name")) copyn(c->name, vs, vn, sizeof c->name);
            else if (key_is(ks, n, "stick")) copyn(c->stick, vs, vn, sizeof c->stick);
            else if (key_is(ks, n, "mouse")) copyn(c->mouse, vs, vn, sizeof c->mouse);
            else if (n > 6 && key_is(ks, 6, "mouse.") && (idx = input_index(ks + 6, n - 6)) >= 0)
                copyn(c->mouse_act[idx], vs, vn, PCTL_ACT_LEN);
            else if ((idx = input_index(ks, n)) >= 0) copyn(c->act[idx], vs, vn, PCTL_ACT_LEN);
            else continue;   /* version, chord.*, unknown keys: kept for later stages */
            count++;
        }
    }
    return count;
}

/* fills the empty fields of c from a parsed preset */
static void merge(pspurp_controls *c, const pspurp_controls *p) {
    int i;
    if (!c->engine[0]) pctl_copy(c->engine, p->engine, sizeof c->engine);
    if (!c->name[0]) pctl_copy(c->name, p->name, sizeof c->name);
    if (!c->stick[0]) pctl_copy(c->stick, p->stick, sizeof c->stick);
    if (!c->mouse[0]) pctl_copy(c->mouse, p->mouse, sizeof c->mouse);
    for (i = 0; i < PCTL_N; i++) {
        if (!c->act[i][0]) pctl_copy(c->act[i], p->act[i], PCTL_ACT_LEN);
        if (!c->mouse_act[i][0]) pctl_copy(c->mouse_act[i], p->mouse_act[i], PCTL_ACT_LEN);
    }
}

int pspurp_controls_fill(pspurp_controls *c, const char *id, const char *presets_text) {
    static pspurp_controls p;   /* not on the stack: kernel threads have small stacks */
    if (!id || !id[0]) return 0;
    pspurp_controls_clear(&p);
    if (!(presets_text && pspurp_controls_parse(&p, presets_text, id)) &&
        !pspurp_controls_parse(&p, PCTL_BUILTIN_PRESETS, id)) return 0;
    merge(c, &p);
    return 1;
}

const char *pspurp_controls_builtin(void) { return PCTL_BUILTIN_PRESETS; }

const char *pspurp_controls_default_preset(const char *engine) {
    static const char *const map[][2] = {
        { "love", "love-gamepad" }, { "pico8", "pico8-symbols" }, { "tic80", "tic80-default" },
        { "ags", "ags-default" }, { "easyrpg", "easyrpg-default" }, { "rpgmaker", "easyrpg-default" },
        { "bitsy", "bitsy-default" }, { "retro", "retro-default" },
    };
    unsigned i;
    if (!engine) return 0;
    for (i = 0; i < sizeof map / sizeof map[0]; i++) if (pctl_strieq(engine, map[i][0])) return map[i][1];
    return 0;
}

/* ------------------------------------------------------------------ file reading */
static char filebuf[PCTL_FILE_MAX];
static int read_text(const char *path) {
    int n = 0;
#ifdef __PSP__
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return -1;
    n = sceIoRead(fd, filebuf, PCTL_FILE_MAX - 1);
    sceIoClose(fd);
#else
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    n = (int)fread(filebuf, 1, PCTL_FILE_MAX - 1, f);
    fclose(f);
#endif
    if (n < 0) n = 0;
    filebuf[n] = 0;
    return n;
}

int pspurp_controls_load(pspurp_controls *c, const char *game_dir, const char *engine) {
    char path[256];
    int pos = 0, i, missing = 0;
    pspurp_controls_clear(c);
    if (game_dir && game_dir[0]) {
        pos = append(path, 0, sizeof path, game_dir);
        if (pos > 0 && path[pos - 1] != '/') pos = append(path, pos, sizeof path, "/");
        append(path, pos, sizeof path, "controls.cfg");
        if (read_text(path) < 0) {   /* a write cut off between remove and rename leaves only the .new file */
            append(path, pos, sizeof path, "controls.cfg.new");
            if (read_text(path) < 0) filebuf[0] = 0;
        }
        if (filebuf[0] && pspurp_controls_parse(c, filebuf, 0) > 0) {
            c->source = PCTL_SRC_GAME;
            if (!c->engine[0] && engine) pctl_copy(c->engine, engine, sizeof c->engine);
            for (i = 0; i < PCTL_N; i++) if (!c->act[i][0]) missing = 1;
            if (c->preset[0] && missing)
                pspurp_controls_fill(c, c->preset, read_text(PCTL_PRESETS_PATH) >= 0 ? filebuf : 0);
            return 1;
        }
        pspurp_controls_clear(c);
    }
    if (engine) {
        const char *id = pspurp_controls_default_preset(engine);
        if (id && pspurp_controls_fill(c, id, 0)) {
            pctl_copy(c->preset, id, sizeof c->preset);
            c->source = PCTL_SRC_BUILTIN;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ actions */
int pspurp_action_next(const char **cursor, pspurp_action *a) {
    const char *p = *cursor, *s, *colon;
    if (!p) return 0;
    while (*p && (is_sp(*p) || *p == ',')) p++;
    if (!*p) { *cursor = p; return 0; }
    s = p;
    while (*p && !is_sp(*p) && *p != ',') p++;
    *cursor = p;
    a->quiet = 0;
    if (*s == '~') { a->quiet = 1; s++; }
    colon = s;
    while (colon < p && *colon != ':') colon++;
    copyn(a->kind, s, (int)(colon - s), sizeof a->kind);
    if (colon < p) copyn(a->arg, colon + 1, (int)(p - colon - 1), sizeof a->arg);
    else a->arg[0] = 0;
    return 1;
}

int pspurp_action_has(const char *value, const char *kind, const char *arg) {
    pspurp_action a;
    while (pspurp_action_next(&value, &a))
        if (pctl_strieq(a.kind, kind) && (!arg || pctl_strieq(a.arg, arg))) return 1;
    return 0;
}

static const char *const key_labels[][2] = {
    { "space", "Space" }, { "return", "Enter" }, { "enter", "Enter" }, { "escape", "Esc" }, { "backspace", "Backspace" },
    { "tab", "Tab" }, { "lshift", "Shift" }, { "rshift", "R-Shift" }, { "lctrl", "Ctrl" }, { "rctrl", "R-Ctrl" },
    { "lalt", "Alt" }, { "ralt", "R-Alt" }, { "up", "Up" }, { "down", "Down" }, { "left", "Left" }, { "right", "Right" },
    { "pageup", "PgUp" }, { "pagedown", "PgDn" }, { "home", "Home" }, { "end", "End" }, { "delete", "Del" },
    { "insert", "Ins" },
};
static const char *const word_labels[][2] = {
    /* LÖVE gamepad buttons */
    { "dpup", "Up" }, { "dpdown", "Down" }, { "dpleft", "Left" }, { "dpright", "Right" },
    { "leftshoulder", "LB" }, { "rightshoulder", "RB" }, { "back", "Back" }, { "start", "Start" }, { "guide", "Guide" },
    { "leftstick", "LS" }, { "rightstick", "RS" },
    /* EasyRPG / Bitsy actions */
    { "decision", "Confirm" }, { "confirm", "Confirm" }, { "cancel", "Cancel" }, { "shift", "Shift" },
    { "menu", "Menu" }, { "plus", "+" }, { "minus", "-" }, { "multiply", "*" }, { "divide", "/" },
    { "fast_forward", "Fast forward" }, { "fast_forward_a", "Fast forward" }, { "toggle_fps", "FPS" },
    { "restart", "Restart" }, { "reset", "Reset" }, { "settings_menu", "Menu" }, { "pause", "Pause" },
    { "prev", "Prev hotspot" }, { "next", "Next hotspot" },
};

static int cap_word(char *out, int pos, int len, const char *s) {
    int first = 1;
    while (*s && pos < len - 1) {
        char ch = *s++;
        if (ch == '_') ch = ' ';
        if (first && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        first = ch == ' ';
        out[pos++] = ch;
    }
    if (len > 0) out[pos] = 0;
    return pos;
}
static int lookup(char *out, int pos, int len, const char *const tab[][2], int n, const char *word) {
    int i;
    for (i = 0; i < n; i++) if (pctl_strieq(word, tab[i][0])) return append(out, pos, len, tab[i][1]);
    return -1;
}

int pspurp_action_label(const pspurp_action *a, char *out, int len) {
    const char *k = a->kind, *g = a->arg;
    int pos = 0, r;
    if (len <= 0) return 0;
    out[0] = 0;
    if (pctl_strieq(k, "none") || !k[0]) return append(out, 0, len, "-");
    if (pctl_strieq(k, "key")) {
        if ((r = lookup(out, 0, len, key_labels, sizeof key_labels / sizeof key_labels[0], g)) >= 0) return r;
        if (g[0] && !g[1]) { char one[2]; one[0] = g[0] >= 'a' && g[0] <= 'z' ? (char)(g[0] - 32) : g[0]; one[1] = 0; return append(out, 0, len, one); }
        if (g[0] == 'k' && g[1] == 'p') { pos = append(out, 0, len, "Num "); return append(out, pos, len, g + 2); }
        return cap_word(out, 0, len, g);
    }
    if (pctl_strieq(k, "mouse") || pctl_strieq(k, "click")) {
        if (pctl_streq(g, "1") || pctl_strieq(g, "left")) return append(out, 0, len, "Left click");
        if (pctl_streq(g, "2") || pctl_strieq(g, "right")) return append(out, 0, len, "Right click");
        if (pctl_streq(g, "3") || pctl_strieq(g, "middle")) return append(out, 0, len, "Middle click");
        pos = append(out, 0, len, "Click ");
        return append(out, pos, len, g);
    }
    if (pctl_strieq(k, "wheel")) return append(out, 0, len, pctl_strieq(g, "down") ? "Wheel down" : "Wheel up");
    if (pctl_strieq(k, "cursor")) {
        if (pctl_strieq(g, "prev")) return append(out, 0, len, "Prev hotspot");
        if (pctl_strieq(g, "next")) return append(out, 0, len, "Next hotspot");
        pos = append(out, 0, len, "Cursor ");
        return append(out, pos, len, g);
    }
    if (pctl_strieq(k, "axis")) { pos = append(out, 0, len, "Axis "); return append(out, pos, len, g); }
    if (pctl_strieq(k, "pad")) {
        pos = append(out, 0, len, "Pad ");
        if ((r = lookup(out, pos, len, word_labels, sizeof word_labels / sizeof word_labels[0], g)) >= 0) return r;
        return cap_word(out, pos, len, g);
    }
    if (pctl_strieq(k, "p8")) {
        if (pctl_strieq(g, "o")) return append(out, 0, len, "O button");
        if (pctl_strieq(g, "x")) return append(out, 0, len, "X button");
        if (pctl_strieq(g, "pause") || pctl_strieq(g, "menu")) return append(out, 0, len, "Pause menu");
        return cap_word(out, 0, len, g);
    }
    if (pctl_strieq(k, "tic") || pctl_strieq(k, "retro")) {
        if (g[0] && !g[1]) { pos = append(out, 0, len, "Button "); return cap_word(out, pos, len, g); }
        return cap_word(out, 0, len, g);
    }
    /* rpg:, bitsy:, ags: and any other engine word */
    if ((r = lookup(out, 0, len, word_labels, sizeof word_labels / sizeof word_labels[0], g)) >= 0) return r;
    if (pctl_strieq(k, "rpg") && (g[0] == 'n' || g[0] == 'N') && g[1] >= '0' && g[1] <= '9' && !g[2]) { pos = append(out, 0, len, "Key "); return append(out, pos, len, g + 1); }
    if (pctl_strieq(k, "sys")) {
        if (pctl_strieq(g, "stretch") || pctl_strieq(g, "screen")) return append(out, 0, len, "Screen mode");
        if (pctl_strieq(g, "mouse")) return append(out, 0, len, "Mouse on/off");
    }
    return cap_word(out, 0, len, g[0] ? g : k);
}

int pspurp_controls_label(const char *value, char *out, int len) {
    pspurp_action a;
    char one[48];
    int pos = 0, n = 0;
    const char *p = value;
    if (len <= 0) return 0;
    out[0] = 0;
    while (pspurp_action_next(&p, &a)) {
        if (a.quiet) continue;
        if (pctl_strieq(a.kind, "none")) continue;
        pspurp_action_label(&a, one, sizeof one);
        if (n++) pos = append(out, pos, len, " / ");
        pos = append(out, pos, len, one);
    }
    if (!n) pos = append(out, 0, len, "-");
    return pos;
}

/* engines: space-separated list, "*" = all */
static const char *const sys_lines[][2] = {
    { "*", "L + R + Start: back to PSPURP" },
    { "*", "HOME: PSPURP menu" },
    { "love", "Select + L: screen mode" },
    { "love", "Select + R: virtual mouse on/off" },
    { "love", "Mouse: stick moves, Cross / Circle click, L / R wheel" },
    { "ags", "Hold L + R + Start 1 s: back to PSPURP" },
    { "ags", "Select + L: screen mode" },
    { "ags", "Select + Square: F5 (save)   Select + Triangle: F7 (load)" },
    { "ags", "Mouse: stick moves the cursor, d-pad nudges it" },
    { "easyrpg", "Select + R: quick save menu" },
    { "pico8", "Select: stretch mode" },
};
static int engine_in(const char *list, const char *engine) {
    if (list[0] == '*') return 1;
    if (!engine) return 0;
    while (*list) {
        const char *e = engine;
        while (*list && *list != ' ' && *e && lc(*list) == lc(*e)) { list++; e++; }
        if ((!*list || *list == ' ') && !*e) return 1;
        while (*list && *list != ' ') list++;
        while (*list == ' ') list++;
    }
    return 0;
}
const char *pspurp_controls_system(const char *engine, int i) {
    unsigned k;
    if (engine && pctl_strieq(engine, "rpgmaker")) engine = "easyrpg";
    for (k = 0; k < sizeof sys_lines / sizeof sys_lines[0]; k++)
        if (engine_in(sys_lines[k][0], engine) && i-- == 0) return sys_lines[k][1];
    return 0;
}

/* ------------------------------------------------------------------ stage 3: writing, live apply */
static int put_line(char *out, int pos, int len, const char *k1, const char *k2, const char *v) {
    if (!v || !v[0]) return pos;
    pos = append(out, pos, len, k1);
    if (k2) pos = append(out, pos, len, k2);
    pos = append(out, pos, len, " = ");
    pos = append(out, pos, len, v);
    return append(out, pos, len, "\n");
}

int pspurp_controls_format(const pspurp_controls *c, const char *section, char *out, int len) {
    int pos = 0, i;
    if (len < 2) return -1;
    out[0] = 0;
    if (section) {
        pos = append(out, pos, len, "[");
        pos = append(out, pos, len, section);
        pos = append(out, pos, len, "]\n");
    } else pos = append(out, pos, len, "version = 1\n");
    pos = put_line(out, pos, len, "engine", 0, c->engine);
    if (!section) pos = put_line(out, pos, len, "preset", 0, c->preset);
    pos = put_line(out, pos, len, "name", 0, c->name);
    pos = put_line(out, pos, len, "stick", 0, c->stick);
    pos = put_line(out, pos, len, "mouse", 0, c->mouse);
    for (i = 0; i < PCTL_N; i++) pos = put_line(out, pos, len, pspurp_ctl_names[i], 0, c->act[i]);
    for (i = 0; i < PCTL_N; i++) pos = put_line(out, pos, len, "mouse.", pspurp_ctl_names[i], c->mouse_act[i]);
    return pos >= len - 1 ? -1 : pos;
}

#ifdef __PSP__
#ifdef __cplusplus
extern "C" {
#endif
int lr_card_begin(const char *who, unsigned timeout_us) __attribute__((weak));
void lr_card_end(void) __attribute__((weak));
#ifdef __cplusplus
}
#endif
#endif
int pspurp_controls_write_file(const char *path, const char *text, int len) {
    char tmp[260];
    int pos = append(tmp, 0, sizeof tmp, path), n;
    if (append(tmp, pos, sizeof tmp, ".new") >= (int)sizeof tmp - 1) return -1;
#ifdef __PSP__
    {
        /* card-write safety (players' lastrun.c, weak: the launcher has none): not while asleep or below the memory
         * floor, never beside another card write; -4 = not now, the caller keeps its edit and retries */
        if (lr_card_begin && !lr_card_begin("controls.cfg", 3000000)) return -4;
        SceUID fd = sceIoOpen(tmp, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (fd < 0) { if (lr_card_begin) lr_card_end(); return fd; }
        n = len > 0 ? sceIoWrite(fd, text, len) : -1;
        sceIoClose(fd);
        if (n != len) { sceIoRemove(tmp); if (lr_card_begin) lr_card_end(); return -2; }
        sceIoRemove(path);                  /* FAT: rename does not replace an existing file */
        n = sceIoRename(tmp, path);
        if (lr_card_begin) lr_card_end();
        return n < 0 ? n : 0;
    }
#else
    {
        FILE *f = fopen(tmp, "wb");
        if (!f) return -1;
        n = (int)fwrite(text, 1, (size_t)len, f);
        fclose(f);
        if (n != len) { remove(tmp); return -2; }
        remove(path);
        return rename(tmp, path) == 0 ? 0 : -3;
    }
#endif
}

#ifdef __PSP__
static SceUID ctl_flag = -1;
static unsigned ctl_next;            /* sceKernelGetSystemTimeLow (us) of the next poll */
#ifdef PCTL_RELOAD_SELFTEST
static char st_dir[200];
static unsigned st_at;
static int st_done;
static void selftest_step(unsigned t) {
    char a[256], b[256];
    int pos;
    SceUID fd;
    int n;
    if (st_done || !st_dir[0] || (int)(t - st_at) < 0) return;
    st_done = 1;
    pos = append(a, 0, sizeof a, st_dir);
    if (pos > 0 && a[pos - 1] != '/') pos = append(a, pos, sizeof a, "/");
    append(a, pos, sizeof a, "controls.cfg.next");
    pctl_copy(b, a, sizeof b);
    b[pos + 12] = 0;                     /* ".../controls.cfg" */
    fd = sceIoOpen(a, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    n = sceIoRead(fd, filebuf, PCTL_FILE_MAX - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    pspurp_controls_write_file(b, filebuf, n);
    pspurp_controls_signal();
}
#endif

int pspurp_controls_watch(const char *game_dir) {
    if (ctl_flag < 0) ctl_flag = sceKernelCreateEventFlag(PCTL_FLAG_NAME, 0, 0, 0);
    ctl_next = sceKernelGetSystemTimeLow() + 1000000;
#ifdef PCTL_RELOAD_SELFTEST
    pctl_copy(st_dir, game_dir, sizeof st_dir);
    st_at = sceKernelGetSystemTimeLow() + 8000000;
#else
    (void)game_dir;
#endif
    return ctl_flag >= 0;
}

int pspurp_controls_changed(void) {
    unsigned t;
    u32 bits = 0;
    if (ctl_flag < 0) return 0;
    t = sceKernelGetSystemTimeLow();
    if ((int)(t - ctl_next) < 0) return 0;
    ctl_next = t + 1000000;
#ifdef PCTL_RELOAD_SELFTEST
    selftest_step(t);
#endif
    if (sceKernelPollEventFlag(ctl_flag, 1, PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR, &bits) < 0) return 0;
    return (bits & 1) != 0;
}

int pspurp_controls_signal(void) {
    static SceUID ids[64];               /* static: the menu runs on a small kernel stack */
    static SceKernelEventFlagInfo info;
    int n = 0, i, hit = 0;
    if (sceKernelGetThreadmanIdList(SCE_KERNEL_TMID_EventFlag, ids, 64, &n) < 0) return 0;
    if (n > 64) n = 64;
    for (i = 0; i < n; i++) {
        info.size = sizeof info;
        if (sceKernelReferEventFlagStatus(ids[i], &info) >= 0 && pctl_streq(info.name, PCTL_FLAG_NAME)) {
            sceKernelSetEventFlag(ids[i], 1);
            hit++;
        }
    }
    return hit;
}
#else   /* host tests: nothing to watch */
int pspurp_controls_watch(const char *game_dir) { (void)game_dir; return 0; }
int pspurp_controls_changed(void) { return 0; }
int pspurp_controls_signal(void) { return 0; }
#endif
