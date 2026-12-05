-- API the native backend gains from the wrapper's shared modules and from small additions of its own, loaded
-- after love_psp.lua and shared.lua:
--   SpriteBatch, ParticleSystem (with size, colour and spin curves)    shared core/spritebatch.lua, core/particles.lua
--   points, arc, line style, line join, point size, colour mask, depth mode, wireframe and friends, intersectScissor,
--   getStackDepth, getStats
--   love.filesystem.newFile and the File object, the path getters
--   love.event.wait, love.math.getRandomState / setRandomState
--   do-nothing answers for window, mouse, touch, audio effect, system and keyboard functions a game may probe

local N = native
local getmetatable = PSP_RAW_GETMETATABLE or getmetatable   -- the real class (love_psp.lua: PSP_LEAF_CLASS)
local PSP_LEAF_CLASS = PSP_LEAF_CLASS or function(C) return C end   -- love_psp.lua's, when loaded
local g = love.graphics
local noop = function() end

-- ── shared draw objects ──────────────────────────────────────────
lv1lua.load("LOVE-WrapLua/core/drawobject.lua")
lv1lua.load("LOVE-WrapLua/core/spritebatch.lua")
lv1lua.load("LOVE-WrapLua/core/particles.lua")
if g._newSpriteBatchNative then g.newSpriteBatch = g._newSpriteBatchNative end   -- the C batch (love_psp.lua)

-- ── Mesh ─────────────────────────────────────────────────────────
-- Vertices live in one flat table (x, y, u, v, r, g, b, a per vertex) that native.draw_mesh reads directly. Only the
-- default vertex format is supported; a texture must be a single tile (up to 512x512).
local MESH_MODES = { fan = 1, strip = 2, triangles = 3 }
local Mesh = {}; Mesh.__index = Mesh; PSP_LEAF_CLASS(Mesh)
local MESH_DEFAULT = { 0, 0, 0, 0, 1, 1, 1, 1 }

local function isDefaultFormat(f)
    return type(f[1]) == "table" and f[1][1] == "VertexPosition" and f[1][3] == 2 and f[2] and f[2][1] == "VertexTexCoord"
        and f[2][3] == 2 and f[3] and f[3][1] == "VertexColor" and f[3][3] == 4 and f[4] == nil
end

local function writeVertex(flat, i, v)
    local base = (i - 1) * 8
    for k = 1, 8 do
        local x = v[k]
        if x == nil then x = MESH_DEFAULT[k] end
        flat[base + k] = x
    end
end

function g.newMesh(a, b, c, d)
    local vertices, mode = a, b
    if type(a) == "table" and type(a[1]) == "table" and type(a[1][1]) == "string" then
        if not isDefaultFormat(a) then
            error("love.graphics.newMesh: only the default vertex format (VertexPosition, VertexTexCoord, VertexColor) is supported", 2)
        end
        vertices, mode = b, c
    end
    mode = mode or "fan"
    if not MESH_MODES[mode] then error("Invalid mesh draw mode: " .. tostring(mode), 2) end
    local flat, count = {}, 0
    if type(vertices) == "number" then
        count = vertices
        for i = 1, count do writeVertex(flat, i, MESH_DEFAULT) end
    elseif type(vertices) == "table" then
        count = #vertices
        for i = 1, count do writeVertex(flat, i, vertices[i]) end
    else
        error("love.graphics.newMesh: expected a vertex table or a vertex count", 2)
    end
    return lv1lua.util.registerDrawObject(setmetatable({ _flat = flat, _n = count, _mode = mode }, Mesh))
end

function Mesh:type() return "Mesh" end
function Mesh:typeOf(t) return t == "Mesh" or t == "Drawable" or t == "Object" end
function Mesh:getVertexCount() return self._n end
function Mesh:setDrawMode(m)
    if not MESH_MODES[m] then error("Invalid mesh draw mode: " .. tostring(m), 2) end
    self._mode = m
end
function Mesh:getDrawMode() return self._mode end
function Mesh:setTexture(t) self._tex = t end
function Mesh:getTexture() return self._tex end
function Mesh:setVertex(i, ...)
    if i < 1 or i > self._n then error("Invalid vertex index: " .. tostring(i), 2) end
    local v = ...
    if type(v) ~= "table" then v = { ... } end
    writeVertex(self._flat, i, v)
end
function Mesh:getVertex(i)
    if i < 1 or i > self._n then error("Invalid vertex index: " .. tostring(i), 2) end
    local f, base = self._flat, (i - 1) * 8
    return f[base + 1], f[base + 2], f[base + 3], f[base + 4], f[base + 5], f[base + 6], f[base + 7], f[base + 8]
end
function Mesh:setVertices(list, start)
    start = start or 1
    if start < 1 or start + #list - 1 > self._n then error("Too many vertices for this Mesh", 2) end
    for i = 1, #list do writeVertex(self._flat, start + i - 1, list[i]) end
end
function Mesh:getVertices()
    local out = {}
    for i = 1, self._n do out[i] = { self:getVertex(i) } end
    return out
end
function Mesh:setVertexMap(map, ...)
    if map == nil then self._map = nil; return end
    if type(map) ~= "table" then map = { map, ... } end
    local copy = {}
    for i = 1, #map do
        local vi = map[i]
        if vi < 1 or vi > self._n then error("Invalid vertex map value: " .. tostring(vi), 2) end
        copy[i] = vi
    end
    self._map = copy
end
function Mesh:getVertexMap()
    if not self._map then return nil end
    local out = {}
    for i = 1, #self._map do out[i] = self._map[i] end
    return out
end
function Mesh:setDrawRange(min, count)
    if min == nil then self._min, self._count = nil, nil; return end
    self._min, self._count = min, count
end
function Mesh:getDrawRange() return self._min, self._count end
function Mesh:setAttributeEnabled() end
function Mesh:isAttributeEnabled() return true end
function Mesh:attachAttribute() end
function Mesh:detachAttribute() end
function Mesh:flush() end
function Mesh:release() self._flat = {}; self._n = 0; return true end
function Mesh:_draw(x, y, r, sx, sy, ox, oy)
    local tex = self._tex
    if tex ~= nil then
        if tex._null then return end
        tex = tex._tex
    end
    local map = self._map
    local total = map and #map or self._n
    local first, last = 1, total
    if self._min then first = self._min; last = math.min(total, first + (self._count or total) - 1) end
    lv1lua.core.withDrawTransform(x, y, r, sx, sy, ox, oy, function()
        N.draw_mesh(tex, self._flat, MESH_MODES[self._mode], map, first, last)
    end)
end

-- ── graphics state kept for the getters ──────────────────────────
local st = {
    lineStyle = "smooth", lineJoin = "miter", pointSize = 1, wireframe = false, depthMode = "always",
    depthWrite = false, cullMode = "none", winding = "ccw", mask = { true, true, true, true },
}
function g.setLineStyle(s)
    if s ~= "smooth" and s ~= "rough" then error("Invalid line style: " .. tostring(s), 2) end
    st.lineStyle = s
