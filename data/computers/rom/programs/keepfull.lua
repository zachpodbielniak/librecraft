-- keepfull <tank side> <machine side>: keeps a tank between 20 % and
-- 90 % by switching the machine that fills it (a pumpjack, a refinery).
local args = { ... }
local tank, machine = args[1], args[2]
if not tank or not machine then print("keepfull <tank side> <machine side>"); return end
print("Watching the " .. tank .. " tank; Ctrl+T stops.")
while true do
  local info = peripheral.call(tank, "getInfo")
  if info then
    local level = 0
    for _, v in pairs(info.bars) do level = v end
    if level > 0.9 then peripheral.call(machine, "setEnabled", false)
    elseif level < 0.2 then peripheral.call(machine, "setEnabled", true) end
  end
  sleep(2)
end
