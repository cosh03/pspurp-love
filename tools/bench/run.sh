#!/bin/bash
# LÖVE PSP compatibility bench, local side: sync this tree to the build host, build the player there, run the bench.
#   tools/bench/run.sh <tag> [game ids]   -> $BUILD_HOST:$BENCH_REMOTE/results/<tag>/ (+ summary.json, sheet.png)
#   then: ssh $BUILD_HOST python3 $BENCH_REMOTE/tools/bench.py report <tag> [<old tag>]
# Settings: local.env (see local.env.example): BUILD_HOST, BUILD_DIR, BENCH_REMOTE, BUILD_PSPDEV.
# Games (TESTING ONLY, never redistribute): $BENCH_REMOTE/games/<id> + index.json on the build host, made once by
#   rsync <pspurp app>/pspurp -> $BENCH_REMOTE/app/ and
#   <app venv python> -c "from pspurp.core import itch; print(itch.load_token())" | ssh $BUILD_HOST \
#     "bash -c 'cd $BENCH_REMOTE; read -r TOK; ITCH_TOKEN=\$TOK nohup python3 -I tools/collect.py 50 > collect.log 2>&1 </dev/null &'"
# A changed Lua patch: rm -rf $BUILD_DIR/native/third_party/lua-5.1.5 on the build host first (re-unpacked there).
# Env: SLOTS (4 PPSSPP on Xvfb :100-:103), PLAY (45 s), REF=1 re-runs the real-LÖVE reference, FLAGS (engine_flags.txt).
set -e
cd "$(dirname "$0")/../.."
[ -f local.env ] && . ./local.env
: "${BUILD_HOST:?set BUILD_HOST in local.env}"
H=$BUILD_HOST; B=${BENCH_REMOTE:-love-bench}; D=${BUILD_DIR:-lovewrap-shared}; TCB=${BUILD_PSPDEV:-pspdev}/bin
rsync -a --exclude .git --exclude '*.o' --exclude '*.elf' --exclude EBOOT.PBP --exclude PARAM.SFO \
      --exclude 'third_party/lua-5.1.5/' --exclude local.env ./ $H:$D/
rsync -a tools/bench/ $H:$B/tools/
ssh $H "bash -c 'set -e; cd; export PATH=\$(realpath $TCB):\$PATH
  cd $D/native/third_party
  [ -d lua-5.1.5 ] || { tar xzf lua-5.1.5.tar.gz && patch -s -p0 -d lua-5.1.5 --strip=1 < lua-5.1.5-psp.patch; }
  cd; make -C $D/native VERSION=bench-$1 2>&1 | grep -E \"error|imports\" || true
  cd $B && ENGINE=\$HOME/$D BENCH=\$HOME/$B SLOTS=${SLOTS:-4} PLAY=${PLAY:-45} REF=${REF:-0} python3 -I tools/bench.py run $* > results-$1.log 2>&1; tail -25 results-$1.log'"