end
function g.getLineStyle() return st.lineStyle end
function g.setLineJoin(j)
    if j ~= "none" and j ~= "miter" and j ~= "bevel" then error("Invalid line join: " .. tostring(j), 2) end
    st.lineJoin = j
end
function g.getLineJoin() return st.lineJoin end
function g.setPointSize(size) st.pointSize = size or 1 end
function g.getPointSize() return st.pointSize end
function g.setWireframe(b) st.wireframe = b and true or false end
function g.isWireframe() return st.wireframe end
function g.setColorMask(r, gr, b, a)
    if r == nil then st.mask = { true, true, true, true } else st.mask = { r and true or false, gr and true or false, b and true or false, a and true or false } end
end
function g.getColorMask() return st.mask[1], st.mask[2], st.mask[3], st.mask[4] end
function g.setDepthMode(mode, write) st.depthMode = mode or "always"; st.depthWrite = write and true or false end
function g.getDepthMode() return st.depthMode, st.depthWrite end
function g.setMeshCullMode(m) st.cullMode = m or "none" end
function g.getMeshCullMode() return st.cullMode end
function g.setFrontFaceWinding(w) st.winding = w or "ccw" end
function g.getFrontFaceWinding() return st.winding end
function g.discard() end
function g.validateShader() return true, "" end
function g.getCanvasFormats() return { normal = true } end
function g.getImageFormats() return { normal = true } end
function g.getTextureTypes() return { ["2d"] = true, volume = false, array = false, cube = false } end

function g.getStackDepth() return N.stack_depth and N.stack_depth() or 0 end
function g.getStats()
    return { drawcalls = 0, drawcallsbatched = 0, canvasswitches = 0, texturememory = N.tex_mem and N.tex_mem() or 0,
             images = 0, canvases = 0, fonts = 0, shaderswitches = 0 }
end

-- intersectScissor(x, y, w, h): shrinks the active scissor to its overlap with the rectangle.
function g.intersectScissor(x, y, w, h)
    local cx, cy, cw, ch = g.getScissor()
    if not cx then return g.setScissor(x, y, w, h) end
    local x1, y1 = math.max(x, cx), math.max(y, cy)
    local x2, y2 = math.min(x + w, cx + cw), math.min(y + h, cy + ch)
    g.setScissor(x1, y1, math.max(0, x2 - x1), math.max(0, y2 - y1))
end

-- ── points ───────────────────────────────────────────────────────
-- points(x1, y1, x2, y2, ...), points({ x1, y1, x2, y2, ... }) or points({ {x, y, r, g, b, a}, ... }); each point
-- is a square of the current point size centred on the position.
function g.points(...)
    local first = ...
    local size = st.pointSize
    local half = size / 2
    local fill = N.fill_rect
    if type(first) ~= "table" then
        local n = select("#", ...)
        local t = { ... }
        for i = 1, n - 1, 2 do fill(t[i] - half, t[i + 1] - half, size, size) end
        return
    end
    if type(first[1]) == "table" then                       -- per-point colour
        local pr, pg, pb, pa = g.getColor()
        for i = 1, #first do
            local p = first[i]
            if p[3] then g.setColor(p[3], p[4], p[5], p[6] or (love._compat and 255 or 1)) end
            fill(p[1] - half, p[2] - half, size, size)
        end
        g.setColor(pr, pg, pb, pa)
        return
    end
    for i = 1, #first - 1, 2 do fill(first[i] - half, first[i + 1] - half, size, size) end
end

