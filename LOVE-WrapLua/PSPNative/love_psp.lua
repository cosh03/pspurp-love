-- LÖVE 11 backend for the native PSP engine (game-independent).
PSP_THREAD_COS = PSP_THREAD_COS or setmetatable({}, { __mode = "k" })
-- Config: global PSP_CONFIG (set by the host script, or psp_config.lua in the game folder = cwd), all optional:
--   identity (save name), title, os (love.system.getOS), font (default TTF path inside game/).
-- Sits on the C module `native` (GPU sprites, polygons, TTF text, pad, fs, zlib).
local N = native
-- the engine's own files are loaded with the real loadfile: a game may replace the global one (TrainPlanner's
-- lua_reload asks getInfo for every file loadfile loads, and psp_imgsizes.lua is not a game file)
local raw_loadfile = loadfile
PSP_CONFIG = PSP_CONFIG or (loadfile("psp_config.lua") or function() return {} end)()
local CFG = PSP_CONFIG
-- Garbage collector: the PSP has ~40 MB of Lua heap, so collect earlier than stock Lua (pause 200).
-- Config: gc_pause (default 130), gc_stepmul (default 300).
collectgarbage("setpause", CFG.gc_pause or 130); collectgarbage("setstepmul", CFG.gc_stepmul or 300)
-- Games written for desktop RAM stop the collector and step it by time (e.g. a 2 GB "ceiling"): on the PSP that
-- ends in "not enough memory". Ignore collectgarbage("stop") unless the config sets gc_allow_stop = true.
if not CFG.gc_allow_stop then
    local real_gc = collectgarbage
    function collectgarbage(opt, ...)
        if opt == "stop" then return 0 end
        return real_gc(opt, ...)
    end
end
local floor, sin, cos, sqrt, abs, max, min = math.floor, math.sin, math.cos, math.sqrt, math.abs, math.max, math.min
local unpack = unpack

local W, H = 480, 272          -- the screen the game sees: 480x272, or its own window size on a virtual screen
local SW, SH = 480, 272        -- the PSP's screen
local VIEW_S = nil             -- scale of the virtual screen, nil when off
local DEFAULT_FONT = (PSP_CONFIG or {}).font or "default.ttf"
local GAME, SAVE = "game/", "save/"

