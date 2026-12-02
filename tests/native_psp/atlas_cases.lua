-- Sprite atlases cut into frame pages by the app's card copy (psp_atlases.lua): quads draw from the pages, and
-- anything that needs the whole picture falls back to it, per Image.
local g, N = love.graphics, native
local function manifest()
    g._atlasManifest({
        ["game/sheet.png"] = { k = 0.5, ow = 1024, oh = 512, full = "game/sheet.png.pages/full.png", pages = { "game/sheet.png.pages/1.t8z" },
            isl = { { 0, 0, 100, 100, 1, 1, 1, 50, 50, 0, 0, 100, 100 }, { 110, 0, 100, 100, 1, 53, 1, 50, 50, 100, 0, 120, 100 } } },
    })
    N.page_load = function(p) table.insert(N.calls, { "page_load", p }); return { tex = p }, 104, 52, false end
    N.page_prefetch = function() return false end
    N.heap_free = function() return 32 * 1024 * 1024 end
    N.cwd = function() return "ms0:/G" end
    N.tex_free = function(t) table.insert(N.calls, { "tex_free", t }) end
    N.pixels["sheet.png"] = { 1, 1 }
end
local function sheet() manifest(); return g.newImage("sheet.png") end

describe("atlas frame pages", function()
    it("reports the atlas's own size", function()
        local img = sheet(); eq(img:getWidth(), 1024); eq(img:getHeight(), 512)
    end)
    it("a quad on a frame draws it from its page at the page scale", function()
        local img = sheet(); local q = g.newQuad(0, 0, 100, 100, 1024, 512)
        N.reset(); g.draw(img, q, 10, 20)
        eq(N.count("page_load"), 1); eq(N.count("image_load"), 0)
        local c = N.last("draw"); eq(c[3], 1); eq(c[4], 1); eq(c[5], 50); eq(c[6], 50); eq(c[10], 2)
    end)
    it("a quad inside a frame is fine too", function()
        local img = sheet(); local q = g.newQuad(10, 10, 20, 20, 1024, 512)
        N.reset(); g.draw(img, q, 0, 0); eq(N.count("image_load"), 0); eq(N.count("page_load"), 1)
    end)
    it("a quad cutting through a frame falls back to the whole picture", function()
        local img = sheet(); local q = g.newQuad(50, 0, 100, 100, 1024, 512)
        N.reset(); g.draw(img, q, 0, 0)
        eq(N.count("page_load"), 0); eq(N.last("image_load")[2], "ms0:/G/game/sheet.png.pages/full.png")
        N.reset(); g.draw(img, g.newQuad(0, 0, 100, 100, 1024, 512), 0, 0); eq(N.count("page_load"), 0)
    end)
    it("drawing without a quad falls back", function()
        local img = sheet(); N.reset(); g.draw(img, 0, 0)
        eq(N.count("image_load"), 1); ok(N.count("draw") >= 1)
    end)
    it("a SpriteBatch (or anything reading the texture) falls back", function()
        local img = sheet(); N.reset()
        local sb = g.newSpriteBatch(img, 4); sb:add(0, 0); g.draw(sb)
        eq(N.count("image_load"), 1)
    end)
    it("a repeat wrap falls back; clamp does not", function()
        local img = sheet(); N.reset(); img:setWrap("clamp", "clamp"); eq(N.count("image_load"), 0)
        img:setWrap("repeat", "repeat"); eq(N.count("image_load"), 1)
    end)
    it("newImageData of the atlas reads the whole picture", function()
        manifest(); N.reset(); love.image.newImageData("sheet.png")
        eq(N.last("image_load")[2], "game/sheet.png.pages/full.png")
    end)
    it("one Image falling back leaves another on pages", function()
        local a, b = sheet(), sheet()
        g.draw(a, 0, 0)
        N.reset(); g.draw(b, g.newQuad(0, 0, 100, 100, 1024, 512), 0, 0); eq(N.count("page_load"), 1)
    end)
    it("a frame whose rectangle overlaps the next frame draws only its own pixels", function()
        local img = sheet(); local q = g.newQuad(100, 0, 120, 100, 1024, 512)   -- the second frame's rectangle
        N.reset(); g.draw(img, q, 0, 0); eq(N.count("image_load"), 0); eq(N.count("draw"), 1)
    end)
    it("is still an Image", function()
        local img = sheet(); eq(img:type(), "Image"); ok(img:typeOf("Texture"))
    end)
end)
