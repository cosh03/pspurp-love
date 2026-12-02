#!/usr/bin/env python3
"""LÖVE PSP compatibility bench, step 2 (runs on the build host, see run.sh). Modelled on tic80-psp/tools/bench.

  bench.py run <tag> [game ids...]    reference (real LÖVE 11.5, once per game) + the PSP player in PPSSPP
  bench.py report <tag> [<old tag>]   table, counts, stats (+ before/after)

Games: $B/games/<id>/ (PSPURP game folders made by collect.py through PSPURP's import) + $B/index.json.
PSP: PSPURP layout per slot (emu/sN/.config/ppsspp/PSP/GAME/PSPURP: chaintest as the launcher stand-in, players/love =
the freshly built player staged like the app does + engine_flags.txt, games/<id>), PSPModel 1, the player sets
333 MHz, silent (SDL_AUDIODRIVER=dummy), Xvfb :100-:103, SLOTS in parallel, ~45 s of play with Start / Cross /
d-pad presses. Reference: love 11.5 under Xvfb on the ORIGINAL download (not the import), same presses, so the
games' own errors don't count against us. Python, not Lua: it drives the PC app's code and the emulators.
Per game: results/<tag>/<id>/{lastrun.log,native_log.txt,psp_log.txt,ppsspp.log,psp.png}, ref/<id>/{out.txt,ref.png}.
"""
import concurrent.futures as cf, json, os, queue, re, shutil, subprocess, sys, time
from collections import Counter
from pathlib import Path

# paths from the environment (see local.env.example)
B = Path(os.path.expanduser(os.environ.get("BENCH", "~/love-bench")))
ENGINE = Path(os.path.expanduser(os.environ.get("ENGINE", "~/lovewrap-shared")))
TC = os.path.join(os.path.expanduser(os.environ.get("PSPDEV", "~/pspdev")), "bin")
LAUNCHER = os.path.expanduser(os.environ.get("PSPURP_LAUNCHER_DIR", "~/pspurp-launcher"))
PPSSPP_MS = os.path.expanduser(os.environ.get("PPSSPP_MS", "~/ms-love/PSP"))
SLOTS = int(os.environ.get("SLOTS", "4"))
PLAY = int(os.environ.get("PLAY", "45"))       # seconds of play after the player starts
FLAGS = os.environ.get("FLAGS", "image_cache=1\nsound_cache=1\npush_all=1\nprofile=1\n")
DISPS = [f":{100 + n}" for n in range(SLOTS)]
# d-pad wiggle + Start/Cross to get past menus (PPSSPP keys: z=Cross space=Start arrows=d-pad; no Select/Circle:
# Select switches the scaling mode, Circle is often "back")
PSP_KEYS = ["space", "z", "Right:400", "z", "Left:400", "Down", "z", "Up", "space", "Right:900", "z", "Left:900"]
if os.environ.get("KEYS"): PSP_KEYS = os.environ["KEYS"].split(",")   # KEYS=z,z,Right:400: a custom press cycle
REF_KEYS = ["Return", "space", "z", "Right:400", "Return", "Left:400", "Down", "z", "Up", "Return", "Right:900", "Left:900"]


def sh(cmd, **kw):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True, errors="replace", **kw)


def index():
    return {e["id"]: e for e in json.loads((B / "index.json").read_text()) if e.get("status") == "ok"}


# ---------------------------------------------------------------- setup
def stage_player(tag):
    """players/love exactly as the app lays it out (pspurp.love_layout): EBOOT (MEMSIZE=1), wrapper, utf8.lua,
    default.ttf, the general shim; plus the bench's engine_flags.txt."""
    P = B / "player" / tag
    shutil.rmtree(P, ignore_errors=True); P.mkdir(parents=True)
    fixes = B / "app/pspurp/runtimes/love/fixes"
    r = sh(f"cd {ENGINE} && bash tools/stage-player.sh {P} {fixes}/utf8.lua {fixes}/psp_shims_pspurp.lua")
    if r.returncode: sys.exit("stage-player failed: " + r.stderr)
    r = sh(f"bash {LAUNCHER}/tools/repack.sh {ENGINE}/native/EBOOT.PBP 'PSPURP LOVE' {P}/EBOOT.PBP")
    if r.returncode: sys.exit("repack failed: " + r.stdout + r.stderr)
    (P / "engine_flags.txt").write_text(FLAGS)
    ct = B / "bin/chaintest.PBP"
    if not ct.is_file():
        ct.parent.mkdir(parents=True, exist_ok=True)
        sh(f"bash {LAUNCHER}/tools/repack.sh {ENGINE}/tools/chaintest/EBOOT.PBP chaintest {ct}")
    return P


