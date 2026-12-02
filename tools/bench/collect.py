#!/usr/bin/env python3
"""LÖVE compatibility bench, step 1 (runs on the build host, see run.sh): fetch ~50 popular free LÖVE games from itch with
PSPURP's own itch code, import each through the app's real pipeline (import_game: conversion, compat mode, shims)
and lay it out as a PSPURP games/<id>/ folder (the library folder minus the shared wrapper, pspurp.love_layout).

  ITCH_TOKEN=... python3 -I collect.py [N=50]   (or the token on stdin; never stored)

Python, not Lua: it drives the PC app (pspurp, rsynced to $B/app). Games are for TESTING ONLY, never
redistributed. Polite: one itch request at a time, >= 1 s apart. Already collected games are kept (rerun = top up).
  $B/dl/<id>/<file>  download     $B/lib  temp PSPURP library     $B/games/<id>/  PSPURP game folder
  $B/index.json      per game: title, url, upload, sizes, LÖVE version, window, shaders, input needs, status
"""
import json, os, re, shutil, sys, time
from pathlib import Path

B = Path(os.path.expanduser(os.environ.get("BENCH", "~/love-bench")))
sys.path.insert(0, str(B / "app"))
os.environ.setdefault("PSPURP_HOME", str(B / "apphome"))
from pspurp.core import itch, pspurp                       # noqa: E402
from pspurp.core.importer import import_game              # noqa: E402
from pspurp.core.library import Library                   # noqa: E402
from pspurp.core.systems import love as lovemod           # noqa: E402

MAX_BYTES = 100 * 1024 * 1024
GAP = 1.0
_last = [0.0]


def polite():
    d = time.time() - _last[0]
    if d < GAP:
        time.sleep(GAP - d)
    _last[0] = time.time()


class PoliteHttp(itch.Http):
    def _do(self, req, follow_redirects=True):
        polite()
        return super()._do(req, follow_redirects)

    def stream(self, url, headers=None, timeout=60.0):
        polite()
        return super().stream(url, headers, timeout)


def strip_comments(t):
    return re.sub(r"--\[(=*)\[.*?\]\1\]|--[^\n]*", "", t, flags=re.S)


def scan(gd: Path) -> dict:
    """Static facts about the imported game (gd = the game's own folder, game/)."""
    texts = []
    for p in lovemod.lua_files(gd):
        if p.name in (lovemod.GENERAL_SHIM, "psp_shims.lua", "utf8.lua"):
            continue
        try:
            texts.append((p, strip_comments(p.read_text(encoding="utf-8", errors="replace"))))
        except OSError:
            pass
    allt = "\n".join(t for _, t in texts)
    conf = (gd / "conf.lua").read_text(encoding="utf-8", errors="replace") if (gd / "conf.lua").is_file() else ""
    m = re.search(r"\bt\.version\s*=\s*[\"']([\d.]+)", conf)
    guessed, how = lovemod.love_version(gd)
    w = re.search(r"\b(?:window|screen)\.width\s*=\s*(\d+)", conf) or re.search(r"\bwidth\s*=\s*(\d+)", conf)
    h = re.search(r"\b(?:window|screen)\.height\s*=\s*(\d+)", conf) or re.search(r"\bheight\s*=\s*(\d+)", conf)
    sm = re.search(r"setMode\s*\(\s*(\d+)\s*,\s*(\d+)", allt)
    win = [int(w.group(1)), int(h.group(1))] if w and h else ([int(sm.group(1)), int(sm.group(2))] if sm else [800, 600])
    size = sum(p.stat().st_size for p in gd.rglob("*") if p.is_file())
    return {
        "conf_version": m.group(1) if m else "", "version_guess": guessed or "11", "version_how": how,
        "window": win, "shaders": bool(re.search(r"\bnewShader\b|\bsetShader\b", allt)),
        "mouse": bool(re.search(r"love\.mouse\.|\bmousepressed\b|\bmousereleased\b", allt)),
        "keyboard": bool(re.search(r"love\.keyboard\.|\bkeypressed\b|\bkeyreleased\b", allt)),
        "textinput": bool(re.search(r"\btextinput\b", allt)),
        "pad": bool(re.search(r"love\.joystick|\bgamepad(?:pressed|released|axis)\b|isGamepadDown|joystickpressed", allt)),
        "keyboard_only": lovemod.keyboard_only(gd), "game_bytes": size, "lua_files": len(texts),
        "has_love_run": bool(re.search(r"function\s+love\.run\b|love\.run\s*=", allt)),
    }


