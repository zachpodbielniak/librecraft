-- ai: talk to the AI your racks run (docs/computers/ai.org)
--
--   ai                         a conversation; an empty line or Ctrl+T ends it
--   ai QUESTION...             one question
--   ai write FILE WHAT...      writes a program
--   ai fix FILE [WHAT'S WRONG] runs it, and mends what breaks
--   ai explain FILE            what a program does
--   ai info                    which model you have, and what the next one takes
local args = { ... }
local W = term.getSize()

-- pieces of text, wrapped between words, as they come
local col, word = 0, ""
local function newline() print(); col = 0 end
local function flush()
  if word == "" then return end
  while #word > W - 1 do
    if col > 0 then newline() end
    write(word:sub(1, W - 1)); word = word:sub(W); newline()
  end
  if col + #word > W - 1 then newline() end
  write(word); col = col + #word; word = ""
end
local function say(piece)
  for c in piece:gmatch("[%z\1-\127\194-\244][\128-\191]*") do
    if c == "\n" then flush(); newline()
    elseif c == " " or c == "\t" then
      flush()
      if col > 0 and col < W - 1 then write(" "); col = col + 1 end
    else word = word .. c end
  end
end

local function ask(text)
  col, word = 0, ""
  write("...")
  local _, y = term.getCursorPos()
  local first = true
  local answer, err = ai.ask(text, function(piece)
    if first then
      term.setCursorPos(1, y); term.clearLine(); first = false
    end
    say(piece)
  end)
  if first then term.setCursorPos(1, y); term.clearLine() end
  flush()
  if col > 0 then newline() end
  if not answer then printError(err) elseif err then print("(that was as long as this model's answers get)") end
  return answer
end

local function compute(tf)
  if tf >= 1000 then return string.format("%.1f PF", tf / 1000) end
  return string.format("%.0f TF", tf)
end

local function info()
  local i, err = ai.info()
  if not i then printError(err); return false end
  if not i.enabled then print("AI is switched off on this server."); return false end
  if i.tier ~= "" then
    print(i.tier .. ", on " .. compute(i.compute) .. " from " .. i.racks .. (i.racks == 1 and " machine" or " machines"))
  else
    print("No AI: this computer reaches " .. compute(i.compute) .. " of graphics compute.")
  end
  if i.next then print("Next: " .. i.next .. " with " .. compute(i.nextCompute)) end
  if not i.trusted then print("It may hold somebody else's programs: the AI can only use this computer's files until you say /net trust NAME.") end
  return i.tier ~= ""
end

local what = args[1]
if what == "info" then info(); return end
if what == "write" and args[3] then
  local file = args[2]
  if not file:find("%.") then file = file .. ".lua" end
  local before = fs.exists(file) and fs.read(file) or nil
  ask("Write a program for this computer, or for my robot if it is one for a robot, and save it on this computer with write_file as \""
      .. file .. "\". Read the documentation it needs first. What it should do: " .. table.concat(args, " ", 3)
      .. "\nThen say in two or three lines how to run it.")
  if fs.exists(file) and fs.read(file) ~= before then print("Saved: " .. file) else print("Nothing was saved.") end
  return
end
if what == "fix" and args[2] then
  local file = args[2]
  if not fs.exists(file) and fs.exists(file .. ".lua") then file = file .. ".lua" end
  local text, err = fs.read(file)
  if not text then printError(err); return end
  local wrong = table.concat(args, " ", 3)
  if wrong == "" then
    local fn, bad = loadfile(file)
    local ok = fn ~= nil
    if fn then
      print("Running " .. file .. " ...")
      ok, bad = pcall(fn)
    end
    if ok then print("It ran without an error. Say what is wrong: ai fix " .. args[2] .. " WHAT"); return end
    wrong = tostring(bad)
    printError(wrong)
  end
  ask("My program \"" .. file .. "\" on this computer does not work. Read it, mend it and save it under the same name. What goes wrong: "
      .. wrong .. "\nThen say in a line or two what it was.")
  return
end
if what == "explain" and args[2] then
  ask("Read \"" .. args[2] .. "\" on this computer and explain shortly what it does and how to use it.")
  return
end
if what then ask(table.concat(args, " ")); return end

-- a conversation: every question carries what was said before
if not info() then return end
print("Ask away. An empty line ends it.")
local said = {}
while true do
  write("> ")
  local line = read()
  if not line or line == "" then break end
  local text = line
  if #said > 0 then
    text = "What we said before:\n" .. table.concat(said, "\n") .. "\n\nNow: " .. line
  end
  local answer = ask(text)
  if answer then
    said[#said + 1] = "I said: " .. line
    said[#said + 1] = "You said: " .. answer
    -- the oldest go first
    local n = 0
    for i = #said, 1, -1 do
      n = n + #said[i]
      if n > 9000 then for _ = 1, i do table.remove(said, 1) end; break end
    end
  end
end
