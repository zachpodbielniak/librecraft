-- quarry [size] [depth]: digs a square pit ahead, layer by layer (5 across,
-- 24 deep). What it digs goes into a chest behind the robot when it is full,
-- or stays in it. A robot's mode 3 (0.97).
if not robot then print("quarry runs on a robot."); return end
local args = { ... }
local size = math.max(1, math.min(tonumber(args[1]) or 5, 16))
local depth = tonumber(args[2]) or 24
if not robot.getToolDetail() then
  print("I have no tool. Put a pickaxe into the slot marked tool.")
  return
end

-- where it is from its start: right, down, ahead; and which way it faces
-- (0 ahead, 1 right, 2 back, 3 left)
local x, y, z, facing = 0, 0, 0, 0

local function turn_to(want)
  local by = (want - facing) % 4
  if by == 3 then robot.turnLeft() else for _ = 1, by do robot.turnRight() end end
  facing = want
end

local function step()
  for _ = 1, 20 do
    if robot.forward() then
      if facing == 0 then z = z + 1 elseif facing == 1 then x = x + 1
      elseif facing == 2 then z = z - 1 else x = x - 1 end
      return true
    end
    if robot.detect() then
      if not robot.dig() then return false end
    else
      robot.attack() sleep(0.4)     -- something stands there
    end
  end
  return false
end

local function sink()
  if robot.detectDown() and not robot.digDown() then return false end
  if not robot.down() then return false end
  y = y + 1
  return true
end

local function rise(to)
  while y > to do
    if not robot.up() then robot.digUp() if not robot.up() then return false end end
    y = y - 1
  end
  return true
end

local function go(tx, tz)
  while z ~= tz do turn_to(z < tz and 0 or 2) if not step() then return false end end
  while x ~= tx do turn_to(x < tx and 1 or 3) if not step() then return false end end
  return true
end

local function full()
  for i = 1, 16 do if robot.getItemCount(i) == 0 then return false end end
  return true
end

-- up, back to the start, everything into the chest behind; and down again
local function unload(again)
  local ox, oy, oz = x, y, z
  if not rise(0) then return false end
  -- (over the pit's own rows, not through its wall)
  while x ~= 0 do turn_to(3) if not step() then return false end end
  while z ~= 0 do turn_to(2) if not step() then return false end end
  turn_to(2)
  for i = 1, 16 do
    if robot.getItemCount(i) > 0 and peripheral.isPresent("front") then robot.select(i) robot.drop() end
  end
  robot.select(1)
  if not again or full() then return false end
  if not go(0, oz) or not go(ox, oz) then return false end
  while y < oy do if not sink() then return false end end
  return true
end

print("A pit " .. size .. " by " .. size .. ", " .. depth .. " deep.")
local why = "that is the depth"
local working = step()
if not working then why = "something hard is in the way" end
-- room and charge to go on: else it says why not
local function fit()
  if full() and not unload(true) then why = "I carry all I can"; return false end
  if robot.getBattery() < (x + y + z) * 0.5 + 12 then why = "my battery runs low"; return false end
  return true
end

while working and y < depth do
  if not fit() then break end
  if not sink() then why = "it gets too hard down there"; break end
  local from_near = z == 1
  for row = 1, size do
    -- a row away from the start or back, whichever end it stands at
    local target = (z == 1) and size or 1
    while z ~= target do
      -- (first: coming back from the chest it faces along its way there)
      if not fit() then working = false; break end
      turn_to(z < target and 0 or 2)
      if not step() then why = "it gets too hard down there"; working = false; break end
    end
    if not working then break end
    if row < size then
      -- the next row: to the right on one layer, to the left on the next
      local side = (y % 2 == 1) and 1 or 3
      turn_to(side)
      if not step() then why = "it gets too hard down there"; working = false; break end
    end
  end
  if working and y % 4 == 0 then print(y .. " deep") end
end
print("Up from " .. y .. ": " .. why .. ".")
unload(false)
turn_to(0)
print("Done.")
