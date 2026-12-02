# Third-party code and assets

| Part | Where | Author / source | Licence |
|---|---|---|---|
| PSPURP changes (native engine, PSPNative backend, tools, tests) | whole repo | PSPURP contributors | MIT (`LICENSE`) |
| LOVE-WrapLua | `LOVE-WrapLua/`, tools, tests | [LukeeGD/LOVE-WrapLua](https://github.com/LukeeGD/LOVE-WrapLua); LÖVE 11.5 work by [legendaryredfox/LOVE-WrapLua](https://github.com/legendaryredfox/LOVE-WrapLua) | MIT (`LICENSE`) |
| LÖVE 11.5 love.physics module + support code | `native/src/physics/modules`, `native/src/physics/common` | [LÖVE](https://love2d.org) development team, [love2d/love](https://github.com/love2d/love) | zlib |
| Box2D 2.3.2 (as shipped in LÖVE 11.5) | `native/src/physics/Box2D` | Erin Catto, [box2d.org](https://box2d.org) | zlib |
| Lua 5.1.5 (+ PSP patch) | `native/third_party/lua-5.1.5.tar.gz`, `lua-5.1.5-psp.patch` | PUC-Rio, [lua.org](https://www.lua.org) | MIT |
| stb_image, stb_truetype | included from the pspdev packages (not in this repo) | Sean Barrett, [nothings/stb](https://github.com/nothings/stb) | Public domain / MIT |
| zlib | linked from the pspdev packages | [zlib.net](https://zlib.net) | zlib |
| PSPSDK | toolchain | [pspdev](https://github.com/pspdev/pspsdk) | BSD |
| LibDeflate | `LOVE-WrapLua/vendor/LibDeflate.lua` | Haoqian He | zlib |
| sha2.lua | `LOVE-WrapLua/vendor/sha2.lua` | Egor Skriptunoff | MIT |
| Bitstream Vera Sans (LÖVE's default font) | `LOVE-WrapLua/Vera.ttf` | Bitstream | Bitstream Vera licence |
| desAnim8 | `game/libraries/desAnim8.lua` | Legendary Redfox, [legendaryredfox/desAnim8](https://github.com/legendaryredfox/desAnim8) | MIT (in the file) |
| anim8 | `game/libraries/anim8.lua` | Enrique García Cota, [kikito/anim8](https://github.com/kikito/anim8) | MIT |
| Sample-game art: Scribble Dungeons | `game/assets/` (PNG, Tilesheet, Vector) | [Kenney](https://kenney.nl/assets/scribble-dungeons) | CC0 |

Licence texts: MIT for LOVE-WrapLua and the PSPURP changes in [`LICENSE`](LICENSE);
[`THIRD_PARTY/`](THIRD_PARTY) holds the LÖVE and Box2D zlib notices, Lua 5.1.5's `COPYRIGHT`, the Bitstream Vera
licence and Kenney's CC0 note. LibDeflate, sha2.lua, anim8 and desAnim8 carry their licence in the file header.

## Not included: the OneLua backend runtime

Upstream LOVE-WrapLua ships a prebuilt OneLua interpreter (`EBOOT.PBP`) and `oneFont.pgf` in its root for the
OneLua (PSP/Vita) backend. Their redistribution terms are not stated, so this repository does not include them.
The PSPURP native player (`native/`) does not need them. To use the old OneLua backend, copy both files from
[LOVE-WrapLua](https://github.com/LukeeGD/LOVE-WrapLua) (or a build from [OneLua](http://onelua.x10.mx/)) into
the repository root.

Upstream's sample game also used Mystic Woods art (no redistribution); it was replaced with Kenney's CC0 Scribble
Dungeons.
