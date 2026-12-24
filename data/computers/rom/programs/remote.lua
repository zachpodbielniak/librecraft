-- remote <host>: another computer's screen and keyboard (Ctrl+T leaves)
local host = ...
if not host then print("remote <host>"); return end
local screen, err = net.remote("screen", host)
if not screen then print(err); return end
local function draw(text)
  local y = 1
  for line in text:gmatch("([^\n]*)\n") do
    if y > 19 then break end
    term.setCursorPos(1, y)
    -- the last cell stays free, or the screen would scroll
    write(y == 19 and line:sub(1, 50) or line)
    y = y + 1
  end
end
term.clear()
draw(screen)
local asked = net.call("remote", "screen", host)
local timer = os.startTimer(0.5)
while true do
  local e, a, b, c = os.pullEventRaw()
  if e == "terminate" then break end
  if e == "char" or e == "key" or e == "paste" then
    net.call("remote", e, host, a)
  elseif e == "net_reply" and a == asked then
    asked = nil
    if b then draw(c) else term.clear(); term.setCursorPos(1, 1); print(c); break end
  elseif e == "timer" and a == timer then
    if not asked then asked = net.call("remote", "screen", host) end
    timer = os.startTimer(0.5)
  end
end
term.setCursorPos(1, 19)
print()
