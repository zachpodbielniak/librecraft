-- librecraft shell
--
-- Commands: help, ls, cat, write <file>, rm <path>, mkdir <path>,
-- cp <from> <to>, clear, id, peripherals, info <side>, on <side>,
-- off <side>, label [text], eject, lua, reboot, shutdown.  "= <expression>" evaluates Lua and prints the result.  Any
-- other word runs rom/programs/<word>.lua or <word>.lua from the
-- computer's own files.

local commands = {}

-- results with their count, so trailing and leading nils still print
local function pack(...) return { n = select("#", ...), ... } end
local function show(res)
  if not res[1] then print(res[2]); return end
  if res.n > 1 then
    local out = {}
    for i = 2, res.n do out[#out + 1] = tostring(res[i]) end
    print(table.concat(out, " "))
  end
end

local function words(line)
  local t = {}
  for w in line:gmatch("%S+") do t[#t + 1] = w end
  return t
end

function commands.help()
  print("help ls cat write rm mkdir cp clear id")
  print("peripherals info on off label eject lua reboot shutdown")
  print("= <lua expression>   programs: " .. table.concat(fs.list("rom/programs"), " "))
end

function commands.ls(path)
  local list, err = fs.list(path or "")
  if not list then print(err); return end
  for _, name in ipairs(list) do
    local full = (path and path ~= "" and (path .. "/") or "") .. name
    print(fs.isDir(full) and (name .. "/") or name)
  end
end
commands.dir = commands.ls

function commands.cat(path)
  if not path then print("cat <file>"); return end
  local text, err = fs.read(path)
  if not text then print(err); return end
  write(text)
  if text:sub(-1) ~= "\n" then print() end
end

-- write <file>: type lines; a line with a single "." ends it
function commands.write(path)
  if not path then print("write <file>"); return end
  local lines = {}
  print("Type lines; '.' alone ends.")
  while true do
    write(": ")
    local line = read()
    if line == "." then break end
    lines[#lines + 1] = line
  end
  local ok, err = fs.write(path, table.concat(lines, "\n") .. "\n", false)
  print(ok and ("wrote " .. path) or err)
end

function commands.rm(path)
  if not path then print("rm <path>"); return end
  local ok, err = fs.delete(path)
  if not ok then print(err) end
end

function commands.mkdir(path)
  if not path then print("mkdir <path>"); return end
  local ok, err = fs.makeDir(path)
  if not ok then print(err) end
end

-- cp <from> <to>: copies a file (to and from a floppy: cp prog.lua disk/prog.lua)
function commands.cp(from, to)
  if not from or not to then print("cp <from> <to>"); return end
  local ok, err = fs.copy(from, to)
  if not ok then print(err) end
end
commands.copy = commands.cp

-- the first disk drive this computer reaches
local function drive()
  local name = peripheral.find("disk_drive")
  if not name then print("No disk drive."); return nil end
  return name
end

-- label [text]: shows (or sets) the floppy's label
function commands.label(...)
  local name = drive()
  if not name then return end
  local text = table.concat({ ... }, " ")
  if text == "" then
    print(peripheral.call(name, "getDiskLabel") or "(no label)")
  else
    peripheral.call(name, "setDiskLabel", text)
  end
end

function commands.eject()
  local name = drive()
  if name then peripheral.call(name, "ejectDisk") end
end

function commands.clear()
  term.clear()
  term.setCursorPos(1, 1)
end

function commands.id()
  print("This is computer " .. string.format("%08x", os.getComputerID()))
end

function commands.peripherals()
  local names = peripheral.getNames()
  if #names == 0 then print("no peripherals") end
  for _, side in ipairs(names) do print(side .. ": " .. peripheral.getType(side)) end
end

function commands.info(side)
  if not side then print("info <side>"); return end
  local info, err = peripheral.call(side, "getInfo")
  if not info then print(err); return end
  print(info.kind .. (info.enabled and " (on)" or " (off)"))
  for label, v in pairs(info.bars) do print(string.format("  %-34s %3d%%", label, math.floor(v * 100 + 0.5))) end
end

function commands.on(side) peripheral.call(side, "setEnabled", true) end
function commands.off(side) peripheral.call(side, "setEnabled", false) end

function commands.lua()
  print("Lua prompt; 'exit' leaves.")
  local env = setmetatable({}, { __index = _G })
  while true do
    write("lua> ")
    local line = read()
    if line:match("^%s*exit%s*%(?%s*%)?%s*$") then return end
    local f, err = loadstring("return " .. line, "=lua")
    if not f then f, err = loadstring(line, "=lua") end
    if not f then print(err) else
      setfenv(f, env)
      show(pack(pcall(f)))
    end
  end
end

function commands.reboot() os.reboot(); sleep(1) end
function commands.shutdown() os.shutdown(); sleep(1) end

local function run(line)
  if line:sub(1, 1) == "=" then
    local f, err = loadstring("return " .. line:sub(2), "=expr")
    if not f then print(err); return end
    show(pack(pcall(f)))
    return
  end
  local w = words(line)
  if #w == 0 then return end
  local name = table.remove(w, 1)
  if commands[name] then
    local ok, err = pcall(commands[name], unpack(w))
    if not ok then print(err) end
    return
  end
  for _, path in ipairs({ "rom/programs/" .. name .. ".lua", name .. ".lua", name }) do
    if fs.exists(path) and not fs.isDir(path) then
      os.run({}, path, unpack(w))
      return
    end
  end
  print("No such program: " .. name)
end

-- a robot (0.40): its mode's program runs first; the shell is there when it ends
if robot then
  commands.mode = function(n, file, ...)
    if not n then
      for i = 1, robot.getModeCount() do
        print(i .. ": " .. (robot.getModeLabel(i) or "-") .. "  " .. (robot.getModeProgram(i) or "(no program)"))
      end
      return
    end
    if not file then print("mode <n> <program> [label]"); return end
    robot.bindMode(tonumber(n), file)
    local label = table.concat({ ... }, " ")
    if label ~= "" then robot.setModeLabel(tonumber(n), label) end
  end
  local m = robot.getMode()
  if m and m > 0 then
    local prog = robot.getModeProgram(m)
    if prog then
      print("Mode " .. m .. ": " .. prog:gsub("^rom/programs/", ""))
      -- the very file that is bound: its own quarry.lua, not the one every
      -- robot comes with (that one is bound as rom/programs/quarry.lua)
      local w = words(prog)
      local path = table.remove(w, 1)
      if path and not fs.exists(path) then path = path .. ".lua" end
      if path and fs.exists(path) and not fs.isDir(path) then os.run({}, path, unpack(w))
      else run((prog:gsub("%.lua$", ""))) end
    elseif not robot.getModeLabel(m) then
      print("Mode " .. m .. " has no program: mode " .. m .. " <file> [label]")
    end
  end
end

print("Type 'help' for commands.")
if fs.exists("startup.lua") then run("startup") end
while true do
  write("> ")
  local line = read()
  run(line)
end
