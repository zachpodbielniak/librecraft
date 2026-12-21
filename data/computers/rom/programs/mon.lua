-- mon <monitor> <text...>: writes a line on a monitor (clearing it first).
-- mon <monitor> touch: prints where the monitor is touched (Ctrl+T stops).
local args = { ... }
local name = args[1]
if not name then print("mon <monitor> <text...> | mon <monitor> touch"); return end
local mon = peripheral.wrap(name)
if not mon then print("No monitor called " .. name); return end
if args[2] == "touch" then
  while true do
    local e, side, x, y = os.pullEvent("monitor_touch")
    print(string.format("touched at %d, %d (%s)", x, y, side))
  end
end
table.remove(args, 1)
mon.clear()
mon.setCursorPos(1, 1)
mon.write(table.concat(args, " "))
