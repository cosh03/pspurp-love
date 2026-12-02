-- PSPURP LÖVE player sample game: walk a Kenney "Scribble Dungeons" character (CC0) around a small room
-- with the d-pad / arrow keys. Uses only stock LÖVE 11 calls: images, colour, transforms, input, timer.
local W, H, T = 480, 272, 32 -- screen size and tile size (the 64 px art drawn at half size)

local img, player = {}, {}
local props = {}

function love.load()
    local base = 'assets/PNG/Default/'
    img.floor = love.graphics.newImage(base .. 'tile.png')
    img.wall = love.graphics.newImage(base .. 'wall.png')
    img.chest = love.graphics.newImage(base .. 'chest.png')
    img.barrel = love.graphics.newImage(base .. 'barrel.png')
    img.player = love.graphics.newImage(base .. 'Characters/green_character.png')
    props = { { img.chest, 3, 2 }, { img.barrel, 11, 2 }, { img.barrel, 12, 6 } }
    player = { x = W / 2, y = H / 2, speed = 90, t = 0, flip = 1 }
end

local function down(...)
    for _, k in ipairs({ ... }) do if love.keyboard.isDown(k) then return true end end
    return false
end

function love.update(dt)
    local dx, dy = 0, 0
    if down('left') then dx = dx - 1 end
    if down('right') then dx = dx + 1 end
    if down('up') then dy = dy - 1 end
    if down('down') then dy = dy + 1 end
    if dx ~= 0 then player.flip = dx end
    player.x = math.max(T * 1.5, math.min(W - T * 1.5, player.x + dx * player.speed * dt))
    player.y = math.max(T * 1.5, math.min(H - T * 1.5, player.y + dy * player.speed * dt))
    player.t = player.t + dt * ((dx ~= 0 or dy ~= 0) and 12 or 3)
end

local function tile(image, cx, cy) love.graphics.draw(image, cx * T, cy * T, 0, 0.5, 0.5) end

function love.draw()
    love.graphics.clear(0.93, 0.9, 0.82)
    for cy = 0, math.ceil(H / T) do
        for cx = 0, math.ceil(W / T) do
            local edge = cx == 0 or cy == 0 or cx >= math.floor(W / T) - 1 or cy >= math.floor(H / T) - 1
            tile(edge and img.wall or img.floor, cx, cy)
        end
    end
    for _, p in ipairs(props) do tile(p[1], p[2], p[3]) end
    local bob = math.sin(player.t) * 2
    love.graphics.draw(img.player, player.x, player.y + bob, 0, 0.5 * player.flip, 0.5, 32, 32)
    love.graphics.setColor(0.15, 0.12, 0.1)
    love.graphics.print('PSPURP LOVE player - d-pad to move', 8, H - 18)
    love.graphics.setColor(1, 1, 1)
end