def main():
    want = int(sys.argv[1]) if len(sys.argv) > 1 else 50
    token = os.environ.pop("ITCH_TOKEN", "") or sys.stdin.read().strip()
    http = PoliteHttp(timeout=60)
    client = itch.ItchClient(token, http)
    for d in ("dl", "games", "lib"):
        (B / d).mkdir(parents=True, exist_ok=True)
    idx_p = B / "index.json"
    index = json.loads(idx_p.read_text()) if idx_p.is_file() else []
    seen = {e["url"] for e in index}
    ok = sum(1 for e in index if e.get("status") == "ok")
    lib = Library(B / "lib")
    is_shared = pspurp.love_layout()[1]
    itch.FEED_GAP = GAP
    src = itch.SOURCES_BY_KEY["love2d"]
    cands = []
    for sort, pages in (("", 3), ("top-rated", 2)):
        for pg in range(1, pages + 1):
            try:
                cands += [(g, sort or "popular", pg) for g in
                          itch.fetch_feed(src, pg, http=http, filters=itch.FeedFilters(price="free", sort=sort))]
            except Exception as e:   # noqa: BLE001
                print("feed", sort, pg, e, flush=True)
    order, dup = [], set()
    for g, how, pg in cands:
        k = g.url.rstrip("/").lower()
        if k not in dup:
            dup.add(k); order.append((g, how, pg))
    print(f"{len(order)} candidates, {ok} already collected", flush=True)
    for g, how, pg in order:
        if ok >= want:
            break
        if g.url in seen:
            continue
        e = {"url": g.url, "title": g.title, "list": f"{how} p{pg}", "platforms": g.platforms}
        index.append(e); seen.add(g.url)
        gid = re.sub(r"[^a-z0-9-]+", "-", (g.author + "-" + g.slug).lower()).strip("-")[:40]
        e["id"] = gid
        try:
            data = itch.game_page_data(g.url, http)
            ups = client.uploads(int(data["id"]))
            picked = [u for u in itch.pick_uploads(ups, "love") if u.size <= MAX_BYTES]
            if not picked:
                big = [u for u in itch.pick_uploads(ups, "love")]
                e["status"] = "skip: too big" if big else "skip: no usable upload"
                print(gid, e["status"], flush=True); continue
            u = picked[0]
            e["upload"] = {"file": u.filename, "size": u.size, "type": u.type, "platforms": u.platforms}
            dd = B / "dl" / gid
            shutil.rmtree(dd, ignore_errors=True); dd.mkdir(parents=True)
            url = client.download_url(u, int(data["id"]))
            f = dd / (u.filename.replace("/", "_") or "download.bin")
            with http.stream(url) as s, open(f, "wb") as out:
                n = 0
                while True:
                    b = s.read(1 << 20)
                    if not b:
                        break
                    n += len(b); out.write(b)
                    if n > MAX_BYTES:
                        raise RuntimeError("download over 100 MB")
            e["dl_bytes"] = n
            rec = import_game(f, lib)
            if rec.system != "love":
                e["status"] = f"skip: imported as {rec.system}"; continue
            src_dir = lib.game_dir(rec.id)
            dest = B / "games" / gid
            shutil.rmtree(dest, ignore_errors=True)
            for p in sorted(src_dir.rglob("*")):
                rel = p.relative_to(src_dir).as_posix()
                if p.is_file() and not is_shared(rel):
                    (dest / rel).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(p, dest / rel)
            e.update(scan(dest / "game"))
            e["lib_id"], e["form"] = rec.id, rec.source
            e["notes"] = list(getattr(rec, "notes", []) or [])[:4]
            e["status"] = "ok"; ok += 1
            print(gid, "ok", e["conf_version"] or e["version_guess"], e["window"], "shaders" if e["shaders"] else "",
                  flush=True)
        except Exception as ex:   # noqa: BLE001
            e["status"] = f"error: {type(ex).__name__}: {str(ex)[:200]}"
            print(gid, e["status"], flush=True)
        finally:
            idx_p.write_text(json.dumps(index, indent=1))
    idx_p.write_text(json.dumps(index, indent=1))
    print(f"collected {ok}", flush=True)


if __name__ == "__main__":
    main()
