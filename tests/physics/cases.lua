-- love.physics cases, run by tests/physics_test.lua inside the host build of native/src/physics (Lua 5.1 with the
-- PSP's float numbers). Expected values are LÖVE 11.5's (the module is LÖVE's own code over Box2D 2.3.2).
local P = love.physics
local fails, count = 0, 0
local function it(name, f)
    count = count + 1
    local ok, err = pcall(f)
    if not ok then fails = fails + 1; io.write("FAIL ", name, ": ", tostring(err), "\n") end
end
local function near(a, b, eps, what)
    if math.abs(a - b) > (eps or 1e-3) then error((what or "value") .. ": " .. tostring(a) .. " ~= " .. tostring(b), 2) end
end
local function eq(a, b, what) if a ~= b then error((what or "value") .. ": " .. tostring(a) .. " ~= " .. tostring(b), 2) end end
local function step(w, n, dt) for _ = 1, n do w:update(dt or 1 / 60) end end

it("meter: default 30, set / get, getDistance in pixels", function()
    eq(P.getMeter(), 30, "default meter")
    P.setMeter(64); eq(P.getMeter(), 64); P.setMeter(30)
    local w = P.newWorld(0, 0)
    local a, b = P.newBody(w, 0, 0), P.newBody(w, 100, 0)
    local sa = P.newFixture(a, P.newCircleShape(10))
    local sb = P.newFixture(b, P.newCircleShape(10))
    local d, x1, y1, x2, y2 = P.getDistance(sa, sb)
    near(d, 80, 0.05, "distance"); near(x1, 10, 0.05); near(x2, 90, 0.05)
    w:destroy()
end)

it("gravity in pixels: a dynamic body falls like Box2D at 30 px/m", function()
    local w = P.newWorld(0, 9.81 * 30)
    local gx, gy = w:getGravity(); near(gx, 0); near(gy, 294.3, 0.01)
    local b = P.newBody(w, 100, 0, "dynamic")
    P.newFixture(b, P.newRectangleShape(10, 10), 1)
    step(w, 60)
    local x, y = b:getPosition()
    near(x, 100, 1e-3, "x")
    -- semi-implicit Euler: y = g dt^2 n(n+1)/2
    near(y, 294.3 * (1 / 3600) * 60 * 61 / 2, 0.5, "y")
    local vx, vy = b:getLinearVelocity(); near(vy, 294.3, 0.1, "vy")
    w:destroy()
end)

it("body: types, angle in radians, velocity, forces, impulses, flags", function()
    local w = P.newWorld(0, 0)
    local b = P.newBody(w, 10, 20, "dynamic")
    eq(b:getType(), "dynamic")
    b:setType("kinematic"); eq(b:getType(), "kinematic")
    b:setType("static"); eq(b:getType(), "static")
    b:setType("dynamic")
    P.newFixture(b, P.newCircleShape(15), 2)
    b:setAngle(math.pi / 2); near(b:getAngle(), math.pi / 2)
    b:setPosition(30, 40); local x, y = b:getPosition(); near(x, 30); near(y, 40)
    eq(b:getX(), x); eq(b:getY(), y)
    b:setLinearVelocity(60, 0); local vx = b:getLinearVelocity(); near(vx, 60)
    b:setAngularVelocity(1.5); near(b:getAngularVelocity(), 1.5)
    local m = b:getMass(); near(m, 2 * math.pi * 0.5 * 0.5, 1e-3, "mass (kg, radius 15 px = 0.5 m)")
    b:setLinearVelocity(0, 0); b:setAngularVelocity(0)
    b:applyLinearImpulse(m * 30, 0)   -- +30 px/s
    near((b:getLinearVelocity()), 30, 1e-2, "impulse")
    b:setLinearVelocity(0, 0)
    b:applyForce(m * 60, 0)           -- 60 px/s^2 for one step
    step(w, 1); near((b:getLinearVelocity()), 1, 1e-2, "force")
    b:setFixedRotation(true); eq(b:isFixedRotation(), true)
    b:setBullet(true); eq(b:isBullet(), true)
    b:setSleepingAllowed(false); eq(b:isSleepingAllowed(), false)
    b:setAwake(true); eq(b:isAwake(), true)
    b:setActive(false); eq(b:isActive(), false); b:setActive(true)
    b:setLinearDamping(0.5); near(b:getLinearDamping(), 0.5)
    b:setGravityScale(2); near(b:getGravityScale(), 2)
    local t = {}; b:setUserData(t); eq(b:getUserData(), t)
    local wx, wy = b:getWorldPoint(15, 0); local lx, ly = b:getLocalPoint(wx, wy); near(lx, 15); near(ly, 0)
    eq(b:getWorld(), w)
    eq(#b:getFixtures(), 1)
    b:destroy(); eq(b:isDestroyed(), true)
    local ok, err = pcall(b.getPosition, b); eq(ok, false); assert(tostring(err):find("destroyed"), err)
    w:destroy()
end)

it("fixture: sensor, friction, restitution, density, filter data, user data", function()
    local w = P.newWorld(0, 0)
    local b = P.newBody(w, 0, 0, "dynamic")
    local f = P.newFixture(b, P.newRectangleShape(0, 0, 20, 10, 0), 3)
    near(f:getDensity(), 3)
    f:setFriction(0.7); near(f:getFriction(), 0.7)
    f:setRestitution(0.4); near(f:getRestitution(), 0.4)
    f:setSensor(true); eq(f:isSensor(), true)
    f:setCategory(2, 3); local c1, c2 = f:getCategory(); eq(c1, 2); eq(c2, 3)
    f:setMask(4); local m = { f:getMask() }; eq(#m, 1); eq(m[1], 4)
    f:setGroupIndex(-5); eq(f:getGroupIndex(), -5)
    f:setFilterData(0x0002, 0xFFFD, 1)
    local cat, mask, grp = f:getFilterData(); eq(cat, 2); eq(mask, 0xFFFD); eq(grp, 1)
    f:setUserData("hello"); eq(f:getUserData(), "hello")
    eq(f:getBody(), b)
    eq(f:getShape():getType(), "polygon")
    eq(f:testPoint(5, 2), true); eq(f:testPoint(50, 50), false)
    local x1, y1, x2, y2 = f:getBoundingBox(); near(x1, -10, 0.5); near(x2, 10, 0.5)
    eq(f:type(), "Fixture"); eq(f:typeOf("Object"), true)
    f:destroy(); eq(f:isDestroyed(), true)
    w:destroy()
end)

it("shapes: circle, polygon, rectangle, edge, chain", function()
    local c = P.newCircleShape(5, 6, 10)
    eq(c:getType(), "circle"); near(c:getRadius(), 10); local x, y = c:getPoint(); near(x, 5); near(y, 6)
    local p = P.newPolygonShape(0, 0, 30, 0, 30, 30)
    eq(p:getType(), "polygon"); eq(select("#", p:getPoints()), 6)
    local r = P.newRectangleShape(10, 20, 40, 20, math.pi / 2)
    local pts = { r:getPoints() }; eq(#pts, 8)
    local minx, maxx = math.huge, -math.huge
    for i = 1, #pts, 2 do minx = math.min(minx, pts[i]); maxx = math.max(maxx, pts[i]) end
    near(minx, 0, 1e-3, "rotated rect min x"); near(maxx, 20, 1e-3, "rotated rect max x")
    local r2 = P.newRectangleShape(40, 20); local q = { r2:getPoints() }; near(q[1], -20); near(q[2], -10)
    local e = P.newEdgeShape(0, 0, 100, 0); eq(e:getType(), "edge"); local a, b, c2, d = e:getPoints(); near(c2, 100)
    local ch = P.newChainShape(true, 0, 0, 100, 0, 100, 100)
    eq(ch:getType(), "chain"); eq(ch:getVertexCount(), 4); eq(ch:getChildCount(), 3)   -- Box2D 2.3 loops repeat the first vertex
    local ex1, ey1, ex2, ey2 = ch:getChildEdge(1):getPoints(); near(ex2, 100)
    local ch2 = P.newChainShape(false, { 0, 0, 10, 0, 20, 5 }); eq(ch2:getVertexCount(), 3)
    local w = P.newWorld(0, 0); local body = P.newBody(w, 100, 0)
    local f = P.newFixture(body, P.newRectangleShape(20, 20))
    local wp = { body:getWorldPoints(f:getShape():getPoints()) }; near(wp[1], 90)
    local m = { c:computeMass(1) }; eq(#m, 4)
    w:destroy()
end)

it("contact callbacks receive Fixture / Contact; normal, positions, touching, setEnabled", function()
    local w = P.newWorld(0, 9.81 * 30)
    local ground = P.newBody(w, 0, 100, "static")
    local gf = P.newFixture(ground, P.newEdgeShape(-200, 0, 200, 0))
    gf:setUserData("ground")
    local ball = P.newBody(w, 0, 50, "dynamic")
    ball:setSleepingAllowed(false)
    local bf = P.newFixture(ball, P.newCircleShape(10), 1)
    bf:setUserData("ball")
    local begins, ends, pres, posts, seenNormal, seenPoints, touching = 0, 0, 0, 0, nil, 0, nil
    local types = {}
    w:setCallbacks(function(a, b, c)
        begins = begins + 1
        types[#types + 1] = a:type() .. "/" .. b:type() .. "/" .. c:type()
        assert(a == gf or a == bf); assert(b == gf or b == bf)
        local nx, ny = c:getNormal(); seenNormal = { nx, ny }
        local p = { c:getPositions() }; seenPoints = #p
        touching = c:isTouching()
        local fa, fb = c:getFixtures(); assert(fa == a and fb == b)
    end, function(a, b, c) ends = ends + 1 end,
    function(a, b, c) pres = pres + 1 end,
    function(a, b, c, ni, ti) posts = posts + 1; assert(type(ni) == "number") end)
    step(w, 120)
    eq(begins, 1, "beginContact"); eq(types[1], "Fixture/Fixture/Contact")
    assert(pres > 0 and posts > 0, "preSolve/postSolve")
    eq(touching, true); eq(seenPoints, 2, "one manifold point x, y")
    near(math.abs(seenNormal[2]), 1, 1e-3, "normal")
    local _, y = ball:getPosition(); near(y, 90, 1.0, "ball rests on the ground")
    eq(#w:getContacts() >= 1, true)
    -- setEnabled(false) in preSolve: the ball falls through
    w:setCallbacks(nil, nil, function(a, b, c) c:setEnabled(false) end, nil)
    step(w, 60)
    local _, y2 = ball:getPosition(); assert(y2 > 120, "fell through: " .. y2)
    ball:destroy()
    step(w, 1)
    w:destroy()
end)

it("destroying bodies and fixtures inside callbacks is deferred (no use after free)", function()
    local w = P.newWorld(0, 9.81 * 30)
    local ground = P.newBody(w, 0, 100, "static")
    P.newFixture(ground, P.newRectangleShape(400, 10))
    local bodies = {}
    for i = 1, 20 do
        local b = P.newBody(w, (i - 10) * 15, 0, "dynamic")
        P.newFixture(b, P.newCircleShape(6), 1):setUserData(i)
        bodies[i] = b
    end
    local destroyed = 0
    w:setCallbacks(function(a, b, c)
        for _, f in ipairs({ a, b }) do
            local bd = f:getBody()
            if bd:getType() == "dynamic" and not bd:isDestroyed() then
                bd:destroy(); destroyed = destroyed + 1
                -- LÖVE: the body still answers until the step ends
            end
        end
        -- using the contact after its body was destroyed in the same callback must not crash
        c:getNormal(); c:isTouching()
    end, function(a, b, c)
        -- endContact for destroyed bodies arrives with the fixtures still valid
        a:getUserData(); b:getUserData()
    end, nil, nil)
    step(w, 120)
    eq(destroyed, 20, "all destroyed")
    for i = 1, 20 do eq(bodies[i]:isDestroyed(), true) end
    eq(w:getBodyCount(), 1)
    -- fixture destroyed inside preSolve
    local b = P.newBody(w, 0, 0, "dynamic"); local f = P.newFixture(b, P.newCircleShape(6), 1)
    w:setCallbacks(nil, nil, function(x, y, c) if not f:isDestroyed() then f:destroy() end end, nil)
    step(w, 120)
    eq(f:isDestroyed(), true)
    collectgarbage(); collectgarbage()
    w:destroy()
    collectgarbage()
end)

it("world: queryBoundingBox, rayCast, getBodies / counts, sleeping, getJoints", function()
    local w = P.newWorld(0, 0)
    local hits = {}
    for i = 1, 5 do
        local b = P.newBody(w, i * 50, 0, "static")
        P.newFixture(b, P.newRectangleShape(20, 20)):setUserData(i)
    end
    eq(w:getBodyCount(), 5); eq(#w:getBodies(), 5)
    local n = 0
    w:queryBoundingBox(40, -10, 110, 10, function(f) n = n + 1; hits[#hits + 1] = f:getUserData(); return true end)
    eq(n, 2, "query hits")
    local first
    w:rayCast(0, 0, 400, 0, function(f, x, y, xn, yn, frac)
        if not first or frac < first.frac then first = { f = f, x = x, frac = frac, xn = xn } end
        return frac   -- clip to the closest
    end)
    eq(first.f:getUserData(), 1); near(first.x, 40, 0.05); near(first.xn, -1)
    local b1, b2 = w:getBodies()[1], w:getBodies()[2]
    local j = P.newDistanceJoint(b1, b2, 0, 0, 10, 0)
    eq(w:getJointCount(), 1); eq(#w:getJoints(), 1)
    j:destroy(); eq(w:getJointCount(), 0)
    w:setSleepingAllowed(false); eq(w:isSleepingAllowed(), false)
    eq(w:isLocked(), false)
    w:destroy(); eq(w:isDestroyed(), true)
end)

it("joints: every type, getType, anchors, motors, limits", function()
    local w = P.newWorld(0, 9.81 * 30)
    local g = P.newBody(w, 0, 0, "static")
    local function dyn(x, y) local b = P.newBody(w, x, y, "dynamic"); P.newFixture(b, P.newCircleShape(5), 1); return b end
    local a, b, c, d = dyn(50, 0), dyn(100, 0), dyn(150, 0), dyn(200, 0)
    local dj = P.newDistanceJoint(g, a, 0, 0, 50, 0, false); eq(dj:getType(), "distance"); near(dj:getLength(), 50)
    dj:setFrequency(4); near(dj:getFrequency(), 4); dj:setDampingRatio(0.5); near(dj:getDampingRatio(), 0.5)
    local rj = P.newRevoluteJoint(g, b, 100, 0, false); eq(rj:getType(), "revolute")
    rj:setLimits(-1, 1); local lo, hi = rj:getLimits(); near(lo, -1); near(hi, 1); rj:setLimitsEnabled(true); eq(rj:areLimitsEnabled(), true)
    rj:setMotorEnabled(true); rj:setMotorSpeed(2); rj:setMaxMotorTorque(100); near(rj:getMotorSpeed(), 2)
    local pj = P.newPrismaticJoint(g, c, 150, 0, 1, 0, false); eq(pj:getType(), "prismatic")
    pj:setLimits(-10, 10); local plo, phi = pj:getLimits(); near(plo, -10); near(phi, 10)
    local mj = P.newMouseJoint(d, 200, 0); eq(mj:getType(), "mouse"); mj:setTarget(210, 5); local tx, ty = mj:getTarget(); near(tx, 210); near(ty, 5)
    mj:setMaxForce(1000); near(mj:getMaxForce(), 1000)
    local wj = P.newWeldJoint(a, b, 75, 0, false); eq(wj:getType(), "weld")
    local ropej = P.newRopeJoint(g, c, 0, 0, 150, 0, 200, false); eq(ropej:getType(), "rope"); near(ropej:getMaxLength(), 200)
    local whj = P.newWheelJoint(g, d, 200, 0, 0, 1, false); eq(whj:getType(), "wheel")
    whj:setSpringFrequency(5); near(whj:getSpringFrequency(), 5)
    local moj = P.newMotorJoint(g, a, 0.3, false); eq(moj:getType(), "motor"); moj:setLinearOffset(10, 0); near((moj:getLinearOffset()), 10)
    local fj = P.newFrictionJoint(g, b, 100, 0, false); eq(fj:getType(), "friction"); fj:setMaxForce(5); near(fj:getMaxForce(), 5)
    local puj = P.newPulleyJoint(c, d, 150, -100, 200, -100, 150, 0, 200, 0, 1, false); eq(puj:getType(), "pulley")
    near(puj:getRatio(), 1)
    local r2 = P.newRevoluteJoint(g, c, 150, 0)
    local p2 = P.newPrismaticJoint(g, d, 200, 0, 0, 1)
    local gj = P.newGearJoint(r2, p2, 2, false); eq(gj:getType(), "gear"); near(gj:getRatio(), 2)
    local j1, j2 = gj:getJoints(); eq(j1, r2); eq(j2, p2)
    local ba, bb = dj:getBodies(); eq(ba, g); eq(bb, a)
    local ax1, ay1, ax2, ay2 = dj:getAnchors(); near(ax2, 50)
    dj:setUserData(7); eq(dj:getUserData(), 7)
    step(w, 30)
    eq(dj:isDestroyed(), false)
    b:destroy()   -- destroys the joints on b
    eq(rj:isDestroyed(), true); eq(wj:isDestroyed(), true)
    w:destroy()
    eq(dj:isDestroyed(), true)
end)

it("objects are deepcopy leaves: getmetatable answers a stand-in without cycles", function()
    local w = P.newWorld(0, 0)
    local b = P.newBody(w, 0, 0, "dynamic"); local f = P.newFixture(b, P.newCircleShape(4))
    for _, o in ipairs({ w, b, f, f:getShape() }) do
        local mt = getmetatable(o)
        assert(type(mt) == "table", "stand-in")
        assert(type(mt.__index) == "function", "__index is a function")
        assert(mt.__index(o, "getType") or mt.__index(o, "type"))
    end
    local function deepcopy(t, depth)
        depth = (depth or 0) + 1
        assert(depth < 20, "deepcopy recursed")
        if type(t) ~= "table" then return t end
        local c = {}
        for k, v in next, t do c[deepcopy(k, depth)] = deepcopy(v, depth) end
        return setmetatable(c, deepcopy(getmetatable(t), depth))
    end
    deepcopy({ body = b, fixture = f, world = w, mt = getmetatable(b) })
    eq(tostring(b):match("^Body: ") ~= nil, true)
    w:destroy()
end)

it("contact filter and many bodies stay stable", function()
    local w = P.newWorld(0, 9.81 * 30)
    local ground = P.newBody(w, 240, 260, "static"); P.newFixture(ground, P.newRectangleShape(480, 20))
    w:setContactFilter(function(a, b) return true end)
    for i = 1, 60 do
        local b = P.newBody(w, 20 + (i % 20) * 22, -(math.floor(i / 20)) * 22, "dynamic")
        P.newFixture(b, (i % 2 == 0) and P.newCircleShape(10) or P.newRectangleShape(18, 18), 1)
    end
    step(w, 300)
    for _, b in ipairs(w:getBodies()) do local x, y = b:getPosition(); assert(b:getType() == "static" or y < 250, "fell through the ground at " .. x .. ", " .. y) end
    w:destroy()
end)

it("world:destroy() inside a callback waits for the step to end", function()
    local w = P.newWorld(0, 9.81 * 30)
    local g = P.newBody(w, 0, 100, "static"); P.newFixture(g, P.newRectangleShape(200, 10))
    local b = P.newBody(w, 0, 0, "dynamic"); P.newFixture(b, P.newCircleShape(5), 1)
    local during
    w:setCallbacks(function() w:destroy(); during = w:isDestroyed() end)
    for _ = 1, 120 do if w:isDestroyed() then break end; w:update(1 / 60) end
    eq(during, false, "still alive inside the callback")
    eq(w:isDestroyed(), true); eq(b:isDestroyed(), true)
    collectgarbage(); collectgarbage()
end)

it("an error in a callback reaches the caller", function()
    local w = P.newWorld(0, 9.81 * 30)
    local g = P.newBody(w, 0, 100, "static"); P.newFixture(g, P.newRectangleShape(200, 10))
    local b = P.newBody(w, 0, 0, "dynamic"); P.newFixture(b, P.newCircleShape(5), 1)
    w:setCallbacks(function() error("boom") end)
    local ok, err
    for _ = 1, 120 do ok, err = pcall(w.update, w, 1 / 60); if not ok then break end end
    eq(ok, false); assert(tostring(err):find("boom"), err)
end)

io.write(string.format("physics: %d cases, %d failed\n", count, fails))
if fails > 0 then os.exit(1) end
