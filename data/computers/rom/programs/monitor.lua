-- monitor: shows every peripheral's bars, refreshed each second.
-- Ctrl+T (terminate) stops it.
while true do
  term.clear()
  term.setCursorPos(1, 1)
  print("Machines (Ctrl+T stops)")
  for _, side in ipairs(peripheral.getNames()) do
    local info = peripheral.call(side, "getInfo")
    if info then
      print(side .. ": " .. info.kind .. (info.enabled and "" or " (off)"))
      for label, v in pairs(info.bars) do
        local filled = math.floor(v * 20 + 0.5)
        print(string.format("  [%s%s] %s", string.rep("#", filled), string.rep(".", 20 - filled), label))
      end
    end
  end
  sleep(1)
end
