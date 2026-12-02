<p align="center"><a href="https://github.com/cosh03/pspurp"><img src="https://raw.githubusercontent.com/cosh03/pspurp/main/assets/brand/pspurp-logo-horizontal-2x.png" width="568" alt="PSPURP – PSP Ultimate Revival Project"></a></p>

# PSPURP – LÖVE Player for PSP

**Play LÖVE (love2d) games on the PSP: a native LÖVE 11.5 runtime for custom firmware PSP homebrew – C engine on
sceGu + Lua 5.1, with love.physics (Box2D), audio, canvases, SpriteBatch and fonts.**

Website: https://pspurp.quire-studio.com · App: [cosh03/pspurp](https://github.com/cosh03/pspurp)

## What it is

This repo is the PSPURP fork of [LOVE-WrapLua](https://github.com/LukeeGD/LOVE-WrapLua), a Lua layer that
re-implements the LÖVE API on console Lua SDKs. PSPURP adds a **native PSP backend** (`native/`, C) so that real
itch.io LÖVE games run without OneLua's overhead:

- `native/` – the C engine: GE sprite rendering with tiled textures, polygons, TrueType text (stb_truetype),
  PNG/JPEG decoding (stb_image) with a decode arena, MP3 audio through the Media Engine plus a software mixer,
  input, files, zlib, a native SpriteBatch, recorded canvases, profiler and `lastrun.log`.
- `native/src/physics/` – **love.physics**: LÖVE 11.5's own module over Box2D 2.3.2, built only into the
  separate physics player (`PHYSICS=1`), because it costs every game about 0.55 MB of heap.
- `LOVE-WrapLua/PSPNative/` – the Lua side of the backend (`boot.lua`, `love_psp.lua`, `shared.lua`,
  `extras.lua`): LÖVE semantics, the virtual screen, compatibility shims.
- `LOVE-WrapLua/` – the upstream cross-platform wrapper (OneLua PSP/Vita, lpp-vita, PS3, 3DS backends), kept.
- `tools/lovepsp.lua` – build, package, stage, audio conversion, manifest (all development steps are Lua).

The PSPURP app imports a `.love` file or folder, converts audio to MP3, applies generic fixes, and installs the
game under `PSP/GAME/PSPURP/games/<id>/`; the launcher starts it with the shared player in
`players/love/` (or `players/love-physics/`).

The upstream multi-platform documentation (API coverage, backends, porting guide) is kept in
[docs/LOVE-WrapLua-README.md](docs/LOVE-WrapLua-README.md); see also [Implemented.md](Implemented.md),
[Changelog.md](Changelog.md) and the design notes in [docs/](docs/).

## Part of PSPURP

PSPURP (PSP Ultimate Revival Project) turns a custom-firmware PSP into a home for indie and retro games: the
desktop app imports games, converts them for the PSP and syncs them to the Memory Stick; the PSP side is a cover
launcher plus one player per engine. Website: **https://pspurp.quire-studio.com**

| Component | Repo |
|---|---|
| Desktop app (Windows/Linux) | [cosh03/pspurp](https://github.com/cosh03/pspurp) |
| PSP cover launcher | [cosh03/pspurp-launcher](https://github.com/cosh03/pspurp-launcher) |
| HOME-menu plugin (PRO/ARK) | [cosh03/pspurp-menu](https://github.com/cosh03/pspurp-menu) |
| RPG Maker 2000/2003 (EasyRPG Player fork) | [cosh03/pspurp-easyrpg, branch psp-pspurp](https://github.com/cosh03/pspurp-easyrpg/tree/psp-pspurp) |
| PICO-8 (FAKE-08 fork) | [cosh03/pspurp-pico8, branch psp](https://github.com/cosh03/pspurp-pico8/tree/psp) |
| TIC-80 | [cosh03/pspurp-tic80](https://github.com/cosh03/pspurp-tic80) |
| LÖVE (love2d) | [cosh03/pspurp-love](https://github.com/cosh03/pspurp-love) |
| Bitsy | [cosh03/pspurp-bitsy](https://github.com/cosh03/pspurp-bitsy) |
| Adventure Game Studio (AGS fork) | [cosh03/pspurp-ags, branch psp](https://github.com/cosh03/pspurp-ags/tree/psp) |
| GBA/GB/GBC/NES via RetroArch | [cosh03/pspurp-retro](https://github.com/cosh03/pspurp-retro) |
| PSPLink fork (USB debugging) | [cosh03/pspurp-psplink, branch pspurp](https://github.com/cosh03/pspurp-psplink/tree/pspurp) |
| Community backend | [cosh03/pspurp-community](https://github.com/cosh03/pspurp-community) |

Most people never build this repo themselves: the [PSPURP app](https://github.com/cosh03/pspurp/releases) ships a
tested binary and installs it on the Memory Stick.

## Status and compatibility

LÖVE on a 333 MHz MIPS with 64 MB is a stretch; be realistic:

- **Real hardware (PSP Street E1000):** small and mid-size 2D games run; e.g. Disposable ~30 fps after the
  image/sound caches; several jam games play fully.
- **Compatibility bench** (50 popular free LÖVE games from itch.io, PPSSPP, 45 s scripted play): about 15 work,
  8 run slowly, the rest fail for reasons such as game-side errors, being too big for 64 MB, native libraries
  (FFI / C modules), or shipping LuaJIT bytecode. Later rounds (native draw path, SpriteBatch, recorded canvases)
  improved draw-bound games.
- **Not supported:** shaders (games that rely on them may show a plain or black screen), 3D/meshes beyond
  simple cases, LuaJIT-only code and FFI, threads with shared state, video. Games with thousands of draw calls a
  frame or heavy per-frame Lua (CPU-bound) are slow.
- Lua is 5.1 with **float32 numbers** (`-DPSP_LUA_FLOAT`), so very large integers lose precision.
- Big games: images larger than the screen are halved on virtual screens; a game larger than the free heap
  (about 40-50 MB on 64 MB models) will not load.

## Using it on the PSP

- **Virtual screen:** a game with a fixed window bigger than 480x272 sees its own size and is scaled with
  letterboxing; `psp_config.lua` (`virtual_screen = false`) turns that off.
- **Controls:** the gamepad maps to `love.joystick`/`gamepad*` callbacks and to keyboard keys for games that only
  read the keyboard; the HOME menu has a "Mouse cursor" row for mouse-only games (Select+R toggles it).
- **Quit:** HOME, or hold **L+R+Start** for 1 s; the player returns to the PSPURP launcher.
- **Files in the game folder:** `save/` (love.filesystem), `psp_config.lua`, `engine_flags.txt`
  (`name=1` switches: `image_cache`, `sound_cache`, `push_all`, `profile`, `catchup`…), `lastrun.log`,
  `native_log.txt`.
- Audio: the Media Engine decodes MP3 only; the app (or `lua tools/lovepsp.lua convert`) turns `.ogg`/`.wav` into
  `.mp3` siblings and the backend plays them under their original names.

## Building

Requirements: the [pspdev toolchain](https://github.com/pspdev/pspdev) (includes stb headers and zlib for PSP),
a host `lua` 5.1+ for the tools, Python 3 for the import check.

```sh
export PSPDEV=/path/to/pspdev PATH=$PSPDEV/bin:$PATH
lua tools/lovepsp.lua build            # native/EBOOT.PBP (unpacks + patches Lua 5.1.5 on first run)
lua tools/lovepsp.lua build --physics  # or: the physics player (love.physics)
tools/stage-player.sh out/love         # fill a players/love folder (EBOOT + wrapper + default font)
lua tools/lovepsp.lua package <game_dir> <out_dir> [identity] [title]   # standalone EBOOT for one game
```

Without `lua tools/lovepsp.lua`, by hand: `cd native/third_party && tar xzf lua-5.1.5.tar.gz && patch -s -p0 -d
lua-5.1.5 --strip=1 < lua-5.1.5-psp.patch`, then `make -C native` (or `make -C native clean && make -C native
PHYSICS=1`). Helper scripts read machine-specific paths and hosts from `local.env` (copy `local.env.example`).

The OneLua backend's prebuilt `EBOOT.PBP` and `oneFont.pgf` are not in this repository (no stated licence); see
[THIRD_PARTY.md](THIRD_PARTY.md) for where to get them. The native player does not need them.

The import table is checked after every build (`tools/check-imports.py`): every stub must sit in exactly one
library or the PSP misroutes calls.

## Testing

- **Lua unit tests** (any PC with Lua): `lua tests/run_all.lua` – mocks for each backend, LÖVE semantics,
  graphics state, audio, filesystem. `tests/physics/` builds love.physics on the host (float Lua, optional
  ASan/UBSan) with LÖVE 11 test cases.
- **PPSSPP:** `tools/play-love.sh` (Xvfb + xdotool), `tools/chaintest/` = a launcher stand-in that starts the shared
  player and checks the return chain; `tools/bench/run.sh` = the compatibility bench (needs your own downloaded
  games; none are included).
- **Real hardware:** `lastrun.log` (exit reason, fps, heap, files) and `native_log.txt` in the game folder;
  `engine_flags.txt` `profile=1` logs frame spikes. Use [PSPLink](https://github.com/cosh03/pspurp-psplink/tree/pspurp)
  for crashes with file:line.

## Based on / credits

- [**LÖVE**](https://love2d.org) (love2d) – the framework whose API this implements; `native/src/physics/` contains
  LÖVE 11.5's love.physics module and support code, unchanged apart from the PSP build glue (zlib licence).
- [**Box2D 2.3.2**](https://box2d.org) by Erin Catto, as shipped inside LÖVE 11.5 (zlib licence).
- [**LOVE-WrapLua**](https://github.com/LukeeGD/LOVE-WrapLua) by LukeeGD (MIT), and Legendary Redfox's LÖVE 11.5
  fork [legendaryredfox/LOVE-WrapLua](https://github.com/legendaryredfox/LOVE-WrapLua) that this repo branches from.
- [Lua 5.1.5](https://www.lua.org) by PUC-Rio (MIT), patched for the PSP (`native/third_party/`).
- [stb_image / stb_truetype](https://github.com/nothings/stb) by Sean Barrett (public domain / MIT), from the
  pspdev packages; [zlib](https://zlib.net).
- [OneLua](http://onelua.x10.mx/) – the original PSP/Vita backend of LOVE-WrapLua.
- [pspdev / PSPSDK](https://github.com/pspdev/pspsdk).

Full list with licences: [THIRD_PARTY.md](THIRD_PARTY.md).

## License

MIT – see [LICENSE](LICENSE): LOVE-WrapLua © 2018 LukeeGD; PSPURP changes © 2026 PSPURP contributors, under the
same licence. Bundled
third-party code keeps its own licence, see [THIRD_PARTY.md](THIRD_PARTY.md).
