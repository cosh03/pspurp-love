-- Generic PSP boot for any LÖVE 11 game placed in game/ (main.lua, conf.lua optional); LÖVE 0.10 / 0.9 games run
-- in the compatibility mode of extras.lua.
-- Optional psp_config.lua in the game folder: return { identity=, title=, os=, font= }.
-- The working directory is the game folder (game/, save/, psp_config.lua, manifest.lua, psp.ini, logs, *.flag).
-- PSP_PLAYER_DIR (set by the host) is where this wrapper lives: "" when everything sits next to the EBOOT
-- (standalone folder), "ms0:/PSP/GAME/PSPURP/players/love/" when the PSPURP launcher started the shared player.
local P = PSP_PLAYER_DIR or ""
local band = bit.band   -- kept before the game can touch the global
PSP_PLAYER_DIR = P
-- strict-mode games (a global __index / __newindex that errors on unknown names, e.g. strict.lua) must not trip over
-- the engine's optional globals: each gets a value now, before the game can lock _G
for _, k in ipairs({ "PSP_HOOK", "PSP_FRAMELOG", "PSP_MEMWATCH", "PSP_LINES", "PSP_COMPAT", "PSP_COMPAT_OFF", "PSP_BOOT_DONE",
                     "PSP_BOOT_ERROR", "PSP_RETURN" }) do
    if rawget(_G, k) == nil then rawset(_G, k, false) end
end
-- engine_flags.txt (player folder, then the game folder, which wins): "name=1" lines switch on engine features that
-- are new and not yet proven on hardware ("name=0" switches one off). Defaults: push_all and image_cache on
-- (image_cache ran Disposable 100 s on a PSP Street without trouble), the others off:
--   image_cache  a path loaded again shares the texture of an earlier Image
--   gc_texture   texture memory drives Lua's garbage collector (a GC step per texture)
--   push_all     love.graphics.push("all") saves / pop restores colour, font, canvas, ... (not only the transform)
--   files_count  the open-file count (files=) in the frame log and lastrun stats (reads libc's file table: the prime
--                suspect for the frame-1 crash on hardware, keep it off)
--   sound_cache  a static Source loaded again from the same path shares the decoded sound of an earlier one
--   sound_prefetch  with sound_cache: when a short sound loads, the other short MP3s of its folder are decoded into
--                the cache by a background thread, so a game that loads each jump/hit sound on first use does not
--                freeze there (default on)
--   boot_trace   native_log.txt gets a step line before and after every require / newImage / newSource / newFont
--                until the third frame (finds a load that crashes the PSP; slow: ~35 ms a line on a card)
--   profile      frame split and the cause of every frame over 50 ms in native_log.txt (default off)
--   sample       Lua sampling profiler (default off, slows the game): every 1000 VM instructions the running Lua
--                function is counted; the top 25 go to psp_log.txt with each stats line (where update/draw time goes)
--   catchup      game time keeps up with real time when frames are slow (default on): a frame that took 2/60 s or
--                more runs love.update twice (dt split between them) before the one draw, so games that count
--                frames or use a fixed dt (Disk Mayhem: dt = 1/60 per update) are not in slow motion; only while
--                two updates take under 40% of the frame. Each update gets at most 0.1 s of dt.
PSP_FLAGS = { push_all = true, image_cache = true, sound_cache = true, sound_prefetch = true, catchup = true }
local FLAG_NAMES = { "image_cache", "sound_cache", "sound_prefetch", "push_all", "gc_texture", "files_count", "profile", "catchup", "sample", "stats_5s", "boot_trace" }
for _, dir in ipairs({ P, "" }) do
    local f = io.open(dir .. "engine_flags.txt", "r")
    if f then
        for line in f:lines() do
            local k, v = line:match("^%s*([%w_]+)%s*=%s*(%S+)")
            if k then PSP_FLAGS[k] = (v == "1" or v == "true" or v == "on") end
        end
        f:close()
    end
end
lv1lua = lv1lua or {}
lv1lua.dataloc = P   -- LOVE-WrapLua/ (shared modules) is loaded from the player folder
-- game modules first, then the game folder (utf8.lua of a standalone folder), then the player (utf8.lua, shims)
package.path = "game/?.lua;game/?/init.lua;./?.lua" .. (P ~= "" and (";" .. P .. "?.lua") or "")
-- the app's general shim (require("psp_shims_pspurp") at the end of main.lua) comes from the player when it has one:
-- a copy an older import left in game/ would keep that import's version of it
if P ~= "" then
    local shim = loadfile(P .. "psp_shims_pspurp.lua")
    if shim then package.preload.psp_shims_pspurp = shim end
