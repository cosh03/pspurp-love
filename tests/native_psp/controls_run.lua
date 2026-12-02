-- Per-game controls (controls.cfg through native.controls) against the mocked native module. One case per child
-- interpreter (the backend loads once): CTL_CASE = none | custom. Run by tests/native_psp_test.lua.
local pass, fail = 0, 0
local suite = "?"
function describe(n, f) suite = n; f() end
function it(d, f)
    local ok, e = pcall(f)
    if ok then pass = pass + 1 else fail = fail + 1; io.write("  FAIL  ", suite, ": ", d, "\n        ", tostring(e), "\n") end
end
function eq(g, w) if g ~= w then error(("want %s, got %s"):format(tostring(w), tostring(g)), 2) end end
function ok(v, m) if not v then error(m or "expected truthy", 2) end end

bit = { band = function(a, b) local r, m = 0, 1; while a > 0 and b > 0 do if a % 2 == 1 and b % 2 == 1 then r = r + m end; a, b, m = math.floor(a / 2), math.floor(b / 2), m * 2 end return r end }
native = dofile(os.getenv("TESTDIR") .. "/mock_native.lua")
local N = native
local case = os.getenv("CTL_CASE") or "none"
os.remove("mouse.cfg")
do   -- a controls-seen.txt from an earlier run: its keys are not written again
    local f = io.open("controls-seen.txt", "wb")
    f:write("# PSPURP: keys the game polled that no PSP button sends (love.keyboard.isDown)\nf\n"); f:close()
end
local mask, lx, ly = 0, 0, 0
N.pad = function() return mask, lx, ly end
local asked
local changed = false   -- stage 3: the HOME menu's signal (native.controls_changed)
N.controls_changed = function() local c = changed; changed = false; return c end
local CUSTOM = { engine = "love", preset = "love-gamepad", name = "Test", stick = "dpad", mouse = "off",
                 act = { UP = "pad:dpup", DOWN = "pad:dpdown", LEFT = "pad:dpleft", RIGHT = "pad:dpright",
                         CROSS = "key:j", CIRCLE = "pad:b ~key:k", SQUARE = "pad:x", TRIANGLE = "none",
                         L = "pad:leftshoulder", R = "pad:rightshoulder", START = "pad:start key:return", SELECT = "key:escape" },
                 mouse_act = { CROSS = "mouse:1", L = "wheel:up" } }
if case == "custom" then
    -- what native.controls returns for a controls.cfg filled from the love-gamepad preset
    N.controls = function(dir)
        asked = dir
        return { engine = "love", preset = "love-gamepad", name = "Test", stick = "dpad", mouse = "off",
                 act = { UP = "pad:dpup", DOWN = "pad:dpdown", LEFT = "pad:dpleft", RIGHT = "pad:dpright",
                         CROSS = "key:j", CIRCLE = "pad:b ~key:k", SQUARE = "pad:x", TRIANGLE = "none",
                         L = "pad:leftshoulder", R = "pad:rightshoulder", START = "pad:start key:return", SELECT = "key:escape" },
                 mouse_act = { CROSS = "mouse:1", L = "wheel:up" } }
    end
else
    N.controls = function(dir) asked = dir; return nil end   -- the game has no controls.cfg
end
PSP_CONFIG = { identity = "t", title = "T", os = "TestOS", font = "default.ttf", keyboard = true, mouse = false }
dofile("love_psp.lua")
dofile("shared.lua")
dofile("extras.lua")

