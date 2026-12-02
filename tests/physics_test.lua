-- love.physics (native/src/physics: LÖVE 11.5's module over Box2D 2.3.2), compiled for the host with the PSP Lua's
-- float numbers (tests/native_c/physics_host.mk) and run against tests/physics/cases.lua. PHYSICS_SAN=1 builds it
-- with AddressSanitizer + UBSan (use after free, leaks). Skipped without a C++ compiler or the unpacked Lua tree.

local T = dofile("tests/runner.lua")

local function ok(cmd)
    local r = os.execute(cmd)
    return r == 0 or r == true
end

io.write("\n=== love.physics (C++, host build) ===\n")
if not ok("command -v c++ >/dev/null 2>&1 && command -v make >/dev/null 2>&1") then
    io.write("  skipped: no C++ compiler\n")
    return T.summary()
end
if not ok("test -f native/third_party/lua-5.1.5/src/lua.h") then
    io.write("  skipped: native/third_party/lua-5.1.5 not unpacked (lua tools/lovepsp.lua build does it)\n")
    return T.summary()
end

local san = os.getenv("PHYSICS_SAN") == "1"
local out = "tests/.physics-host" .. (san and "-san" or "")
T.describe("love.physics", function()
    T.it("builds", function()
        T.ok(ok("make -s -j8 -f tests/native_c/physics_host.mk" .. (san and " SAN=1" or "") .. " >/dev/null 2>&1"),
             "make -f tests/native_c/physics_host.mk failed")
    end)
    T.it("passes tests/physics/cases.lua", function()
        local p = io.popen("'" .. out .. "/physhost' tests/physics/cases.lua 2>&1")
        local txt = p:read("*a")
        p:close()
        T.ok(txt:match("physics: %d+ cases, 0 failed") and not txt:match("Sanitizer"), txt)
    end)
end)
return T.summary()
