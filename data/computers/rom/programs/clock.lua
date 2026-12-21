-- clock [monitor]: how long this computer has run, large on a monitor
-- (the first one found).  Ctrl+T stops it.
local name = ({ ... })[1] or peripheral.find("monitor")
if not name then print("No monitor."); return end
local mon = peripheral.wrap(name)
mon.setTextScale(2)
while true do
  local w, h = mon.getSize()
  local t = math.floor(os.clock())
  local text = string.format("%02d:%02d:%02d", math.floor(t / 3600), math.floor(t / 60) % 60, t % 60)
  mon.setBackgroundColor(15)
  mon.clear()
  mon.setTextColor(mon.isColor() and 4 or 0)
  mon.setCursorPos(math.max(1, math.floor((w - #text) / 2) + 1), math.max(1, math.floor((h + 1) / 2)))
  mon.write(text)
  sleep(1)
end
