-- stairs [depth]: digs a stair down ahead, high enough to walk (24 blocks),
-- then comes back up. A robot's mode 4 (0.97).
if not robot then print("stairs runs on a robot."); return end
local depth = tonumber(({ ... })[1]) or 24
if not robot.getToolDetail() then
  print("I have no tool. Put a pickaxe into the slot marked tool.")
  return
end

local function clear(look, dig)
  local tries = 0
  while look() and tries < 12 do
    if not dig() then return false end
    tries = tries + 1
  end
  return not look()
end

local gone, why = 0, "that is the depth"
while gone < depth do
  if robot.getBattery() < gone * 1.0 + 10 then why = "my battery runs low"; break end
  if not clear(robot.detect, robot.dig) then why = "that is too hard for my tool"; break end
  if not robot.forward() then why = "something is in the way"; break end
  -- head room over the step it stands on, and over that
  clear(robot.detectUp, robot.digUp)
  if not clear(robot.detectDown, robot.digDown) or not robot.down() then
    robot.back()
    why = "that is too hard for my tool"
    break
  end
  gone = gone + 1
  if gone % 8 == 0 then print(gone .. " down") end
end
print("Up from " .. gone .. ": " .. why .. ".")
for _ = 1, gone do
  if not robot.up() then break end
  robot.back()
end
print("Done.")