-- ── arc ──────────────────────────────────────────────────────────
-- arc(drawmode, arctype, x, y, radius, angle1, angle2 [, segments]); arctype "pie" (default), "open", "closed".
-- A filled arc of more than half a turn is not convex, so it is drawn as a fan of triangles.
function g.arc(mode, arctype, x, y, radius, a1, a2, segments)
    if type(arctype) == "number" then                       -- arc(mode, x, y, radius, a1, a2 [, segments])
        arctype, x, y, radius, a1, a2, segments = "pie", arctype, x, y, radius, a1, a2
    end
    arctype = arctype or "pie"
    segments = segments or 20
    local pts = {}
    for i = 0, segments do
        local a = a1 + (a2 - a1) * i / segments
        pts[#pts + 1] = x + math.cos(a) * radius
        pts[#pts + 1] = y + math.sin(a) * radius
    end
    if mode == "fill" then
        local n = #pts / 2
        for i = 2, n - 1 do
            g.polygon("fill", { x, y, pts[2 * i - 1], pts[2 * i], pts[2 * i + 1], pts[2 * i + 2] })
        end
        return
    end
    if arctype == "pie" then table.insert(pts, 1, y); table.insert(pts, 1, x) end
    for i = 1, #pts - 3, 2 do g.line(pts[i], pts[i + 1], pts[i + 2], pts[i + 3]) end
    if arctype ~= "open" then g.line(pts[#pts - 1], pts[#pts], pts[1], pts[2]) end
end

-- ── love.filesystem.newFile and File ─────────────────────────────
local fs = love.filesystem
local File = {}; File.__index = File; PSP_LEAF_CLASS(File)
local function open_path(path, mode)
    if mode == "r" then
        for _, prefix in ipairs({ fs.getSaveDirectory(), "game/" }) do
            local f = io.open(prefix .. path, "rb")
            if f then return f end
        end
        return nil
    end
    local dir = path:match("^(.*)/[^/]+$")
    if dir then fs.createDirectory(dir) end
    local f = io.open(fs.getSaveDirectory() .. path, mode == "a" and "ab" or "wb")
    if not f and mode == "a" then f = io.open(fs.getSaveDirectory() .. path, "wb") end
    return f
end
function fs.newFile(path, mode)
    local file = setmetatable({ _path = path, _mode = "c" }, File)
    if mode then
        local ok, err = file:open(mode)
        if not ok then return nil, err end
    end
    return file
end
-- After a sleep / wake the PSP's open file handles are dead: a File opened before it is reopened at its last
-- position on the next use (the AGS player's FileStream does the same).
local pgen = N.power_gen or function() return 0 end
local function alive(self)
    local f = self._f
    if not f or self._gen == pgen() then return f end
    pcall(f.close, f)
    local m = self._mode
    local nf = open_path(self._path, m == "r" and "r" or "a")
    if nf and m == "r" and (self._pos or 0) > 0 then nf:seek("set", self._pos) end
    self._f, self._gen = nf, pgen()
    if not nf then self._mode = "c" end
    return nf
end
local function mark(self) local f = self._f; if f then self._pos = f:seek("cur") or self._pos end end
-- Writing Files keep no card handle: the data collects in RAM and goes to the card through native.card_write on
-- flush / close (card-write safety: one writer, nothing while asleep or below the memory floor; deferred, not lost).
local CW = fs._cardWrite
local function wcommit(self)
    local b = self._wb
    if not b or (#b == 0 and not self._wfirst) then return true end
    local data = table.concat(b)
    self._wb = {}
    local ok = CW(fs.getSaveDirectory() .. self._path, data, not (self._wfirst and self._mode == "w"))
    self._wfirst = false
    if love.filesystem._saveChanged then love.filesystem._saveChanged() end
    return ok
end
function File:open(mode)
    if self._f or self._wb then return false, "File is already open" end
    if mode ~= "r" and mode ~= "w" and mode ~= "a" then error("Invalid file mode: " .. tostring(mode), 2) end
    if mode ~= "r" and love.filesystem._saveChanged then love.filesystem._saveChanged() end   -- cached stats (love_psp.lua)
    if mode ~= "r" and CW then
        local dir = self._path:match("^(.*)/[^/]+$")
        if dir then fs.createDirectory(dir) end
        self._wb, self._wfirst, self._wsize, self._mode = {}, true, 0, mode
        return true
    end
    local f = open_path(self._path, mode)
    if not f then return false, "Could not open file " .. self._path end
    self._f, self._mode, self._gen, self._pos = f, mode, pgen(), 0
    return true
end
function File:close()
    if self._wb then local ok = wcommit(self); self._wb = nil; self._mode = "c"; return ok end
    if self._f then self._f:close(); self._f = nil; self._mode = "c" end return true
end
function File:isOpen() return self._f ~= nil or self._wb ~= nil end
function File:getMode() return self._mode end
function File:getFilename() return self._path end
function File:getSize()
    if self._f then
        local here = self._f:seek("cur"); local size = self._f:seek("end"); self._f:seek("set", here); return size
    end
    local info = fs.getInfo(self._path)
    return info and info.size or 0
end
function File:read(a, b)
    alive(self)
    if not self._f or self._mode ~= "r" then return nil, "File is not opened for reading" end
    if a == "data" then a = b end
    local data
    if a == nil or a == "all" then data = self._f:read("*a") else data = self._f:read(a) end
    data = data or ""
    mark(self)
    return data, #data
end
function File:write(data, size)
    if self._wb then
        if type(data) ~= "string" then data = data:getString() end
        if size then data = data:sub(1, size) end
        self._wb[#self._wb + 1] = data; self._wsize = self._wsize + #data
        return true
    end
    alive(self)
    if not self._f or self._mode == "r" then return false, "File is not opened for writing" end
    if type(data) ~= "string" then data = data:getString() end
    if size then data = data:sub(1, size) end
    self._f:write(data)
    mark(self)
    return true
end
function File:lines()
    alive(self)
    if not self._f then return function() end end
    return function() return self._f:read("*l") end
end
function File:seek(pos)
    alive(self)
    if self._f then local ok = self._f:seek("set", pos) ~= nil; if ok then self._pos = pos end; return ok end
    return false
end
function File:tell() if self._wb then return self._wsize end return self._f and self._f:seek("cur") or -1 end
function File:isEOF()
    if not self._f then return true end
    local here = self._f:seek("cur")
    return here >= self._f:seek("end") and (self._f:seek("set", here) or true)
end
function File:flush() if self._wb then return wcommit(self) end if self._f then self._f:flush() end return true end
function File:setBuffer() return true end
function File:getBuffer() return "none", 0 end
function File:release() self:close(); return true end
function File:type() return "File" end
function File:typeOf(t) return t == "File" or t == "Object" end

fs.getSource = function() return "game/" end
fs.setSource = noop
fs.getUserDirectory = function() return fs.getSaveDirectory() end
fs.getAppdataDirectory = function() return fs.getSaveDirectory() end
fs.areSymlinksEnabled = function() return false end
fs.setSymlinksEnabled = noop
if not package.searchpath then
    function package.searchpath(name, path, sep, rep)
        name = name:gsub("%" .. (sep or "."), rep or "/")
        local tried = {}
        for t in path:gmatch("[^;]+") do
            local f = t:gsub("%?", name)
            local h = io.open(f, "rb")
            if h then h:close(); return f end
            tried[#tried + 1] = "\n\tno file '" .. f .. "'"
        end
        return nil, table.concat(tried)
    end
end
local require_path = "?.lua;?/init.lua"
fs.getRequirePath = function() return require_path end
fs.setRequirePath = function(p)
    require_path = tostring(p)
    local parts = {}
    for t in require_path:gmatch("[^;]+") do parts[#parts + 1] = "game/" .. t:gsub("^/+", "") end
    local tail = package.path:match(";%./%?%.lua.*$") or ""
    package.path = table.concat(parts, ";") .. tail
end
fs.getCRequirePath = function() return "" end
fs.setCRequirePath = noop

-- ── event.wait ───────────────────────────────────────────────────
-- Blocks until an event arrives; with no input source other than the pad, that means polling the queue.
function love.event.wait()
    for _ = 1, 600 do
        love.event.pump()
        local name, a, b, c, d, e, f = love.event.poll()()
        if name then return name, a, b, c, d, e, f end
        if love.timer and love.timer.sleep then love.timer.sleep(0.016) end
    end
end

-- ── random state ─────────────────────────────────────────────────
-- The C generator's state cannot be read, and counting draws would put a Lua call in front of every
-- love.math.random, so the state is the seed: setRandomState restarts the sequence from the seed it names.
do
    local seed = 0
    local setseed = love.math.setRandomSeed
    function love.math.setRandomSeed(s, s2)
        seed = (tonumber(s) or 0) + (tonumber(s2) or 0) * 4294967296
        return setseed(seed)
    end
    function love.math.getRandomState() return tostring(seed) end
    function love.math.setRandomState(state)
        local s = tonumber(state)
        if not s then error("Invalid random state: " .. tostring(state), 2) end
        seed = s
        setseed(s)
    end
end

-- ── stubs a game may probe ───────────────────────────────────────
local w = love.window
for _, name in ipairs({ "close", "maximize", "restore", "requestAttention", "setPosition", "setDisplaySleepEnabled" }) do
    w[name] = w[name] or noop
end
w.getPosition = w.getPosition or function() return 0, 0, 1 end
w.hasMouseFocus = w.hasMouseFocus or function() return false end
w.isMaximized = w.isMaximized or function() return false end
w.isMinimized = w.isMinimized or function() return false end
w.isDisplaySleepEnabled = w.isDisplaySleepEnabled or function() return false end
w.getDisplayName = w.getDisplayName or function() return "PSP" end
w.getDisplayOrientation = w.getDisplayOrientation or function() return "landscape" end
w.getIcon = w.getIcon or function() return nil end

local m = love.mouse
m.setX = m.setX or noop
m.setY = m.setY or noop
m.getCursor = m.getCursor or function() return nil end
m.getSystemCursor = m.getSystemCursor or function() return {} end

love.touch = love.touch or {}
love.touch.getPressure = love.touch.getPressure or function() return 0 end

local a = love.audio
for _, name in ipairs({ "getActiveEffects", "setEffect", "setMixWithSystem" }) do a[name] = a[name] or noop end
a.getEffect = a.getEffect or function() return nil end
a.getDopplerScale = a.getDopplerScale or function() return 1 end
a.getMaxSceneEffects = a.getMaxSceneEffects or function() return 0 end
a.getOrientation = a.getOrientation or function() return 0, 0, -1, 0, 1, 0 end
a.getVelocity = a.getVelocity or function() return 0, 0, 0 end

love.system.vibrate = love.system.vibrate or noop
package.loaded.love = package.loaded.love or love   -- require "love" (LÖVE preloads it)
love.touch = love.touch or {}
love.touch.getTouchCount = love.touch.getTouchCount or function() return #(love.touch.getTouches and love.touch.getTouches() or {}) end
-- LuaJIT (real LÖVE) lets a coroutine yield from inside pcall / xpcall; Lua 5.1 raises "attempt to yield across
-- metamethod/C-call boundary". Inside a coroutine, pcall runs its function in a coroutine of its own and passes
-- yields up; outside one (the main loop) the real pcall is used, so the common case costs nothing.
do
    local rpcall, rxpcall, running = pcall, xpcall, coroutine.running
    local create, resume, yield, status = coroutine.create, coroutine.resume, coroutine.yield, coroutine.status
    local function pass(co, handler, ok, ...)
        if not ok then
            if handler then return false, handler(...) end
            return false, ...
        end
        if status(co) == "dead" then return true, ... end
        return pass(co, handler, resume(co, yield(...)))
    end
    local function callable(f)
        if type(f) == "function" then return f end
        return function(...) return f(...) end
    end
    function pcall(f, ...)
        if not running() then return rpcall(f, ...) end
        local co = create(callable(f))
        return pass(co, nil, resume(co, ...))
    end
    function xpcall(f, handler, ...)
        if not running() then return rxpcall(f, handler) end
        local co = create(callable(f))
        return pass(co, handler, resume(co, ...))
    end
end
-- fields LÖVE itself sets that games read: love._os (an OS name), love._version*, love._modules (loaded modules)
love._os = love._os or (love.system.getOS and love.system.getOS()) or "PSP"
if not love._version and love.getVersion then
    local M, m, r = love.getVersion()
    love._version, love._version_major, love._version_minor, love._version_revision = M .. "." .. m .. "." .. r, M, m, r
end
if not love._modules then
    love._modules = {}
    for _, k in ipairs({ "audio", "data", "event", "filesystem", "font", "graphics", "image", "joystick", "keyboard",
                         "math", "mouse", "physics", "sound", "system", "thread", "timer", "touch", "video", "window" }) do
        if type(love[k]) == "table" and not rawget(love[k], "_psp_missing") then love._modules[k] = true end
    end
end
love.system.hasBackgroundMusic = love.system.hasBackgroundMusic or function() return false end
love.keyboard.hasScreenKeyboard = love.keyboard.hasScreenKeyboard or function() return false end

-- ── keyboard from the pad ────────────────────────────────────────
-- For games played with the keyboard only (psp_config.lua keyboard = true, set by the app when the code reads the
-- keyboard and never a joystick): the pad also presses keys. love.keyboard.isDown / isScancodeDown answer for every
-- key of a held button; keypressed / keyreleased are sent for the first key(s) of the list (the d-pad sends both the
-- arrow and its WASD key, so two-player games on one keyboard start both players).
--   d-pad  up/w down/s left/a right/d     Cross space (also return, z)   Circle x (also backspace)
--   Square c (also lshift)   Triangle v (also tab)   Start return   L q   R e
-- (a game with its own controls.cfg gets its keys from it instead: love_psp.lua, PSP_CONTROLS; checked every frame,
-- since the HOME menu can add or remove that file while the game runs)
local PAD_KEYS   -- the table below when that mode is on (controls-seen.txt: the keys the pad sends)
if (PSP_CONFIG or {}).keyboard then
    local KEYS = {   -- mask, keys (held), number of them sent as events
        { 0x10, { "up", "w" }, 2 }, { 0x40, { "down", "s" }, 2 }, { 0x80, { "left", "a" }, 2 }, { 0x20, { "right", "d" }, 2 },
        { 0x4000, { "space", "return", "z" }, 1 }, { 0x2000, { "x", "backspace" }, 1 }, { 0x8000, { "c", "lshift" }, 1 },
        { 0x1000, { "v", "tab" }, 1 }, { 0x8, { "return" }, 1 }, { 0x100, { "q" }, 1 }, { 0x200, { "e" }, 1 },
    }
    -- keys the game is known to read (the app's detection, games/<id>/controls-used.txt "key:<k>" lines): a button
    -- also sends keypressed / keyreleased for those of its keys, not only for its first one(s), so a game that waits
    -- for keypressed("tab") gets it from Triangle (v, tab) even though only "v" is sent by default
    local used = {}
    do
        local dir = PSP_GAME_DIR or "."
        local f = io.open(dir .. (dir:sub(-1) == "/" and "" or "/") .. "controls-used.txt", "r")
        if f then
            for line in f:lines() do
                local k = line:match("^%s*key:([%w_]+)")
                if k then used[k] = true end
            end
            f:close()
        end
    end
    local function sends(k, i, key) return i <= k[3] or used[key] end
    local held, prev, ctl = {}, 0, false
    local band = bit.band
    local ev = love.event
    local pump = ev.pump
    function ev.pump(...)
        local r = pump(...)
        local mask = N.pad()
        if PSP_CONTROLS then   -- controls.cfg sends the keys: what this table holds goes up
            if not ctl then
                ctl = true
                for _, k in ipairs(KEYS) do
                    if band(prev, k[1]) ~= 0 then
                        for i, key in ipairs(k[2]) do if sends(k, i, key) then ev.push("keyreleased", key, key, false) end end
                    end
                end
                held, prev = {}, 0
            end
            return r
        elseif ctl then ctl = false; prev = mask end   -- back to this table: buttons held now wait for a release
        if mask ~= prev then
            for _, k in ipairs(KEYS) do
                local was, now = band(prev, k[1]) ~= 0, band(mask, k[1]) ~= 0
                if was ~= now then
                    for i, key in ipairs(k[2]) do
                        held[key] = (held[key] or 0) + (now and 1 or -1)
                        if held[key] <= 0 then held[key] = nil end
                        if sends(k, i, key) then ev.push(now and "keypressed" or "keyreleased", key, key, false) end
                    end
                end
            end
            prev = mask
        end
        return r
    end
    local function down(...)
        for i = 1, select("#", ...) do
            local k = select(i, ...)
            if type(k) == "table" then for _, kk in ipairs(k) do if held[kk] then return true end end
            elseif held[k] then return true end
        end
        return false
    end
    local kb = love.keyboard
    local o_down, o_sdown = kb.isDown, kb.isScancodeDown   -- love_psp.lua's: the controls.cfg keys
    kb.isDown = function(...) if PSP_CONTROLS then return o_down(...) end return down(...) end
    kb.isScancodeDown = function(...) if PSP_CONTROLS then return o_sdown(...) end return down(...) end
    love.keyboard.hasKeyboard = function() return true end
    PAD_KEYS = KEYS
end

-- ── keys the game polls that no button sends (controls-seen.txt) ──
-- The desktop app reads this file to offer those keys in the controls editor ("learn while playing"). Wraps the
-- final isDown / isScancodeDown (controls.cfg, the keyboard table above, or the stub). The keys a button sends are
-- seen from the start; every other name the game asks for is appended once (the file's own lines are read back on
-- the first new name, so a restart adds nothing twice), at most 64. A table lookup per call; IO errors are ignored.
do
    local kb = love.keyboard
    local seen, loaded, count = {}, false, 0
    -- the keys a controls.cfg sends count as seen (love_psp.lua calls it again after a live reload)
    function PSP_CONTROLS_SEEN(ctl)
        if not ctl then return end
        for _, t in ipairs({ ctl.act, ctl.mouse_act }) do
            for _, list in pairs(t) do
                for _, a in ipairs(list) do if a[1] == "key" then seen[a[2]] = true end end
            end
        end
    end
    if PSP_CONTROLS then PSP_CONTROLS_SEEN(PSP_CONTROLS)
    elseif PAD_KEYS then
        for _, k in ipairs(PAD_KEYS) do for _, key in ipairs(k[2]) do seen[key] = true end end
    end
    local dir = PSP_GAME_DIR or "."
    local path = dir .. (dir:sub(-1) == "/" and "" or "/") .. "controls-seen.txt"
    local HEADER = "# PSPURP: keys the game polled that no PSP button sends (love.keyboard.isDown)\n"
    local function note(k)
        if type(k) == "table" then for _, kk in ipairs(k) do if not seen[kk] then note(kk) end end return end
        if type(k) ~= "string" then return end
        if not loaded then
            loaded = true
            pcall(function()
                local f = io.open(path, "rb")
                if not f then return end
                local data = f:read("*a") or ""; f:close()
                for line in data:gmatch("[^\r\n]+") do
                    if line:sub(1, 1) ~= "#" then
                        if not seen[line] then count = count + 1 end
                        seen[line] = true
                    end
                end
                if data ~= "" then HEADER = "" end
            end)
            if seen[k] then return end
        end
        seen[k] = true
        if count >= 64 then return end
        count = count + 1
        pcall(function()
            if N.card_write then   -- card-write safety (cardfile.c)
                if N.card_write(path, HEADER .. k .. "\n", true) then HEADER = "" end
                return
            end
            local f = io.open(path, "ab")
            if not f then f = io.open(path, "wb") end   -- the emulator host FS cannot append to a missing file
            if not f then return end
            f:write(HEADER, k, "\n"); f:close()
            HEADER = ""
        end)
    end
    local function wrap(fn)
        return function(k, ...)
            if not seen[k] then note(k) end
            if ... ~= nil then for i = 1, select("#", ...) do local kk = select(i, ...); if not seen[kk] then note(kk) end end end
            return fn(k, ...)
        end
    end
    kb.isDown = wrap(kb.isDown)
    kb.isScancodeDown = wrap(kb.isScancodeDown)
end

-- ── LÖVE 0.10 / 0.9 compatibility ────────────────────────────────
-- Checklist: the LÖVE 11.0 changelog (removed and renamed APIs, colours in 0-1 instead of 0-255).
-- Always present (LÖVE 11 still has them, deprecated, or they cost nothing): the old love.filesystem queries
-- (exists, isFile, isDirectory, isSymlink, getLastModified, getSize), the renamed functions (getPixelScale,
-- hasCursor, getSourceCount, getChannels, setAreaSpread, isCreated, getCompressedImageFormats, newScreenshot,
-- Shader:sendInt/sendFloat/...), Image:getData and love.audio.rewind.
-- PSP_COMPAT(version) turns the 0.10 mode on for a game made for LÖVE 0.x (conf.lua t.version, or what the app
-- found in its code, psp_config.lua love_version): every colour the game passes or gets back is 0-255 and is
-- scaled to the 0-1 the engine uses (setColor, getColor, setBackgroundColor, getBackgroundColor, clear, coloured
-- text, SpriteBatch:setColor, ParticleSystem:setColors, Mesh vertex colours, ImageData pixels, points), a source
-- without a type streams, love.math.random takes LÖVE's edge cases (random(0), an empty or fractional range; the
-- 11 mode keeps the bare C call), and love.window.getMode answers with 0.10 flags (vsync true, fullscreentype "desktop").
do
    local floor = math.floor
    -- sounds are converted to .mp3 for the PSP, and manifest.lua lists them under their original .ogg / .wav name
    -- (newSource plays the .mp3 for it): getInfo answers for that name too
    local getInfo = fs.getInfo
    function fs.getInfo(path, ...)
        local r = getInfo(path, ...)
        if r == nil and type(path) == "string" then
            local low = path:lower()
            if low:sub(-4) == ".ogg" or low:sub(-4) == ".wav" or low:sub(-5) == ".flac" then
                r = getInfo((path:gsub("%.[^./]+$", ".mp3")), ...)
            end
        end
        return r
    end
    -- removed love.filesystem queries, answered through getInfo
    local function info(path, kind)
        if type(path) ~= "string" then return nil end
        return fs.getInfo(path, kind)
    end
    fs.exists = fs.exists or function(p) return info(p) ~= nil end
    fs.isFile = fs.isFile or function(p) return info(p, "file") ~= nil end
    fs.isDirectory = fs.isDirectory or function(p) return info(p, "directory") ~= nil end
    fs.isSymlink = fs.isSymlink or function(p) return info(p, "symlink") ~= nil end
    fs.getLastModified = fs.getLastModified or function(p)
        local i = info(p); if not i then return nil, "File does not exist" end
        return i.modtime
    end
    fs.getSize = fs.getSize or function(p)
        local i = info(p); if not i then return nil, "File does not exist" end
        return i.size
    end
    fs.mkdir = fs.mkdir or fs.createDirectory          -- 0.8 names
    fs.enumerate = fs.enumerate or fs.getDirectoryItems

    -- renamed / removed window, mouse, audio and graphics functions
    local w = love.window
    w.isCreated = w.isCreated or w.isOpen
    w.getPixelScale = w.getPixelScale or w.getDPIScale
    w.getWidth = w.getWidth or function() return g.getWidth() end            -- 0.9
    w.getHeight = w.getHeight or function() return g.getHeight() end
    w.getDimensions = w.getDimensions or function() return g.getDimensions() end
    local m = love.mouse
    m.hasCursor = m.hasCursor or m.isCursorSupported or function() return false end
    local au = love.audio
    au.getSourceCount = au.getSourceCount or au.getActiveSourceCount
    au.rewind = au.rewind or function(...)
        local list = { ... }
        if #list == 1 and type(list[1]) == "table" and not getmetatable(list[1]) then list = list[1] end
        for i = 1, #list do local s = list[i]; if s and s.seek then s:seek(0) end end
    end
    g.getCompressedImageFormats = g.getCompressedImageFormats or function() return {} end
    g.getRawImageFormats = g.getRawImageFormats or function() return { rgba8 = true } end
    g.getMaxImageSize = g.getMaxImageSize or function() return love._backend.limits.texturesize end   -- 0.9
    g.getMaxPointSize = g.getMaxPointSize or function() return love._backend.limits.pointsize end
    g.isSupported = g.isSupported or function(...)                                  -- 0.9
        local sup = g.getSupported()
        for i = 1, select("#", ...) do
            local k = select(i, ...)
            if k == "shader" or k == "pixeleffect" or k == "subtractive" or k == "hdrcanvas" or k == "multicanvas"
                or k == "mipmap" or k == "dxt" or k == "bc5" or k == "srgb" then return false end
            if sup[k] == false then return false end
        end
        return true
    end
    g.point = g.point or function(x, y) g.points(x, y) end                         -- 0.9
    g.setPointStyle = g.setPointStyle or noop
    g.getPointStyle = g.getPointStyle or function() return "rough" end
    g.newScreenshot = g.newScreenshot or function()
        local rgba = N.screen_rgba and N.screen_rgba()
        if rgba and g._ImageData._fromRGBA then return g._ImageData._fromRGBA(g.getWidth(), g.getHeight(), rgba) end
        return love.image.newImageData(g.getWidth(), g.getHeight())
    end
    -- shaders draw unshaded (or as a recognised trivial one): the 0.10 send variants go to send
    local Sh = getmetatable(g.newShader())
    if Sh then
        for _, k in ipairs({ "sendInt", "sendBoolean", "sendFloat", "sendMatrix", "sendTexture" }) do Sh[k] = Sh[k] or Sh.send or noop end
        Sh.getExternVariable = Sh.getExternVariable or function() return nil end
        Sh.getChannels = Sh.getChannels or function(self) return self.getChannelCount and self:getChannelCount() or 2 end
    end
    -- Image:getData (0.10: the ImageData an Image was made from), Source:getChannels: on the classes, set on the
    -- first object made
    local newImage = g.newImage
    local imageDone = false
    function g.newImage(src, ...)
        local img = newImage(src, ...)
        if not imageDone and type(img) == "table" then
            imageDone = true
            local I = getmetatable(img)
            if I and I == g._AtlasImage then I = g._Image end   -- the class Images and atlas Images share
            if I then
                rawset(I, "getData", function(self)
                    if not self._data then self._data = setmetatable({ _tex = self._tex, w = self.w, h = self.h }, g._ImageData) end
                    return self._data
                end)
                rawset(I, "refresh", rawget(I, "refresh") or noop)
            end
        end
        if type(src) == "table" and getmetatable(src) == g._ImageData and type(img) == "table" then img._data = src end
        return img
    end
    local newSource = au.newSource
    local sourceDone = false
    local COMPAT = false   -- the 0.10 mode (set by PSP_COMPAT)
    love.sound = love.sound or {}
    local Decoder = {}; Decoder.__index = Decoder; PSP_LEAF_CLASS(Decoder)
    function Decoder:getChannelCount() return 2 end
    Decoder.getChannels = Decoder.getChannelCount
    function Decoder:getBitDepth() return 16 end
    function Decoder:getSampleRate() return 22050 end
    function Decoder:getDuration() return -1 end
    function Decoder:clone() return setmetatable({ _path = self._path }, Decoder) end
    function Decoder:decode() return nil end
    function Decoder:seek() end
    if not love.sound.newDecoder then
        function love.sound.newDecoder(path) return setmetatable({ _path = type(path) == "table" and path.getFilename and path:getFilename() or path }, Decoder) end
    end
    -- SoundData: a userdata like LÖVE's (sound libraries test type(x) == "userdata": TEsound in ARR World asserted
    -- "#sound > 0" on our old table stand-in). It keeps the file it was made from; newSource(soundData) plays that
    -- file as a static source. Samples are not decoded: getSample answers 0, a SoundData made from a sample count
    -- plays silence.
    local SoundData = {}
    local sd_path = setmetatable({}, { __mode = "k" })
    local SD_PROTO = newproxy and newproxy(true)
    if SD_PROTO then
        local M = getmetatable(SD_PROTO)
        M.__index = SoundData
        M.__tostring = function(u) return "SoundData: " .. tostring(sd_path[u] or "silence") end
        M.__metatable = { __index = function(_, k) return SoundData[k] end }   -- a deepcopy leaf (PSP_LEAF_CLASS)
        function SoundData:type() return "SoundData" end
        function SoundData:typeOf(t) return t == "SoundData" or t == "Data" or t == "Object" end
        function SoundData:getChannelCount() return 2 end
        SoundData.getChannels = SoundData.getChannelCount
        function SoundData:getBitDepth() return 16 end
        function SoundData:getSampleRate() return 22050 end
        function SoundData:getSampleCount() return 0 end
        function SoundData:getDuration() return 0 end
        function SoundData:getSample() return 0 end
        function SoundData:setSample() end
        function SoundData:getSize() return 0 end
        function SoundData:getString() return "" end
        function SoundData:getPointer() return nil end
        function SoundData:clone() local u = newproxy(SD_PROTO); sd_path[u] = sd_path[self]; return u end
        function SoundData:release() return true end
        function love.sound.newSoundData(src)
            local path
            if type(src) == "string" then path = src
            elseif type(src) == "table" and getmetatable(src) == Decoder then path = src._path
            elseif type(src) == "table" and src.getFilename then path = src:getFilename() end
            local u = newproxy(SD_PROTO)
            sd_path[u] = path
            return u
        end
    end
    function au.newSource(path, kind, ...)
        if type(path) == "table" and getmetatable(path) == Decoder then path = path._path; kind = kind or "stream" end
        if type(path) == "userdata" and SD_PROTO and getmetatable(path) == getmetatable(SD_PROTO) then
            path, kind = sd_path[path] or "", "static"
        end
        if kind == nil and COMPAT then kind = "stream" end                -- 0.10: a source without a type streams
        local s = newSource(path, kind, ...)
        if not sourceDone and type(s) == "table" and not s._stub then
            sourceDone = true
            local S = getmetatable(s)
            if S and S.getChannelCount then S.getChannels = S.getChannels or S.getChannelCount end
        end
        return s
    end
    -- SpriteBatch:bind / unbind (0.9; gone in 0.10) and addq / setq (0.8): the PSP batch needs no binding
    local newSB = g.newSpriteBatch
    if newSB then
        function g.newSpriteBatch(...)
            local sb = newSB(...)
            if type(sb) == "table" then
                sb.bind = sb.bind or noop
                sb.unbind = sb.unbind or noop
                sb.addq = sb.addq or sb.add
                sb.setq = sb.setq or sb.set
            end
            return sb
        end
    end
    -- ParticleSystem:setAreaSpread (renamed setEmissionArea in 11; the PSP particles have no area)
    local newPS = g.newParticleSystem
    local SCALE = 1   -- 255 in the 0.10 mode
    function g.newParticleSystem(...)
        local ps = newPS(...)
        if type(ps) == "table" and not ps._stub then
            ps.setAreaSpread = ps.setAreaSpread or ps.setEmissionArea or noop
            ps.getAreaSpread = ps.getAreaSpread or function() return "none", 0, 0 end
            ps.setEmissionArea = ps.setEmissionArea or noop
            local setColors = ps.setColors
            if setColors then
                function ps:setColors(...)
                    if SCALE == 1 then return setColors(self, ...) end
                    local t = { ... }
                    for i = 1, select("#", ...) do
                        local v = t[i]
                        if type(v) == "table" then
                            t[i] = { (v[1] or 0) / 255, (v[2] or 0) / 255, (v[3] or 0) / 255, (v[4] or 255) / 255 }
                        elseif type(v) == "number" then t[i] = v / 255 end
                    end
                    return setColors(self, unpack(t, 1, select("#", ...)))
                end
            end
            local getColors = ps.getColors
            if getColors then
                function ps:getColors()
                    local r = { getColors(self) }
                    if SCALE ~= 1 then
                        for i = 1, #r do
                            local v = r[i]
                            if type(v) == "table" then r[i] = { v[1] * 255, v[2] * 255, v[3] * 255, (v[4] or 1) * 255 }
                            elseif type(v) == "number" then r[i] = v * 255 end
                        end
                    end
                    return unpack(r)
                end
            end
        end
        return ps
    end

    -- ── the 0.10 mode ────────────────────────────────────────────
    -- 0.10 kept colours as bytes: a value above 255 (setColor(400, 400, 400) for "brighter") is clamped
    local function c01(v) v = (tonumber(v) or 0) / 255; return v < 0 and 0 or v > 1 and 1 or v end
    local function down(v) if type(v) == "number" then return c01(v) end return v end
    local function up(v) if type(v) == "number" then return floor(v * 255 + 0.5) end return v end
    local function coloured(text)          -- a coloured-text table with 0-255 colours, as 0-1
        if type(text) ~= "table" then return text end
        local out = {}
        for i = 1, #text do
            local v = text[i]
            if type(v) == "table" then out[i] = { down(v[1] or 255), down(v[2] or 255), down(v[3] or 255), down(v[4] or 255) }
            else out[i] = v end
        end
        return out
    end
    local raw = {}
    local function wrapMethods(obj, map)
        local mt = getmetatable(obj)
        if not mt then return end
        for name, make in pairs(map) do
            local f = rawget(mt, name)
            if f then rawset(mt, name, make(f)) end
        end
    end
    function PSP_COMPAT(version)
        version = tostring(version or "")
        local major = tonumber(version:match("^(%d+)"))
        if major ~= 0 or COMPAT then return false end
        COMPAT, SCALE = true, 255
        love._compat = version
        if PSP_LOG then PSP_LOG("LÖVE " .. version .. " game: 0.10 compatibility mode (colours 0-255)") end
        raw.setColor, raw.getColor = g.setColor, g.getColor
        raw.setBackgroundColor, raw.getBackgroundColor, raw.clear = g.setBackgroundColor, g.getBackgroundColor, g.clear
        raw.reset, raw.print, raw.printf, raw.newText = g.reset, g.print, g.printf, g.newText
        raw.newMesh, raw.newSpriteBatch, raw.getMode = g.newMesh, g.newSpriteBatch, love.window.getMode
        local rs, rgc, rsb, rgb, rcl = raw.setColor, raw.getColor, raw.setBackgroundColor, raw.getBackgroundColor, raw.clear
        g.setColor = function(r, gg, b, a)
            if type(r) == "table" then r, gg, b, a = r[1], r[2], r[3], r[4] end
            return rs(c01(r), c01(gg), c01(b), c01(a or 255))
        end
        if rs == N.set_color and N.set_color255 then g.setColor = N.set_color255 end   -- the same conversion in one C call
        g.getColor = function() local r, gg, b, a = rgc(); return up(r), up(gg), up(b), up(a) end
        g.setBackgroundColor = function(r, gg, b, a)
            if type(r) == "table" then r, gg, b, a = r[1], r[2], r[3], r[4] end
            return rsb(c01(r), c01(gg), c01(b), c01(a or 255))
        end
        g.getBackgroundColor = function() local r, gg, b, a = rgb(); return up(r), up(gg), up(b), up(a) end
        g.clear = function(r, gg, b, a, ...)
            if r == nil or r == false then return rcl(r) end
            if type(r) == "table" then                         -- clear({r,g,b,a}, ...) per canvas
                local t = { r, gg, b, a, ... }
                for i = 1, #t do if type(t[i]) == "table" then local c = t[i]; t[i] = { down(c[1]), down(c[2]), down(c[3]), down(c[4] or 255) } end end
                return rcl(unpack(t))
            end
            return rcl(c01(r), c01(gg), c01(b), c01(a or 255))
        end
        g.reset = function(...) local r = raw.reset(...); rs(1, 1, 1, 1); return r end
        -- Text:set / setf / add / addf take 0-255 coloured text; the Text class is wrapped with the first Text made
        -- (an empty one, so nothing is converted twice), and every string then goes through the wrapped set
        local function newText(font, text)
            local t = raw.newText(font, "")
            if not raw.textDone then
                raw.textDone = true
                local function conv(f) return function(self, s, ...) return f(self, coloured(s == nil and "" or s), ...) end end
                wrapMethods(t, { set = conv, setf = conv, add = conv, addf = conv })
            end
            if text ~= nil and text ~= "" then t:set(text) end
            return t
        end
        g.newText = newText
        -- the engine's print builds a Text for coloured text: the wrapped one, so its colours convert once
        g.print = function(text, ...)
            if type(text) == "table" then return newText(g.getFont(), text):_draw(...) end
            return raw.print(text, ...)
        end
        g.printf = function(text, ...) return raw.printf(coloured(text), ...) end
        -- SpriteBatch:setColor / getColor in 0-255 (the batch's draw multiplies by getColor, which stays consistent)
        if raw.newSpriteBatch then
            g.newSpriteBatch = function(...)
                local sb = raw.newSpriteBatch(...)
                local sc, gc = sb.setColor, sb.getColor
                if sc then
                    sb.setColor = function(self, r, gg, b, a)
                        if type(r) == "table" then r, gg, b, a = r[1], r[2], r[3], r[4] end
                        if r == nil then return sc(self) end
                        return sc(self, c01(r), c01(gg), c01(b), c01(a or 255))
                    end
                end
                if gc then
                    sb.getColor = function(self)
                        local r, gg, b, a = gc(self)
                        if r == nil then return nil end
                        return up(r), up(gg), up(b), up(a)
                    end
                end
                return sb
            end
        end
        -- Mesh vertex colours (fields 5-8 of a vertex) in 0-255
        local function v01(v)
            if type(v) ~= "table" then return v end
            local o = { v[1], v[2], v[3], v[4] }
            for k = 5, 8 do o[k] = v[k] ~= nil and c01(v[k]) or nil end
            return o
        end
        if raw.newMesh then
            local meshDone = false
            g.newMesh = function(a, b, c, d)
                if type(a) == "table" and type(a[1]) == "table" and type(a[1][1]) == "string" then
                    if type(b) == "table" then local t = {}; for i = 1, #b do t[i] = v01(b[i]) end; b = t end
                elseif type(a) == "table" then
                    local t = {}; for i = 1, #a do t[i] = v01(a[i]) end; a = t
                end
                local mesh = raw.newMesh(a, b, c, d)
                if not meshDone then
                    meshDone = true
                    wrapMethods(mesh, {
                        setVertex = function(f) return function(self, i, v, ...)
                            if type(v) == "table" then return f(self, i, v01(v)) end
                            local t = { v, ... }
                            return f(self, i, v01(t))
                        end end,
                        getVertex = function(f) return function(self, i)
                            local t = { f(self, i) }
                            for k = 5, 8 do if t[k] then t[k] = up(t[k]) end end
                            return unpack(t, 1, 8)
                        end end,
                        setVertices = function(f) return function(self, list, ...)
                            local t = {}; for i = 1, #list do t[i] = v01(list[i]) end
                            return f(self, t, ...)
                        end end,
                    })
                end
                return mesh
            end
        end
        -- ImageData pixels in 0-255 (mapPixel goes through getPixel / setPixel)
        local ID = g._ImageData
        local gp, sp = ID.getPixel, ID.setPixel
        ID.getPixel = function(self, x, y) local r, gg, b, a = gp(self, x, y); return up(r), up(gg), up(b), up(a) end
        ID.setPixel = function(self, x, y, r, gg, b, a)
            if type(r) == "table" then r, gg, b, a = r[1], r[2], r[3], r[4] end
            return sp(self, x, y, c01(r), c01(gg), c01(b), c01(a or 255))
        end
        raw.getPixel, raw.setPixel = gp, sp
        -- love.window.getMode: 0.10 flags
        love.window.getMode = function()
            local ww, hh, flags = raw.getMode()
            local f = {}
            for k, v in pairs(flags or {}) do f[k] = v end
            f.vsync = true; f.fullscreentype = "desktop"; f.highdpi = false; f.srgb = false; f.refreshrate = 60
            return ww, hh, f
        end
        -- love.math.random like LÖVE: random(m) is floor(r*m)+1 and random(m, n) floor(r*(n-m+1))+m for any numbers
        -- (Lua 5.1's math.random errors on an empty interval: random(0), random(5, 1)). Plain integer ranges keep the C call.
        local rnd = love.math.random
        love.math.random = function(a, b)
            if a == nil then return rnd() end
            if b == nil then
                if a >= 1 and a % 1 == 0 then return rnd(a) end
                return floor(rnd() * a) + 1
            end
            if a <= b and a % 1 == 0 and b % 1 == 0 then return rnd(a, b) end
            return floor(rnd() * (b - a + 1) + a)
        end

        package.loaded["love.graphics"] = g
        return true
    end
    -- back to the plain 0-1 API (the crash screen draws with it)
    function PSP_COMPAT_OFF()
        if not COMPAT then return end
        for _, k in ipairs({ "setColor", "getColor", "setBackgroundColor", "getBackgroundColor", "clear", "reset" }) do
            if raw[k] then g[k] = raw[k] end
        end
    end
end

-- ── love.graphics.push("all") ────────────────────────────────────
-- The native push / pop keep only the transform. push("all") also saves the colour, background colour, blend mode,
-- font, shader, canvas, scissor, line width / style / join, point size and colour mask, and pop puts back the ones
-- that changed (LÖVE semantics). Without this a game that sets a colour inside push("all") ... pop() kept it, e.g.
-- NEON PHASE's title fade left everything drawn afterwards black. The state is read and written through the
-- current love.graphics functions, so the 0.10 colour mode and the app's canvas shim see the usual calls.
-- push_all=0 in engine_flags.txt turns it off (hardware isolation).
if PSP_FLAGS and PSP_FLAGS.push_all then
    local g = love.graphics
    local npush, npop = g.push, g.pop
    local saved, depth = {}, 0
    local STATE = {   -- getter, setter (looked up at call time: later layers wrap them)
        { "getColor", "setColor" }, { "getBackgroundColor", "setBackgroundColor" }, { "getBlendMode", "setBlendMode" },
        { "getFont", "setFont" }, { "getShader", "setShader" }, { "getCanvas", "setCanvas" },
        { "getScissor", "setScissor" }, { "getLineWidth", "setLineWidth" }, { "getLineStyle", "setLineStyle" },
        { "getStencilTest", "setStencilTest" },
        { "getLineJoin", "setLineJoin" }, { "getPointSize", "setPointSize" }, { "getColorMask", "setColorMask" },
    }
    local function same(a, b)
        if a.n ~= b.n then return false end
        for i = 1, a.n do if a[i] ~= b[i] then return false end end
        return true
    end
    local function pack(...) return { n = select("#", ...), ... } end
    function g.push(kind)
        if depth >= 64 then return npush() end   -- the native stack is full too (it ignores further pushes)
        depth = depth + 1
        if kind == "all" then
            local s = {}
            for i, k in ipairs(STATE) do
                local get = g[k[1]]
                if get and g[k[2]] then s[i] = pack(get()) end
            end
            saved[depth] = s
        else
            saved[depth] = false
        end
        return npush()
    end
    function g.pop()
        if depth == 0 then return npop() end      -- lenient like the native stack (LÖVE would raise an error)
        local s = saved[depth]
        saved[depth] = nil
        depth = depth - 1
        npop()
        if s then
            for i, k in ipairs(STATE) do
                local was = s[i]
                if was then
                    local now = pack(g[k[1]]())
                    if not same(was, now) then g[k[2]](unpack(was, 1, was.n)) end
                end
            end
        end
    end
    -- a frame starts with an empty stack (love.graphics.origin in the main loop does not pop in LÖVE either, but a
    -- game that errors between push and pop must not keep growing the stack): resync with the native depth
    local origin = g.origin
    function g.origin()
        local nd = N.stack_depth and N.stack_depth()
        if nd and nd < depth then for i = nd + 1, depth do saved[i] = nil end; depth = nd end
        return origin()
    end
    -- reset() leaves the stack alone (LÖVE), so the saved push("all") states stay with it
    -- push / pop in C: a plain one is one call, push("all") levels call back here (native.pushk_make)
    if N.pushk_make then
        local function save_all(d)
            local st = {}
            for i, k in ipairs(STATE) do
                local get = g[k[1]]
                if get and g[k[2]] then st[i] = pack(get()) end
            end
            saved[d] = st
        end
        local function restore_all(d)
            local st = saved[d]
            saved[d] = nil
            if not st then return end
            for i, k in ipairs(STATE) do
                local was = st[i]
                if was then
                    local now = pack(g[k[1]]())
                    if not same(was, now) then g[k[2]](unpack(was, 1, was.n)) end
                end
            end
        end
        g.push, g.pop = N.pushk_make(save_all, restore_all)
    end
end