def slot_setup(n, player):
    h = B / "emu" / f"s{n}"
    psp = h / ".config/ppsspp/PSP"
    sysd = psp / "SYSTEM"
    if not (sysd / "ppsspp.ini").is_file():
        sysd.mkdir(parents=True, exist_ok=True)
        src = Path(PPSSPP_MS) / "SYSTEM"
        shutil.copy(src / "controls.ini", sysd)
        ini = (src / "ppsspp.ini").read_text()
        for k, v in (("PSPModel", "1"), ("RemoteDebuggerOnStartup", "False"), ("DumpAudio", "False"),
                     ("IgnoreBadMemAccess", "False"), ("CPUSpeed", "0"), ("FrameSkip", "0")):
            ini = re.sub(rf"^{k} = .*$", f"{k} = {v}", ini, flags=re.M)
        (sysd / "ppsspp.ini").write_text(ini)
    t = psp / "GAME/PSPURP"
    shutil.rmtree(t / "players/love", ignore_errors=True)
    (t / "games").mkdir(parents=True, exist_ok=True)
    shutil.copytree(player, t / "players/love")
    shutil.copy(B / "bin/chaintest.PBP", t / "EBOOT.PBP")
    return {"home": str(h), "pspurp": t}


def xkeys(env, wid, keys, t_end, first_delay):
    time.sleep(first_delay)
    i = 0
    while time.time() < t_end:
        k, _, ms = keys[i % len(keys)].partition(":")
        subprocess.run(["xdotool", "keydown", "--window", wid, k], env=env, capture_output=True)
        time.sleep(int(ms or 120) / 1000)
        subprocess.run(["xdotool", "keyup", "--window", wid, k], env=env, capture_output=True)
        i += 1
        yield
        time.sleep(1.3)


def window_of(env, pid, tries=20):
    for _ in range(tries):
        w = subprocess.run(["xdotool", "search", "--pid", str(pid)], env=env, capture_output=True, text=True).stdout.split()
        if w: return w[-1]
        time.sleep(0.5)
    return None


def shot(env, wid, out):
    try:
        subprocess.run(["import", "-window", wid if wid else "root", out], env=env, capture_output=True, timeout=15)
    except subprocess.TimeoutExpired:
        pass


def stop(p):
    if p.poll() is None:
        p.terminate()
        try: p.wait(3)
        except subprocess.TimeoutExpired: p.kill(); p.wait()


# ---------------------------------------------------------------- reference: real LÖVE on the original download
def ref_source(gid, e):
    """Path love runs: the original .love / folder / fused exe / love.js export (unpacked once into ref/<id>/src)."""
    sys.path.insert(0, str(B / "app"))
    os.environ.setdefault("PSPURP_HOME", str(B / "apphome"))
    from pspurp.core.systems import love as lovemod, webexport
    from pspurp.core import archives
    d = B / "ref" / gid
    srcd = d / "src"
    dl = next((B / "dl" / gid).iterdir())
    if not srcd.exists():
        srcd.mkdir(parents=True)
        if dl.suffix.lower() == ".love":
            shutil.copy(dl, srcd / dl.name)
        else:
            try: archives.extract(dl, srcd / "x")
            except Exception: shutil.copy(dl, srcd / dl.name)
    root = srcd / "x" if (srcd / "x").exists() else srcd
    det = lovemod.LOVE.detect(root)
    if det is None: return None
    form = det.extra.get("form")
    if form == "folder": return det.root
    if form == "web":
        w = srcd / "web"
        if not w.exists(): webexport.extract_love_export(det.extra["web"], w, None)
        return w
    return det.root / det.main_file


