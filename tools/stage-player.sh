#!/bin/bash
# stage-player.sh <out> [extra files...]
# Fills <out> (= ms0:/PSP/GAME/PSPURP/players/love on the card) with the shared LÖVE player: the native EBOOT, the
# PSPNative wrapper and the LOVE-WrapLua shared modules it loads, and LÖVE's default font. Extra files (the PC
# app's generic fixes such as utf8.lua, psp_shims_pspurp.lua) are copied next to them. Run from the repo root
# after `make -C native` (which also runs the import check).
set -euo pipefail
OUT=$1; shift
[ -f native/EBOOT.PBP ] || { echo "native/EBOOT.PBP missing: build first" >&2; exit 1; }
mkdir -p "$OUT/LOVE-WrapLua/core"
cp native/EBOOT.PBP "$OUT/EBOOT.PBP"
for f in boot.lua love_psp.lua psp_ffi.lua shared.lua extras.lua; do cp "LOVE-WrapLua/PSPNative/$f" "$OUT/$f"; done
for f in core/loader.lua core/util.lua core/drawobject.lua core/spritebatch.lua core/particles.lua; do
    cp "LOVE-WrapLua/$f" "$OUT/LOVE-WrapLua/$f"
done
for f in math.lua math data.lua data vendor; do cp -R "LOVE-WrapLua/$f" "$OUT/LOVE-WrapLua/"; done
cp LOVE-WrapLua/Vera.ttf "$OUT/default.ttf"
for f in "$@"; do cp "$f" "$OUT/"; done
echo "staged $(du -sh "$OUT" | cut -f1) in $OUT"
