#!/usr/bin/env python3
"""Card copies for the bench games, made by an app tree: mkcards.py <name> [ids] -> $B/cards_<name>/<id>/card (app_<name>/pspurp)."""
import sys, os, shutil, json, time
from pathlib import Path
B = Path(os.path.expanduser(os.environ.get("BENCH", "~/love-bench")))
which = sys.argv[1]
sys.path.insert(0, str(B / f"app_{which}"))
os.environ.setdefault("PSPURP_HOME", str(B / f"apphome_{which}"))
from pspurp.core.systems import love as lovemod
out = B / f"cards_{which}"
ids = sys.argv[2:] or sorted(p.name for p in (B / "games").iterdir() if p.is_dir())
for gid in ids:
    t0 = time.time()
    d = out / gid
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    os.symlink(B / "games" / gid / "game", d / "game")
    try:
        notes = lovemod.make_card_copy(d)
    except Exception as e:
        notes = ["ERROR " + repr(e)]
    cd = lovemod.card_dir(d)
    n_at = 0
    if (cd / "psp_atlases.lua").exists():
        n_at = (cd / "psp_atlases.lua").read_text().count('"] = { k =')
    print(json.dumps({"id": gid, "atlases": n_at, "notes": notes, "s": round(time.time() - t0)}), flush=True)