local function frame(m, x, y)
    mask, lx, ly = m, x or 0, y or 0
    love.event.pump()
    local out = {}
    for name, a, b, c in love.event.poll() do
        if name ~= "joystickadded" then
            if name == "gamepadpressed" or name == "gamepadreleased" or name == "gamepadaxis" then a = b end
            out[#out + 1] = name .. (a ~= nil and (" " .. tostring(a)) or "") .. ((name:find("^mouse") or name == "wheelmoved") and (" " .. tostring(b)) or "")
        end
    end
    return table.concat(out, ",")
end
local joy = love.joystick.getJoysticks()[1]

if case == "none" then
    describe("controls: no controls.cfg = the built-in behaviour", function()
        it("asks for the game folder", function() eq(asked, ".") end)
        it("Cross: gamepad a + the keyboard table's space", function()
            eq(frame(0x4000), "gamepadpressed a,keypressed space")
            ok(joy:isGamepadDown("a")); ok(love.keyboard.isDown("space")); ok(love.keyboard.isDown("return")); ok(love.keyboard.isDown("z"))
            eq(frame(0), "gamepadreleased a,keyreleased space")
        end)
        it("d-pad up: dpup + up and w", function() eq(frame(0x10), "gamepadpressed dpup,keypressed up,keypressed w"); frame(0) end)
        it("Select alone: back on release; Select+L is the view chord", function()
            eq(frame(0x1), ""); eq(frame(0), "gamepadpressed back,gamepadreleased back")
            frame(0x1); eq(frame(0x101), "keypressed q"); eq(frame(0x1), "keyreleased q"); eq(frame(0), "")   -- (the keyboard table ignores chords, as before)
        end)
        it("the stick feeds the axes", function() eq(frame(0, 1, 0), "gamepadaxis leftx"); eq(frame(0, 0, 0), "gamepadaxis leftx") end)
        it("live reload to a controls.cfg: held Cross goes up, stays ignored until let go, then sends key:j", function()
            eq(frame(0x4000), "gamepadpressed a,keypressed space")
            local c2 = {}; for k, v in pairs(CUSTOM) do c2[k] = v end
            c2.act = { CROSS = "key:y", LEFT = "pad:dpleft" }   -- (not j or h: the controls-seen tests below need them unsent)
            N.controls = function() return c2 end; changed = true
            eq(frame(0x4000), "gamepadreleased a,keyreleased space")
            ok(not joy:isGamepadDown("a")); ok(not love.keyboard.isDown("space")); ok(not love.keyboard.isDown("y"))
            eq(frame(0x4000), ""); eq(frame(0), "")
            eq(frame(0x4000), "keypressed y"); ok(love.keyboard.isDown("y")); eq(frame(0), "keyreleased y")
            eq(frame(0, -1, 0), "gamepadpressed dpleft"); frame(0)   -- stick = dpad now
            N.controls = function() return nil end; changed = true
            eq(frame(0), ""); eq(frame(0x4000), "gamepadpressed a,keypressed space"); frame(0)   -- and back
        end)
        it("mouse on (Select+R): Cross = button 1, L = wheel up", function()
            frame(0x1); frame(0x201); frame(0x1); frame(0)
            eq(frame(0x4000), "mousepressed 240 136,gamepadpressed a,keypressed space"); frame(0)
            eq(frame(0x100), "wheelmoved 0 1,gamepadpressed leftshoulder,keypressed q"); frame(0)
        end)
    end)
else
    describe("controls: a custom controls.cfg", function()
        it("Cross = key:j only (no gamepad a, no keyboard table)", function()
            eq(frame(0x4000), "keypressed j")
            ok(love.keyboard.isDown("j")); ok(not joy:isGamepadDown("a")); ok(not love.keyboard.isDown("space"))
            eq(frame(0), "keyreleased j"); ok(not love.keyboard.isDown("j"))
        end)
        it("~key is held only", function()
            eq(frame(0x2000), "gamepadpressed b"); ok(love.keyboard.isDown("k")); eq(frame(0), "gamepadreleased b")
        end)
        it("none does nothing", function() eq(frame(0x1000), ""); eq(frame(0), "") end)
        it("stick = dpad: the stick presses the d-pad inputs, no axes", function()
            eq(frame(0, -1, 0), "gamepadpressed dpleft"); ok(joy:isGamepadDown("dpleft"))
            eq(frame(0, 0, 0), "gamepadreleased dpleft"); eq(joy:getGamepadAxis("leftx"), 0)
            eq(frame(0, 0, 0.9), "gamepadpressed dpdown"); frame(0)
        end)
        it("Select alone runs SELECT's actions; Select+L stays the view chord", function()
            eq(frame(0x1), ""); eq(frame(0), "keypressed escape,keyreleased escape")
            frame(0x1); eq(frame(0x101), ""); frame(0x1); eq(frame(0), "")
        end)
        it("mouse = off at start; Select+R turns it on and mouse.L / mouse.CROSS are added", function()
            eq(frame(0x100), "gamepadpressed leftshoulder"); frame(0)
            frame(0x1); frame(0x201); frame(0x1); frame(0)
            eq(frame(0x100), "gamepadpressed leftshoulder,wheelmoved 0 1"); eq(frame(0), "gamepadreleased leftshoulder")
            eq(frame(0x4000), "keypressed j,mousepressed 240 136"); ok(love.mouse.isDown(1))
            eq(frame(0), "keyreleased j,mousereleased 240 136")
        end)
        it("a key held by two inputs: one press, released with the last", function()
            eq(frame(0x8), "gamepadpressed start,keypressed return"); ok(love.keyboard.isDown("return")); frame(0)
        end)
        it("live reload: Cross = pad:a now; held keys/mouse go up first; the mouse keeps the Select+R choice", function()
            eq(frame(0x4000), "keypressed j,mousepressed 240 136")
            local c2 = {}; for k, v in pairs(CUSTOM) do c2[k] = v end
            c2.preset = "love-test2"; c2.act = { CROSS = "pad:a" }; c2.mouse_act = {}
            N.controls = function() return c2 end; changed = true
            eq(frame(0x4000), "keyreleased j,mousereleased 240 136")
            ok(not love.keyboard.isDown("j")); ok(not love.mouse.isDown(1))
            eq(frame(0), ""); eq(frame(0x4000), "gamepadpressed a"); eq(frame(0), "gamepadreleased a")
            eq(frame(0x2000), ""); frame(0)   -- CIRCLE is no longer mapped (the file fills nothing else here)
        end)
    end)
end
describe("controls-seen.txt: keys the game polls that no button sends", function()
    local mapped, unmapped = "up", "j"   -- the keyboard table sends up, not j
    if case == "custom" then mapped, unmapped = "j", "up" end   -- Cross = key:j
    local function lines()
        local f = io.open("controls-seen.txt", "rb"); local t = {}
        for l in f:read("*a"):gmatch("[^\n]+") do t[#t + 1] = l end
        f:close(); return t
    end
    local function count(name) local n = 0; for _, l in ipairs(lines()) do if l == name then n = n + 1 end end return n end
    it("an unmapped key is written once, a mapped one never", function()
        for _ = 1, 5 do love.keyboard.isDown(unmapped); love.keyboard.isDown(mapped) end
        eq(count(unmapped), 1); eq(count(mapped), 0)
    end)
    it("table and several arguments, isScancodeDown too; repeated polls do not rewrite", function()
        love.keyboard.isScancodeDown({ "h", mapped }); love.keyboard.isDown("h", "g", unmapped)
        local before = #lines()
        for _ = 1, 10 do love.keyboard.isDown("h", "g"); love.keyboard.isScancodeDown(unmapped) end
        eq(#lines(), before); eq(count("h"), 1); eq(count("g"), 1)
    end)
    it("the earlier file's keys are kept, not duplicated", function()
        love.keyboard.isDown("f"); eq(count("f"), 1)
        eq(lines()[1], "# PSPURP: keys the game polled that no PSP button sends (love.keyboard.isDown)")
        eq(count(lines()[1]), 1)
    end)
end)
io.write(("controls tests: %d passed, %d failed\n"):format(pass, fail))
os.exit(fail == 0 and 0 or 1)