end
-- LÖVE sets the global `arg` (command-line arguments, arg[0] = game path); games read #arg
arg = arg or { [0] = "game" }
-- Boot trace into native_log.txt (each line appended and closed): the last line names the step a hardware-only
-- crash happened in, since psp_log.txt only starts once love_psp.lua has run.
local function STEP(m) if native.step then native.step(string.format("%s [lua %dKB]", m, collectgarbage("count"))) end end
PSP_STEP = STEP
do local all, seen = {}, {}   -- every flag with its state, e.g. "image_cache=1 ... files_count=0"
   for _, k in ipairs(FLAG_NAMES) do seen[k] = true; all[#all + 1] = k .. "=" .. (PSP_FLAGS[k] and "1" or "0") end
   for k, v in pairs(PSP_FLAGS) do if not seen[k] then all[#all + 1] = k .. "=" .. (v and "1" or "0") end end
   if native.lastrun then native.lastrun("flags", table.concat(all, " ")) end
   if native.gc_texture then native.gc_texture(PSP_FLAGS.gc_texture and true or false) end
   if native.audio_cache then native.audio_cache(PSP_FLAGS.sound_cache and true or false, PSP_FLAGS.sound_prefetch and true or false) end end
local function run_file(name)
    name = P .. name
    STEP("open " .. name)
    local f, err = io.open(name, "rb")
    if not f then error(err, 0) end
    local size = f:seek("end"); f:seek("set", 0)
    STEP("read " .. name .. " " .. tostring(size) .. " bytes")
    local src = f:read("*a")
    f:close()
    STEP("parse " .. name .. " " .. #src .. " bytes read")
    local chunk, perr = loadstring(src, "@" .. name)
    if not chunk then error(perr, 0) end
    STEP("run " .. name)
    chunk()
    STEP("done " .. name)
end
local f = io.open("psp_log.txt", "w"); if f then f:close() end
-- watchdog.flag next to the EBOOT: log a traceback every 30M VM instructions (finds stalls)
if loadfile("watchdog.flag") then
    local n = 0
    PSP_HOOK = function() n = n + 1; if n <= 8 then PSP_LOG("WATCHDOG #" .. n .. " " .. debug.traceback("", 2)) end end
end
if loadfile("framelog.flag") then PSP_FRAMELOG = 120 end   -- framelog.flag: log every 120 presents
run_file("love_psp.lua")
run_file("shared.lua")
run_file("extras.lua")
-- ffi/jit/table.new shim for games written for LuaJIT (psp_ffi.lua is shipped with the backend)
STEP("load psp_ffi.lua")
local ffi_shim = loadfile(P .. "psp_ffi.lua"); if ffi_shim then package.preload.ffi = ffi_shim; ffi_shim() end
STEP("done psp_ffi.lua")
-- Trace the first boot into native_log.txt: every require, image, font and audio source, and the first frames.
-- The per-file trace (require, newImage, newSource, newFont, newImageData) only with the boot_trace flag: every step
-- is an append + close of native_log.txt on the card (~35 ms on a PSP: a FAT path walk per open), and DUD's 1400 of
-- them were 50 s of its 131 s load. The boot steps around them stay.
if PSP_FLAGS.boot_trace then
    local real_require = require
    function require(name)
        if package.loaded[name] ~= nil then return real_require(name) end
        STEP("require> " .. tostring(name))
        local r = real_require(name)
        STEP("require< " .. tostring(name))
        return r
    end
    local function wrap(tbl, key, label)
        local f = tbl and tbl[key]
        if type(f) ~= "function" then return end
        -- returns exactly what f returns (a fixed "return r1, r2" gave callers an extra nil: table.insert(t, newImage(x))
        -- then saw 3 arguments and failed)
        local function after(a, ...)
            if not rawget(_G, "PSP_BOOT_DONE") then STEP(label .. "< " .. tostring(a) .. ((...) == nil and " -> nil" or "")) end
            return ...
        end
        tbl[key] = function(a, ...)
            if not rawget(_G, "PSP_BOOT_DONE") then STEP(label .. "> " .. tostring(a)) end
            return after(a, f(a, ...))
        end
    end
    wrap(love.audio, "newSource", "audio")
    wrap(love.graphics, "newImage", "image")
    wrap(love.graphics, "newFont", "font")
    wrap(love.graphics, "newImageData", "imagedata")
    wrap(love.image, "newImageData", "imagedata")
end
-- The game's print and io.write go to psp_log.txt through the engine's writer thread (native.log_print, 64 KB a run):
-- written on the main thread they cost a Memory Stick write each (~85 ms on a PSP; Disposable prints on every jump)
if native.log_print then
    local tostring, concat, select, lp = tostring, table.concat, select, native.log_print
    function print(...)
        local n = select("#", ...)
        local t = { ... }
        for i = 1, n do t[i] = tostring(t[i]) end
        lp(concat(t, "\t", 1, n))
    end
    local stdout, iowrite = io.stdout, io.write
    io.write = function(...)
        if io.output() ~= stdout then return iowrite(...) end
        local n = select("#", ...)
        local t = { ... }
        for i = 1, n do t[i] = tostring(t[i]) end
        lp(concat(t, "", 1, n), true)
        return stdout
    end
end
-- trace_require.flag next to the EBOOT: log every require (enter/leave) to find where a boot stops
if loadfile("trace_require.flag") then
    local real, depth = require, 0
    -- game print() output goes to psp_log.txt too (otherwise it is lost on the PSP)
    function print(...)
        local t = { ... }
        for i = 1, select("#", ...) do t[i] = tostring(t[i]) end
        PSP_LOG("print: " .. table.concat(t, "\t"))
    end
    local gi = love.filesystem.getInfo
    love.filesystem.getInfo = function(path, ...)
        local r = gi(path, ...)
        if r == nil then PSP_LOG("getInfo MISSING: " .. tostring(path)) end
        return r
    end
    local rl = love.filesystem.load
    love.filesystem.load = function(path, ...)
        local before = collectgarbage("count")
        local fn, err = rl(path, ...)
        if not fn then return fn, err end
        return function(...)
            PSP_LOG("load> " .. tostring(path) .. string.format(" [lua %dKB]", collectgarbage("count")))
            local b = collectgarbage("count")
            local r = { fn(...) }
            local d = collectgarbage("count") - b
            if d > 256 then PSP_LOG(string.format("load %s: +%dKB (now %dKB)", tostring(path), d, collectgarbage("count"))) end
            return unpack(r)
        end
    end
    -- memory watch: every 200k VM instructions, log a traceback when the heap grew by more than 6 MB
    local rr = love.filesystem.read
    love.filesystem.read = function(path, ...)
        PSP_LOG("fs.read " .. tostring(path) .. string.format(" [lua %dKB]", collectgarbage("count")))
        return rr(path, ...)
    end
    local last = collectgarbage("count")
    local function memwatch()
        local c = collectgarbage("count")
        if c - last > 2048 then PSP_LOG(string.format("MEMWATCH heap %dKB (+%dKB)\n%s", c, c - last, debug.traceback("", 2))) end
        last = c
    end
    -- ring buffer of the last executed lines: "not enough memory" carries no traceback, this shows where it happened
    local ring, rn = {}, 0
    PSP_LINES = function() local t = {}; for i = 1, 40 do local e = ring[(rn + i) % 40 + 1]; if e then t[#t + 1] = e end end return table.concat(t, "\n") end
    local getinfo = debug.getinfo
    PSP_MEMWATCH = function(ev, line)
        if ev == "line" then local i = getinfo(2, "S"); rn = (rn + 1) % 40; ring[rn + 1] = i.short_src .. ":" .. line else memwatch() end
    end
    debug.sethook(PSP_MEMWATCH, "", 20000)
    function require(name)
        PSP_LOG(string.rep(" ", depth) .. "require> " .. tostring(name) .. string.format("  [lua %dKB free %dKB]", collectgarbage("count"), native.mem() / 1024)); depth = depth + 1
        local ok, r = pcall(real, name); depth = depth - 1
        PSP_LOG(string.rep(" ", depth) .. "require< " .. tostring(name) .. (ok and "" or (" ERR " .. tostring(r))))
        if not ok then error(r, 0) end
        return r
    end
end
if PSP_HOOK then debug.sethook(PSP_HOOK, "", 30000000) end
if native.palette and loadfile("nopalette.flag") then native.palette(false) end   -- A/B: RGBA8888 textures only
STEP("cpu 333")
native.cpu(333)
STEP("begin_frame")
native.begin_frame()
STEP("begin_frame done")

-- lastrun.log (native.lastrun & co, the standard per-run log in the game folder): no-ops on an older host
local LR = native.lastrun or function() end
local function crash_screen(msg)
    if PSP_COMPAT_OFF then PSP_COMPAT_OFF() end   -- the crash screen draws with 0-1 colours
    if PSP_LINES then PSP_LOG("LAST LINES:\n" .. PSP_LINES()) end
    PSP_LOG("FATAL: " .. tostring(msg) .. string.format("  [lua %dKB, free %dKB, largest block %dKB, tex %dKB]", collectgarbage("count"), native.mem() / 1024, select(2, native.mem()) / 1024, (native.tex_mem and native.tex_mem() or 0) / 1024))
    local lines = {}
    for l in tostring(msg):gmatch("[^\n]+") do lines[#lines + 1] = l:gsub("\t", "  ") end
    local ok, font = pcall(love.graphics.newFont, 12)
    -- no font (low memory) or nothing to say: the debug-font screen of the host, which needs no memory
    if (not ok or not font or #lines == 0) and native.fatal then native.fatal(msg) end
    lines[#lines + 1] = ""
    lines[#lines + 1] = "Press any button to leave."
    for i = 1, 1800 do
        if native.home and native.home() then return "home" end
        if i > 60 and band(native.pad(), 0xF3F9) ~= 0 then break end   -- any button after 1 s (not HOLD/MS bits)
        love.graphics.clear(0.4, 0, 0, 1)
        love.graphics.setColor(1, 1, 1, 1)
        if ok then
            love.graphics.setFont(font)
            for k = 1, math.min(#lines, 20) do love.graphics.print(lines[k]:sub(1, 90), 4, 4 + (k - 1) * 12) end
        end
        love.graphics.present()
    end
    return "error"
end
-- The game stopped with an error: log it (before drawing anything), show it, leave (launcher or XMB).
local function crash(msg)
    msg = tostring(msg or "")
    if not msg:match("^[^\n]*%S") then msg = "Error (the game gave no message; details in lastrun.log)\n" .. msg end
    LR("error", msg)
    -- the host's debug-font screen needs no memory, font or GPU state (a LÖVE font under low memory can fail
    -- or stall); the LÖVE-drawn screen is only the fallback for an older host
    if native.fatal then native.fatal(msg) end
    local ok, how = pcall(crash_screen, msg)
    if not ok then
        LR("note", "error screen failed: " .. tostring(how))
        if native.fatal then native.fatal(msg) end
    end
    native.exit(how == "home" and "home" or "error")
end

-- love.update for one frame of real length dt (see the catchup flag). k updates of dt/k each when the frame was
-- longer than 1.5/60 s and the extra updates cost at most half the frame (no spiral on update-bound games).
-- profile=1: file I/O the game does (love.filesystem, io.open/read/write) is timed for event=hitch io=
if PSP_FLAGS.profile and native.prof_io and native.time then
    local clock, note = native.time, native.prof_io
    local function timed(f)
        return function(...)
            local t0 = clock()
            local a, b, c, d = f(...)
            note(clock() - t0)
            return a, b, c, d
        end
    end
    local fs = love.filesystem
    for _, k in ipairs({ "read", "write", "append", "getInfo", "load", "lines", "getDirectoryItems", "exists",
                         "isFile", "isDirectory", "newFile", "createDirectory", "remove" }) do
        if type(fs[k]) == "function" then fs[k] = timed(fs[k]) end
    end
    if io and io.open then io.open = timed(io.open) end
end
local MAX_DT, TICK = 0.1, 1 / 60
local upd_cost = 0
local sample_dump   -- engine flag sample: writes the sampling profile (set in the main loop)
local ups_sum, ups_n = 0, 0   -- updates per drawn frame (stats ups=); locals: strict-mode games forbid new globals
local function run_update(dt)
    local upd = love.update
    if not upd then return end
    local k = 1
    -- catch-up: one extra update when a frame took two ticks or more, only while two updates stay under 40% of the
    -- frame. When the game's update is itself what makes frames slow (Spectral Slash on a PSP: 15+ ms a call),
    -- more updates per frame only make the next frame slower still (60 -> 13 fps spiral with 3 updates): the game
    -- runs a little slow instead.
    if PSP_FLAGS.catchup and dt > TICK * 1.5 and upd_cost * 2 <= dt * 0.4 then k = 2 end
    ups_sum, ups_n = ups_sum + k, ups_n + 1
    local sub = dt / k
    if sub > MAX_DT then sub = MAX_DT end
    local clock = native.time
    for i = 1, k do
        local t0 = clock()
        upd(sub)
        local c = clock() - t0
        upd_cost = upd_cost * 0.8 + c * 0.2
        if love.update ~= upd then break end   -- the game swapped its update (a state change): one call is enough
    end
end

-- Standard LÖVE 11 main loop, used when the game does not define love.run.
local function default_run()
    STEP("love.load")
    if love.load then love.load(arg, arg) end
    STEP("love.load done")
    if native.milestone then native.milestone("game_loaded") end
    if love.timer then love.timer.step() end
    local dt = 0
    -- engine flag "profile": the frame split (events / update / draw / present / sleep) and every frame over 50 ms
    -- with its cause go to native_log.txt (native.prof_frame)
    if PSP_FLAGS.profile and native.prof_mark then
        local M, gcc = native.prof_mark, collectgarbage
        local kb_last = gcc("count")
        return function()
            M(0)
            local kb0 = gcc("count")
            if love.event then
                love.event.pump()
                for name, a, b, c, d, e, f in love.event.poll() do
                    if name == "quit" then if not love.quit or not love.quit() then return a or 0 end end
                    love.handlers[name](a, b, c, d, e, f)
                end
            end
            M(1)
            if love.timer then dt = love.timer.step() end
            run_update(dt)
            M(2)
            love.graphics.origin()
            love.graphics.clear(love.graphics.getBackgroundColor())
            if love.draw then love.draw() end
            M(3)
            love.graphics.present()
            M(4)
            if love.timer then love.timer.sleep(0.001) end
            M(5)
            local kb = gcc("count")
            -- a drop of the Lua heap within or since the last frame = a GC cycle ended (its atomic phase ran here)
            local drop = math.max(kb_last - kb0, 0) + math.max(kb0 - kb, 0)
            kb_last = kb
            native.prof_frame(drop, kb)
        end
    end
    return function()
        if love.event then
            love.event.pump()
            for name, a, b, c, d, e, f in love.event.poll() do
                if name == "quit" then if not love.quit or not love.quit() then return a or 0 end end
                love.handlers[name](a, b, c, d, e, f)
            end
        end
        if love.timer then dt = love.timer.step() end
        run_update(dt)
        love.graphics.origin()
        love.graphics.clear(love.graphics.getBackgroundColor())
        if love.draw then love.draw() end
        love.graphics.present()
        if love.timer then love.timer.sleep(0.001) end
    end
end

local conf_version, conf_window
local ok, err = xpcall(function()
    if PSP_BOOT_ERROR then error(PSP_BOOT_ERROR, 0) end
    -- LÖVE order: conf.lua (love.conf) first, then main.lua
    STEP("load game/conf.lua")
    local conf = loadfile("game/conf.lua")
    if conf then
        STEP("run game/conf.lua")
        conf()
        STEP("love.conf")
        if love.conf then
            local t = { window = {}, modules = {}, audio = {}, graphics = {}, version = "11.5", identity = nil }
            t.screen = t.window   -- LÖVE 0.8 conf.lua sets t.screen.width / height (the window table since 0.9)
            love.conf(t)
            conf_version = t.version
            LR("title", (PSP_CONFIG or {}).title or (t.window and t.window.title) or t.title or "")
            conf_window = t.window
        end
    end
    -- Virtual screen (love_psp.lua g._setVirtual): a game whose conf.lua asks for a fixed window larger than 480x272
    -- (resizable and fullscreen ones too, see below) is drawn at that size and scaled down to fit. psp_config.lua virtual_screen:
    -- false = never (a game with its own PSP fix), true = always (800x600, LÖVE's default, when conf.lua gives none).
    do
        local vs = (PSP_CONFIG or {}).virtual_screen
        local cw = conf_window or {}
        local w, h = tonumber(cw.width), tonumber(cw.height)
        -- fullscreen and resizable games that name a window size get that size too: on a desktop they would get the
        -- monitor's size or the window they asked for, and games that derive their scale from it (Disposable divides
        -- 1440x810 by 3; 1,000,000 shrimp floors 480/960 to a scale of 0) would see a corner or nothing at 480x272
        local auto = w and h and (w > 480 or h > 272)
        -- no size in conf.lua: LÖVE opens 800x600, and games lay out for it (Don't Get a Virus places its windows
        -- at random(100, getWidth() - w - 100)); a game that sets its own mode later gets that one (g._remode)
        if not (w or h) and conf_window and vs == nil then
            -- no size: LÖVE opens 800x600, or the desktop's resolution when fullscreen (1920x1080, the common one;
            -- Don't Get a Virus lays out for sys.w / 1920). Decided once main.lua has run: a game with love.resize
            -- adapts to any window (FNF Rewritten letterboxes its 1280x720 itself) and keeps the PSP's 480x272.
            PSP_DEFAULT_WINDOW = conf_window.fullscreen and { 1920, 1080 } or { 800, 600 }
        end
        if vs == true or (vs == nil and auto) then
            w, h = w or 800, h or 600
            if love.graphics._setVirtual(w, h) then
                local _, _, s = love.graphics._getVirtual()
                PSP_LOG(string.format("virtual screen %dx%d at %.3f", w, h, s)); LR("note", string.format("virtual screen %dx%d scale %.3f", w, h, s))
            end
        end
    end
    -- a game made for LÖVE 0.10 / 0.9 (conf.lua t.version, or psp_config.lua love_version from the app's check):
    -- 0-255 colours and the old APIs (extras.lua)
    if PSP_COMPAT then PSP_COMPAT((PSP_CONFIG or {}).love_version or conf_version) end
    -- load watchdog: a game still loading after 20 s (no first frame) gets its Lua traceback in lastrun.log, once,
    -- from a count hook (every 1M instructions; removed at the first frame). Finds a load that loops in Lua.
    if debug and debug.sethook and native.time then
        local t0, dumped = native.time(), false
        PSP_LOAD_HOOK = true
        debug.sethook(function()
            if not dumped and native.time() - t0 > 20 then
                dumped = true
                local tb = debug.traceback("load still running after 20 s", 2)
                LR("note", tb:sub(1, 1500)); pcall(PSP_LOG, tb)
            end
        end, "", 1000000)
    end
    STEP("load game/main.lua")
    local main, perr = loadfile("game/main.lua")
    if not main then
        -- PSPURP appends require("psp_shims_pspurp") to main.lua; after a top-level `return` (MoonScript output
        -- and others end with one) that line is a syntax error: load the game's own text, the shim runs below
        local f = io.open("game/main.lua", "rb")
        local src = f and f:read("*a"); if f then f:close() end
        local stripped = src and src:gsub("%s*require%(\"psp_shims_pspurp\"%)%s*$", "\n")
        if stripped and stripped ~= src then main = loadstring(stripped, "@game/main.lua") end
        if not main then error(perr, 0) end
    end
    PSP_LOG("conf ok; running main.lua"); STEP("run game/main.lua"); main(); PSP_LOG("main.lua ok; love.run=" .. tostring(love.run ~= nil))
    -- the general shim must run even when main.lua returned before its last line (an early top-level return)
    if not package.loaded["psp_shims_pspurp"] and love.filesystem.getInfo and love.filesystem.getInfo("psp_shims_pspurp.lua") then
        require("psp_shims_pspurp")
    end
    if PSP_DEFAULT_WINDOW and not love.resize and not love.graphics._getVirtual() then
        local w, h = PSP_DEFAULT_WINDOW[1], PSP_DEFAULT_WINDOW[2]
        if love.graphics._setVirtual(w, h) then
            local _, _, sc = love.graphics._getVirtual()
            PSP_LOG(string.format("virtual screen %dx%d at %.3f (LÖVE's default window)", w, h, sc))
            LR("note", string.format("virtual screen %dx%d scale %.3f (default window)", w, h, sc))
        end
    end
    STEP("main.lua done")
    local loop
    if love.run then
        loop = love.run()
        -- a LÖVE 0.10 love.run is the main loop itself: when it returns, the game has quit
        if type(loop) ~= "function" then local code = loop; loop = function() return code or 0 end end
    else
        loop = default_run()
    end
    PSP_LOG("love.run returned loop")
    STEP("main loop")
    if PSP_FLAGS.sample and debug and debug.sethook then
        local counts, getinfo, total = {}, debug.getinfo, 0
        debug.sethook(function()
            local info = getinfo(2, "S")
            if info then
                local k = info.short_src .. ":" .. (info.linedefined or 0)
                counts[k] = (counts[k] or 0) + 1; total = total + 1
            end
        end, "", 1000)
        sample_dump = function()
            local list = {}
            for k, v in pairs(counts) do list[#list + 1] = { k, v } end
            table.sort(list, function(a, b) return a[2] > b[2] end)
            PSP_LOG(string.format("sample: %d samples (1 per 1000 Lua instructions)", total))
            for i = 1, math.min(25, #list) do PSP_LOG(string.format("  %5.1f%% %s", 100 * list[i][2] / math.max(total, 1), list[i][1])) end
            counts, total = {}, 0
        end
    end
    local frames = 0
    local getTime = love.timer and love.timer.getTime or function() return 0 end
    local st0, stn, worst, tprev = getTime(), 0, 0, getTime()
    local stats_every = 10
    while true do
        if frames < 3 then STEP("frame " .. (frames + 1)) end
        local r = loop()
        frames = frames + 1
        if frames == 1 and native.milestone then native.milestone("first_frame") end
        if frames == 1 and PSP_LOAD_HOOK and debug and debug.sethook then
            if not PSP_FLAGS.sample then debug.sethook() end   -- the sampler (engine flag sample) replaced it already
            PSP_LOAD_HOOK = nil
        end
        if frames <= 3 then STEP("frame " .. frames .. " done") end
        -- lastrun.log stats every ~30 s: frames per second, worst frame, Lua heap, free memory
        local now = getTime()
        if now - tprev > worst then worst = now - tprev end
        tprev = now; stn = stn + 1
        if now - st0 >= stats_every and native.stats then
            stats_every = PSP_FLAGS.stats_5s and 5 or 30   -- the first window at 10 s (a short session still gets one), then every 30 s (stats_5s: 5 s, to measure one scene)
            -- profile=1: where the frame time went (native.prof_stats, averages per frame in ms; see engine.c)
            local prof = PSP_FLAGS.profile and native.prof_stats and (" " .. native.prof_stats()) or ""
            if sample_dump then sample_dump() end
            if ups_n > 0 then prof = prof .. string.format(" ups=%.2f", ups_sum / ups_n); ups_sum, ups_n = 0, 0 end
            native.stats(string.format("fps=%.1f worst_ms=%d lua_kb=%d free_kb=%d tex_kb=%d files=%d", stn / (now - st0), math.floor(worst * 1000),
                collectgarbage("count"), native.mem() / 1024, (native.tex_mem and native.tex_mem() or 0) / 1024, PSP_FLAGS.files_count and native.files and native.files() or -1) .. prof)
            st0, stn, worst = now, 0, 0
        end
        if frames == 3 then STEP("frame 3 done; boot trace off"); PSP_BOOT_DONE = true end
        if frames == 1 or frames % 300 == 0 then
            PSP_LOG(string.format("frame %d t=%.1f lua=%dKB free=%dKB tex=%dKB files=%d", frames, love.timer.getTime(), collectgarbage("count"), native.mem() / 1024, (native.tex_mem and native.tex_mem() or 0) / 1024, PSP_FLAGS.files_count and native.files and native.files() or -1))
        end
        if r then break end
        -- HOME -> "Quit game? Yes": leave like love.event.quit (love.quit may save; it cannot cancel)
        if native.home and native.home() then
            STEP("HOME quit")
            if love.quit then pcall(love.quit) end
            break
        end
    end
end, function(e) return debug.traceback(tostring(e), 2) end)
if not ok then pcall(STEP, "FATAL " .. tostring(err):sub(1, 400)); crash(err) end
-- back to the PSPURP launcher (PSP_RETURN) or the XMB; stops audio first. Reason quit, or home after HOME -> Yes.
pcall(STEP, "exit" .. (PSP_RETURN and (" -> " .. PSP_RETURN) or ""))
native.exit()