-- LÖVE objects are userdata: a game's deepcopy (DUD: for k, v in next, t do ... end; setmetatable(copy,
-- deepcopy(getmetatable(t)))) treats them as leaves. Ours are tables whose class has Class.__index = Class, so such a
-- deepcopy recursed through the class forever (DUD's Play: "stack overflow" in deepcopy). getmetatable(object) now
-- answers a small stand-in without cycles (its __index a function into the class), which a deepcopy copies in a
-- few steps and which still works as the copy's metatable. The wrapper itself reads the real metatable
-- (debug.getmetatable).
local getmetatable = debug and debug.getmetatable or getmetatable
PSP_RAW_GETMETATABLE = getmetatable
local LEAF_MM = { "__tostring", "__eq", "__lt", "__le", "__len", "__call", "__concat", "__unm", "__add", "__sub", "__mul", "__div", "__mod", "__pow", "__newindex" }
function PSP_LEAF_CLASS(C)
    local ci = rawget(C, "__index")
    local P = { __index = type(ci) == "function" and ci or function(_, k) return C[k] end }
    for _, m in ipairs(LEAF_MM) do P[m] = rawget(C, m) end
    rawset(C, "__metatable", P)
    return C
end

function PSP_LOG(msg)
    -- through the engine's log writer (one card writer at a time, nothing while asleep / below the memory floor)
    if native.log_print then native.log_print(tostring(msg)); return end
    local f, err = io.open("psp_log.txt", "a")
    if f then f:write(tostring(msg), "\n"); f:close()
    elseif native.lastrun then native.lastrun("log", "(psp_log.txt: " .. tostring(err) .. ") " .. tostring(msg)) end
end

love = { _version = "11.5", _psp = true }
function love.getVersion() return 11, 5, 0, "Mysterious Mysteries" end
-- LÖVE 11.x code runs here ("11.3", 11 or 11, 3, 0); deprecation warnings are never printed
function love.isVersionCompatible(v, ...)
    local major = type(v) == "string" and tonumber(v:match("^(%d+)")) or tonumber(v)
    return major == 11
end
do
local deprecation_output = true
function love.setDeprecationOutput(b) deprecation_output = b and true or false end
function love.hasDeprecationOutput() return deprecation_output end
end
local love = love

-- Honest capability table, same schema as LOVE-WrapLua's core/capabilities.lua (love._backend).
love._backend = {
    renderer  = "PSP native (GU)",
    tier      = 2,   -- partial: no shader yet (canvas: 2 render targets in VRAM)
    limits    = { pointsize = 1, texturesize = 512, multicanvas = 1, canvasmsaa = 0, potonly = false },   -- larger images are tiled
    supported = { clampzero = false, glsl3 = false, instancing = false, multicanvasformats = false, lighten = false,
                  fullnpot = false, pixelshaderhighp = false, shaderderivatives = false, canvas = true, shader = false },
    features  = { transform = true, quaddraw = true, polygonfill = true, primitives = true, scissor = true, blendmode = true,
                  rotation = true, scaling = true, tiling = true, fonts = "ttf", text = true },
    emulator  = "PPSSPP",
    rendersensitive = { blendmode = false, framebufferread = true, texturefilter = true, savepersistence = true },
    system    = { cores = 1, battery = false, vibrate = false, openurl = false, clipboard = "memory" },
    audio     = { voices = 24, seek = true, pitch = true, formats = "mp3" },   -- C mixer thread, see native/src/audio.c
    blend     = { native = true, modes = { alpha = true, add = true, multiply = true, subtract = true, screen = true } },
}

if PSP_STEP then PSP_STEP("love_psp: filesystem") end
-- ------------------------------------------------------------------ filesystem
local fs = {}
love.filesystem = fs
PSP_FSCOUNT = {}

local function exists(p) return N.stat(p) ~= nil end
-- A stat on the Memory Stick takes 20-40 ms on a PSP, and every newSource / newImage / getInfo resolved its path with
-- two of them (save folder, then game folder): Disposable's first jump of each kind spent ~85 ms there. The game
-- folder does not change while the game runs, so its answers are kept; the save folder's are kept until the game
-- writes, removes or makes something there (fs.write / append / remove / createDirectory clear them).
local game_seen, save_seen = {}, {}
local function cached_stat(cache, p)   -- kind, size, mtime (nil when absent), from the cache when known
    local v = cache[p]
    if v == nil then
        local kind, size, mtime = N.stat(p)
        v = kind and { kind, size, mtime } or false
        cache[p] = v
    end
    if v then return v[1], v[2], v[3] end
end
local function cached_exists(cache, p) return cached_stat(cache, p) ~= nil end
-- Existence without a stat. On the owner's card a stat or an open costs ~15 ms each (a FAT path walk), and
-- resolve() spent two per picture (save folder, then game folder): DUD's 600 pictures waited 17 s for them.
-- The game folder: the build manifest (manifest.lua, every folder's names; the app's card copy only replaces
-- listed files) answers for anything but sounds (those are converted to .mp3 and listed under their original
-- names, so they keep the stat). The save folder: one listing per folder, until the game writes there.
local manifest
do local f = loadfile("manifest.lua"); if f then manifest = f() end end
local manifest_low = {}   -- folder -> { lower-case name -> true }
local AUDIO_EXT = { ogg = true, wav = true, mp3 = true, flac = true, oga = true, pcm = true, mod = true, xm = true, it = true, s3m = true }
local function manifest_has(rel)   -- true / false from the manifest, nil when it cannot tell
    if not manifest then return nil end
    local ext = rel:match("%.([%w]+)$")
    if ext and AUDIO_EXT[ext:lower()] then return nil end
    if manifest[rel] then return true end   -- a folder
    local dir, name = rel:match("^(.*)/([^/]+)$")
    if not dir then dir, name = "", rel end
    local list = manifest[dir]
    if not list then return nil end
    local low = manifest_low[dir]
    if not low then low = {}; for _, n in ipairs(list) do low[n:lower()] = true end; manifest_low[dir] = low end
    return low[name:lower()] == true
end
local save_lists = {}   -- save sub-folder -> { lower-case name -> name } (false: no such folder)
local function save_list(dir)
    local l = save_lists[dir]
    if l == nil then
        local items = N.listdir and N.listdir(SAVE .. dir)
        l = false
        if items then l = {}; for _, n in ipairs(items) do l[n:lower()] = n end end
        save_lists[dir] = l
    end
    return l
end
local function save_has(rel)   -- false when the save folder's listing says it is absent, else nil (ask stat)
    local dir, name = rel:match("^(.*)/([^/]+)$")
    if not dir then dir, name = "", rel end
    local l = save_list(dir)
    if not l or not l[name:lower()] then return false end
    return nil
end
local function resolve(path)
    path = path:gsub("^%./", ""):gsub("/%./", "/"):gsub("//+", "/"):gsub("^/", "")
    if save_has(path) ~= false and cached_exists(save_seen, SAVE .. path) then return SAVE .. path end
    local m = manifest_has(path)
    if m then return GAME .. path end
    if m == nil and cached_exists(game_seen, GAME .. path) then return GAME .. path end
    -- a path that already names the game folder (what our require hands to loadfile, e.g. "game/Engine/x.lua";
    -- TrainPlanner's lua_reload asks getInfo(...).modtime for the files it loaded)
    if GAME ~= "" and path:sub(1, #GAME) == GAME then
        local m2 = manifest_has(path:sub(#GAME + 1))
        if m2 then return path end
        if m2 == nil and cached_exists(game_seen, path) then return path end
    end
    return nil
end
local function save_changed() save_seen = {}; save_lists = {} end
fs._saveChanged = save_changed   -- extras.lua File objects opened for writing
local function ensure_dirs(path)
    local dir = ""
    for part in path:gmatch("([^/]+)/") do
        dir = dir .. part .. "/"
        if not exists(SAVE .. dir) then N.mkdir(SAVE .. dir) end
    end
end
fs.getSaveDirectory = function() return SAVE end
fs.getSourceBaseDirectory = function() return "." end
fs.getWorkingDirectory = function() return "." end
fs.setIdentity = function() end
fs.getIdentity = function() return CFG.identity or "love" end
fs.isFused = function() return true end   -- a packaged game, like a fused .exe (no game path in arg)
-- Saves go through native.card_write (cardfile.c): one card writer at a time, nothing while the PSP sleeps or below
-- the memory floor (HW 2026-12-04: such writes lost the card's whole free space); then the data is kept in RAM and
-- written as soon as the card is allowed, and reads see it meanwhile (native.card_pending).
local CW, CP = N.card_write, N.card_pending
fs._cardWrite = CW
function fs.read(path, size)
    if CP then
        local d = CP(SAVE .. path)
        if d then if size then d = d:sub(1, size) end return d, #d end
    end
    local p = resolve(path)
    if not p then return nil, "Could not open file " .. tostring(path) end
    local f, err = io.open(p, "rb")
    if not f then return nil, "Could not open file " .. p .. " (" .. tostring(err) .. ", " .. (N.files and N.files() or -1) .. " files open)" end
    local data = size and f:read(size) or f:read("*a")
    f:close()
    return data, #data
end
function fs.write(path, data)
    save_changed()
    ensure_dirs(path)
    if CW then
        if type(data) ~= "string" then data = data:getString() end
        if CW(SAVE .. path, data, false) then return true end
        return false, "cannot write " .. path
    end
    local f = io.open(SAVE .. path, "wb"); if not f then return false, "cannot write " .. path end
    f:write(data); f:close(); return true
end
function fs.append(path, data)
    save_changed()
    ensure_dirs(path)
    if CW then
        if type(data) ~= "string" then data = data:getString() end
        if CW(SAVE .. path, data, true) then return true end
        return false, "cannot append " .. path
    end
    local f = io.open(SAVE .. path, "ab")
    if not f then f = io.open(SAVE .. path, "wb") end   -- the emulator host FS cannot append to a missing file
    if not f then return false, "cannot append " .. path end
    f:write(data); f:close(); return true
end
function fs.getInfo(path, filter)
    local p = resolve(path)
    if not p then return nil end
    local kind, size, mtime = cached_stat(p:sub(1, #SAVE) == SAVE and save_seen or game_seen, p)
    if not kind then kind = manifest and manifest[p:sub(#GAME + 1)] and "directory" or "file" end
    if filter and filter ~= kind then return nil end
    return { type = kind, size = size or 0, modtime = mtime or 0 }
end
function fs.createDirectory(path)
    save_changed()
    ensure_dirs(path .. "/")
    return true
end
function fs.remove(path)
    save_changed()
    local p = SAVE .. path
    return exists(p) and N.remove(p) or false
end
function fs.getDirectoryItems(path)
    local seen, out = {}, {}
    path = path:gsub("/$", "")
    -- the game dir comes from the build manifest (correct file-name case), the save dir from the device
    local mlist = manifest and manifest[path]
    if mlist then for _, n in ipairs(mlist) do seen[n] = true; out[#out + 1] = n end
    elseif not manifest then
        local list = N.listdir(GAME .. path)
        if list then for _, n in ipairs(list) do seen[n] = true; out[#out + 1] = n end end
    end
    local list = save_list(path)   -- cached until the game writes to its save folder
    if list then
        for _, n in pairs(list) do if not seen[n] then seen[n] = true; out[#out + 1] = n end end
    end
    table.sort(out)
    return out
end
function fs.load(path)
    local p = resolve(path)
    if not p then return nil, "Could not open file " .. tostring(path) end
    return loadfile(p)
end
-- like LÖVE: one string per line without its "\n" / "\r\n", and no extra empty line after the last newline
function fs.lines(path)
    local data = fs.read(path) or ""
    local pos, n = 1, #data
    return function()
        if pos > n then return nil end
        local e = data:find("\n", pos, true)
        local line
        if e then line = data:sub(pos, e - 1); pos = e + 1 else line = data:sub(pos); pos = n + 1 end
        if line:sub(-1) == "\r" then line = line:sub(1, -2) end
        return line
    end
end
fs.mount = function() return true end
fs.unmount = function() return true end
for _, name in ipairs({ "read", "write", "append", "getInfo", "createDirectory", "remove", "getDirectoryItems", "load" }) do
    local orig = fs[name]
    fs[name] = function(a, ...)
        local k = name .. ":" .. tostring(a)
        PSP_FSCOUNT[k] = (PSP_FSCOUNT[k] or 0) + 1
        return orig(a, ...)
    end
end

if PSP_STEP then PSP_STEP("love_psp: timer") end
-- ----------------------------------------------------------------------- timer
local timer = {}
love.timer = timer
do
    local t0 = N.time()
    local last, delta, avg, frames, fpst, fps = t0, 0, 0, 0, t0, 0
    function timer.getTime() return N.time() - t0 end
    function timer.step()
        local n = N.time(); delta = n - last; last = n
        avg = avg * 0.9 + delta * 0.1
        frames = frames + 1
        if n - fpst >= 1 then fps = frames; frames = 0; fpst = n end
        return delta
    end
    function timer.getDelta() return delta end
    function timer.getAverageDelta() return avg end
    function timer.getFPS() return fps end
    -- inside a love.thread coroutine, sleeping hands control back to the main loop (threads are cooperative)
function timer.sleep(s)
    local co = coroutine.running()
    if co and PSP_THREAD_COS[co] then coroutine.yield() else N.sleep(s) end
end
end

if PSP_STEP then PSP_STEP("love_psp: system") end
-- ----------------------------------------------------------------------- system
love.system = {
    getOS = function() return CFG.os or "PSP" end,
    getProcessorCount = function() return 1 end,
    openURL = function() return false end,
    getClipboardText = function() return "" end,
    setClipboardText = function() end,
    getPowerInfo = function() return "unknown", nil, nil end,
}
love.arg = { parseGameArguments = function() return {} end }
love.data = {
    compress = function(_, _, data) return N.deflate(data) end,
    decompress = function(_, _, data) return N.inflate(data) end,
}

if PSP_STEP then PSP_STEP("love_psp: window/mouse/touch/keyboard stubs") end
-- ----------------------------------------------------------------------- window/mouse/touch/keyboard stubs
love.window = {
    getMode = function() return W, H, { fullscreen = true, vsync = 1, resizable = false, display = 1, msaa = 0, minwidth = W, minheight = H, borderless = false, centered = true } end,
    -- the size a game asked for is kept (love.window._asked = {w, h}): the app's shim answers with love.resize(480, 272)
    -- on a virtual screen: see g._remode
    updateMode = function(w, h) if type(w) == "number" and type(h) == "number" then love.window._asked = { w, h }; love.graphics._remode(w, h) end return true end,
    setMode = function(w, h) if type(w) == "number" and type(h) == "number" then love.window._asked = { w, h }; love.graphics._remode(w, h) end return true end,
    getDesktopDimensions = function() return W, H end,
    getFullscreenModes = function() return { { width = W, height = H } } end,
    getDisplayCount = function() return 1 end,
    toPixels = function(...) return ... end, fromPixels = function(...) return ... end,
    getDPIScale = function() return 1 end, getPixelScale = function() return 1 end,
    isOpen = function() return true end, getTitle = function() return CFG.title or "LOVE" end, setTitle = function() end,
    showMessageBox = function() return true end, setFullscreen = function() return true end,
    getFullscreen = function() return true end, setVSync = function() end, getVSync = function() return 1 end,
    hasFocus = function() return true end, getSafeArea = function() return 0, 0, W, H end,
    isVisible = function() return true end, setIcon = function() return true end,
}
local noop = function() end
love.mouse = {
    setVisible = noop, isVisible = function() return false end, setGrabbed = noop, isGrabbed = function() return false end,
    setRelativeMode = noop, getRelativeMode = function() return false end,
    getPosition = function() return 0, 0 end, getX = function() return 0 end, getY = function() return 0 end,
    isDown = function() return false end, setPosition = noop, newCursor = function() return {} end, setCursor = noop,
}
love.touch = { getTouches = function() return {} end, getPosition = function() return 0, 0 end }
love.keyboard = {
    isDown = function() return false end, isScancodeDown = function() return false end, setKeyRepeat = noop,
    hasKeyRepeat = function() return false end, setTextInput = noop, hasTextInput = function() return false end,
    hasKeyboard = function() return false end,
}

if PSP_STEP then PSP_STEP("love_psp: graphics") end
-- ----------------------------------------------------------------------- graphics
local g = {}
love.graphics = g
local bg = { 0, 0, 0, 1 }
local linew = 1
local default_linear = false
local blend_mode = "alpha"
local cur_font
local scissor_rect

local Image = {}; Image.__index = Image; PSP_LEAF_CLASS(Image)
local Quad = {}; Quad.__index = Quad; PSP_LEAF_CLASS(Quad)
local Font = {}; Font.__index = Font; PSP_LEAF_CLASS(Font)
local Text = {}; Text.__index = Text; PSP_LEAF_CLASS(Text)
local Stub = {}; Stub.__index = Stub; PSP_LEAF_CLASS(Stub)

-- Virtual screen: a game made for a fixed window larger than the PSP's (conf.lua t.window 800x600, not resizable)
-- sees that size from getWidth/getDimensions/getMode, and the engine scales everything drawn to the screen by one
-- uniform factor (480x272 fit, centred, black bars). Canvases keep their own pixels. Turned on by boot.lua from conf.lua;
-- psp_config.lua virtual_screen = false turns it off for a game, = true forces it (800x600 when conf.lua gives no size).
function g._setVirtual(w, h)
    if not w or (w <= SW and h <= SH) then
        local was = VIEW_S
        VIEW_S = nil; W, H = SW, SH; N.view()
        if was and g._reraster then g._reraster() end
        if g._viewChanged then g._viewChanged() end
        return false
    end
    local s = math.min(SW / w, SH / h)
    local rw, rh = math.floor(w * s + 0.5), math.floor(h * s + 0.5)
    local ox, oy = math.floor((SW - rw) / 2), math.floor((SH - rh) / 2)
    local was = VIEW_S
    VIEW_S = s; W, H = w, h
    N.view(s, ox, oy, ox, oy, rw, rh)
    if was ~= s and g._reraster then g._reraster() end
    if g._viewChanged then g._viewChanged() end
    return true
end

-- View modes (Select+L cycles, a 2 s note in the corner, kept per game in psp_view.txt): how the game's picture is
-- scaled to the PSP's screen. See view_mode in native/src/engine.c.
--   Nearest (fill)  the game's own resolution scaled to fill, nearest neighbour (the default: as fast as the old
--                   per-game fixes, pixel art stays hard-edged)
--   Sharp (fill)    the same, linear filtering where a fraction scale would double rows unevenly
--   Pixel-perfect   a whole-number scale of the main canvas (or of the virtual screen), centred
--   Full-res        canvases and text rasterised at their final size: crispest text, more GPU and glyph work
local VIEW_NAMES = { "Nearest (fill)", "Sharp (fill)", "Pixel-perfect", "Full-res (crisp text)" }
local view_mode, view_note_until, view_pp = 0, 0, nil   -- view_pp: the scale Pixel-perfect applied
do
    local f = io.open("psp_view.txt", "r")
    if f then
        local m = tonumber((f:read("*l") or ""):match("mode=(%d)"))
        f:close()
        if m and m >= 0 and m <= 3 then view_mode = m end
    end
end
if N.view_mode then N.view_mode(view_mode) end
local function base_view()   -- the game's own view: scale, width, height (1, 480, 272 without a virtual screen)
    return VIEW_S or 1, W, H
end
local function set_scale(s)
    local _, w, h = base_view()
    local rw, rh = math.floor(w * s + 0.5), math.floor(h * s + 0.5)
    local ox, oy = math.floor((SW - rw) / 2), math.floor((SH - rh) / 2)
    N.view(s, ox, oy, math.max(ox, 0), math.max(oy, 0), math.min(rw, SW), math.min(rh, SH))
end
local function restore_view()
    view_pp = nil
    if VIEW_S then set_scale(VIEW_S) else N.view() end
end
-- Pixel-perfect: the main canvas (the one covering most of the screen) at a whole-number scale, or, without one, the
-- virtual screen at 1/n; checked every 30 frames, so a game that changes canvases settles again
local pp_tick = 0
local function pixel_perfect_step()
    pp_tick = pp_tick + 1
    if pp_tick % 30 ~= 1 then return end
    local s0 = base_view()
    local cur = view_pp or s0
    local m = N.dominant_mag and N.dominant_mag() or 0
    local bm = m > 0 and m * s0 / cur or s0              -- what the main canvas's scale is under the game's own view
    local t = bm >= 1 and math.floor(bm + 1e-3) or 1 / math.ceil(1 / bm - 1e-3)
    local s = s0 * t / bm
    if math.abs(s - cur) > 1e-3 then view_pp = s; set_scale(s) end
end
function g._viewChanged() if view_mode == 2 then view_pp = nil; pp_tick = 0 end end
function g._cycleView()
    view_mode = (view_mode + 1) % 4
    if N.view_mode then N.view_mode(view_mode) end
    if view_mode == 2 then pp_tick = 0 elseif view_pp then restore_view() end
    if g._reraster then g._reraster() end
    view_note_until = (N.time and N.time() or 0) + 2
    local f = io.open("psp_view.txt", "w")   -- written only when the choice changes
    if f then f:write("mode=", view_mode, "\n"); f:close() end
    PSP_LOG("view mode: " .. VIEW_NAMES[view_mode + 1])
end
local view_font
local function draw_view_note()
    if view_mode == 2 then pixel_perfect_step() end
    if view_note_until == 0 or not N.time or N.time() > view_note_until then return end
    if not view_font then
        local ok, f = pcall(g.newFont, 12)
        view_font = ok and f or false
    end
    if not view_font then return end
    local s0 = base_view()
    local scale = view_pp or s0
    local m = N.dominant_mag and N.dominant_mag() or 0
    local fill = m > 0 and m or scale
    local text = string.format("Screen: %s  %.2fx", VIEW_NAMES[view_mode + 1], fill)
    -- a game drawn at the PSP's own size (no virtual screen, no scaled canvas): the modes all look the same
    if not VIEW_S and (m == 0 or math.abs(m - 1) < 0.02) then text = "Screen: native 480x272 (no scaling)" end
    N.canvas_set(nil); N.view(); N.origin(); N.scissor(); N.blend(0)
    local w = N.font_width(view_font._f, text)
    N.set_color(0, 0, 0, 0.7); N.fill_rect(4, 4, w + 12, 20)
    N.set_color(1, 1, 1, 1); N.font_draw(view_font._f, text, 10, 7)
    if view_pp then set_scale(view_pp) elseif VIEW_S then set_scale(VIEW_S) end
end
g._drawViewNote = draw_view_note
function g._getVirtual() if VIEW_S then return W, H, VIEW_S end end
function g._viewScale() return view_pp or VIEW_S or 1 end   -- screen pixels per game pixel (the virtual mouse)
-- setMode / updateMode on a virtual screen: a game with love.resize adapts to whatever window it gets (resolution
-- libraries such as push.lua), so it gets the real 480x272 screen and the app's shim sends love.resize(480, 272);
-- a game without love.resize keeps a virtual screen of the new size.
-- A game with no conf.lua window size (LÖVE's 800x600 default) that sets a bigger fixed window from love.load
-- (setMode(1280, 576)) gets the virtual screen too, so it is not cut off on the right; psp_config.lua
-- virtual_screen = false keeps the plain 480x272 screen.
function g._remode(w, h)
    if not VIEW_S then
        if CFG.virtual_screen ~= false and not love.resize and (w > SW or h > SH) and g._setVirtual(w, h) then
            PSP_LOG(string.format("setMode %dx%d: virtual screen at %.3f", w, h, VIEW_S))
            if native.lastrun then native.lastrun("note", string.format("virtual screen %dx%d scale %.3f (setMode)", w, h, VIEW_S)) end
        end
        return
    end
    if love.resize then
        g._setVirtual(nil)
        PSP_LOG(string.format("setMode %dx%d with love.resize: virtual screen off", w, h))
    else g._setVirtual(w, h) end
end
function g.getWidth() return W end
function g.getHeight() return H end
function g.getDimensions() return W, H end
g.getPixelWidth = g.getWidth; g.getPixelHeight = g.getHeight; g.getPixelDimensions = g.getDimensions
function g.getDPIScale() return 1 end
function g.isActive() return true end
function g.isCreated() return true end
function g.isGammaCorrect() return false end
function g.getSystemLimits() return love._backend.limits end
function g.getRendererInfo() return "PSP", "GE", "Sony", "1.0" end
function g.getSupported() return love._backend.supported end
function g.setDefaultFilter(min, mag) default_linear = (min == "linear" or mag == "linear") end
function g.getDefaultFilter() return default_linear and "linear" or "nearest", default_linear and "linear" or "nearest" end
function g.setLineStyle() end
function g.setLineJoin() end
function g.setLineWidth(w) linew = w; if N.line_width then N.line_width(w) end end
function g.getLineWidth() return linew end
function g.setPointSize() end
function g.setColorMask() end
function g.setDepthMode() end
function g.setWireframe() end
function g.setMeshCullMode() end

local function readcolor(a, b, c, d)
    if type(a) == "table" then return a[1], a[2], a[3], a[4] or 1 end
    return a, b, c, d or 1
end
g.setColor, g.getColor = N.set_color, N.get_color
function g.setBackgroundColor(a, b, c, d) bg[1], bg[2], bg[3], bg[4] = readcolor(a, b, c, d) end
function g.getBackgroundColor() return bg[1], bg[2], bg[3], bg[4] end
-- cleartint.flag next to the EBOOT: every clear is pulled halfway to magenta, so a hardware run shows the clears
-- really happen (and cover the whole screen).
local clear_tint = loadfile("cleartint.flag") ~= nil
function g.clear(a, b, c, d)
    local r, gg, bb, aa
    if a == nil or a == false then r, gg, bb, aa = bg[1], bg[2], bg[3], bg[4]
    else r, gg, bb, aa = readcolor(a, b, c, d) end
    if clear_tint then r, gg, bb = (r + 1) / 2, gg / 2, (bb + 1) / 2 end
    N.clear(r, gg, bb, aa)
end
function g.setBlendMode(mode)
    blend_mode = mode
    -- subtract and screen in the GE too (DUD draws its whole scene subtracted at an offset as a drop shadow: as
    -- alpha it was a second, light copy of everything)
    N.blend(mode == "add" and 1 or mode == "multiply" and 2 or mode == "subtract" and 3 or mode == "screen" and 4 or 0)
end
function g.getBlendMode() return blend_mode, "alphamultiply" end
function g.setScissor(x, y, w, h)
    if x == nil then scissor_rect = nil; N.scissor(); return end
    scissor_rect = { x, y, w, h }; N.scissor(x, y, w, h)
end
function g.getScissor() if scissor_rect then return unpack(scissor_rect) end end

-- transforms live in C (matrix stack)
g.push, g.pop, g.origin, g.translate, g.scale, g.rotate = N.push, N.pop, N.origin, N.translate, N.scale, N.rotate
g.shear = N.shear
function g.transformPoint(x, y)
    local a, b, c, d, e, f = N.get_matrix()
    return a * x + c * y + e, b * x + d * y + f
end
function g.inverseTransformPoint(x, y)
    local a, b, c, d, e, f = N.get_matrix()
    local det = a * d - b * c
    if det == 0 then return x, y end
    x, y = x - e, y - f
    return (d * x - c * y) / det, (a * y - b * x) / det
end
-- A love.math Transform keeps a column-major 3x3 in `_m`: columns (1,2), (4,5) and the translation (7,8).
function g.applyTransform(t)
    local m = t and t._m
    if m then N.mul_matrix(m[1], m[2], m[4], m[5], m[7], m[8]) end
end
function g.replaceTransform(t)
    local m = t and t._m
    if m then N.set_matrix(m[1], m[2], m[4], m[5], m[7], m[8]) end
end
-- LÖVE's reset: the current transform back to the origin (the stack itself stays, so a push ... reset() ... pop()
-- still pops), colour white, no canvas, no scissor, alpha blending, line width 1
function g.reset()
    N.origin(); g.setColor(1, 1, 1, 1)
    if g.setCanvas then g.setCanvas() end
    g.setBlendMode("alpha"); g.setScissor(); linew = 1; if N.line_width then N.line_width(1) end
end

-- images
local ImageData = {}; ImageData.__index = ImageData; PSP_LEAF_CLASS(ImageData)
-- Path-keyed image cache. Some games create an Image every time something happens (a jump, a hit): decoding the PNG
-- from the Memory Stick each time stutters. A path loaded again shares the texture of an Image still alive (weak
-- table) or of one of the last few loaded (kept for a while, at most IMAGE_KEEP_PIXELS in all). Textures cannot be
-- changed after creation here (ImageData edits make a new texture), so sharing is invisible to the game; the one
-- per-Image state, the filter, is applied at draw time for shared textures (_sf).
local image_cache = setmetatable({}, { __mode = "v" })
local present_n, draws_n   -- frames presented (set below, with the frame log)
local atlas_for, new_atlas_image, AtlasImage   -- sprite atlases cut into frame pages (defined below)
local quad_seq, quad_by_seq   -- quads in the order made (g.newQuad, below)
local warm_frame, warm_count, warm_done, warm_dirs = -1, 0, {}, {}
local WARM_FILE_MAX, WARM_PIXELS = 64 * 1024, 256 * 1024   -- per folder
-- at the end of a loading frame: the other small pictures of the folders it loaded from, into the image cache
-- Bounded: at most WARM_MS of loading per frame (the rest waits for the next frame) and only while the heap has
-- WARM_ROOM to spare. Unbounded, DUD's Play (a burst over a dozen folders, ~15 ms a file open on a PSP card)
-- spent 10 s in one frame, then 15 s more until the heap ran out.
local WARM_MS, WARM_ROOM = 0.06, 12 * 1024 * 1024
local warm_queue, warm_px = {}, {}   -- { rel path, folder } still to warm; pixels warmed per folder
local function warm_folders()
    local dirs = warm_dirs; warm_dirs = {}
    for _, dir in ipairs(dirs) do
        -- the sizes of the folder's files in one directory read (a stat per file is ~15 ms on a card); only the
        -- small pictures are warmed (a background the game never asked for is not decoded behind its back)
        local sizes = N.dir_sizes and N.dir_sizes(GAME .. dir)
        local ok, items = pcall(love.filesystem.getDirectoryItems, dir)
        for _, name in ipairs(ok and items or {}) do
            local low = name:lower()
            if low:match("%.png$") or low:match("%.jpe?g$") then
                local size = sizes and sizes[name]
                if (not sizes and not N.dir_sizes) or (size and size >= 0 and size <= WARM_FILE_MAX) then warm_queue[#warm_queue + 1] = { dir .. "/" .. name, dir } end
            end
        end
    end
    local t0, clock = N.time(), N.time
    local px_by_dir = warm_px
    while warm_queue[1] do
        if clock() - t0 > WARM_MS or (N.heap_free and N.heap_free() < WARM_ROOM) then
            if N.heap_free and N.heap_free() < WARM_ROOM then warm_queue = {} end   -- no room: stop warming
            return
        end
        local e = table.remove(warm_queue, 1)
        local px = px_by_dir[e[2]] or 0
        if px < WARM_PIXELS then   -- per folder: backgrounds in one folder do not crowd out another folder's sprites
            local ok2, img = pcall(love.graphics.newImage, e[1])   -- a cache hit when already loaded
            if ok2 and img and img.w then px_by_dir[e[2]] = px + img.w * img.h end
        end
    end
end
local IMAGE_KEEP_PIXELS = 1024 * 1024   -- recently used images kept decoded after the game drops them (was 512K)
local kept, kept_px = {}, 0
local function image_keep(p, img)
    for i = #kept, 1, -1 do if kept[i][1] == p then kept_px = kept_px - kept[i][3]; table.remove(kept, i) end end
    local px = img.w * img.h
    if px > IMAGE_KEEP_PIXELS / 2 then return end   -- large images (backgrounds) are loaded once anyway
    kept[#kept + 1] = { p, img, px }
    kept_px = kept_px + px
    while kept_px > IMAGE_KEEP_PIXELS or #kept > 128 do kept_px = kept_px - kept[1][3]; table.remove(kept, 1) end
end
-- Images the app stored smaller at import (bigger than they can ever appear on the PSP) keep their original size for
-- the game: psp_imgsizes.lua next to the game maps "game/<path>" -> { width, height }, and the engine draws the
-- stored pixels at that size (getWidth, quads and draws behave as with the original file).
local imgsizes
local function orig_size(p)
    if imgsizes == nil then
        local f = raw_loadfile("psp_imgsizes.lua")
        local ok, t = pcall(function() return f and f() end)
        imgsizes = ok and type(t) == "table" and t or false
    end
    return imgsizes and imgsizes[p] or nil
end
function g.newImage(path)
    if type(path) == "table" and getmetatable(path) == ImageData then  -- from love.image.newImageData (shares the texture)
        local d = path
        local tex = d._tex
        if not tex and not d._rg then d:_materialize() end
        if d._rg then
            tex = d:_upload()
            if not tex then error("Could not create the texture (out of memory)", 2) end
        end
        N.tex_filter(tex, default_linear)
        return setmetatable({ _tex = tex, w = d.w, h = d.h, linear = default_linear }, Image)
    end
    if type(path) ~= "string" then error("Could not open file " .. tostring(path), 2) end
    local p = resolve(path)
    if not p then
        -- not found, or the Memory Stick refused the query (no free handles): collect garbage (closes files and
        -- frees textures the game dropped) and look again before giving up
        collectgarbage("collect")
        p = resolve(path)
        if not p then
            local _, e = N.stat(GAME .. path:gsub("^/", ""))
            error(("Could not open file %s (stat errno %s, %d files open)"):format(path, tostring(e), N.files and N.files() or -1), 2)
        end
    end
    local ae = atlas_for(p)
    if ae then return new_atlas_image(p, ae, ae.ow and { ae.ow, ae.oh } or orig_size(p)) end
    local hit = PSP_FLAGS and PSP_FLAGS.image_cache and image_cache[p]
    if hit and hit._tex then   -- Images are immutable: a path loaded again shares the texture (no decode)
        hit._sf = true
        image_keep(p, hit)
        return setmetatable({ _tex = hit._tex, w = hit.w, h = hit.h, linear = default_linear, _sf = true }, Image)
    end
    local o = orig_size(p)
    local t0 = N.time and N.time()
    local tex, w, h = N.image_load(p, o and o[1], o and o[2])
    if not tex then
        collectgarbage("collect")
        tex, w, h = N.image_load(p, o and o[1], o and o[2])
    end
    -- a picture loaded while the game runs (after its first frames) holds up a frame: name it in lastrun.log
    if t0 and (present_n or 0) > 3 and N.event then
        N.event(string.format("image_load path=%s ms=%d", p, math.floor((N.time() - t0) * 1000 + 0.5)))
        -- a burst of loads in one frame is a level loading: its folders' other small pictures are loaded at the
        -- end of that frame too (warm_folders), so the ones the game makes on first use later (Disposable's lash
        -- and explosion sprites at the first attack: 130 ms in PPSSPP, ~500 ms on a PSP) are already decoded
        if warm_frame ~= present_n then warm_frame, warm_count = present_n, 0 end
        warm_count = warm_count + 1
        local dir = p:match("^game/(.*)/[^/]+$")
        if warm_count >= 3 and dir and not warm_done[dir] then warm_done[dir] = true; warm_dirs[#warm_dirs + 1] = dir end
    end
    if not tex then error("Could not load image " .. p .. ": " .. tostring(w), 2) end
    N.tex_filter(tex, default_linear)
    local img = setmetatable({ _tex = tex, w = w, h = h, linear = default_linear }, Image)
    if PSP_FLAGS and PSP_FLAGS.image_cache then image_cache[p] = img; image_keep(p, img) end
    return img
end
function ImageData:getWidth() return self.w end
function ImageData:getHeight() return self.h end
function ImageData:getDimensions() return self.w, self.h end
local function inRange(d, x, y, level)
    if type(x) ~= "number" or type(y) ~= "number" or x < 0 or y < 0 or x >= d.w or y >= d.h then
        error(("Attempt to get out-of-range pixel (%s, %s)"):format(tostring(x), tostring(y)), level + 1)
    end
end
-- CPU pixels live as two numbers per pixel (r + g*256, b + a*256), which stay exact in single precision floats.
local function materialize(d)
    if d._rg then return end
    local rg, ba, n = {}, {}, d.w * d.h
    if d._tex then
        local i = 1
        for y = 0, d.h - 1 do
            for x = 0, d.w - 1 do
                local r, gr, b, a = N.tex_pixel(d._tex, x, y)
                rg[i], ba[i] = r + gr * 256, b + a * 256; i = i + 1
            end
        end
    else
        for i = 1, n do rg[i], ba[i] = 0, 0 end
    end
    d._rg, d._ba, d._tex = rg, ba, nil
end
ImageData._materialize = materialize
function ImageData:getPixel(x, y)
    inRange(self, x, y, 2)
    if self._rg then
        local i = y * self.w + x + 1
        local rg, ba = self._rg[i], self._ba[i]
        return (rg % 256) / 255, math.floor(rg / 256) / 255, (ba % 256) / 255, math.floor(ba / 256) / 255
    end
    if not self._tex then return 0, 0, 0, 0 end
    local r, gr, b, a = N.tex_pixel(self._tex, x, y)
    return r / 255, gr / 255, b / 255, a / 255
end
local function to255(v) v = (tonumber(v) or 0) * 255 + 0.5; return v < 0 and 0 or v > 255 and 255 or math.floor(v) end
function ImageData:setPixel(x, y, r, gr, b, a)
    inRange(self, x, y, 2)
    if type(r) == "table" then r, gr, b, a = r[1], r[2], r[3], r[4] end
    materialize(self)
    local i = y * self.w + x + 1
    self._rg[i] = to255(r) + to255(gr) * 256
    self._ba[i] = to255(b) + to255(a == nil and 1 or a) * 256
end
function ImageData:mapPixel(fn, sx, sy, sw, sh)
    sx, sy = sx or 0, sy or 0; sw, sh = sw or self.w - sx, sh or self.h - sy
    for y = sy, sy + sh - 1 do
        for x = sx, sx + sw - 1 do
            local r, gr, b, a = fn(x, y, self:getPixel(x, y))
            self:setPixel(x, y, r, gr, b, a)
        end
    end
end
function ImageData:clone()
    materialize(self)
    local rg, ba = {}, {}
    for i = 1, self.w * self.h do rg[i], ba[i] = self._rg[i], self._ba[i] end
    return setmetatable({ w = self.w, h = self.h, _rg = rg, _ba = ba }, ImageData)
end
function ImageData:paste(src, dx, dy, sx, sy, sw, sh)
    materialize(self); materialize(src)
    sx, sy = sx or 0, sy or 0; sw, sh = sw or src.w - sx, sh or src.h - sy
    for y = 0, sh - 1 do
        local ty, fy = dy + y, sy + y
        if ty >= 0 and ty < self.h and fy >= 0 and fy < src.h then
            for x = 0, sw - 1 do
                local tx, fx = dx + x, sx + x
                if tx >= 0 and tx < self.w and fx >= 0 and fx < src.w then
                    local to, from = ty * self.w + tx + 1, fy * src.w + fx + 1
                    self._rg[to], self._ba[to] = src._rg[from], src._ba[from]
                end
            end
        end
    end
end
function ImageData:getFormat() return "rgba8" end
function ImageData:getString()
    materialize(self)
    local rg, ba, parts, n = self._rg, self._ba, {}, self.w * self.h
    -- unpack and string.char take at most about 8000 values per call (LUAI_MAXCSTACK), so 1024 pixels at a time
    local char, floor = string.char, math.floor
    for from = 1, n, 1024 do
        local bytes, k = {}, 0
        for i = from, math.min(n, from + 1023) do
            local p, q = rg[i], ba[i]
            bytes[k + 1], bytes[k + 2], bytes[k + 3], bytes[k + 4] = p % 256, floor(p / 256), q % 256, floor(q / 256)
            k = k + 4
        end
        parts[#parts + 1] = char(unpack(bytes, 1, k))
    end
    return table.concat(parts)
end
function ImageData:_upload()
    return (N.image_from_rgba(self.w, self.h, self:getString()))
end
function ImageData._fromRGBA(w, h, str)
    local rg, ba, byte = {}, {}, string.byte
    if #str < w * h * 4 then str = str .. string.rep("\0", w * h * 4 - #str) end
    for i = 1, w * h do
        local r, gr, b, a = byte(str, i * 4 - 3, i * 4)
        rg[i], ba[i] = r + gr * 256, b + a * 256
    end
    return setmetatable({ w = w, h = h, _rg = rg, _ba = ba }, ImageData)
end
-- In the engine: the pixels as one C block of 4 bytes a pixel (native.pix_*), not two Lua numbers a pixel (~8x less
-- memory: Whalelord's ImageData work ran the PSP out of memory). _rg stays the "has CPU pixels" mark for callers.
if N.pix_new then
    local pnew, pget, pset, pmap, pstr, pclone, ppaste = N.pix_new, N.pix_get, N.pix_set, N.pix_map, N.pix_string, N.pix_clone, N.pix_paste
    materialize = function(d)
        if d._rg then return end
        d._rg = pnew(d.w, d.h, d._tex)
        d._tex = nil
    end
    ImageData._materialize = materialize
    function ImageData:getPixel(x, y)
        if self._rg then return pget(self._rg, x, y) end
        inRange(self, x, y, 2)
        if not self._tex then return 0, 0, 0, 0 end
        local r, gr, b, a = N.tex_pixel(self._tex, x, y)
        return r / 255, gr / 255, b / 255, a / 255
    end
    function ImageData:setPixel(x, y, r, gr, b, a)
        if type(r) == "table" then r, gr, b, a = r[1], r[2], r[3], r[4] end
        materialize(self)
        pset(self._rg, x, y, r, gr, b, a)
    end
    function ImageData:mapPixel(fn, sx, sy, sw, sh) materialize(self); pmap(self._rg, fn, sx, sy, sw, sh) end
    function ImageData:clone() materialize(self); return setmetatable({ w = self.w, h = self.h, _rg = pclone(self._rg) }, ImageData) end
    function ImageData:paste(src, dx, dy, sx, sy, sw, sh) materialize(self); materialize(src); ppaste(self._rg, src._rg, dx, dy, sx, sy, sw, sh) end
    function ImageData:getString() materialize(self); return pstr(self._rg) end
    function ImageData._fromRGBA(w, h, str) return setmetatable({ w = w, h = h, _rg = pnew(w, h, str) }, ImageData) end
end
function ImageData:encode(format, filename)
    if format ~= "png" then error("Unsupported image format: " .. tostring(format) .. " (png only)", 2) end
    local png = N.png_encode(self.w, self.h, self:getString())
    if not png then error("Could not encode the image", 2) end
    if filename then love.filesystem.write(filename, png) end
    return love.filesystem.newFileData(png, filename or "image.png")
end
function ImageData:release() return true end            -- an unmodified file ImageData shares its texture with the Image
function ImageData:type() return "ImageData" end
function ImageData:typeOf(t) return t == "ImageData" or t == "Data" or t == "Object" end
g._ImageData = ImageData
function Image:getWidth() return self.w end
function Image:getHeight() return self.h end
function Image:getDimensions() return self.w, self.h end
Image.getPixelWidth = Image.getWidth; Image.getPixelHeight = Image.getHeight; Image.getPixelDimensions = Image.getDimensions
function Image:getDPIScale() return 1 end
function Image:setFilter(min, mag) self.linear = (min == "linear" or mag == "linear"); if self._tex then N.tex_filter(self._tex, self.linear) end end
function Image:getFilter() return self.linear and "linear" or "nearest", self.linear and "linear" or "nearest" end
function Image:setWrap() end
function Image:type() return "Image" end
function Image:typeOf(t) return t == "Image" or t == "Texture" or t == "Drawable" end
function Image:release() end

-- Sprite atlases cut into frame pages by the app's card copy (psp_atlases.lua: atlas path -> scale k, pages and
-- islands {x, y, w, h (atlas pixels), page, px, py, pw, ph (page pixels)}). The game loads the big atlas and makes
-- Quads into it as usual; the AtlasImage reports the atlas's own size, and a draw through a Quad draws the islands
-- it covers from their pages, scaled back to atlas units. Pages are loaded when first drawn and kept in an LRU within
-- ATLAS_BUDGET bytes; a page leaves after the frame's GE work (present). FNF Rewritten: 8192 px character sheets drawn
-- from frames at screen size instead of a 1024 px squeeze of the whole sheet.
-- Anything else falls back, per Image and for good, to the whole picture (the card copy's usual smaller copy, `full`
-- in the manifest): a draw without a Quad, a Quad that cuts through a frame instead of holding whole frames or lying
-- inside one, a repeat wrap, and every path that reads the texture itself (SpriteBatch, Mesh, ImageFont, getData:
-- they all ask for img._tex, which loads the whole picture). Shaders are stubs on the PSP, so none samples it.
AtlasImage = setmetatable({}, { __index = Image })
local atlas_fallback
AtlasImage.__index = function(t, k)
    if k == "_tex" then return atlas_fallback(t, "texture") end
    return AtlasImage[k]
end
PSP_LEAF_CLASS(AtlasImage)
g._AtlasImage = AtlasImage
g._Image = Image
function AtlasImage:setWrap(h, v)
    if (h and h ~= "clamp") or (v and v ~= "clamp") then atlas_fallback(self, "wrap") end
end
function AtlasImage:type() return "Image" end
function AtlasImage:setFilter(min, mag)
    self.linear = (min == "linear" or mag == "linear")
    for _, pg in ipairs(self._pages) do if pg.tex then N.tex_filter(pg.tex, self.linear) end end
    local t = rawget(self, "_tex")
    if t then N.tex_filter(t, self.linear) end
end
local atlases
function atlas_for(p)
    if atlases == nil then
        local f = raw_loadfile("psp_atlases.lua")
        local ok, t = pcall(function() return f and f() end)
        atlases = ok and type(t) == "table" and t or false
    end
    return atlases and atlases[p] or nil
end
function g._atlasManifest(t) atlases = t end   -- tests
-- Pages stay while the heap has room: they leave (least recently drawn first) only when atlas pages hold more than
-- ATLAS_BUDGET and the free heap is under ATLAS_RESERVE, so a scene whose frames need more than the budget (FNF week
-- 5: four characters and a crowd) keeps them instead of reloading pages every frame.
local ATLAS_BUDGET, ATLAS_RESERVE = 6 * 1024 * 1024, 5 * 1024 * 1024
local ATLAS_AHEAD, ATLAS_AHEAD_ROOM = 6, 2 * 1024 * 1024   -- quads (frames) read ahead, heap kept for them
local atlas_lru, atlas_bytes, atlas_free = {}, 0, {}
local atlas_loads, atlas_evicted, atlas_ahead_hits, atlas_ahead_asked = 0, 0, 0, 0   -- loaded pages (oldest first), their bytes, pages to free
local function page_tex(img, pg)
    if pg.tex then pg.used = present_n; return pg.tex end
    -- .t8z: pages read straight into textures (native.page_load: 256 colours, or 32-bit where 256 would band)
    local load = pg.path:sub(-4) == ".t8z" and N.page_load or N.image_load
    local before = N.tex_mem and N.tex_mem() or 0
    local t0 = N.time()
    local tex, w, h, ahead = load(pg.path)
    if not tex then collectgarbage("collect"); tex, w, h, ahead = load(pg.path) end
    if ahead then atlas_ahead_hits = atlas_ahead_hits + 1 end
    if not tex then return nil end
    N.tex_filter(tex, img.linear)
    local after = N.tex_mem and N.tex_mem()
    local bytes = after and after - before or w * h
    pg.tex, pg.used, pg.bytes = tex, present_n, bytes > 0 and bytes or w * h
    atlas_loads = atlas_loads + 1
    -- profile=1: a page read on the frame that drew it (not ready from the loader thread) is named in lastrun.log
    local ms = math.floor((N.time() - t0) * 1000 + 0.5)
    if PSP_FLAGS and PSP_FLAGS.profile and N.event and ms >= 10 then
        N.event(string.format("atlas_page path=%s ms=%d n=%d held_kb=%d evicted=%d ahead=%d/%d room_kb=%d", pg.path, ms, atlas_loads, atlas_bytes / 1024, atlas_evicted, atlas_ahead_hits, atlas_ahead_asked, (N.heap_free and N.heap_free() or 0) / 1024))
    end

    atlas_lru[#atlas_lru + 1] = pg
    atlas_bytes = atlas_bytes + pg.bytes
    -- over budget: the least recently drawn pages not drawn this frame leave after present
    local i = 1
    local room = N.heap_free and N.heap_free() or 0
    -- (ATLAS_AHEAD_ROOM more kept free for the pages being read ahead)
    while atlas_bytes > ATLAS_BUDGET and room < ATLAS_RESERVE + ATLAS_AHEAD_ROOM and i <= #atlas_lru do
        local old = atlas_lru[i]
        if old.used ~= present_n then
            table.remove(atlas_lru, i)
            atlas_bytes = atlas_bytes - old.bytes
            atlas_free[#atlas_free + 1] = old.tex
            room = room + old.bytes
            atlas_evicted = atlas_evicted + 1
            old.tex = nil
        else i = i + 1 end
    end
    return tex
end
function atlas_fallback(img, why)
    if rawget(img, "_fb") then return rawget(img, "_tex") end
    rawset(img, "_fb", true)
    -- its pages leave after this frame's GE work
    for _, pg in ipairs(img._pages) do
        if pg.tex then
            for i = #atlas_lru, 1, -1 do if atlas_lru[i] == pg then table.remove(atlas_lru, i) end end
            atlas_bytes = atlas_bytes - (pg.bytes or 0)
            atlas_free[#atlas_free + 1] = pg.tex
            pg.tex = nil
        end
    end
    local tex = img._full and N.image_load(img._full, img.w, img.h)
    if tex then N.tex_filter(tex, img.linear); rawset(img, "_tex", tex) else rawset(img, "_null", true) end
    if N.event then N.event(string.format("atlas_fallback path=%s why=%s full=%s", tostring(img._path), why, tex and "yes" or "no")) end
    return tex
end
g._atlasFallback = function(img, why) return atlas_fallback(img, why) end
function g._atlasFree()   -- present: after end_frame (the GE no longer reads them)
    for i = 1, #atlas_free do N.tex_free(atlas_free[i]) end
    atlas_free = {}
end
function new_atlas_image(p, e, o)
    local pages = {}
    -- full paths: the loader thread that reads pages ahead has no current folder
    local cwd = N.cwd and N.cwd() or ""
    if cwd ~= "" and cwd:sub(-1) ~= "/" then cwd = cwd .. "/" end
    for i, path in ipairs(e.pages) do pages[i] = { path = path:find(":", 1, true) and path or cwd .. path, i = i } end
    return setmetatable({ w = o and o[1] or 0, h = o and o[2] or 0, linear = default_linear, _pages = pages, _isl = e.isl,
                          _k = e.k, _qcache = setmetatable({}, { __mode = "k" }), _path = p,
                          _full = e.full and (e.full:find(":", 1, true) and e.full or cwd .. e.full) }, AtlasImage)
end
-- the islands a quad covers (cached per quad and viewport)
local function quad_islands(img, q)
    local key = q.x .. "," .. q.y .. "," .. q.w .. "," .. q.h
    local c = img._qcache[q]
    if c and c.key == key then return c end
    c = { key = key, ok = true }
    local x0, y0, x1, y1 = q.x, q.y, q.x + q.w, q.y + q.h
    -- the quad of a frame in the metadata (s[10..13], the frame's rectangle): that frame's pixels only, even where
    -- frames overlap in the atlas
    if not img._byframe then
        local by = {}
        for _, s in ipairs(img._isl) do if s[10] then by[s[10] .. "," .. s[11] .. "," .. s[12] .. "," .. s[13]] = s end end
        img._byframe = by
    end
    local exact = img._byframe[key]
    if exact then c[1] = exact; img._qcache[q] = c; return c end
    for _, s in ipairs(img._isl) do
        local sx0, sy0, sx1, sy1 = s[1], s[2], s[1] + s[3], s[2] + s[4]
        if sx0 < x1 and sx1 > x0 and sy0 < y1 and sy1 > y0 then
            c[#c + 1] = s
            -- a frame: the quad holds the island whole, or lies inside it; anything else is not a frame of this atlas
            local holds = sx0 >= x0 and sy0 >= y0 and sx1 <= x1 and sy1 <= y1
            local inside = x0 >= sx0 and y0 >= sy0 and x1 <= sx1 and y1 <= sy1
            if not holds and not inside then c.ok = false end
        end
    end
    img._qcache[q] = c
    return c
end
local nativedraw_ = N.draw
function g._drawAtlas(img, q, x, y, r, sx, sy, ox, oy)
    if not q then return end   -- the whole atlas at once: not drawn (a game draws frames through Quads)
    x, y, r, sx = x or 0, y or 0, r or 0, sx or 1
    sy, ox, oy = sy or sx, ox or 0, oy or 0
    local k = img._k
    local qx, qy, qx1, qy1 = q.x, q.y, q.x + q.w, q.y + q.h
    for _, s in ipairs(quad_islands(img, q)) do
        local tex = page_tex(img, img._pages[s[5]])
        if not tex then   -- a page that cannot be read: the whole picture from the next draw on
            atlas_fallback(img, "page")
            return
        end
        do
            -- the part of the island inside the quad, in atlas pixels, then in page pixels
            local ix0, iy0 = math.max(qx, s[1]), math.max(qy, s[2])
            local ix1, iy1 = math.min(qx1, s[1] + s[3]), math.min(qy1, s[2] + s[4])
            if ix1 > ix0 and iy1 > iy0 then
                local px, py = s[6] + (ix0 - s[1]) * k, s[7] + (iy0 - s[2]) * k
                local pw, ph = (ix1 - ix0) * k, (iy1 - iy0) * k
                -- page pixel u is quad-local (ix0 - qx) + u / k: scale sx / k, origin (ox - (ix0 - qx)) * k
                nativedraw_(tex, px, py, pw, ph, x, y, r, sx / k, sy / k, (ox - (ix0 - qx)) * k, (oy - (iy0 - qy)) * k)
            end
        end
    end
    -- read ahead: the pages of the next quads made after this one (the animation's coming frames) go to the loader
    -- thread, which reads them while this thread waits for the GE, so the frame that needs one finds it ready
    if q._seq and q._ahead ~= present_n and N.page_prefetch then
        q._ahead = present_n
        local room
        for n = q._seq + 1, q._seq + ATLAS_AHEAD do
            local nq = quad_by_seq[n]
            if not nq or nq._sw ~= q._sw then break end
            for _, s in ipairs(quad_islands(img, nq)) do
                local pg = img._pages[s[5]]
                if not pg.tex and pg.ahead ~= present_n and pg.path:sub(-4) == ".t8z" then
                    room = room or (N.heap_free and N.heap_free() or 0)
                    if room < ATLAS_RESERVE + 300 * 1024 then return end
                    pg.ahead = present_n
                    if N.page_prefetch(pg.path) then room = room - 270 * 1024; atlas_ahead_asked = atlas_ahead_asked + 1 end
                end
            end
        end
    end
end

-- Quads are numbered as made: a game makes an animation's quads in frame order, so the quads after the one drawn are
-- the frames coming next (atlas pages read ahead in that order, see g._drawAtlas)
quad_seq, quad_by_seq = 0, setmetatable({}, { __mode = "v" })
function g.newQuad(x, y, w, h, sw, sh)
    quad_seq = quad_seq + 1
    local q = setmetatable({ x = x, y = y, w = w, h = h, _seq = quad_seq, _sw = sw }, Quad)
    quad_by_seq[quad_seq] = q
    return q
end
function Quad:getViewport() return self.x, self.y, self.w, self.h end
function Quad:setViewport(x, y, w, h) self.x, self.y, self.w, self.h = x, y, w, h end
function Quad:type() return "Quad" end
function Quad:release() return true end
function Quad:typeOf(t) return t == "Quad" or t == "Object" end

-- stubs for features the PSP lacks: shaders, canvas, video
function Stub:send() end
function Stub:sendColor() end
function Stub:hasUniform() return false end
function Stub:getWidth() return self._w or W end
function Stub:getHeight() return self._h or H end
function Stub:getDimensions() return self._w or W, self._h or H end
Stub.getPixelWidth = Stub.getWidth; Stub.getPixelHeight = Stub.getHeight; Stub.getPixelDimensions = Stub.getDimensions
function Stub:setFilter() end
function Stub:getFilter() return "linear", "linear" end
function Stub:release() end
function Stub:play() end
function Stub:pause() end
function Stub:isPlaying() return false end
function Stub:getSource() return nil end
function Stub:getDuration() return 0 end
function Stub:rewind() end
function Stub:seek() end
function Stub:tell() return 0 end
function Stub:setLooping() end
function Stub:newImageData() return {} end
function Stub:getWarnings() return "" end
g.newVideo = function() return setmetatable({ _stub = true }, Stub) end
-- cube / array / volume textures (skyboxes, shader inputs): an Image that draws nothing, so a game that makes one for
-- an effect still runs without it (Hoarder's Horrible House of Stuff)
local function null_image() return setmetatable({ w = 1, h = 1, _null = true, linear = false }, Image) end
g.newCubeImage, g.newArrayImage, g.newVolumeImage = null_image, null_image, null_image
-- instancing needs a vertex shader: the mesh draws once; a layer of an array texture (null here) draws the texture
function g.drawInstanced(mesh, n, ...) return g.draw(mesh, ...) end
function g.drawLayer(tex, layer, ...) return g.draw(tex, ...) end
-- Shaders: the GE has no programmable stage. newShader returns a Shader that takes uniforms (send / hasUniform /
-- getExternVariable) and draws unshaded, so the game runs on; a few trivial pixel shaders are recognised from their
-- source and done with the GE (native.shade): "solid" (rgb = the draw colour or a fixed colour, alpha = texel alpha:
-- silhouettes, hit flashes, tints) and "grey" (luminance, optionally mixed by a float uniform).
do
local Shader = {}; Shader.__index = Shader; PSP_LEAF_CLASS(Shader)
g._Shader = Shader
local cur_shader
local function shader_strip(code)
    code = code:gsub("/%*.-%*/", " "):gsub("//[^\n]*", " ")
    return code
end
-- the body of vec4 effect(...) { ... } with its parameter names, or nil
local function shader_effect(code)
    local params, rest = code:match("vec4%s+effect%s*(%b())%s*(.*)")
    if not params then return nil end
    local body = rest:match("^(%b{})")
    if not body then return nil end
    local names = {}
    for ty, name in params:gmatch("([%w_]+)%s+([%w_]+)%s*[,%)]") do names[#names + 1] = name end
    return body:sub(2, -2), names
end
local function num(v) return tonumber((v:gsub("[fF]$", ""))) end
local function classify_shader(code)
    code = shader_strip(code)
    local body, p = shader_effect(code)
    if not body or #p < 3 then return nil end
    local col, tex, tc = p[1], p[2], p[3]
    local b = body:gsub("%s+", "")
    if b:find("discard", 1, true) or b:find("if%(") or b:find("for%(") or b:find("while%(") then return nil end
    local nret = select(2, b:gsub("return", ""))
    if nret ~= 1 then return nil end
    local ret = b:match("return(.-);$") or b:match("return(.-);")
    if not ret then return nil end
    local texel = "Texel%(" .. tex .. "," .. tc .. "%)"
    -- the only texture read is Texel(tex, tc) (directly or through one local), used for its alpha only
    local texvar = b:match("vec4([%w_]+)=" .. texel .. ";")
    local avar = b:match("float([%w_]+)=" .. texel .. "%.a;") or b:match("number([%w_]+)=" .. texel .. "%.a;")
    local nTex = select(2, b:gsub("Texel%(", ""))
    -- solid: return vec4(<rgb>, <alpha>) where <alpha> reads the texel's alpha (and maybe the colour's)
    local rgb, alpha
    local inner = ret:match("^vec4(%b())$")
    if inner then
        local args, depth, start = {}, 0, 2
        for i = 2, #inner - 1 do
            local ch = inner:sub(i, i)
            if ch == "(" then depth = depth + 1 elseif ch == ")" then depth = depth - 1
            elseif ch == "," and depth == 0 then args[#args + 1] = inner:sub(start, i - 1); start = i + 1 end
        end
        args[#args + 1] = inner:sub(start, -2)
        if #args == 2 then rgb, alpha = args[1], args[2]
        elseif #args == 4 then rgb, alpha = args[1] .. "," .. args[2] .. "," .. args[3], args[4] end
    end
    if rgb and nTex == 1 then
        local aok = alpha:find(texel .. "%.a") or (avar and alpha:find(avar, 1, true)) or (texvar and alpha:find(texvar .. ".a", 1, true))
        local only_alpha = not (texvar and (b:gsub(texvar .. "%.a", ""):find(texvar .. "[^%w_]")))
        if aok and only_alpha then
            if rgb == col .. ".rgb" or rgb == col .. ".xyz" then return { mode = 1 } end
            local r, gg, bb = rgb:match("^([%d%.]+f?),([%d%.]+f?),([%d%.]+f?)$")
            if not r then local v = rgb:match("^vec3%(([%d%.]+f?)%)$"); if v then r, gg, bb = v, v, v end end
            if not r then r, gg, bb = rgb:match("^vec3%(([%d%.]+f?),([%d%.]+f?),([%d%.]+f?)%)$") end
            if r and num(r) and num(gg) and num(bb) then return { mode = 1, rgb = { num(r), num(gg), num(bb) } } end
        end
    end
    -- grey: one Texel read into a local, a luminance (dot with weights or (r+g+b)/3) and no other texture work
    if nTex == 1 and texvar then
        local lum = b:find("dot%(") or b:find(texvar .. "%.r%+" .. texvar .. "%.[gb]%+" .. texvar .. "%.[gb]")
        if lum and not b:find("sin%(") and not b:find("cos%(") and not b:find("pow%(") and not b:find("step%(")
            and not b:find("[", 1, true) and not b:find("int(", 1, true) and ret:find("^vec4%(") then
            local amount
            if b:find("mix%(") then
                for ty, name in code:gmatch("extern%s+([%w_]+)%s+([%w_]+)%s*;") do if ty == "float" or ty == "number" then amount = amount or name end end
                for ty, name in code:gmatch("uniform%s+([%w_]+)%s+([%w_]+)%s*;") do if ty == "float" or ty == "number" then amount = amount or name end end
                if not amount then return nil end
            end
            return { mode = 2, amount = amount }
        end
    end
    return nil
end
g._classifyShader = classify_shader
local function shade_apply(sh)
    if not N.shade then return end
    local fx = sh and sh._fx
    if not fx then N.shade(0)
    elseif fx.mode == 1 then
        if fx.rgb then N.shade(1, 1, fx.rgb[1], fx.rgb[2], fx.rgb[3]) else N.shade(1, 1) end
    else
        local amt = 1
        if fx.amount then amt = tonumber(sh._u[fx.amount]) or 0 end
        N.shade(2, amt)
    end
end
function g.newShader(a, b)
    local code = ""
    for _, c in ipairs({ a or "", b or "" }) do
        if type(c) == "string" then
            -- a file name instead of source
            if c ~= "" and #c < 256 and not c:find("[\n;{]") and love.filesystem and love.filesystem.getInfo and love.filesystem.getInfo(c) then
                c = love.filesystem.read(c) or ""
            end
            code = code .. "\n" .. c
        end
    end
    local u = {}
    for kw, ty, name in code:gmatch("(%a+)%s+([%w_]+)%s+([%w_]+)%s*[;%[=]") do
        if kw == "extern" or kw == "uniform" then u[#u + 1] = name; u[name] = true end
    end
    local ok, fx = pcall(classify_shader, code)
    return setmetatable({ _u = {}, _names = u, _fx = ok and fx or nil, _code = code }, Shader)
end
-- only plain values are kept (an Image or Canvas sent as a sampler would stay alive for nothing: nothing samples it)
function Shader:send(name, ...)
    local v = (...)
    if type(v) == "number" or type(v) == "boolean" then self._u[name] = v end
    if self == cur_shader and self._fx and self._fx.amount == name then shade_apply(self) end
end
function Shader:sendColor() end
function Shader:hasUniform(name) return self._names[name] == true end
function Shader:getExternVariable(name)
    if self._names[name] then return "float", 1, 1 end
end
function Shader:getWarnings() return "" end
function Shader:release() return true end
function Shader:type() return "Shader" end
function Shader:typeOf(t) return t == "Shader" or t == "Object" end
function g.setShader(sh)
    if sh ~= nil and getmetatable(sh) ~= Shader then sh = nil end
    if sh == cur_shader then return end
    cur_shader = sh
    shade_apply(sh)
end
function g.getShader() return cur_shader end
end
-- Canvas: render-to-texture in spare VRAM (native.canvas_*): ~960 KB next to the screen buffers, a canvas takes
-- its 64-aligned width x height x 4 (a 320x180 one 230 KB, a 480x272 one 557 KB). A canvas that does not fit (wider or
-- taller than 512, or VRAM exhausted) is "null": drawing into it goes to the screen (the general shim scales it to
-- fit there) and drawing the canvas itself draws nothing.
local Canvas = setmetatable({}, { __index = Image }); Canvas.__index = Canvas; PSP_LEAF_CLASS(Canvas)
g._Canvas = Canvas
local current_canvas = nil
function g.newCanvas(w, h)
    if type(w) ~= "number" then w, h = W, H end   -- the screen size the game sees
    h = type(h) == "number" and h or w
    local tex = N.canvas_new(w, h)
    local rec = false
    -- no VRAM for it (over 512, or the pool is used up): a recorded canvas keeps its draws and replays them when
    -- it is drawn (native.canvas_rec), so "draw into a 960x540 canvas, then draw it scaled" still shows everything
    if not tex and N.canvas_rec then tex = N.canvas_rec(w, h); rec = tex ~= nil end
    if tex then N.tex_filter(tex, default_linear) end
    return setmetatable({ _tex = tex, w = w, h = h, linear = default_linear, _null = tex == nil, _rec = rec }, Canvas)
end
function Canvas:type() return "Canvas" end
function Canvas:typeOf(t) return t == "Canvas" or t == "Texture" or t == "Drawable" or t == "Object" end
function Canvas:getMSAA() return 0 end
function Canvas:getFormat() return "normal" end
function Canvas:newImageData() return setmetatable({ w = self.w, h = self.h }, ImageData) end   -- CPU readback: not supported
function Canvas:renderTo(fn) local prev = current_canvas; g.setCanvas(self); fn(); g.setCanvas(prev) end
function g.setCanvas(c, ...)
    if type(c) == "table" and getmetatable(c) ~= Canvas then c = c[1] end   -- {canvas, stencil = true}
    current_canvas = c
    if c == nil or c._null then N.canvas_set(nil) else N.canvas_set(c._tex) end
    if scissor_rect then N.scissor(scissor_rect[1], scissor_rect[2], scissor_rect[3], scissor_rect[4]) else N.scissor() end
end
function g.getCanvas() return current_canvas end
-- clear() without a colour: a canvas becomes transparent (LÖVE 0.10+; the screen keeps the background colour)
local clear_screen = g.clear
function g.clear(a, ...)
    if (a == nil or a == false) and current_canvas and not current_canvas._null then return N.clear(0, 0, 0, 0) end
    return clear_screen(a, ...)
end
-- LÖVE 0.9 / 0.10 Canvas:clear([r, g, b, a]): clears that canvas (transparent by default), whatever is drawn to now
function Canvas:clear(...)
    if self._null then return end
    local prev = current_canvas
    g.setCanvas(self)
    if select("#", ...) == 0 then N.clear(0, 0, 0, 0) else love.graphics.clear(...) end   -- love.graphics: 0-255 in compat mode
    g.setCanvas(prev)
end

present_n, draws_n = 0, 0   -- frame log (PSP_FRAMELOG); declared before newImage
-- draw: (drawable, [quad,] x, y, r, sx, sy, ox, oy)
local nativedraw, fontdraw = N.draw, N.font_draw

function g.draw(obj, a, b, c, d, e, f, h, i)
    draws_n = draws_n + 1
    -- draw(drawable, [quad,] transform): a love.math Transform instead of x, y, r, ...
    local tq = (getmetatable(a) == Quad) and b or a
    if type(tq) == "table" and tq._m then
        N.push(); g.applyTransform(tq)
        if tq == b then g.draw(obj, a) else g.draw(obj) end
        N.pop(); return
    end
    local mt = getmetatable(obj)
    if mt == AtlasImage then
        if not rawget(obj, "_fb") then
            if getmetatable(a) == Quad and quad_islands(obj, a).ok then g._drawAtlas(obj, a, b, c, d, e, f, h, i); return end
            atlas_fallback(obj, getmetatable(a) == Quad and "quad" or "whole")
        end
        mt = Image
    end
    if mt == Image or mt == Canvas then
        if obj._null then return end
        if obj._sf then N.tex_filter(obj._tex, obj.linear) end   -- a texture shared by Images (image cache)
        if getmetatable(a) == Quad then
            nativedraw(obj._tex, a.x, a.y, a.w, a.h, b, c, d, e, f, h, i)
        else
            nativedraw(obj._tex, 0, 0, obj.w, obj.h, a, b, c, d, e, f, h)
        end
    elseif mt == Text then
        obj:_draw(a, b, c, d, e, f, h)
    elseif obj ~= nil and lv1lua and lv1lua.util.isDrawObject(obj) then   -- SpriteBatch, ParticleSystem (shared)
        obj:_draw(a, b, c, d, e, f, h)
    end
    -- Canvas / Video / Shader stubs draw nothing
end

-- Native SpriteBatch (native.sb_*): the sprites (quad, placement, colour) live in C and one call draws them all, so a
-- whole tile map costs one draw call instead of one per tile. extras.lua puts it in place of the shared Lua batch
-- (core/spritebatch.lua, which replays love.graphics.draw per sprite and stays for hosts without the C side).
if N.sb_new then
    local sb_add, sb_addm, sb_count, sb_color = N.sb_add, N.sb_addm, N.sb_count, N.sb_color
    local SpriteBatch = {}; SpriteBatch.__index = SpriteBatch; PSP_LEAF_CLASS(SpriteBatch)
    g._SpriteBatch = SpriteBatch
    local function tmat(t) local m = t._m; return m[1], m[2], m[4], m[5], m[7], m[8] end
    -- add / set: (quad, x, y, r, sx, sy, ox, oy, kx, ky), (x, y, ...), (transform) or (quad, transform)
    local function put(self, id, a, b, c, d, e, f, h, i, j, k)
        if type(a) == "table" then
            if getmetatable(a) == Quad then
                if type(b) == "table" and b._m then return sb_addm(self._n, id, a.x, a.y, a.w, a.h, tmat(b)) end
                return sb_add(self._n, id, a.x, a.y, a.w, a.h, b, c, d, e, f, h, i, j, k)
            elseif a._m then
                local img = self._image
                return sb_addm(self._n, id, 0, 0, img.w or 0, img.h or 0, tmat(a))
            end
        end
        local img = self._image
        return sb_add(self._n, id, 0, 0, img.w or 0, img.h or 0, a, b, c, d, e, f, h, i, j)
    end
    function SpriteBatch:add(a, b, c, d, e, f, h, i, j, k)
        if type(a) == "table" and getmetatable(a) == Quad and type(b) ~= "table" then
            return sb_add(self._n, 0, a.x, a.y, a.w, a.h, b, c, d, e, f, h, i, j, k)
        end
        return put(self, 0, a, b, c, d, e, f, h, i, j, k)
    end
    function SpriteBatch:set(id, a, b, c, d, e, f, h, i, j, k)
        if type(id) ~= "number" or id < 1 then return end
        put(self, floor(id), a, b, c, d, e, f, h, i, j, k)
    end
    -- array textures draw as null images on the PSP: a layer index is accepted and the sprite added as usual
    function SpriteBatch:addLayer(layer, ...) return self:add(...) end
    function SpriteBatch:setLayer(id, layer, ...) return self:set(id, ...) end
    function SpriteBatch:clear() N.sb_clear(self._n) end
    function SpriteBatch:flush() end
    function SpriteBatch:getImage() return self._image end
    SpriteBatch.getTexture = SpriteBatch.getImage
    function SpriteBatch:setTexture(t) self._image = t end
    SpriteBatch.setImage = SpriteBatch.setTexture
    function SpriteBatch:getCount() return (sb_count(self._n)) end
    function SpriteBatch:getBufferSize() local _, cap = sb_count(self._n); return max(cap, self._size) end
    function SpriteBatch:setBufferSize(n) self._size = n; N.sb_reserve(self._n, n) end
    function SpriteBatch:setColor(r, gg, b, a)
        if type(r) == "table" then r, gg, b, a = r[1], r[2], r[3], r[4] end
        if r == nil then self._color = nil; sb_color(self._n)
        else self._color = { r, gg, b, a or 1 }; sb_color(self._n, r, gg, b, a or 1) end
    end
    function SpriteBatch:getColor() local c = self._color; if c then return c[1], c[2], c[3], c[4] end end
    function SpriteBatch:setDrawRange(s, c)
        if s == nil then self._range = nil; N.sb_range(self._n) else self._range = { s, c }; N.sb_range(self._n, s, c) end
    end
    function SpriteBatch:getDrawRange() local r = self._range; if r then return r[1], r[2] end; return 1, self:getCount() end
    function SpriteBatch:attachAttribute() end
    function SpriteBatch:detachAttribute() end
    function SpriteBatch:release() return true end
    function SpriteBatch:type() return "SpriteBatch" end
    function SpriteBatch:typeOf(t) return t == "SpriteBatch" or t == "Drawable" or t == "Object" end
    -- draw(batch, ...) through the Lua path (a Transform argument)
    function SpriteBatch:_draw(x, y, r, sx, sy, ox, oy, kx, ky)
        local img = self._image
        if type(img) ~= "table" or img._null or not img._tex then return end
        if img._sf then N.tex_filter(img._tex, img.linear) end
        N.sb_draw(self._n, img._tex, x, y, r, sx, sy, ox, oy, kx, ky)
    end
    function g._newSpriteBatchNative(image, size, usage)
        size = tonumber(size) or 1000
        local sb = setmetatable({ _image = image, _n = N.sb_new(size), _size = size }, SpriteBatch)
        if lv1lua and lv1lua.util and lv1lua.util.registerDrawObject then lv1lua.util.registerDrawObject(sb) end
        return sb
    end
end
-- love.graphics.draw in C for Images, Canvases, Quads and native SpriteBatches (one call, no Lua frame); everything
-- else falls back to the Lua g.draw above with the same arguments
if N.gdraw_make then g.draw = N.gdraw_make(g.draw, Image, Canvas, Quad, g._SpriteBatch) end

-- fonts
local font_cache = {}
local live_fonts = setmetatable({}, { __mode = "k" })
local newBMFont
function g.newFont(path, size, ...)
    if type(path) == "number" then size = path; path = DEFAULT_FONT end
    if path == nil then path = DEFAULT_FONT end
    -- AngelCode BMFont: newFont("x.fnt"[, "x.png"]) (LÖVE reads the .fnt; its pages are images)
    if type(path) == "string" and path:lower():match("%.fnt$") then return newBMFont(path, size) end
    size = tonumber(size) or 12
    local p = resolve(path)
    -- the default font ships once with the shared player (players/love/default.ttf); a copy in game/ wins
    if not p and path == DEFAULT_FONT and (PSP_PLAYER_DIR or "") ~= "" and exists(PSP_PLAYER_DIR .. path) then
        p = PSP_PLAYER_DIR .. path
    end
    if not p then error("Could not open font " .. tostring(path), 2) end
    -- Config font_raster_scale: glyphs are rasterised at size * scale and drawn at size, for games drawn under a
    -- global scale (a 320x180 game shown at 1.5x): the glyph texels then land 1:1 on screen pixels.
    -- On a virtual screen the glyphs are rasterised at the size they appear on the PSP (an 800x600 game's 32 px text
    -- is 14.5 px on screen), so they stay sharp instead of losing rows to nearest sampling.
    -- Without font_raster_scale the engine also follows the size text really appears at (inside canvases drawn
    -- scaled, under love.graphics.scale): native font_variant keeps up to three more rasterisations per font.
    local rsize = size * (CFG.font_raster_scale or VIEW_S or 1)
    if rsize > 40 then rsize = 40 end
    local nf, asc, desc, lh = N.font_load(p, size, rsize, default_linear, not CFG.font_raster_scale)
    if not nf then error("font load failed: " .. tostring(asc), 2) end
    local f = setmetatable({ _f = nf, size = size, asc = asc, desc = desc, lh = lh, lineheight = 1, linear = default_linear, _path = p, _rsize = rsize }, Font)
    live_fonts[f] = true
    return f
end
-- the virtual screen changed scale (setMode): glyphs of the fonts made so far are rasterised again for it
function g._reraster()
    for f in pairs(live_fonts) do
        local rsize = f.size * (CFG.font_raster_scale or VIEW_S or 1)
        if rsize > 40 then rsize = 40 end
        if rsize ~= f._rsize then
            local nf = N.font_load(f._path, f.size, rsize, f.linear, not CFG.font_raster_scale)
            if nf then f._f = nf; f._rsize = rsize end
        end
    end
end
function g.setNewFont(path, size) cur_font = g.newFont(path, size); return cur_font end
function g.setFont(f) cur_font = f end
function g.getFont()
    if not cur_font then cur_font = g.newFont(DEFAULT_FONT, 12) end
    return cur_font
end
local function plain(text)
    if type(text) == "table" then
        local parts = {}
        for i = 1, #text do if type(text[i]) == "string" then parts[#parts + 1] = text[i] end end
        return table.concat(parts)
    end
    return tostring(text)
end
local CHAR = "[%z\1-\127\194-\244][\128-\191]*"
-- An image font keeps `_g` (character -> {x, width} in the image) and draws quads of `_img`; a TTF font keeps `_f`.
local function imgwidth(font, text)
    local gl, extra, best = font._g, font.extra, 0
    for line in (text .. "\n"):gmatch("([^\n]*)\n") do
        local w = 0
        for ch in line:gmatch(CHAR) do local q = gl[ch]; if q then w = w + (q[7] or q[2]) + extra end end
        if w > best then best = w end
    end
    return best
end
local function fwidth(font, text)
    if font._g then return imgwidth(font, text) end
    return N.font_width(font._f, text)
end
local function imgdraw(font, text, x, y, r, sx, sy, ox, oy, penx, peny, cr, cg, cb, ca)
    r = r or 0; sx = sx or 1; sy = sy or sx; ox = ox or 0; oy = oy or 0
    local gl, tex, h, extra = font._g, font._img._tex, font.h, font.extra
    local lh = h * font.lineheight
    local cs, sn = 1, 0
    if r ~= 0 then cs, sn = cos(r), sin(r) end
    local r0, g0, b0, a0
    if cr then
        r0, g0, b0, a0 = N.get_color()
        N.set_color(r0 * cr, g0 * cg, b0 * cb, a0 * (ca or 1))
    end
    local py = peny
    for line in (text .. "\n"):gmatch("([^\n]*)\n") do
        local px = penx
        for ch in line:gmatch(CHAR) do
            local q = gl[ch]
            if q then
                if q[7] then   -- BMFont glyph: {x, w, y, h, xoffset, yoffset, xadvance, page texture}
                    if q[2] > 0 and q[4] > 0 then
                        local lx, ly = (px + q[5] - ox) * sx, (py + q[6] - oy) * sy
                        nativedraw(q[8], q[1], q[3], q[2], q[4], x + lx * cs - ly * sn, y + lx * sn + ly * cs, r, sx, sy, 0, 0)
                    end
                    px = px + q[7] + extra
                else
                    local lx, ly = (px - ox) * sx, (py - oy) * sy
                    nativedraw(tex, q[1], 0, q[2], h, x + lx * cs - ly * sn, y + lx * sn + ly * cs, r, sx, sy, 0, 0)
                    px = px + q[2] + extra
                end
            end
        end
        py = py + lh
    end
    if cr then N.set_color(r0, g0, b0, a0) end
end
function g.newImageFont(src, glyphs, extra)
    local img
    if type(src) == "string" or getmetatable(src) == ImageData then img = g.newImage(src)
    elseif getmetatable(src) == Image or getmetatable(src) == AtlasImage then img = src
    else error("newImageFont: expected a filename, an Image or an ImageData", 2) end
    local tex, w, h = img._tex, img.w, img.h
    local sr, sg, sb, sa = N.tex_pixel(tex, 0, 0)
    local function spacer(x)
        local r, gr, b, a = N.tex_pixel(tex, x, 0)
        return r == sr and gr == sg and b == sb and a == sa
    end
    local ranges, x = {}, 0
    while x < w do
        while x < w and spacer(x) do x = x + 1 end
        if x >= w then break end
        local start = x
        while x < w and not spacer(x) do x = x + 1 end
        ranges[#ranges + 1] = { start, x - start }
    end
    local gl, n = {}, 0
    for ch in glyphs:gmatch(CHAR) do
        n = n + 1
        if not ranges[n] then break end
        gl[ch] = ranges[n]
    end
    -- like LÖVE's ImageRasterizer: glyph i takes the i-th run of the image; extra runs are ignored and glyphs past
    -- the last run are simply missing (LÖVE raises no error for a count mismatch, and games ship such fonts)
    local total = select(2, glyphs:gsub(CHAR, ""))
    if total ~= #ranges and PSP_LOG then
        PSP_LOG(("newImageFont: %d glyphs in the image, %d in the string"):format(#ranges, total))
    end
    return setmetatable({ _g = gl, _img = img, h = h, size = h, asc = h, desc = 0, lh = h, extra = extra or 0, lineheight = 1 }, Font)
end
-- BMFont (text format): glyphs of one or more page images; drawn like an image font
local function utf8char(c)
    if c < 0x80 then return string.char(c) end
    if c < 0x800 then return string.char(0xC0 + floor(c / 64), 0x80 + c % 64) end
    if c < 0x10000 then return string.char(0xE0 + floor(c / 4096), 0x80 + floor(c / 64) % 64, 0x80 + c % 64) end
    return string.char(0xF0 + floor(c / 262144), 0x80 + floor(c / 4096) % 64, 0x80 + floor(c / 64) % 64, 0x80 + c % 64)
end
newBMFont = function(path, imgpath)
    local data = love.filesystem.read(path)
    if not data then error("Could not open font " .. tostring(path), 3) end
    local dir = path:match("^(.*/)") or ""
    local lh, base, pages, gl = 0, 0, {}, {}
    for line in data:gmatch("[^\r\n]+") do
        local tag = line:match("^(%a+)")
        local kv = {}
        for k, v in line:gmatch("(%w+)=(\"[^\"]*\"%S*)") do kv[k] = v:sub(2, -2) end
        for k, v in line:gmatch("(%w+)=(-?%d+)") do kv[k] = kv[k] or tonumber(v) end
        if tag == "common" then lh, base = tonumber(kv.lineHeight) or 0, tonumber(kv.base) or 0
        elseif tag == "page" then
            local id = tonumber(kv.id) or 0
            local file = (id == 0 and type(imgpath) == "string") and imgpath or (dir .. tostring(kv.file))
            pages[id] = g.newImage(file)
        elseif tag == "char" and type(kv.id) == "number" and kv.id >= 0 and kv.id <= 0x10FFFF then
            local pg = pages[tonumber(kv.page) or 0] or pages[0]
            if pg then
                gl[utf8char(kv.id)] = { kv.x or 0, kv.width or 0, kv.y or 0, kv.height or 0, kv.xoffset or 0, kv.yoffset or 0,
                    kv.xadvance or kv.width or 0, pg._tex }
            end
        end
    end
    if not pages[0] then error("BMFont " .. path .. ": no page image", 3) end
    return setmetatable({ _g = gl, _img = pages[0], h = lh, size = lh, asc = base, desc = base - lh, lh = lh, extra = 0,
        lineheight = 1 }, Font)
end
function Font:getWidth(text)
    if self._g then return imgwidth(self, plain(text)) end
    return N.font_width(self._f, plain(text))
end
function Font:getHeight() return floor(self.asc - self.desc + 0.5) end
function Font:getAscent() return self.asc end
function Font:getDescent() return self.desc end
function Font:getBaseline() return self.asc end
function Font:getLineHeight() return self.lineheight end
function Font:setLineHeight(h) self.lineheight = h end
function Font:hasGlyphs(text)
    if self._g then
        for ch in plain(text):gmatch(CHAR) do if ch ~= "\n" and not self._g[ch] then return false end end
        return true
    end
    return N.font_has(self._f, plain(text))
end
function Font:setFilter(min, mag)
    self.linear = (min == "linear" or mag == "linear")
    if self._f and N.font_filter then N.font_filter(self._f, self.linear) end
end
function Font:getFilter()
    local f = self.linear == false and "nearest" or "linear"
    return f, f
end
function Font:getDPIScale() return 1 end
function Font:setFallbacks() end
function Font:getKerning() return 0 end
function Font:type() return "Font" end
function Font:typeOf(t) return t == "Font" or t == "Object" end
function Font:getWrap(text, limit)
    text = plain(text)
    local lines, maxw = {}, 0
    for para in (text .. "\n"):gmatch("([^\n]*)\n") do
        local line = ""
        for word in para:gmatch("%S+") do
            local try = line == "" and word or (line .. " " .. word)
            if line ~= "" and self:getWidth(try) > limit then
                lines[#lines + 1] = line; maxw = max(maxw, self:getWidth(line)); line = word
            else line = try end
        end
        lines[#lines + 1] = line; maxw = max(maxw, self:getWidth(line))
    end
    return maxw, lines
end

-- Text objects: font + string or coloured-text table
local function segments(text)
    if type(text) == "table" then
        local segs, col = {}, nil
        for i = 1, #text do
            local v = text[i]
            if type(v) == "table" then col = v elseif type(v) == "string" then segs[#segs + 1] = { col, v } end
        end
        return segs
    end
    return { { nil, tostring(text) } }
end
function g.newText(font, text)
    local t = setmetatable({ font = font }, Text)
    t:set(text or "")
    return t
end
function Text:set(text)
    self._src = text
    self.items = nil
    self.segs = segments(text)
    local w = 0
    for _, s in ipairs(self.segs) do local sw = fwidth(self.font, s[2]); s[3] = sw; w = w + sw end
    self.w = w
    local _, n = plain(text):gsub("\n", "")
    self.h = (text == "" or (type(text) == "table" and #self.segs == 0)) and 0 or self.font:getHeight() * (n + 1)
end
-- add / addf: more text at its own place and transform; items keep their source so setFont can lay them out again
function Text:add(text, x, y, r, sx, sy, ox, oy, kx, ky)
    local items = self.items or {}
    self.items = items
    local it = { src = text, segs = segments(text), x = x or 0, y = y or 0, r = r or 0, sx = sx or 1, sy = sy or sx or 1, ox = ox or 0, oy = oy or 0 }
    local w = 0
    for _, s in ipairs(it.segs) do local sw = fwidth(self.font, s[2]); s[3] = sw; w = w + sw end
    local _, n = plain(text):gsub("\n", "")
    it.w, it.h = w, self.font:getHeight() * (n + 1)
    items[#items + 1] = it
    -- the extent of everything added (unrotated)
    self.w = max(self.w or 0, it.x - it.ox * it.sx + w * it.sx)
    self.h = max(self.h or 0, it.y - it.oy * it.sy + it.h * it.sy)
    return #items
end
function Text:addf(text, limit, align, x, y, r, sx, sy, ox, oy, kx, ky)
    local font = self.font
    local _, lines = font:getWrap(plain(text), limit or 1e9)
    local first = nil
    x, y = x or 0, y or 0
    for i, line in ipairs(lines) do
        local lw = fwidth(font, line)
        local dx = 0
        if align == "center" then dx = floor((limit - lw) / 2) elseif align == "right" then dx = limit - lw end
        local idx = Text._add(self, line, x, y, r, sx, sy, (ox or 0) - dx, (oy or 0) - (i - 1) * font:getHeight() * (font.lineheight or 1), kx, ky)
        first = first or idx
    end
    return first or 1
end
function Text:setf(text, limit, align)
    if not limit then return self:set(text) end
    Text._set(self, "")
    Text._addf(self, text, limit, align, 0, 0)
end
function Text:clear() Text._set(self, "") end
function Text:getWidth() return self.w end
function Text:getHeight() return self.h end
function Text:getDimensions() return self.w, self.h end
function Text:getFont() return self.font end
function Text:setFont(f)
    if not f or f == self.font then return end
    local items = self.items
    self.font = f
    Text._set(self, self._src or "")
    if items then for _, it in ipairs(items) do Text._add(self, it.src, it.x, it.y, it.r, it.sx, it.sy, it.ox, it.oy) end end
end
-- the unwrapped methods (the 0.10 colour layer wraps the public ones; internal calls must not convert twice)
Text._set, Text._add, Text._addf = Text.set, Text.add, Text.addf
function Text:type() return "Text" end
function Text:typeOf(t) return t == "Text" or t == "Drawable" or t == "Object" end
function Text:release() return true end
local function text_segs(font, segs, x, y, r, sx, sy, ox, oy)
    local fn = font._f
    local draw = fn and fontdraw or imgdraw
    if not fn then fn = font end
    local penx, n = 0, #segs
    for i = 1, n do
        local s = segs[i]
        local col = s[1]
        if col then draw(fn, s[2], x, y, r, sx, sy, ox, oy, penx, 0, col[1], col[2], col[3], col[4] or 1)
        else draw(fn, s[2], x, y, r, sx, sy, ox, oy, penx, 0) end
        if i < n then penx = penx + (s[3] or fwidth(font, s[2])) end
    end
end
function Text:_draw(x, y, r, sx, sy, ox, oy)
    local items = self.items
    if items then
        g.push(); g.translate(x or 0, y or 0)
        if r and r ~= 0 then g.rotate(r) end
        if sx then g.scale(sx, sy or sx) end
        if ox or oy then g.translate(-(ox or 0), -(oy or 0)) end
        text_segs(self.font, self.segs, 0, 0)
        for i = 1, #items do local it = items[i]; text_segs(self.font, it.segs, it.x, it.y, it.r, it.sx, it.sy, it.ox, it.oy) end
        g.pop()
        return
    end
    x, y = x or 0, y or 0   -- draw(text) alone: at the origin, like LÖVE
    local penx = 0
    local font = self.font
    local fn = font._f
    local draw = fn and fontdraw or imgdraw
    if not fn then fn = font end
    local segs = self.segs
    local n = #segs
    for i = 1, n do
        local s = segs[i]
        local col = s[1]
        if col then draw(fn, s[2], x, y, r, sx, sy, ox, oy, penx, 0, col[1], col[2], col[3], col[4] or 1)
        else draw(fn, s[2], x, y, r, sx, sy, ox, oy, penx, 0) end
        -- the pen only moves for a following segment; widths are cached per segment
        if i < n then
            local w = s[3]
            if not w then w = fwidth(font, s[2]); s[3] = w end
            penx = penx + w
        end
    end
end
function g.print(text, x, y, r, sx, sy, ox, oy)
    local font = g.getFont()
    if type(text) == "table" then g.newText(font, text):_draw(x, y, r, sx, sy, ox, oy)
    elseif font._g then imgdraw(font, tostring(text), x, y, r, sx, sy, ox, oy, 0, 0)
    else fontdraw(font._f, tostring(text), x, y, r, sx, sy, ox, oy, 0, 0) end
end
function g.printf(text, x, y, limit, align, r, sx, sy, ox, oy)
    local font = g.getFont()
    local _, lines = font:getWrap(text, limit)
    local lh = font:getHeight() * font.lineheight
    for i, line in ipairs(lines) do
        local w = font:getWidth(line)
        local dx = 0
        if align == "center" then dx = (limit - w) / 2 elseif align == "right" then dx = limit - w end
        if font._g then imgdraw(font, line, x, y, r, sx, sy, ox, oy, dx, (i - 1) * lh)
        else fontdraw(font._f, line, x, y, r, sx, sy, ox, oy, dx, (i - 1) * lh) end
    end
end

-- primitives (transform + colour applied in C)
local fill_poly, fill_rect, nline, rect_line, nellipse = N.fill_poly, N.fill_rect, N.line, N.rect_line, N.ellipse
local function segment(x1, y1, x2, y2) nline(x1, y1, x2, y2, linew) end
local function rounded(x, y, w, h, rx, ry)
    rx = min(rx, w / 2); ry = min(ry or rx, h / 2)
    local pts, seg = {}, 6
    local function corner(cx, cy, a0)
        for i = 0, seg do
            local a = a0 + (math.pi / 2) * i / seg
            pts[#pts + 1] = cx + cos(a) * rx; pts[#pts + 1] = cy + sin(a) * ry
        end
    end
    corner(x + w - rx, y + h - ry, 0); corner(x + rx, y + h - ry, math.pi / 2)
    corner(x + rx, y + ry, math.pi); corner(x + w - rx, y + ry, math.pi * 1.5)
    return pts
end
local function outline(pts)
    local n = #pts
    for i = 1, n, 2 do local j = (i + 2 > n) and 1 or i + 2; nline(pts[i], pts[i + 1], pts[j], pts[j + 1], linew) end
end
function g.rectangle(mode, x, y, w, h, rx, ry)
    if rx and rx > 0 then
        local pts = rounded(x, y, w, h, rx, ry)
        if mode == "fill" then fill_poly(pts) else outline(pts) end
    elseif mode == "fill" then fill_rect(x, y, w, h)
    elseif rect_line then rect_line(x, y, w, h, linew)
    else outline({ x, y, x + w, y, x + w, y + h, x, y + h }) end
end
-- "fill" / "line" rectangles without rounded corners in one C call (native.rect_make), the rest through the Lua above
if N.rect_make then g.rectangle = N.rect_make(g.rectangle) end
function g.polygon(mode, ...)
    local pts = ...
    if type(pts) ~= "table" then pts = { ... } end
    if mode == "fill" then fill_poly(pts) else outline(pts) end
end
function g.line(...)
    local pts = ...
    if type(pts) ~= "table" then pts = { ... } end
    for i = 1, #pts - 3, 2 do nline(pts[i], pts[i + 1], pts[i + 2], pts[i + 3], linew) end
end
function g.circle(mode, x, y, r, segs)
    if nellipse then return nellipse(mode == "fill", x, y, r, r, segs or 24, linew) end
    segs = segs or 24
    local pts = {}
    for i = 0, segs - 1 do local a = 2 * math.pi * i / segs; pts[#pts + 1] = x + cos(a) * r; pts[#pts + 1] = y + sin(a) * r end
    g.polygon(mode, pts)
end
function g.points() end

-- frame handling
local screenshots = {}
function g.captureScreenshot(target)
    if type(target) ~= "string" and type(target) ~= "function" then
        error("captureScreenshot expects a filename or a callback function", 2)
    end
    screenshots[#screenshots + 1] = target
end
local function flushScreenshots()
    local list = screenshots; screenshots = {}
    local rgba = N.screen_rgba()
    if not rgba then return end
    for _, target in ipairs(list) do
        if type(target) == "string" then
            local png = N.png_encode(SW, SH, rgba)
            if png then love.filesystem.write(target, png) end
        else
            target(ImageData._fromRGBA(SW, SH, rgba))
        end
    end
end
function g.present()
    if warm_dirs[1] or warm_queue[1] then warm_folders() end
    present_n = present_n + 1
    if g._drawCursor then g._drawCursor() end
    draw_view_note()
    if PSP_FRAMELOG and present_n % PSP_FRAMELOG == 0 then
        PSP_LOG(string.format("present #%d t=%.1f lua=%dKB tex=%dKB draws/frame~%d canvas=%s", present_n, love.timer.getTime(), collectgarbage("count"), (N.tex_mem and N.tex_mem() or 0) / 1024, draws_n, tostring(current_canvas ~= nil)))
    end
    draws_n = 0
    local trace = present_n <= 3 and PSP_STEP
    if trace then trace("present " .. present_n .. ": end_frame") end
    N.end_frame(true)
    if g._atlasFree then g._atlasFree() end
    if trace then trace("present " .. present_n .. ": end_frame done") end
    if screenshots[1] then flushScreenshots() end
    N.begin_frame()
    if trace then trace("present " .. present_n .. ": begin_frame done") end
    N.reset_stack()
    N.blend(0); N.scissor(); scissor_rect = nil; current_canvas = nil
end
love._begin = function() N.begin_frame() end

if PSP_STEP then PSP_STEP("love_psp: audio / sound") end
-- ------------------------------------------------------------------------ audio / sound
-- Sources are C voices mixed by the engine's audio thread (native/src/audio.c): .mp3 only, decoded on the Media Engine,
-- with pitch, volume, looping and seek. `lovepsp package` converts a game's .ogg and .wav files to .mp3, and a name
-- ending in .ogg or .wav plays its .mp3 sibling. A file that cannot be played (other formats, missing, unreadable, an
-- .ogg or .wav that was not converted) gives a silent source and a
-- line in psp_log.txt, so a game that loads its sounds at start keeps running.
local Source = {}; Source.__index = Source; PSP_LEAF_CLASS(Source)
local all_sources = setmetatable({}, { __mode = "k" })

local function wrap_source(h, kind)
    local s = setmetatable({ _h = h, _kind = kind, _vol = 1, _pitch = 1, _loop = false }, Source)
    all_sources[s] = true
    return s
end

love.audio = {}
local NOAUDIO = loadfile("noaudio.flag") ~= nil   -- noaudio.flag next to the EBOOT: every source is silent (A/B runs)
function love.audio.newSource(path, kind)
    if NOAUDIO then return setmetatable({ _stub = true }, Stub) end
    if type(path) ~= "string" then
        PSP_LOG("audio: newSource needs a file name, got " .. type(path) .. "; silent source")
        return setmetatable({ _stub = true }, Stub)
    end
    local sibling = path:gsub("%.[oO][gG][gG]$", ".mp3")
    sibling = sibling:gsub("%.[wW][aA][vV]$", ".mp3")
    local p = resolve(sibling) or resolve(path)
    if not p then
        PSP_LOG("audio: " .. path .. " not found; silent source")
        return setmetatable({ _stub = true }, Stub)
    end
    local h, err = N.audio_new(p, kind == "stream")
    if not h then
        PSP_LOG("audio: " .. path .. ": " .. tostring(err) .. "; silent source")
        return setmetatable({ _stub = true }, Stub)
    end
    return wrap_source(h, kind or "static")
end
local function each(list, fn, ...)
    if #list == 1 and type(list[1]) == "table" and not getmetatable(list[1]) then list = list[1] end
    for i = 1, #list do local s = list[i]; if s and s[fn] then s[fn](s, ...) end end
end
function love.audio.play(...) each({ ... }, "play") end
function love.audio.pause(...)
    if select("#", ...) == 0 then for s in pairs(all_sources) do if s:isPlaying() then s:pause() end end
    else each({ ... }, "pause") end
end
function love.audio.stop(...)
    if select("#", ...) == 0 then for s in pairs(all_sources) do s:stop() end
    else each({ ... }, "stop") end
end
function love.audio.resume(...) each({ ... }, "play") end
function love.audio.setVolume(v) N.audio_master(v) end
function love.audio.getVolume() return N.audio_master() end
function love.audio.getActiveSourceCount() return N.audio_count() end
love.audio.setPosition = noop
love.audio.getPosition = function() return 0, 0, 0 end
love.audio.setOrientation = noop
love.audio.setVelocity = noop
love.audio.setDistanceModel = noop
love.audio.getDistanceModel = function() return "inverseclamped" end
love.audio.setDopplerScale = noop
love.audio.getMaxSourceEffects = function() return 0 end
love.audio.isEffectsSupported = function() return false end
love.audio.getRecordingDevices = function() return {} end

function Source:play() return N.audio_play(self._h) end
function Source:pause() N.audio_pause(self._h) end
function Source:stop() N.audio_stop(self._h) end
function Source:resume() N.audio_play(self._h) end
function Source:rewind() N.audio_seek(self._h, 0) end
function Source:isPlaying() return N.audio_is_playing(self._h) end
function Source:isPaused() return N.audio_is_paused(self._h) end
function Source:isStopped() return not N.audio_is_playing(self._h) and not N.audio_is_paused(self._h) end
function Source:setVolume(v) self._vol = v; N.audio_volume(self._h, v) end
function Source:getVolume() return self._vol end
function Source:setPitch(p) self._pitch = p; N.audio_pitch(self._h, p) end
function Source:getPitch() return self._pitch end
function Source:setLooping(b) self._loop = b and true or false; N.audio_loop(self._h, self._loop) end
function Source:isLooping() return self._loop end
local function secs(self, v, unit)
    if unit == "samples" then local rate = N.audio_info(self._h); return v * rate end
    return v
end
function Source:seek(pos, unit)
    if unit == "samples" then local rate = N.audio_info(self._h); pos = pos / rate end
    N.audio_seek(self._h, pos)
end
function Source:tell(unit) return secs(self, N.audio_tell(self._h), unit) end
function Source:getDuration(unit) return secs(self, N.audio_duration(self._h), unit) end
function Source:getChannelCount() local _, ch = N.audio_info(self._h); return ch end
function Source:getType() return self._kind end
function Source:clone()
    local h = N.audio_clone(self._h)
    if not h then return setmetatable({ _stub = true }, Stub) end
    local c = wrap_source(h, self._kind)
    c:setVolume(self._vol); c:setPitch(self._pitch); c:setLooping(self._loop)
    return c
end
function Source:release() N.audio_stop(self._h); return true end
function Source:type() return "Source" end
function Source:typeOf(t) return t == "Source" or t == "Object" end
-- 3D audio: the mixer is stereo without positions; the settings are kept so the getters answer what was set
do
local function src3(set, get, n, ...)
    local def = { ... }
    Source[set] = function(self, ...) local v = { ... }; for i = 1, n do if v[i] == nil then v[i] = def[i] end end; self["_" .. set] = v end
    Source[get] = function(self) local v = rawget(self, "_" .. set) or def; return unpack(v, 1, n) end
end
src3("setPosition", "getPosition", 3, 0, 0, 0)
src3("setVelocity", "getVelocity", 3, 0, 0, 0)
src3("setDirection", "getDirection", 3, 0, 0, 0)
src3("setCone", "getCone", 4, math.pi * 2, math.pi * 2, 0, 0)
src3("setAttenuationDistances", "getAttenuationDistances", 2, 1, 3.4e38)
src3("setRolloff", "getRolloff", 1, 1)
src3("setAirAbsorption", "getAirAbsorption", 1, 0)
src3("setVolumeLimits", "getVolumeLimits", 2, 0, 1)
function Source:setRelative(b) self._rel = b and true or false end
function Source:isRelative() return self._rel or false end
Source.setEffect = function() return false end
Source.setFilter = function() return false end
function Source:getFilter() return nil end
function Source:getEffect() return false end
function Source:getActiveEffects() return {} end
function Source:getFreeBufferCount() return 0 end
function Source:queue() return false end
end

love.sound = { newSoundData = function() return setmetatable({ _stub = true }, Stub) end }
function Stub:setVolume() end
function Stub:setPitch() end
function Stub:stop() end
function Stub:setPosition() end
function Stub:isLooping() return false end
function Stub:clone() return setmetatable({ _stub = true }, Stub) end
-- audio is silent: queueable sources never ask for data (0 free buffers), sound data is empty
function Stub:getFreeBufferCount() return 0 end
function Stub:queue() return true end
function Stub:getSampleCount() return 0 end
function Stub:getSample() return 0 end
function Stub:setSample() end
function Stub:getSampleRate() return 44100 end
function Stub:getChannelCount() return 2 end
function Stub:getBitDepth() return 16 end
function Stub:getVolume() return 1 end
function Stub:getPitch() return 1 end
function Stub:isStopped() return true end
function Stub:isPaused() return false end
function Stub:getType() return "static" end
-- Quad/Image: an unknown public method is a harmless no-op too (release/flush-style calls)
for _, class in ipairs({ Quad, Image }) do
    setmetatable(class, { __index = function(_, k) if type(k) == "string" and k:sub(1, 1) ~= "_" then return function() end end end })
end
-- any other method a game calls on a stub object is a harmless no-op
setmetatable(Stub, { __index = function(_, k) if type(k) == "string" and k:sub(1, 1) ~= "_" then return function() end end end })

if PSP_STEP then PSP_STEP("love_psp: threads") end
-- ----------------------------------------------------------------------- threads (cooperative coroutines)
local thread = {}
love.thread = thread
local channels = {}
local running = {}
local Channel = {}; Channel.__index = Channel; PSP_LEAF_CLASS(Channel)
function thread.getChannel(name)
    local c = channels[name]
    if not c then c = setmetatable({ q = {}, first = 1, last = 0 }, Channel); channels[name] = c end
    return c
end
function thread.newChannel() return setmetatable({ q = {}, first = 1, last = 0 }, Channel) end
-- LÖVE copies tables sent through a channel (the sender may keep mutating its table); functions/userdata pass by reference.
local function chcopy(v, seen)
    if type(v) ~= "table" or getmetatable(v) then return v end   -- LÖVE objects are shared, plain tables are copied
    if seen[v] then return seen[v] end
    local c = {}; seen[v] = c
    for k, x in pairs(v) do c[chcopy(k, seen)] = chcopy(x, seen) end
    return c
end
function Channel:push(v) self.last = self.last + 1; self.q[self.last] = chcopy(v, {}); return self.last end
function Channel:supply(v) return self:push(v) end
function Channel:pop()
    if self.first > self.last then return nil end
    local v = self.q[self.first]; self.q[self.first] = nil; self.first = self.first + 1
    return v
end
function Channel:peek() if self.first > self.last then return nil end return self.q[self.first] end
function Channel:getCount() return self.last - self.first + 1 end
function Channel:clear() self.q = {}; self.first = 1; self.last = 0 end
function Channel:demand(timeout)
    while self.first > self.last do
        if not coroutine.running() then return nil end
        coroutine.yield()
    end
    return self:pop()
end
local Thread = {}; Thread.__index = Thread; PSP_LEAF_CLASS(Thread)
function thread.newThread(src)
    if type(src) ~= "string" then  -- FileData / ByteData
        local code = src:getString()
        return setmetatable({ code = code, name = (src.getFilename and src:getFilename() or "thread"):sub(1, 40) }, Thread)
    end
    local code = src
    if not src:find("\n") and love.filesystem.getInfo(src) then code = love.filesystem.read(src) end
    return setmetatable({ code = code, name = src:sub(1, 40) }, Thread)
end
function Thread:start(...)
    if self.code:find("https") then self.dead = true; return end  -- no network on the PSP
    local chunk, err = loadstring(self.code, "=thread")
    if not chunk then PSP_LOG("thread compile error: " .. tostring(err)); self.dead = true; return end
    local env = setmetatable({}, { __index = _G })
    setfenv(chunk, env)
    local args = { ... }
    self.co = coroutine.create(function() return chunk(unpack(args)) end)
    PSP_THREAD_COS[self.co] = true
    if PSP_MEMWATCH then debug.sethook(self.co, PSP_MEMWATCH, "", 20000) end
    if PSP_HOOK then debug.sethook(self.co, function() PSP_LOG("[thread " .. self.name .. "]"); PSP_HOOK() end, "", 30000000) end
    running[#running + 1] = self
    self:_step()
end
function Thread:_step()
    if self.dead or not self.co then return end
    local ok, err = coroutine.resume(self.co)
    if not ok then self.err = err; self.dead = true; PSP_LOG("thread error (" .. self.name .. "): " .. tostring(err)) end
    if coroutine.status(self.co) == "dead" then self.dead = true end
end
function Thread:isRunning() return not self.dead end
function Thread:getError() return self.err end
function Thread:wait() end
function thread._step() for i = 1, #running do running[i]:_step() end end

-- require("love.xxx") inside thread code
-- (love.image/joystick/keyboard/mouse/touch are filled in later by the stubs section; resolve lazily)
for _, name in ipairs({ "system", "timer", "thread", "filesystem", "audio", "sound", "data", "window", "graphics", "event", "math" }) do
    package.loaded["love." .. name] = love[name] or true
end
-- love.physics: LÖVE 11.5's own module over Box2D 2.3.2, in C++ (native/src/physics). Opened on first use, so a game
-- without physics keeps the Lua memory its ~25 types would take; until then love.physics forwards to it.
if N.physics_open and love.physics == nil then
    local real
    love.physics = setmetatable({}, { __index = function(t, k)
        if not real then
            real = N.physics_open()   -- sets love.physics to the real module table
            if PSP_LOG then PSP_LOG("love.physics opened") end
        end
        local v = real[k]
        rawset(t, k, v)
        return v
    end })
elseif love.physics == nil then
    -- the small player (built without PHYSICS=1): any use of love.physics stops with a clear message; the PC app
    -- starts games that use it with the physics player (players/love-physics)
    love.physics = setmetatable({ _psp_missing = true }, { __index = function(_, k)
        error("This game needs the physics player (love.physics." .. tostring(k) .. "): sync it again with PSPURP, "
              .. "which puts it on the memory stick.", 2)
    end })
end
for _, name in ipairs({ "image", "joystick", "keyboard", "mouse", "touch", "video", "font", "physics" }) do
    package.preload["love." .. name] = function() love[name] = love[name] or {}; return love[name] end
end
package.loaded["bit"] = package.loaded["bit"] or bit
love.math = love.math or { random = math.random, setRandomSeed = math.randomseed }

if PSP_STEP then PSP_STEP("love_psp: utf8") end
-- ----------------------------------------------------------------------- utf8 (LÖVE 11 ships the Lua 5.3 module)
do
    local u = {}
    u.charpattern = "[\0-\x7F\xC2-\xF4][\x80-\xBF]*"
    local function enc(c)
        if c < 0x80 then return string.char(c)
        elseif c < 0x800 then return string.char(0xC0 + math.floor(c / 0x40), 0x80 + c % 0x40)
        elseif c < 0x10000 then return string.char(0xE0 + math.floor(c / 0x1000), 0x80 + math.floor(c / 0x40) % 0x40, 0x80 + c % 0x40)
        else return string.char(0xF0 + math.floor(c / 0x40000), 0x80 + math.floor(c / 0x1000) % 0x40, 0x80 + math.floor(c / 0x40) % 0x40, 0x80 + c % 0x40) end
    end
    function u.char(...)
        local t = { ... }
        for i = 1, #t do t[i] = enc(t[i]) end
        return table.concat(t)
    end
    -- decode the sequence at byte i: returns codepoint, next index (or nil on invalid)
    local function dec(s, i)
        local c = s:byte(i); if not c then return nil end
        if c < 0x80 then return c, i + 1 end
        local n, cp
        if c >= 0xF0 and c <= 0xF4 then n, cp = 3, c - 0xF0 elseif c >= 0xE0 then n, cp = 2, c - 0xE0
        elseif c >= 0xC2 and c < 0xE0 then n, cp = 1, c - 0xC0 else return nil end
        for k = 1, n do
            local b = s:byte(i + k); if not b or b < 0x80 or b > 0xBF then return nil end
            cp = cp * 64 + (b - 0x80)
        end
        return cp, i + n + 1
    end
    local function posrel(i, len) if i >= 0 then return i elseif -i > len then return 0 else return len + i + 1 end end
    function u.len(s, i, j)
        local len = #s; i = posrel(i or 1, len); j = posrel(j or -1, len); local n = 0
        while i <= j do
            local cp, nx = dec(s, i); if not cp then return nil, i end
            i = nx; n = n + 1
        end
        return n
    end
    function u.codepoint(s, i, j)
        local len = #s; i = posrel(i or 1, len); j = posrel(j or i, len); local out = {}
        while i <= j do
            local cp, nx = dec(s, i); if not cp then error("invalid UTF-8 code", 2) end
            out[#out + 1] = cp; i = nx
        end
        return unpack(out)
    end
    function u.offset(s, n, i)
        local len = #s
        i = i and posrel(i, len) or (n > 0 and 1 or len + 1)
        local function cont(p) local b = s:byte(p); return b and b >= 0x80 and b < 0xC0 end
        if n == 0 then while i > 1 and cont(i) do i = i - 1 end return i end
        if cont(i) then error("initial position is a continuation byte", 2) end
        if n < 0 then
            while n < 0 and i > 1 do repeat i = i - 1 until i <= 1 or not cont(i); n = n + 1 end
        else
            n = n - 1
            while n > 0 and i <= len do repeat i = i + 1 until not cont(i); n = n - 1 end
        end
        if n == 0 then return i end
    end
    function u.codes(s)
        return function(_, i)
            if i > 0 then local _, nx = dec(s, i); i = nx or (i + 1) else i = 1 end
            if i > #s then return nil end
            local cp = dec(s, i); if not cp then error("invalid UTF-8 code", 2) end
            return i, cp
        end, s, 0
    end
    package.loaded.utf8 = u; love.utf8 = u
    if rawget(_G, "utf8") == nil then utf8 = u end
end

if PSP_STEP then PSP_STEP("love_psp: joystick + events") end
-- ----------------------------------------------------------------------- joystick + events
local J = {}; J.__index = J; PSP_LEAF_CLASS(J)
local joy = setmetatable({}, J)
local gp = { name = "PSP", down = {}, axes = { leftx = 0, lefty = 0, rightx = 0, righty = 0, triggerleft = 0, triggerright = 0 } }
function J:isGamepad() return true end
function J:getName() return "PSP" end
function J:getGUID() return "psp" end
function J:getID() return 1, 1 end
function J:isConnected() return true end
function J:getGamepadMappingString() return "" end
function J:isGamepadDown(...)
    for i = 1, select("#", ...) do if gp.down[(select(i, ...))] then return true end end
    return false
end
local axes_read = false   -- the game reads the stick as axes (the virtual mouse then leaves the axes fed)
function J:getGamepadAxis(a) axes_read = true; return gp.axes[a] or 0 end
-- the raw joystick view of the pad, in SDL game controller order: axes leftx, lefty, rightx, righty, triggerleft,
-- triggerright; buttons a, b, x, y, back, guide, start, leftstick, rightstick, leftshoulder, rightshoulder; one hat
do
local AXES = { "leftx", "lefty", "rightx", "righty", "triggerleft", "triggerright" }
local RAWBTN = { "a", "b", "x", "y", "back", "guide", "start", "leftstick", "rightstick", "leftshoulder", "rightshoulder" }
local RAWIDX = {}; for i, n in ipairs(RAWBTN) do RAWIDX[n] = i end
J._rawidx = RAWIDX
function J:getAxis(i) axes_read = true; local n = AXES[i]; return n and gp.axes[n] or 0 end
function J:getAxes() axes_read = true; local a = gp.axes; return a.leftx, a.lefty, a.rightx, a.righty, a.triggerleft, a.triggerright end
function J:getAxisCount() return 6 end
function J:getButtonCount() return #RAWBTN end
function J:getHatCount() return 1 end
function J:isDown(...)
    for i = 1, select("#", ...) do local n = RAWBTN[(select(i, ...))]; if n and gp.down[n] then return true end end
    return false
end
function J:getHat(i)
    if i ~= 1 then return "c" end
    local d = gp.down
    local v = (d.dpup and "u" or d.dpdown and "d" or "") .. (d.dpleft and "l" or d.dpright and "r" or "")
    return v == "" and "c" or v
end
function J:getGamepadMapping(input)
    for i, n in ipairs(AXES) do if n == input then return "axis", i end end
    if RAWIDX[input] then return "button", RAWIDX[input] end
    local hat = { dpup = "u", dpdown = "d", dpleft = "l", dpright = "r" }
    if hat[input] then return "hat", 1, hat[input] end
    return nil
end
function J:getDeviceInfo() return 0x054C, 0x0268, 1 end   -- vendor, product, version (a Sony pad)
function J:getInstanceID() return 1 end
local vib_l, vib_r = 0, 0
function J:setVibration(l, r) vib_l, vib_r = l or 0, r or l or 0; return false end
function J:getVibration() return vib_l, vib_r end
function J:isVibrationSupported() return false end
function J:type() return "Joystick" end
function J:typeOf(t) return t == "Joystick" or t == "Object" end
function J:release() return true end
end
love.joystick = {
    getJoysticks = function() return { joy } end,
    getJoystickCount = function() return 1 end,
    loadGamepadMappings = noop,
}

local event = {}
love.event = event
local queue, qh = {}, 1
function event.push(name, ...) queue[#queue + 1] = { name, ... } end
function event.quit(code) event.push("quit", code) end
function event.clear() queue = {}; qh = 1 end
function event.poll()
    return function()
        if qh > #queue then queue = {}; qh = 1; return nil end
        local e = queue[qh]; queue[qh] = false; qh = qh + 1
        return unpack(e)
    end
end

local BUTTONS = {
    { 0x1, "back" }, { 0x8, "start" }, { 0x10, "dpup" }, { 0x20, "dpright" }, { 0x40, "dpdown" }, { 0x80, "dpleft" },
    { 0x100, "leftshoulder" }, { 0x200, "rightshoulder" }, { 0x1000, "y" }, { 0x2000, "b" }, { 0x4000, "a" }, { 0x8000, "x" },
}
local prev_mask, frame_no = 0, 0
local sel_chord, l_eaten, r_eaten = false, false, false
-- autoplay.lua returns either a list {frame, "press"|"release", button} or a function(api) run as a
-- coroutine, one step per pump: api.tap(btn), api.wait(frames), api.wait_until(fn), api.log(msg)
local autoplay, autoplay_co
local btn_event
do
    local f = loadfile("autoplay.lua")
    if f then
        local r = f()
        if type(r) == "function" then
            local api = {}
            function api.wait(n) for _ = 1, n do coroutine.yield() end end
            function api.wait_until(fn, max) local n = 0; while not fn() do coroutine.yield(); n = n + 1; if max and n > max then return false end end return true end
            function api.press(b) btn_event(b, true) end
            function api.release(b) btn_event(b, false) end
            function api.tap(b) btn_event(b, true); api.wait(4); btn_event(b, false); api.wait(4) end
            api.log = PSP_LOG
            autoplay_co = coroutine.create(function() r(api) end)
        else autoplay = r end
    end
end
btn_event = function(name, down)
    gp.down[name] = down or nil
    event.push(down and "gamepadpressed" or "gamepadreleased", joy, name)
    -- LÖVE sends the raw joystick event for a gamepad button as well (queued only for a game that handles it)
    local raw = J._rawidx[name]
    if raw and (down and rawget(love, "joystickpressed") or not down and rawget(love, "joystickreleased")) then
        event.push(down and "joystickpressed" or "joystickreleased", joy, raw)
    end
end
local function axis_event(name, v)
    v = floor(v * 20 + 0.5) / 20
    if abs(v) < 0.2 then v = 0 end
    if gp.axes[name] ~= v then gp.axes[name] = v; event.push("gamepadaxis", joy, name, v) end
end

-- ----------------------------------------------------------------------- per-game controls (PSPURP controls.cfg)
-- native.controls(game folder) gives the game's controls.cfg (format: pspurp-launcher docs/CONTROLS.md) with the
-- inputs it leaves out filled from its preset, or nil: no file = the player's built-in behaviour, unchanged (the
-- gamepad always, the keyboard of extras.lua when psp_config says keyboard, the mouse as below). With a file every
-- input runs its actions: pad:<button> (gamepadpressed + isGamepadDown), key:<k> (keypressed + isDown), ~key:<k>
-- (isDown only), mouse:1/2/3 (at the virtual pointer), wheel:up/down, axis:<axis>[+/-], sys:screen, sys:mouse,
-- none; mouse.<INPUT> actions are added while the virtual mouse is on. stick = analog (axes) / mouse (the virtual
-- mouse starts on) / dpad (the stick is the d-pad inputs) / off. The reserved chords (Select+L, Select+R,
-- L+R+Start, HOME) stay as they are.
-- Stage 3 (live): the HOME menu's Controls page saves a new controls.cfg and signals; native.controls_changed()
-- is true once after that and event.pump rebuilds CTL from the file (ctl_reload below), releasing what the old map
-- held first.
local CTL
local function ctl_build(c, reload)
    local CTL
    if type(c) == "table" then
        local function parse(v)
            local list = {}
            for tok in tostring(v or ""):gmatch("%S+") do
                local quiet = tok:sub(1, 1) == "~"
                if quiet then tok = tok:sub(2) end
                local kind, a = tok:match("^([%w_]+):(.+)$")
                if kind then list[#list + 1] = { kind:lower(), a, quiet } end
            end
            return list
        end
        local MASK = { UP = 0x10, DOWN = 0x40, LEFT = 0x80, RIGHT = 0x20, CROSS = 0x4000, CIRCLE = 0x2000,
                       SQUARE = 0x8000, TRIANGLE = 0x1000, L = 0x100, R = 0x200, START = 0x8, SELECT = 0x1 }
        CTL = { name = c.name, preset = c.preset, stick = (c.stick ~= "" and c.stick or "analog"):lower(),
                mouse = (c.mouse ~= "" and c.mouse or "auto"):lower(), act = {}, mouse_act = {}, keys = false }
        for input, m in pairs(MASK) do
            CTL.act[m] = parse((c.act or {})[input])
            CTL.mouse_act[m] = parse((c.mouse_act or {})[input])
            for _, l in ipairs({ CTL.act[m], CTL.mouse_act[m] }) do
                for _, a in ipairs(l) do if a[1] == "key" then CTL.keys = true end end
            end
        end
        if PSP_LOG and not reload then PSP_LOG("controls: " .. tostring(c.name) .. " (" .. tostring(c.preset) .. "), stick " .. CTL.stick .. ", mouse " .. CTL.mouse) end
        if native.lastrun then native.lastrun("note", "controls " .. tostring(c.preset) .. " stick=" .. CTL.stick .. " mouse=" .. CTL.mouse) end
    end
    return CTL
end
CTL = ctl_build(N.controls and N.controls(PSP_GAME_DIR or "."))
PSP_CONTROLS = CTL   -- extras.lua: no pad-to-keyboard table when the game has its own mapping

-- ----------------------------------------------------------------------- virtual mouse
-- The analog stick moves a pointer (deadzone, acceleration), Cross = button 1, Circle = button 2, L / R = wheel
-- up / down; mousemoved / mousepressed / mousereleased / wheelmoved and love.mouse in the game's coordinates (the
-- virtual screen's). On when psp_config.lua says mouse = true (the app: the code reads the mouse), or, unless it
-- says mouse = false, as soon as the game asks love.mouse for the position / buttons or has mouse callbacks after
-- love.load. Select + R (or the HOME menu's "Mouse cursor" row, which sends that chord) turns it on / off for this
-- game: the choice is kept in mouse.cfg in the game folder. While on, the stick feeds the gamepad axes only for a
-- game that reads them (gamepadaxis / joystickaxis, getGamepadAxis / getAxis): no double input elsewhere. The
-- pointer is drawn unless the game hid it (setVisible(false), e.g. a game that draws its own) or set its own
-- (newCursor / setCursor: that picture is drawn).
local mouse = { x = 0, y = 0, on = false, decided = false, visible = true, down = {}, used = false, cursor = nil }
do
    local m = love.mouse
    local cfg_mode   -- "on" / "off" from mouse.cfg (the owner's choice), nil = automatic
    local f = io.open("mouse.cfg", "r")
    if f then cfg_mode = (f:read("*l") or ""):match("^(%a+)"); f:close() end
    local function publish()   -- the menu plugin reads it for its "Mouse cursor" row
        local dev = (N.cwd and tostring(N.cwd() or "") or ""):match("^(%w+:)") or "ms0:"
        local o = io.open(dev .. "/PSP/PSPURP/love-mouse.txt", "w")
        if o then o:write(mouse.on and "on\n" or "off\n"); o:close() end
    end
    local function set_on(v, why)
        v = v and true or false
        mouse.decided = true
        if mouse.on == v then return end
        mouse.on = v
        if v then
            local w, h = g.getDimensions(); mouse.x, mouse.y = w / 2, h / 2
            gp.axes.leftx, gp.axes.lefty = 0, 0
        else
            for b in pairs(mouse.down) do mouse.down[b] = nil; love.event.push("mousereleased", mouse.x, mouse.y, b, false, 1) end
        end
        PSP_LOG("mouse: " .. (v and "on" or "off") .. " (" .. why .. ")")
        if native.lastrun then native.lastrun("note", "mouse " .. (v and "on" or "off") .. " (" .. why .. ")") end
        publish()
    end
    mouse.set_on = set_on
    -- after a live controls reload: the new file's mouse / stick start state, unless the owner chose with Select+R
    function mouse.apply_ctl()
        if cfg_mode or not CTL then return end
        if CTL.mouse == "on" or (CTL.mouse ~= "off" and CTL.stick == "mouse") then set_on(true, "controls.cfg")
        elseif CTL.mouse == "off" then set_on(false, "controls.cfg") end
    end
    if cfg_mode == "on" then set_on(true, "mouse.cfg") elseif cfg_mode == "off" then mouse.decided = true
    elseif CTL and (CTL.mouse == "on" or (CTL.mouse ~= "off" and CTL.stick == "mouse")) then set_on(true, "controls.cfg")
    elseif CTL and CTL.mouse == "off" then mouse.decided = true
    elseif PSP_CONFIG.mouse == true then set_on(true, "psp_config")
    elseif PSP_CONFIG.mouse == false then mouse.decided = true end
    publish()
    function mouse.toggle()
        set_on(not mouse.on, "Select+R")
        cfg_mode = mouse.on and "on" or "off"
        local o = io.open("mouse.cfg", "w"); if o then o:write(mouse.on and "on\n" or "off\n"); o:close() end
    end
    local function used() if not mouse.decided and not mouse.used then mouse.used = true end end
    -- with the pointer off the game sees it in the middle of the screen (not at 0, 0): games that aim or pan the
    -- camera by the pointer's offset from the centre (ARR World) then look straight ahead
    local function pos()
        if mouse.on then return mouse.x, mouse.y end
        local w, h = g.getDimensions()
        return w / 2, h / 2
    end
    m.getPosition = function() used(); return pos() end
    m.getX = function() used(); return (pos()) end
    m.getY = function() used(); local _, y = pos(); return y end
    m.setPosition = function(x, y) mouse.x, mouse.y = tonumber(x) or mouse.x, tonumber(y) or mouse.y end
    m.setX = function(x) mouse.x = tonumber(x) or mouse.x end
    m.setY = function(y) mouse.y = tonumber(y) or mouse.y end
    m.isDown = function(...)
        used()
        for i = 1, select("#", ...) do
            local b = select(i, ...)
            if type(b) == "table" then for _, bb in ipairs(b) do if mouse.down[bb] then return true end end
            elseif mouse.down[b] then return true end
        end
        return false
    end
    m.setVisible = function(v) mouse.visible = v and true or false end
    m.isVisible = function() return mouse.on and mouse.visible end
    m.newCursor = function(src, hx, hy)
        local ok, img = pcall(g.newImage, src)
        return { _img = ok and img or nil, hx = tonumber(hx) or 0, hy = tonumber(hy) or 0, type = function() return "Cursor" end,
                 typeOf = function(_, t) return t == "Cursor" or t == "Object" end, release = function() end }
    end
    m.setCursor = function(c) mouse.cursor = c end
    m.getCursor = function() return mouse.cursor end
    m.getSystemCursor = function() return { _system = true, type = function() return "Cursor" end } end
    m.isCursorSupported = function() return true end
    m.hasCursor = function() return true end
end
local function mouse_auto()   -- not decided yet: the game reads the mouse?
    if mouse.used or love.mousepressed or love.mousereleased or love.mousemoved or love.wheelmoved then
        mouse.set_on(true, mouse.used and "game reads love.mouse" or "mouse callbacks")
    end
end
local m_last_t
local function mouse_step(mask, prev, lx, ly)
    local t = love.timer.getTime()
    local dt = m_last_t and math.min(t - m_last_t, 0.1) or 0
    m_last_t = t
    local mag = math.sqrt(lx * lx + ly * ly)
    if mag > 0.18 then
        -- screen pixels per second: slow near the deadzone for aiming, up to ~420 px/s at full tilt
        local k = (mag - 0.18) / 0.82; if k > 1 then k = 1 end
        local speed = (40 + 380 * k * k) / g._viewScale()
        local w, h = g.getDimensions()
        local nx = math.max(0, math.min(w - 1, mouse.x + lx / mag * speed * dt * k))
        local ny = math.max(0, math.min(h - 1, mouse.y + ly / mag * speed * dt * k))
        local dx, dy = nx - mouse.x, ny - mouse.y
        if dx ~= 0 or dy ~= 0 then
            mouse.x, mouse.y = nx, ny
            love.event.push("mousemoved", nx, ny, dx, dy, false)
        end
    end
    if CTL then return end   -- controls.cfg: the mouse buttons are its mouse.<INPUT> actions
    for _, b in ipairs({ { 0x4000, 1 }, { 0x2000, 2 } }) do
        local was, now = bit.band(prev, b[1]) ~= 0, bit.band(mask, b[1]) ~= 0
        if was ~= now then
            mouse.down[b[2]] = now or nil
            love.event.push(now and "mousepressed" or "mousereleased", mouse.x, mouse.y, b[2], false, 1)
        end
    end
end
-- the pointer, drawn last in the frame in the game's coordinates (see g.present)
local arrow = { 0, 0, 0, 11, 3, 8, 5, 12, 7, 11, 5, 7, 9, 7 }
function g._drawCursor()
    if not mouse.on or not mouse.visible then return end
    local c = mouse.cursor
    if c and c._system == nil and not c._img then return end
    local r, gg, b, a = g.getColor()
    local sc = g.getCanvas and g.getCanvas()
    if sc then g.setCanvas() end
    g.push(); g.origin()
    local k = 1 / g._viewScale()
    if c and c._img then
        g.setColor(1, 1, 1, 1)
        g.draw(c._img, mouse.x - c.hx * k, mouse.y - c.hy * k, 0, k, k)
    else
        local pts, out = {}, {}
        for i = 1, #arrow, 2 do pts[i] = mouse.x + arrow[i] * k; pts[i + 1] = mouse.y + arrow[i + 1] * k end
        g.setColor(0, 0, 0, 1); g.polygon("line", pts)
        g.setColor(1, 1, 1, 1); g.polygon("fill", pts)
        g.setColor(0, 0, 0, 1); g.polygon("line", pts)
    end
    g.pop()
    g.setColor(r, gg, b, a)
end
-- controls.cfg: an input goes down / up; the actions run at the press are the ones undone at the release
local ctl_input, ctl_release_all
do
    local held, loud, pads, active = {}, {}, {}, {}
    local function key(k, down, quiet)
        held[k] = (held[k] or 0) + (down and 1 or -1); if held[k] <= 0 then held[k] = nil end
        if quiet then return end
        local n = (loud[k] or 0) + (down and 1 or -1)
        loud[k] = n > 0 and n or nil
        if (down and n == 1) or (not down and n <= 0) then event.push(down and "keypressed" or "keyreleased", k, k, false) end
    end
    local function run(a, down)
        local kind, arg = a[1], a[2]
        if kind == "pad" then
            local n = (pads[arg] or 0) + (down and 1 or -1)
            pads[arg] = n > 0 and n or nil
            if (down and n == 1) or (not down and n <= 0) then btn_event(arg, down) end
        elseif kind == "key" then key(arg, down, a[3])
        elseif kind == "mouse" then
            local b = tonumber(arg)
            if b then mouse.down[b] = down or nil; event.push(down and "mousepressed" or "mousereleased", mouse.x, mouse.y, b, false, 1) end
        elseif kind == "wheel" then
            if down then event.push("wheelmoved", 0, arg == "down" and -1 or 1) end
        elseif kind == "axis" then
            local name, sign = arg:match("^(%a+)([+-]?)$")
            if name and gp.axes[name] then
                local v = down and (sign == "-" and -1 or 1) or 0
                -- held by a button: the stick feed below leaves this axis alone until release
                gp.axis_held = gp.axis_held or {}
                gp.axis_held[name] = down and v or nil
                if gp.axes[name] ~= v then gp.axes[name] = v; event.push("gamepadaxis", joy, name, v) end
            end
        elseif kind == "sys" and down then
            if arg == "screen" and g._cycleView then g._cycleView() elseif arg == "mouse" then mouse.toggle() end
        end
    end
    ctl_input = function(m, down)
        if down then
            local list = {}
            for _, a in ipairs(CTL.act[m]) do list[#list + 1] = a end
            if mouse.on then for _, a in ipairs(CTL.mouse_act[m]) do list[#list + 1] = a end end
            active[m] = list
            for _, a in ipairs(list) do run(a, true) end
        else
            local list = active[m]; active[m] = nil
            if list then for _, a in ipairs(list) do run(a, false) end end
        end
    end
    -- the inputs down now (under the map they were pressed with) all go up: before a live reload
    ctl_release_all = function()
        for m in pairs(active) do ctl_input(m, false) end
    end
    -- love.keyboard answers from the controls.cfg keys while the current file sends any (CTL.keys), else as before
    local function down(...)
        for i = 1, select("#", ...) do
            local k = select(i, ...)
            if type(k) == "table" then for _, kk in ipairs(k) do if held[kk] then return true end end
            elseif held[k] then return true end
        end
        return false
    end
    local kb = love.keyboard
    local o_down, o_sdown, o_has = kb.isDown, kb.isScancodeDown, kb.hasKeyboard
    kb.isDown = function(...) if CTL and CTL.keys then return down(...) end return o_down(...) end
    kb.isScancodeDown = function(...) if CTL and CTL.keys then return down(...) end return o_sdown(...) end
    kb.hasKeyboard = function() if CTL and CTL.keys then return true end return o_has() end
end
-- live reload (stage 3): what the old map holds goes up, the new file is read and applied (buttons, stick, mouse
-- start state); the PSP buttons held at the swap stay ignored until let go (ctl_block), so nothing sticks down and
-- nothing is pressed twice
local ctl_block = 0
local function ctl_reload()
    if CTL then ctl_release_all()
    else
        for _, b in ipairs(BUTTONS) do
            if bit.band(prev_mask, b[1]) ~= 0 and b[1] ~= 0x1 and gp.down[b[2]] then btn_event(b[2], false) end
        end
    end
    for b in pairs(mouse.down) do mouse.down[b] = nil; event.push("mousereleased", mouse.x, mouse.y, b, false, 1) end
    gp.axis_held = nil
    prev_mask, sel_chord, l_eaten, r_eaten = 0, false, false, false
    ctl_block = 0x7fffffff
    CTL = ctl_build(N.controls(PSP_GAME_DIR or "."), true)
    PSP_CONTROLS = CTL
    if PSP_CONTROLS_SEEN then PSP_CONTROLS_SEEN(CTL) end
    mouse.apply_ctl()
    axis_event("leftx", 0); axis_event("lefty", 0)
    local line = "controls: reloaded (preset " .. (CTL and tostring(CTL.preset) or "built-in") .. ")"
    PSP_LOG(line)
    if native.lastrun then native.lastrun("note", line) end
end
local sent_added = false
function event.pump()
    if not sent_added then sent_added = true; event.push("joystickadded", joy) end
    frame_no = frame_no + 1
    local mask, lx, ly = N.pad()
    if N.controls_changed and N.controls_changed() then ctl_reload() end
    if CTL then
        local st = CTL.stick
        if st == "off" then lx, ly = 0, 0
        elseif st == "dpad" and not mouse.on then
            -- the stick is the d-pad inputs (half tilt)
            if ly < -0.5 then mask = mask + (bit.band(mask, 0x10) == 0 and 0x10 or 0) end
            if ly > 0.5 then mask = mask + (bit.band(mask, 0x40) == 0 and 0x40 or 0) end
            if lx < -0.5 then mask = mask + (bit.band(mask, 0x80) == 0 and 0x80 or 0) end
            if lx > 0.5 then mask = mask + (bit.band(mask, 0x20) == 0 and 0x20 or 0) end
            lx, ly = 0, 0
        end
    end
    if ctl_block ~= 0 then ctl_block = bit.band(ctl_block, mask); mask = mask - bit.band(mask, ctl_block) end
    if not mouse.decided and frame_no > 1 then mouse_auto() end
    if mouse.on then
        mouse_step(mask, prev_mask, lx, ly)
        -- L / R: the wheel (not with Select: Select+L / Select+R are chords; controls.cfg: its mouse.L / mouse.R)
        if not CTL and bit.band(mask, 0x1) == 0 then
            if bit.band(mask, 0x100) ~= 0 and bit.band(prev_mask, 0x100) == 0 then love.event.push("wheelmoved", 0, 1) end
            if bit.band(mask, 0x200) ~= 0 and bit.band(prev_mask, 0x200) == 0 then love.event.push("wheelmoved", 0, -1) end
        end
    end
    for _, b in ipairs(BUTTONS) do
        local was, now = bit.band(prev_mask, b[1]) ~= 0, bit.band(mask, b[1]) ~= 0
        if was ~= now then
            local bit1 = b[1]
            if bit1 == 0x1 then
                -- Select is a chord key: Select+L cycles the view mode (no Select for the game then); alone, the game
                -- gets its press and release when Select is let go
                if now then sel_chord = false
                elseif not sel_chord then
                    if CTL then ctl_input(0x1, true); ctl_input(0x1, false)
                    else btn_event("back", true); btn_event("back", false) end
                end
            elseif bit1 == 0x100 and bit.band(mask, 0x1) ~= 0 and now then
                sel_chord = true; l_eaten = true
                if g._cycleView then g._cycleView() end
            elseif bit1 == 0x100 and not now and l_eaten then
                l_eaten = false
            elseif bit1 == 0x200 and bit.band(mask, 0x1) ~= 0 and now then
                sel_chord = true; r_eaten = true
                mouse.toggle()
            elseif bit1 == 0x200 and not now and r_eaten then
                r_eaten = false
            elseif CTL then
                ctl_input(bit1, now)
            else
                btn_event(b[2], now)
            end
        end
    end
    prev_mask = mask
    -- with the mouse on, the stick still feeds the axes of a game that reads them (it moves with the stick there)
    if (not mouse.on or axes_read or love.gamepadaxis or love.joystickaxis) and not (CTL and CTL.stick ~= "analog" and CTL.stick ~= "mouse") then
        local ah = gp.axis_held
        if not (ah and ah.leftx) then axis_event("leftx", lx) end
        if not (ah and ah.lefty) then axis_event("lefty", ly) end
    end
    if autoplay_co and coroutine.status(autoplay_co) ~= "dead" then
        local ok, err = coroutine.resume(autoplay_co)
        if not ok then PSP_LOG("autoplay error: " .. tostring(err)); autoplay_co = nil end
    end
    if autoplay then
        for _, a in ipairs(autoplay) do
            if a[1] == frame_no then btn_event(a[3], a[2] == "press") end
        end
    end
    thread._step()
end


if PSP_STEP then PSP_STEP("love_psp: extra API") end
-- ----------------------------------------------------------------------- extra API (third-party games)
do
    local g, noop = love.graphics, function() end
    function g.ellipse(mode, x, y, rx, ry, segs)
        if N.ellipse then return N.ellipse(mode == "fill", x, y, rx, ry or rx, segs or 24, g.getLineWidth()) end
        segs = segs or 24
        local pts = {}
        for i = 0, segs - 1 do local a = i / segs * 2 * math.pi; pts[#pts + 1] = x + cos(a) * rx; pts[#pts + 1] = y + sin(a) * (ry or rx) end
        g.polygon(mode, pts)
    end
    -- stencil: the GE's stencil is the framebuffer alpha (native.stencil_*, see engine.c): 8 bits on the screen,
    -- 2 bits in a canvas
    if N.stencil_begin then
        local OPS = { replace = 0, increment = 1, decrement = 2, incrementwrap = 3, decrementwrap = 4, invert = 5 }
        -- LÖVE compares the pixel's stencil to the value; the GE compares the value to the pixel: the order turns round
        local GE = { never = 0, always = 1, equal = 2, notequal = 3, less = 6, lequal = 7, greater = 4, gequal = 5 }
        local test_mode, test_value = "always", 0
        function g.stencil(fn, action, value, keepvalues)
            N.stencil_begin(OPS[action or "replace"] or 0, tonumber(value) or 1, keepvalues and true or false)
            local ok, err = pcall(fn)
            N.stencil_end()
            if not ok then error(err, 0) end
        end
        function g.setStencilTest(mode, value)
            if mode == nil or mode == "always" then test_mode, test_value = "always", 0; N.stencil_test(); return end
            local f = GE[mode]
            if not f then error("Invalid compare mode: " .. tostring(mode), 2) end
            test_mode, test_value = mode, tonumber(value) or 0
            N.stencil_test(f, test_value)
        end
        function g.getStencilTest() return test_mode, test_value end
        -- LÖVE 0.9 / 0.10: setStencil(fn) / setInvertedStencil(fn) draw where fn drew (or did not)
        function g.setStencil(fn) if fn then g.stencil(fn, "replace", 1); g.setStencilTest("greater", 0) else g.setStencilTest() end end
        function g.setInvertedStencil(fn) if fn then g.stencil(fn, "replace", 1); g.setStencilTest("equal", 0) else g.setStencilTest() end end
        love._backend.features.stencil = true
    else
        g.stencil, g.setStencilTest, g.getStencilTest = function(fn) end, noop, function() return "always", 0 end
        love._backend.features.stencil = false
    end
    g.flushBatch = noop
    -- an inert fallback for a host that does not load extras.lua; extras.lua replaces it with the shared ParticleSystem
    g.newParticleSystem = function() return setmetatable({ _stub = true }, { __index = function() return noop end }) end
    love._backend.features.particles = "basic"
    love.filesystem.getRealDirectory = function() return GAME end
    love.filesystem.newFileData = function(data, name)
        if name == nil then  -- newFileData(filepath)
            local path = data
            data = love.filesystem.read(path)
            if not data then error("Could not open file " .. tostring(path), 2) end
            name = path
        end
        local fd = { _data = data }
        function fd:getString() return data end
        function fd:getSize() return #data end
        function fd:getFilename() return name end
        function fd:getPointer() return data end  -- the ffi shim (psp_ffi.lua) accepts a Lua string as a pointer
        function fd:type() return "FileData" end
        function fd:release() end
        return fd
    end
    love.image = love.image or {}
    -- GPU-compressed textures (DDS / KTX / PKM / ASTC): the GE has none of these formats
    love.image.isCompressed = love.image.isCompressed or function() return false end
    love.image.newCompressedData = love.image.newCompressedData or function(f)
        error("Could not parse compressed data: compressed textures are not supported on the PSP", 2)
    end
    love.image.newImageData = function(a, h)
        if type(a) == "string" or (type(a) == "table" and a.getString) then   -- path or FileData
            local p = type(a) == "string" and resolve(a) or nil
            if not p then error("Could not open file " .. tostring(a), 2) end
            local o = orig_size(p)
            local ae = atlas_for(p)   -- an atlas cut into pages: its whole picture
            local tex, w, ht = N.image_load(ae and ae.full or p, o and o[1], o and o[2])
            if not tex then error("Could not decode image " .. p .. ": " .. tostring(w), 2) end
            return setmetatable({ _tex = tex, w = w, h = ht }, love.graphics._ImageData)
        end
        return setmetatable({ w = a, h = h }, love.graphics._ImageData)      -- blank: size only
    end
    love.window.minimize = noop
    -- modules LÖVE always has but the PSP engine doesn't implement: present (empty), so games that keep a reference
    -- (font = love.font) or store their own fields in them (font.main = …) still start
    love.font = love.font or {}
    -- love.font: Rasterizer / GlyphData over the engine's fonts. A Rasterizer holds the Font it describes, so metrics
    -- come from the same rasterisation the game draws with; glyph bitmaps stay in the engine (GlyphData has the
    -- metrics and an empty pixel string).
    do
        local Rasterizer = {}; Rasterizer.__index = Rasterizer; PSP_LEAF_CLASS(Rasterizer)
        local GlyphData = {}; GlyphData.__index = GlyphData; PSP_LEAF_CLASS(GlyphData)
        g._Rasterizer = Rasterizer
        local function utf8char(c)
            if c < 0x80 then return string.char(c) end
            return utf8 and utf8.char and utf8.char(c) or string.char(c % 256)
        end
        local function rast(font, kind) return setmetatable({ _font = font, _kind = kind }, Rasterizer) end
        local F = love.font
        function F.newTrueTypeRasterizer(a, b)
            if type(a) == "number" or a == nil then return rast(g.newFont(a or 12), "truetype") end
            if type(a) == "table" and a.getFilename then a = a:getFilename() end
            return rast(g.newFont(a, b or 12), "truetype")
        end
        function F.newBMFontRasterizer(path, imgs) return rast(g.newFont(path), "bmfont") end
        function F.newImageRasterizer(img, glyphs, extra) return rast(g.newImageFont(img, glyphs, extra), "image") end
        function F.newRasterizer(a, b, ...)
            if type(a) == "string" and a:lower():match("%.fnt$") then return F.newBMFontRasterizer(a, b) end
            if type(a) == "table" and getmetatable(a) ~= nil and type(b) == "string" then return F.newImageRasterizer(a, b, ...) end
            return F.newTrueTypeRasterizer(a, b)
        end
        function F.newGlyphData(r, glyph) return r:getGlyphData(glyph) end
        function Rasterizer:getAscent() return self._font:getAscent() end
        function Rasterizer:getDescent() return self._font:getDescent() end
        function Rasterizer:getHeight() return self._font:getHeight() end
        function Rasterizer:getLineHeight() return self._font:getHeight() * (self._font:getLineHeight() or 1) end
        function Rasterizer:getAdvance() return self._font:getWidth("M") end
        function Rasterizer:hasGlyphs(...) return self._font:hasGlyphs(...) end
        function Rasterizer:getGlyphCount()
            if not self._count then
                local n = 0
                for c = 32, 0x2FFF do if self._font:hasGlyphs(utf8char(c)) then n = n + 1 end end
                self._count = n
            end
            return self._count
        end
        function Rasterizer:getGlyphData(glyph)
            local ch = type(glyph) == "number" and utf8char(glyph) or tostring(glyph)
            local f = self._font
            local w = f:getWidth(ch)
            local cp = type(glyph) == "number" and glyph or (utf8 and utf8.codepoint and utf8.codepoint(ch, 1)) or ch:byte(1)
            return setmetatable({ _ch = ch, _cp = cp, _w = w, _h = f:getHeight(), _asc = f:getAscent() }, GlyphData)
        end
        function Rasterizer:type() return "Rasterizer" end
        function Rasterizer:typeOf(t) return t == "Rasterizer" or t == "Object" end
        function Rasterizer:release() return true end
        function GlyphData:getGlyph() return self._cp end
        function GlyphData:getGlyphString() return self._ch end
        function GlyphData:getAdvance() return self._w end
        function GlyphData:getWidth() return self._w end
        function GlyphData:getHeight() return self._h end
        function GlyphData:getDimensions() return self._w, self._h end
        function GlyphData:getBearing() return 0, self._asc end
        function GlyphData:getBoundingBox() return 0, 0, self._w, self._h end
        function GlyphData:getFormat() return "la8" end
        function GlyphData:getString() return "" end
        function GlyphData:getSize() return 0 end
        function GlyphData:clone() return setmetatable({ _ch = self._ch, _cp = self._cp, _w = self._w, _h = self._h, _asc = self._asc }, GlyphData) end
        function GlyphData:type() return "GlyphData" end
        function GlyphData:typeOf(t) return t == "GlyphData" or t == "Data" or t == "Object" end
        function GlyphData:release() return true end
        -- newFont(rasterizer): the Font it holds
        local newFont = g.newFont
        function g.newFont(a, ...)
            if type(a) == "table" and getmetatable(a) == Rasterizer then return a._font end
            return newFont(a, ...)
        end
    end
    love.video = love.video or {}
    -- (love.mouse.isCursorSupported: the virtual mouse answers)
    love.keyboard.getKeyFromScancode = function(sc) return sc end
    love.keyboard.getScancodeFromKey = function(k) return k end
    -- the PSP pad is always a known gamepad: report a mapping so games skip their "unsupported device" setup
    love.joystick.getGamepadMappingString = function(guid) return tostring(guid) .. ",PSP,a:b0,b:b1,x:b2,y:b3,back:b4,start:b5,leftshoulder:b6,rightshoulder:b7,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,leftx:a0,lefty:a1," end
    love.joystick.setGamepadMapping = function() return true end
    love.joystick.loadGamepadMappings = noop
    love.joystick.saveGamepadMappings = function() return "" end
    love.audio.newQueueableSource = function() return setmetatable({ _stub = true }, Stub) end
    -- love.data.encode/decode: base64 and hex
    love.data.encode = function(_, fmt, data) if fmt == "hex" then return (data:gsub(".", function(c) return ("%02x"):format(c:byte()) end)) end return N.b64encode(data) end
    love.data.decode = function(_, fmt, data) if fmt == "hex" then return (data:gsub("%x%x", function(h) return string.char(tonumber(h, 16)) end)) end return N.b64decode(data) end
end

-- love.handlers holds a real entry per LÖVE event, like LÖVE's boot.lua: libraries enumerate it with pairs() to learn the
-- callback names (hump.gamestate registerEvents hooks only the names it finds, so an empty table left every scene
-- without keypressed / gamepadpressed). Any other event name still dispatches through __index.
local function handler(name) return function(...) local f = love[name]; if f then return f(...) end end end
love.handlers = setmetatable({}, { __index = function(_, name) return handler(name) end })
for _, name in ipairs({ "keypressed", "keyreleased", "textinput", "textedited", "mousemoved", "mousepressed", "mousereleased",
    "wheelmoved", "touchpressed", "touchreleased", "touchmoved", "joystickpressed", "joystickreleased", "joystickaxis",
    "joystickhat", "gamepadpressed", "gamepadreleased", "gamepadaxis", "joystickadded", "joystickremoved", "focus",
    "mousefocus", "visible", "quit", "threaderror", "resize", "filedropped", "directorydropped", "lowmemory",
    "displayrotated" }) do
    love.handlers[name] = handler(name)
end

love.quit = nil
function love.run_unused() end
