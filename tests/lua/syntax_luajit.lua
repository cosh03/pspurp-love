-- Syntax the PSP Lua (5.1 + native/third_party patch) takes from LuaJIT / Lua 5.2: goto + labels, \x \z \u{} escapes,
-- statements after break, 12LL / 0xFFULL literals. Run with a host Lua built from the patched tree (tools/bench/README in
-- bench.py: love-bench/bin/hostlua): hostlua tests/lua/syntax_luajit.lua -> ok
local out = {}
for i = 1, 6 do
  if i % 2 == 0 then goto continue end
  out[#out+1] = i
  ::continue::
end
assert(table.concat(out, ",") == "1,3,5", table.concat(out, ","))
-- closures capturing per-iteration locals, goto out of nested block with upvalues
local fs = {}
for i = 1, 3 do
  local v = i * 10
  do
    local w = v + 1
    fs[#fs+1] = function() return w end
    if i == 2 then goto skip end
  end
  fs[#fs+1] = function() return v end
  ::skip::
end
local r = {} for _, f in ipairs(fs) do r[#r+1] = f() end
assert(table.concat(r, ",") == "11,10,21,31,30", table.concat(r, ","))
-- backward goto loop
local n = 0
::top::
n = n + 1
if n < 5 then goto top end
assert(n == 5)
-- nested loops, goto out of inner loop
local hits = 0
for a = 1, 3 do
  for b = 1, 3 do
    if b == 2 then goto next_a end
    hits = hits + 1
  end
  ::next_a::
end
assert(hits == 3)
-- goto as an identifier still works
local goto = 5; goto = goto + 1; assert(goto == 6)
local t = { goto = 1 }; assert(t.goto == 1)
-- escapes
assert("\x41\x62" == "Ab")
assert("a\z
        b" == "ab")
assert("\u{48}\u{e9}\u{20AC}" == "H\195\169\226\130\172")
-- break not last
while true do break; local x = 1 end
-- method call colon still fine
local o = { f = function(self, x) return x end }; assert(o:f(3) == 3)
-- while loop continue with repeated closure
local k, acc = 0, 0
while k < 10 do
  k = k + 1
  if k % 3 ~= 0 then goto cont end
  acc = acc + k
  ::cont::
end
assert(acc == 18)
print("ok")
