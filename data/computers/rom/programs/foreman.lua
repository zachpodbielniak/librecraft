-- foreman: a goal for your robots (docs/computers/crews.org)
--
--   foreman [-t MINUTES] [-b WH] [-m MODE] GOAL...
--
-- Asks the AI for a plan, waits for your yes, has it write each robot's
-- program, starts them, and looks after them until the goal is reached, the
-- time is up or the crew has used so much battery.  Q stops it all.
-- The limits are kept here, not by the AI.
local args = { ... }
local minutes, budget, mode = 20, 500, 4
while args[1] and args[1]:sub(1, 1) == "-" do
  local o, v = table.remove(args, 1), tonumber(args[1])
  if not v or v <= 0 then printError("foreman: " .. o .. " what?"); return end
  table.remove(args, 1)
  if o == "-t" then minutes = v elseif o == "-b" then budget = v elseif o == "-m" then mode = math.floor(v)
  else printError("foreman: -t MINUTES, -b WH or -m MODE, not " .. o); return end
end
local goal = table.concat(args, " ")
if goal == "" then print("foreman [-t MINUTES] [-b WH] [-m MODE] GOAL"); return end

local info, err = ai.info()
if not info or not info.enabled or info.tier == "" then
  printError(err or (info and not info.enabled and "AI is switched off on this server.") or "No AI: too little graphics compute within reach.")
  return
end
local robots
robots, err = ai.robots()
if not robots then printError(err); return end
if #robots == 0 then printError("You have no robots near a player."); return end

local function ask(text, how)
  print("(thinking...)")
  local answer, why = ai.ask(text, nil, how)
  if not answer then printError(why) end
  return answer
end

-- 1. the plan
local rules = "You are the foreman of a crew of my robots. My goal: " .. goal .. "\n"
  .. "Limits: " .. minutes .. " minutes, " .. budget .. " Wh of battery for all together, only my own land.\n"
local plan
local change = ""
while true do
  plan = ask(rules .. (plan and ("Your plan was:\n" .. plan .. "\nChange it: " .. change .. "\n") or "")
    .. "Look at my_robots, my_land and my_storage. Then answer with the plan only: one line for each robot you want, "
    .. "beginning with its 16 digit id, then what it does; and a last line with what may go wrong. Leave out the robots you do not need. Use as few as it takes. "
    .. "If the goal needs a tool a robot does not hold (a pickaxe for stone and ores, or nothing drops), say so in the last line. Load and start nothing yet.", "look")
  if not plan then return end
  print(plan)
  write("Go ahead? (yes, no, or what to change) ")
  local said = read()
  if not said or said == "" or said:lower():match("^n") then print("Nothing was done."); return end
  if said:lower():match("^y") then break end
  change = said
end
local crew, known, was_off = {}, {}, {}
for _, r in ipairs(robots) do known[r.id] = r; was_off[r.id] = not r.on end
-- (a robot is in the crew when a line begins with it, a "1." or a "Robot" before it or not; not when it is only spoken of)
for line in plan:lower():gmatch("[^\n]+") do
  for at, id in line:gmatch("()(%x+)") do
    if at > 12 then break end
    if known[id] then crew[#crew + 1] = known[id]; known[id] = nil; break end
  end
end
if #crew == 0 then printError("The plan names none of your robots."); return end

-- 2. their programs
local told = ask(rules .. "The plan, which I accepted:\n" .. plan .. "\nNow write each robot's program and load it with load_robot, mode " .. mode
  .. ", label crew. Read the robots documentation first. A program works in small rounds, prints a line after each, "
  .. "stays on my land, and ends by itself when its work is done or its battery is under a sixth. Do not start them: I do. Then say in a line each what you loaded.")
if not told then return end
print(told)

-- 3. work
-- the crew, and whoever was off before and is not now; those that would not
local function halt()
  local stop, left = {}, {}
  for _, r in ipairs(crew) do stop[r.id] = true end
  for _, r in ipairs(ai.robots() or {}) do
    if r.on and was_off[r.id] then stop[r.id] = true end
  end
  for id in pairs(stop) do
    local ok
    for _ = 1, 5 do
      ok = ai.crew("stop", id)
      if ok then break end
      sleep(1)
    end
    if not ok then left[#left + 1] = id end
  end
  return left
end
local working = 0
for _, r in ipairs(crew) do
  local ok, why = ai.crew("start", r.id, mode)
  if ok then working = working + 1 else printError(r.id .. ": " .. tostring(why)) end
end
if working == 0 then printError("Nobody started."); return end
print(working .. " at work. Q stops them.")

local used, last = 0, {}
for _, r in ipairs(crew) do last[r.id] = r.battery end
local began, looked = os.clock(), os.clock()
local over
while not over do
  local timer = os.startTimer(10)
  local e, a
  repeat e, a = os.pullEventRaw() until e == "terminate" or e == "char" or (e == "timer" and a == timer)
  if e == "terminate" or (e == "char" and a:lower() == "q") then over = "You stopped it."; break end
  local now = ai.robots()
  local any = false
  for _, r in ipairs(now or {}) do
    if last[r.id] then
      if r.battery < last[r.id] then used = used + last[r.id] - r.battery end
      last[r.id] = r.battery
      any = any or r.on
    end
  end
  if used >= budget then over = "The battery budget is used up."
  elseif os.clock() - began >= minutes * 60 then over = "The time is up."
  elseif now and not any then over = "Everybody has stopped."
  elseif os.clock() - looked >= 180 then
    looked = os.clock()
    local how = ask(rules .. "The crew is at work by this plan:\n" .. plan .. "\nSo far " .. math.floor(used) .. " Wh and "
      .. math.floor((os.clock() - began) / 60) .. " minutes. Look at each robot_screen. If the goal is reached begin your answer with DONE. "
      .. "If a program is broken, load a mended one. Say in one or two lines how it goes.")
    if how then
      print(how)
      if how:match("^%s*DONE") then over = "The goal is reached." end
    end
  end
end
local left = halt()
print(over .. " " .. math.floor(used) .. " Wh, " .. math.ceil((os.clock() - began) / 60) .. " minutes.")
if #left == 0 then print("Everybody has stopped.")
else printError("Still at work, go and look: " .. table.concat(left, " ")) end
