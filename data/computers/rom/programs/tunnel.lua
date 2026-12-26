-- tunnel [length]: digs a tunnel one wide and two high ahead (32 blocks),
-- then comes back. A robot's mode 2 (0.97).
if not robot then print("tunnel runs on a robot."); return end
local length = tonumber(({ ... })[1]) or 32
if not robot.getToolDetail() then
  print("I have no tool. Put a pickaxe into the slot marked tool.")
  return
end

local function full()
  for i = 1, 16 do if robot.getItemCount(i) == 0 then return false end end
  return true
end

local gone, why = 0, "that is the length"
while gone < length do
  -- enough left to come back, and some
  if robot.getBattery() < gone * 0.5 + 8 then why = "my battery runs low"; break end
  if full() then why = "I carry all I can"; break end
  local tries = 0
  while robot.detect() and tries < 12 do
    if not robot.dig() then break end
    tries = tries + 1          -- sand and gravel fall in again
  end
  if robot.detect() then why = "that is too hard for my tool"; break end
  local ok, err = robot.forward()
  if not ok then why = tostring(err); break end
  gone = gone + 1
  if robot.detectUp() then robot.digUp() end
  if gone % 8 == 0 then print(gone .. " blocks") end
end
print("Back after " .. gone .. ": " .. why .. ".")
robot.turnLeft() robot.turnLeft()
for _ = 1, gone do
  if not robot.forward() then robot.dig() robot.forward() end
end
robot.turnLeft() robot.turnLeft()
print("Done.")
