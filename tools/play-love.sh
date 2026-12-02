#!/bin/bash
# play-love.sh <outdir> <model 0=PSP-1000> "<steps>"
# Private emulator for the LÖVE player: Xvfb display :81, HOME=$EMU_HOME (local.env) whose
# .config/ppsspp/PSP -> $PPSSPP_MS (a private memory stick). GAMEDIR = folder under PSP/GAME to boot
# (default PSPURP). Steps: wait:S  key:<xdotool key>:<ms>  kd:/ku:<key>  shot:<name>
# PPSSPP keys (controls.ini): z=Cross x=Circle a=Square s=Triangle space=Start Return=Select arrows=d-pad
OUT=$1; MODEL=$2; STEPS=$3; mkdir -p $OUT
D=${DISP:-:81}
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
MS=${PPSSPP_MS:-$HOME/ms-love/PSP}
export HOME=${EMU_HOME:-$HOME/emu-home-love}
INI=$MS/SYSTEM/ppsspp.ini
sed -i "s/^PSPModel = .*/PSPModel = $MODEL/" "$INI"
Xvfb $D -screen 0 1024x768x24 >/dev/null 2>&1 & XP=$!; sleep 1
DISPLAY=$D PPSSPPSDL --windowed --log=$OUT/ppsspp.log $MS/GAME/${GAMEDIR:-PSPURP}/EBOOT.PBP >/dev/null 2>&1 & PP=$!
sleep 3; WID=$(DISPLAY=$D xdotool search --pid $PP 2>/dev/null | tail -1)
for s in $STEPS; do
  IFS=: read -r cmd a b <<<"$s"
  case $cmd in
    wait) sleep $a;;
    kd) DISPLAY=$D xdotool keydown --window $WID $a;;
    ku) DISPLAY=$D xdotool keyup --window $WID $a;;
    key) DISPLAY=$D xdotool keydown --window $WID $a; sleep $(awk "BEGIN{print ${b:-120}/1000}"); DISPLAY=$D xdotool keyup --window $WID $a; sleep 0.4;;
    shot) DISPLAY=$D import -window root -crop 1024x768+0+0 $OUT/$a.png 2>/dev/null;;
  esac
  kill -0 $PP 2>/dev/null || { echo "EMULATOR EXITED at $s"; break; }
done
kill $PP 2>/dev/null; sleep 1; kill -9 $PP 2>/dev/null; kill $XP 2>/dev/null
exit 0