def ref_run(disp, gid, e):
    d = B / "ref" / gid
    d.mkdir(parents=True, exist_ok=True)
    try:
        src = ref_source(gid, e)
    except Exception as ex:   # noqa: BLE001
        (d / "out.txt").write_text(f"ref setup failed: {ex}"); return
    if src is None:
        (d / "out.txt").write_text("ref setup failed: no game found"); return
    env = dict(os.environ, DISPLAY=disp, SDL_AUDIODRIVER="dummy", HOME=str(B / "refhome" / gid),
               XDG_DATA_HOME=str(B / "refhome" / gid / "share"))
    with open(d / "out.txt", "w") as out:
        p = subprocess.Popen(["love", str(src)], env=env, stdout=out, stderr=subprocess.STDOUT)
        t0 = time.time()
        wid = window_of(env, p.pid)
        if wid:
            for _ in xkeys(env, wid, REF_KEYS, t0 + PLAY - 3, 4):
                if p.poll() is not None: break
            shot(env, wid, str(d / "ref.png"))
        rc = p.poll()
        stop(p)
    with open(d / "out.txt", "a") as out:
        out.write(f"\n[bench] rc={rc} window={'yes' if wid else 'no'} t={time.time() - t0:.0f}\n")


# ---------------------------------------------------------------- PSP run
def psp_run(slot, disp, gid, out):
    t = slot["pspurp"]
    gd = t / "games" / gid
    shutil.rmtree(gd, ignore_errors=True)
    shutil.copytree(B / "games" / gid, gd)
    # CARD=<name>: the app's card copy over the game, as the sync lays it out (made by tools/mkcards.py <name>)
    card = B / f"cards_{os.environ['CARD']}" / gid / "card" if os.environ.get("CARD") else None
    if card and card.is_dir():
        shutil.copytree(card, gd, dirs_exist_ok=True, ignore=shutil.ignore_patterns("love_card.json"))
    (t / "chaintest.txt").write_text(f"eboot=ms0:/PSP/GAME/PSPURP/players/love/EBOOT.PBP\n"
                                     f"arg=ms0:/PSP/GAME/PSPURP/games/{gid}\nreturn=none\n")
    env = dict(os.environ, HOME=slot["home"], DISPLAY=disp, SDL_AUDIODRIVER="dummy")
    p = subprocess.Popen(["PPSSPPSDL", "--windowed", f"--log={out}/ppsspp.log", str(t / "EBOOT.PBP")], env=env,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    lr = gd / "lastrun.log"
    state = "timeout"
    wid = window_of(env, p.pid)
    if wid:
        time.sleep(3)
        subprocess.run(["xdotool", "key", "--window", wid, "z"], env=env, capture_output=True)  # chaintest: start
        t_end = time.time() + PLAY + 3
        for n, _ in enumerate(xkeys(env, wid, PSP_KEYS, t_end, 8)):
            if os.environ.get("SHOTS"): shot(env, wid, f"{out}/shot_{n:02d}.png")   # SHOTS=1: one picture per key press
            txt = lr.read_text(errors="replace") if lr.exists() else ""
            if re.search(r"^(error|exit|stall)=", txt, re.M):   # oom= alone: the game may go on (reserve freed)
                time.sleep(2); state = "ended"; break
            if p.poll() is not None:
                state = "emu_exit"; break
        if p.poll() is None: shot(env, wid, f"{out}/psp.png")
    else:
        state = "no_window"
    stop(p)
    for f in ("lastrun.log", "native_log.txt", "psp_log.txt"):
        if (gd / f).exists(): shutil.copy(gd / f, f"{out}/{f}")
    Path(f"{out}/psp_state.txt").write_text(state)
    shutil.rmtree(gd, ignore_errors=True)


# ---------------------------------------------------------------- parsing
KEYLINE = re.compile(r"^([a-z_]+)=(.*)$")


def parse_lastrun(txt):
    r = {"milestones": [], "stats": [], "notes": []}
    cur = None
    for line in txt.splitlines():
        m = KEYLINE.match(line)
        if m and m.group(1) in ("lastrun", "player", "version", "build", "game", "game_dir", "return", "start", "mem",
                                 "milestone", "flags", "title", "power", "stats", "error", "oom", "exit", "stall",
                                 "note", "leave", "cpu", "log"):
            k, v = m.group(1), m.group(2)
            cur = None
            if k == "milestone": r["milestones"].append(v.split()[0])
            elif k == "stats": r["stats"].append(dict(re.findall(r"(\w+)=([\d.-]+)", v)))
            elif k in ("error", "oom", "stall", "exit", "mem", "cpu", "leave"):
                r[k] = v; cur = k if k in ("error", "oom") else None
            elif k in ("note", "log"): r["notes"].append(v)
        elif cur:
            r[cur] += "\n" + line
    return r


PROF = re.compile(r"prof (\d+) frames: avg ([\d.]+)ms \(([\d.]+) fps\) events (\d+) update (\d+) draw (\d+) present (\d+) "
                  r"sleep (\d+) \(us\) worst (\d+)ms spikes>50ms (\d+)(?: calls (\d+) ge (\d+) gc_kb (\d+) tex_kb (\d+))?")


def parse_prof(txt):
    out = []
    for m in PROF.finditer(txt):
        g = m.groups()
        d = {"n": int(g[0]), "ms": float(g[1]), "fps": float(g[2]), "events": int(g[3]), "update": int(g[4]),
             "draw": int(g[5]), "present": int(g[6]), "sleep": int(g[7]), "worst": int(g[8]), "spikes": int(g[9])}
        if g[10] is not None:
            d.update(calls=int(g[10]), ge=int(g[11]), gc_kb=int(g[12]), tex_kb=int(g[13]))
        out.append(d)
    return out


def rd(p):
    return Path(p).read_text(errors="replace") if Path(p).exists() else ""


def parse_ref(gid):
    txt = rd(B / "ref" / gid / "out.txt")
    if not txt: return {"s": "none"}
    if txt.startswith("ref setup failed"): return {"s": "n/a", "msg": txt[:200]}
    m = re.search(r"^Error: (.*)", txt, re.M)
    if m: return {"s": "error", "msg": m.group(1)[:200]}
    if "[bench] rc=None" in txt: return {"s": "ok"}
    m = re.search(r"rc=(-?\d+)", txt)
    return {"s": "exit", "msg": f"rc={m.group(1) if m else '?'} " + txt.strip().splitlines()[0][:150] if txt.strip() else ""}


def parse_psp(out):
    lr = parse_lastrun(rd(f"{out}/lastrun.log"))
    prof = parse_prof(rd(f"{out}/native_log.txt"))
    pl = rd(f"{out}/ppsspp.log")
    state = rd(f"{out}/psp_state.txt") or "?"
    r = {"state": state, "milestones": lr["milestones"], "notes": lr["notes"][:6]}
    steady = prof[1:] or prof
    if steady:
        n = sum(p["n"] for p in steady)
        avg = lambda k: sum(p.get(k, 0) * p["n"] for p in steady) / n
        r["prof"] = {k: round(avg(k), 1) for k in ("ms", "update", "draw", "present", "events", "sleep", "calls", "ge", "gc_kb")}
        r["fps"] = round(1000.0 / r["prof"]["ms"], 1) if r["prof"]["ms"] else 0
        r["tex_kb"] = max(p.get("tex_kb", 0) for p in prof)
        r["spikes"] = sum(p["spikes"] for p in steady)
    elif lr["stats"]:
        r["fps"] = float(lr["stats"][-1].get("fps", 0))
    else:   # a game with its own love.run has no profiler split: fps from the psp_log frame lines
        fr = re.findall(r"^frame (\d+) t=([\d.]+)", rd(f"{out}/psp_log.txt"), re.M)
        if len(fr) >= 2 and float(fr[-1][1]) > float(fr[0][1]):
            r["fps"] = round((int(fr[-1][0]) - int(fr[0][0])) / (float(fr[-1][1]) - float(fr[0][1])), 1)
    if lr["stats"]:
        s = lr["stats"][-1]
        r["lua_kb"], r["free_kb"], r["tex_kb"] = int(float(s.get("lua_kb", 0))), int(float(s.get("free_kb", 0))), \
            max(r.get("tex_kb", 0), int(float(s.get("tex_kb", 0))))
    if "mem" in lr: r["mem"] = lr["mem"]
    if "error" in lr:
        msg = lr["error"]
        r["s"], r["msg"] = ("oom" if re.search(r"out of memory|not enough memory", msg, re.I) else "error"), msg[:900]
        return r
    if "stall" in lr: r["s"], r["msg"] = "hang", "stall: " + lr["stall"][:200]; return r
    if "oom" in lr: r["s"], r["msg"] = "oom", lr["oom"][:600]; return r
    crash = re.search(r"(Bad execution access|Bad memory access|Invalid memory access|MemFault|Break instruction hit|Crash!|"
                      r"Unaligned|address error).{0,200}", pl, re.I)
    if crash: r["s"], r["msg"] = "crash", crash.group(0)[:250]; return r
    if "first_frame" not in lr["milestones"]:
        r["s"], r["msg"] = "hang", "no first frame (last milestone " + (lr["milestones"][-1] if lr["milestones"] else "none") + f", {state})"
        return r
    if "exit" in lr: r["s"], r["msg"] = "exit", lr["exit"]; return r
    r["s"] = "ok"
    return r


def classify(c):
    p, ref, g = c["psp"], c["ref"], c["game"]
    if p["s"] == "oom": return "too big for memory"
    if p["s"] in ("error", "crash", "hang"):
        m = p.get("msg") or ""
        if "precompiled chunk" in m: return "LuaJIT bytecode"
        if re.search(r"module '(enet|socket[.\w]*|ssl|luasteam|https)' not found|fmodstudio|ffi shim: C function 'SDL", m):
            return "needs a native library"
        if ref["s"] == "error": return "game error (desktop too)"
        return {"error": "OUR error", "crash": "OUR crash", "hang": "OUR hang"}[p["s"]]
    if g.get("mouse") and not g.get("keyboard") and not g.get("pad"): return "needs mouse"
    if p.get("fps") is None: return "OUR hang"
    return "works" if p["fps"] >= 45 else "slow"


# ---------------------------------------------------------------- run / report
def run(tag, ids):
    idx = index()
    ids = ids or sorted(idx)
    R = B / "results" / tag
    R.mkdir(parents=True, exist_ok=True)
    player = stage_player(tag)
    xs = [subprocess.Popen(["Xvfb", d, "-screen", "0", "1024x768x24"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL) for d in DISPS]
    time.sleep(1)
    try:
        dq = queue.Queue()
        for d in DISPS: dq.put(d)
        todo_ref = [g for g in ids if os.environ.get("REF") == "1" or not (B / "ref" / g / "out.txt").exists()]

        def rjob(gid):
            d = dq.get()
            try: ref_run(d, gid, idx[gid])
            finally: dq.put(d)
            print("ref", gid, parse_ref(gid)["s"], flush=True)
        with cf.ThreadPoolExecutor(SLOTS) as ex: list(ex.map(rjob, todo_ref))
        sq = queue.Queue()
        for n, d in enumerate(DISPS): sq.put((slot_setup(n, player), d))

        def pjob(gid):
            s, d = sq.get()
            out = R / gid
            shutil.rmtree(out, ignore_errors=True); out.mkdir(parents=True)
            try: psp_run(s, d, gid, str(out))
            finally: sq.put((s, d))
            print("psp", gid, parse_psp(str(out)).get("s"), flush=True)
        with cf.ThreadPoolExecutor(SLOTS) as ex: list(ex.map(pjob, ids))
    finally:
        for x in xs: x.terminate()
    summary = []
    for gid in ids:
        c = {"id": gid, "title": idx[gid]["title"], "game": idx[gid], "ref": parse_ref(gid), "psp": parse_psp(str(R / gid))}
        c["class"] = classify(c)
        summary.append(c)
    (R / "summary.json").write_text(json.dumps(summary, indent=1))
    sheet(tag)
    report(tag)


def sheet(tag):
    R = B / "results" / tag
    S = json.loads((R / "summary.json").read_text())
    args = []
    for c in S:
        p = R / c["id"] / "psp.png"
        lab = f"{c['id'][:22]} {c['class'][:10]} {c['psp'].get('fps', '')}"
        if p.exists(): args += ["-label", lab, str(p)]
        else: args += ["-label", lab, "xc:gray"]
    subprocess.run(["montage", *args, "-geometry", "240x136+2+2", "-tile", "8x", "-pointsize", "10",
                    str(R / "sheet.png")], capture_output=True)


def report(tag, old=None):
    S = json.loads((B / "results" / tag / "summary.json").read_text())
    print(f"{'id':30} {'class':24} {'psp':5} {'fps':>5} {'ref':5} {'ver':5} {'win':9} {'sh':2} {'MB':>5} msg")
    for c in S:
        p, g = c["psp"], c["game"]
        ver = g.get("conf_version") or g.get("version_guess", "")
        msg = (p.get("msg") or "").replace("\n", " | ")
        print(f"{c['id'][:30]:30} {c['class'][:24]:24} {p.get('s', '?'):5} {p.get('fps', ''):>5} {c['ref']['s'][:5]:5} "
              f"{ver[:5]:5} {'x'.join(map(str, g.get('window', []))):9} {'S' if g.get('shaders') else '':2} "
              f"{g.get('game_bytes', 0) / 1e6:5.1f} {msg[:150]}")
    cnt = Counter(c["class"] for c in S)
    print("\nCOUNTS", tag, dict(cnt))
    G = [c["game"] for c in S]
    vers = Counter((g.get("conf_version") or ("guess " + g.get("version_guess", "?"))) for g in G)
    print("VERSIONS", dict(vers))
    sz = sorted(g.get("game_bytes", 0) / 1e6 for g in G)
    print(f"SIZE MB median {sz[len(sz) // 2]:.1f} max {sz[-1]:.1f}  over 20 MB: {sum(1 for s in sz if s > 20)}")
    shc = [c for c in S if c["game"].get("shaders")]
    print(f"SHADERS {len(shc)} games: " + ", ".join(f"{c['id']}({c['class']})" for c in shc))
    print("INPUT pad %d keyboard %d keyboard_only %d mouse %d mouse_only %d textinput %d" % (
        sum(g.get("pad", False) for g in G), sum(g.get("keyboard", False) for g in G), sum(g.get("keyboard_only", False) for g in G),
        sum(g.get("mouse", False) for g in G), sum(1 for g in G if g.get("mouse") and not g.get("keyboard") and not g.get("pad")),
        sum(g.get("textinput", False) for g in G)))
    wins = Counter("x".join(map(str, g.get("window", []))) for g in G)
    print("WINDOWS", dict(wins.most_common(8)))
    P = [c["psp"]["prof"] for c in S if c["psp"].get("prof") and c["psp"]["prof"].get("calls") is not None and c["psp"].get("s") == "ok"]
    if P:
        n = len(P)
        calls = sum(p["calls"] for p in P) / n
        ge = sum(p["ge"] for p in P) / n
        share = sum(p["draw"] / (p["ms"] * 1000) for p in P if p["ms"]) / n
        upd = sum(p["update"] / (p["ms"] * 1000) for p in P if p["ms"]) / n
        pres = sum(p["present"] / (p["ms"] * 1000) for p in P if p["ms"]) / n
        per = [p["draw"] / p["calls"] for p in P if p["calls"]]
        work = sum(p["draw"] / max(1, p["draw"] + p["update"] + p["events"]) for p in P) / n
        slow = [p for p in P if p["ms"] > 22]
        wslow = sum(p["draw"] / max(1, p["draw"] + p["update"] + p["events"]) for p in slow) / max(1, len(slow))
        heavy = [c for c in S if c["psp"].get("prof", {}).get("calls", 0) >= 200]
        print(f"DRAW {n} running games: avg {calls:.0f} draw calls/frame, {ge:.0f} GE batches/frame, draw {share * 100:.0f}% "
              f"update {upd * 100:.0f}% present {pres * 100:.0f}% of frame time; ~{sorted(per)[len(per) // 2]:.0f} us per call "
              f"(median); games with >=200 calls/frame: {len(heavy)}\n     draw = {work * 100:.0f}% of the CPU work (events+update+draw); "
              f"in the {len(slow)} games under 45 fps: {wslow * 100:.0f}%")
        for c in sorted(S, key=lambda c: -c["psp"].get("prof", {}).get("calls", 0))[:8]:
            p = c["psp"].get("prof", {})
            if p: print(f"   {c['id'][:30]:30} calls {p.get('calls')} ge {p.get('ge')} draw {p.get('draw')}us of {p.get('ms')}ms fps {c['psp'].get('fps')}")
    if old:
        O = {c["id"]: c for c in json.loads((B / "results" / old / "summary.json").read_text())}
        print("BEFORE", old, dict(Counter(c["class"] for c in O.values() if c["id"] in {x["id"] for x in S})))
        for c in S:
            o = O.get(c["id"])
            if o and (o["class"] != c["class"] or abs((o["psp"].get("fps") or 0) - (c["psp"].get("fps") or 0)) > 8):
                print(f"  {c['id']}: {o['class']} {o['psp'].get('fps')} -> {c['class']} {c['psp'].get('fps')}")


if __name__ == "__main__":
    if sys.argv[1] == "run": run(sys.argv[2], sys.argv[3:])
    elif sys.argv[1] == "sheet": sheet(sys.argv[2])
    else: report(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None)
