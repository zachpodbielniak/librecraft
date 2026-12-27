-- librecraft computer BIOS
--
-- Runs first on every boot.  It builds the familiar API on the host's
-- primitives (term, fs, os, peripheral), then runs rom/shell.lua.  The
-- program waits for events by yielding: the host resumes it with the
-- event's name and arguments.

local W, H = term.getSize()

-- ── events ─────────────────────────────────────────────────────────────
function os.pullEventRaw(filter)
  return coroutine.yield(filter)
end

function os.pullEvent(filter)
  local e = { os.pullEventRaw(filter) }
  if e[1] == "terminate" then error("Terminated", 0) end
  return unpack(e)
end

function sleep(seconds)
  local id = os.startTimer(seconds or 0)
  repeat local _, t = os.pullEvent("timer") until t == id
end

function os.version() return "librecraft BIOS 1.0" end

-- ── output ─────────────────────────────────────────────────────────────
local function newline()
  local _, y = term.getCursorPos()
  if y >= H then
    term.scroll(1)
    term.setCursorPos(1, H)
  else
    term.setCursorPos(1, y + 1)
  end
end

-- write: wraps at the right edge and on "\n"; returns lines printed
function write(text)
  text = tostring(text)
  local lines = 0
  local i = 1
  while i <= #text do
    local c = text:sub(i, i)
    if c == "\n" then
      newline(); lines = lines + 1
    elseif c == "\t" then
      term.write(" ")
    else
      local x = term.getCursorPos()
      if x > W then newline(); lines = lines + 1 end
      term.write(c)
    end
    i = i + 1
  end
  return lines
end

-- print: a line; returns nothing, as in Lua (0.97: the prompt answered
-- print(1 + 1) with "2" and then a 1, the lines it took)
function print(...)
  local parts = {}
  for i = 1, select("#", ...) do parts[#parts + 1] = tostring((select(i, ...))) end
  write(table.concat(parts, "\t"))
  newline()
end

function printError(...) print(...) end

-- read: one line from the keyboard (char, key and paste events)
function read(hide)
  local line = ""
  local sx, sy = term.getCursorPos()
  -- clearLine wipes the prompt too: keep it
  local function redraw_keep()
    local x, y = sx, sy
    term.setCursorPos(x, y)
    term.write(string.rep(" ", W - x + 1))
    term.setCursorPos(x, y)
    local shown = hide and string.rep(hide, #line) or line
    local room = W - x
    if #shown > room then shown = shown:sub(-room) end
    term.write(shown)
  end
  while true do
    local e, v = os.pullEvent()
    if e == "char" or e == "paste" then
      line = line .. v
      redraw_keep()
    elseif e == "key" then
      if v == "enter" then
        newline()
        return line
      elseif v == "backspace" and #line > 0 then
        line = line:sub(1, -2)
        redraw_keep()
      end
    end
  end
end

-- ── files ──────────────────────────────────────────────────────────────
-- fs.open(path, mode): "r" reads (readLine, readAll), "w"/"a" write
-- (write, writeLine, flush, close).  Writes reach the disk on flush/close.
function fs.open(path, mode)
  mode = mode or "r"
  if mode == "r" then
    local data, err = fs.read(path)
    if not data then return nil, err end
    local pos = 1
    return {
      readLine = function()
        if pos > #data then return nil end
        local nl = data:find("\n", pos, true)
        local line
        if nl then line = data:sub(pos, nl - 1); pos = nl + 1
        else line = data:sub(pos); pos = #data + 1 end
        return line
      end,
      readAll = function()
        local rest = data:sub(pos); pos = #data + 1; return rest
      end,
      close = function() end,
    }
  elseif mode == "w" or mode == "a" then
    local buf = {}
    local append = (mode == "a")
    local h = {}
    function h.write(s) buf[#buf + 1] = tostring(s) end
    function h.writeLine(s) buf[#buf + 1] = tostring(s) .. "\n" end
    function h.flush()
      local ok, err = fs.write(path, table.concat(buf), append)
      buf = {}; append = true
      return ok, err
    end
    function h.close() return h.flush() end
    if not append then
      local ok, err = fs.write(path, "", false)
      if not ok then return nil, err end
      append = true
    end
    return h
  end
  return nil, "bad mode"
end

function loadfile(path, env)
  local text, err = fs.read(path)
  if not text then return nil, err end
  local f, lerr = loadstring(text, "@" .. path)
  if not f then return nil, lerr end
  setfenv(f, env or getfenv(2))
  return f
end

function dofile(path)
  local f = assert(loadfile(path))
  return f()
end

-- os.run(env, path, ...): runs a program in its own environment
function os.run(env, path, ...)
  local e = setmetatable(env or {}, { __index = _G })
  local f, err = loadfile(path, e)
  if not f then printError(err); return false end
  local ok, perr = pcall(f, ...)
  if not ok then
    if perr ~= "Terminated" then printError(perr) else print("Terminated") end
    return false
  end
  return true
end

-- peripheral helpers
function peripheral.isPresent(side) return peripheral.getType(side) ~= nil end
function peripheral.find(kind)
  for _, side in ipairs(peripheral.getNames()) do
    if peripheral.getType(side) == kind then return side end
  end
  return nil
end

-- peripheral.wrap(name): a table whose methods call the peripheral
-- (0.39): local mon = peripheral.wrap("top"); mon.write("hi")
function peripheral.wrap(name)
  if not peripheral.isPresent(name) then return nil end
  return setmetatable({}, { __index = function(_, method)
    return function(...) return peripheral.call(name, method, ...) end
  end })
end

-- fs.copy(from, to): copies one file (across disks too: "disk/prog.lua")
function fs.copy(from, to)
  local data, err = fs.read(from)
  if not data then return nil, err end
  return fs.write(to, data, false)
end

-- ── gps (0.39) ─────────────────────────────────────────────────────────
-- Four or more computers running "gps host x y z" answer pings on channel
-- gps.CHANNEL with where they are; the modem tells how far each answer
-- came from, and three spheres meet in two points the fourth picks from.
gps = { CHANNEL = 65534 }

local function sub(a, b) return { a[1] - b[1], a[2] - b[2], a[3] - b[3] } end
local function add(a, b) return { a[1] + b[1], a[2] + b[2], a[3] + b[3] } end
local function mul(a, k) return { a[1] * k, a[2] * k, a[3] * k } end
local function dot(a, b) return a[1] * b[1] + a[2] * b[2] + a[3] * b[3] end
local function cross(a, b)
  return { a[2] * b[3] - a[3] * b[2], a[3] * b[1] - a[1] * b[3], a[1] * b[2] - a[2] * b[1] }
end
local function len(a) return math.sqrt(dot(a, a)) end

-- the two points at distances r1, r2, r3 from p1, p2, p3 (nil when apart)
local function trilaterate(p1, r1, p2, r2, p3, r3)
  local ex = sub(p2, p1)
  local d = len(ex)
  if d == 0 then return nil end
  ex = mul(ex, 1 / d)
  local i = dot(ex, sub(p3, p1))
  local ey = sub(sub(p3, p1), mul(ex, i))
  local ely = len(ey)
  if ely == 0 then return nil end
  ey = mul(ey, 1 / ely)
  local ez = cross(ex, ey)
  local j = dot(ey, sub(p3, p1))
  local x = (r1 * r1 - r2 * r2 + d * d) / (2 * d)
  local y = (r1 * r1 - r3 * r3 + i * i + j * j) / (2 * j) - (i / j) * x
  local zz = r1 * r1 - x * x - y * y
  if zz < -1 then return nil end
  local z = math.sqrt(math.max(zz, 0))
  local base = add(p1, add(mul(ex, x), mul(ey, y)))
  return add(base, mul(ez, z)), add(base, mul(ez, -z))
end

-- gps.locate([timeout]): x, y, z, or nil when fewer than four hosts answer
function gps.locate(timeout)
  -- a satellite in orbit (0.44) answers anywhere at once
  local sx, sy, sz = os.satellite()
  if sx then return sx, sy, sz end
  local reply = 65000 + os.getComputerID() % 500
  modem.open(reply)
  modem.transmit(gps.CHANNEL, reply, "PING")
  local fixes = {}
  local timer = os.startTimer(timeout or 2)
  while #fixes < 4 do
    local e, a, b, c, d = os.pullEvent()
    if e == "timer" and a == timer then break end
    if e == "modem_message" and a == reply then
      local x, y, z = c:match("^GPS (%-?%d+) (%-?%d+) (%-?%d+)$")
      if x then fixes[#fixes + 1] = { pos = { tonumber(x), tonumber(y), tonumber(z) }, dist = d } end
    end
  end
  modem.close(reply)
  if #fixes < 4 then return nil end
  local a, b = trilaterate(fixes[1].pos, fixes[1].dist, fixes[2].pos, fixes[2].dist, fixes[3].pos, fixes[3].dist)
  if not a then return nil end
  -- the fourth host's distance picks the right one (distances are whole blocks)
  local function err(p) return math.abs(len(sub(p, fixes[4].pos)) - fixes[4].dist) end
  local p = (not b or err(a) <= err(b)) and a or b
  return math.floor(p[1] + 0.5), math.floor(p[2] + 0.5), math.floor(p[3] + 0.5)
end

-- ── robots (0.40) ──────────────────────────────────────────────────────
-- On a robot, `robot` drives it.  Moving, turning and digging take ticks:
-- they return true when done, or false and why (blocked, battery empty).
-- Everything else answers at once.  See docs/computers/robots.org.
if host.kind() == "robot" then
  robot = {}
  local function wait(task)
    while true do
      local _, t, ok, why = os.pullEvent("robot_done")
      if t == task then
        if ok then return true end
        return false, why
      end
    end
  end
  local function action(name)
    return function()
      local task, why = host.call(name)
      if not task then return false, why end
      return wait(task)
    end
  end
  for _, name in ipairs({ "forward", "back", "up", "down", "turnLeft", "turnRight", "dig", "digUp", "digDown" }) do
    robot[name] = action(name)
  end
  local function now(name)
    return function(...) return host.call(name, ...) end
  end
  for _, name in ipairs({ "detect", "detectUp", "detectDown", "inspect", "inspectUp", "inspectDown",
                          "place", "placeUp", "placeDown", "drop", "dropUp", "dropDown",
                          "suck", "suckUp", "suckDown", "select", "getSelectedSlot", "getItemCount",
                          "getItemDetail", "equip", "getToolDetail", "attack", "fire", "getBattery", "refuel",
                          "till", "tillDown", "plant", "plantDown", "harvest", "harvestDown",
                          "getPosition", "getFacing", "getMode", "getModeCount", "getModeLabel",
                          "getModeProgram", "setModeLabel", "bindMode", "getPairingCode", "getId", "scan" }) do
    robot[name] = now(name)
  end
end

-- robots.command(id, code, command, ...): commands a robot over the radio
-- (it must be within this computer's radio range or its own, 128 blocks):
--   "deploy", text, path [, mode [, label]]   writes a program into it
--   "bindMode", n, path [, label] / "setMode", n / "start" / "stop" / "getTerminal"
-- returns ok, answer (or false, why) once the robot answers (2 s at most).
-- robots.send() sends without waiting; the answer is a robot_reply event.
function robots.command(id, code, command, ...)
  local ok, err = robots.send(id, code, command, ...)
  if not ok then return false, err end
  local timer = os.startTimer(2)
  while true do
    local e, a, b, c = os.pullEvent()
    if e == "robot_reply" and a == id then return b, c end
    if e == "timer" and a == timer then return false, "no answer" end
  end
end

-- ── network ────────────────────────────────────────────────────────────
-- http.get(url): waits for the answer; returns body, status or nil, reason
function http.get(url)
  local id, err = http.request(url)
  if not id then return nil, err end
  while true do
    local e, rid, a, b = os.pullEvent()
    if e == "http_success" and rid == id then return b, a end
    if e == "http_failure" and rid == id then return nil, a end
  end
end

-- websocket.open(url): waits until connected; returns a socket or nil, reason.
-- socket.send(text), socket.receive([timeout]) -> message or nil when
-- closed or timed out, socket.close()
function websocket.open(url)
  local id, err = websocket.connect(url)
  if not id then return nil, err end
  while true do
    local e, rid, a = os.pullEvent()
    if e == "websocket_success" and rid == id then break end
    if e == "websocket_failure" and rid == id then return nil, a end
  end
  local closed = false
  local s = {}
  function s.send(text) return websocket.send(id, text) end
  function s.receive(timeout)
    if closed then return nil end
    local timer = timeout and os.startTimer(timeout)
    while true do
      local e, rid, a = os.pullEvent()
      if e == "websocket_message" and rid == id then return a end
      if e == "websocket_closed" and rid == id then closed = true; return nil end
      if e == "timer" and rid == timer then return nil end
    end
  end
  function s.close() closed = true; websocket.close(id) end
  return s
end

-- ── the game's own net ─────────────────────────────────────────────────
-- Machines have a name and an address (docs/computers/net-api.org).  Every
-- function returns nil and a reason when it cannot.
for _, op in ipairs({ "info", "hosts", "lookup", "listen", "unlisten", "send", "ping", "trace",
                      "name", "address", "vlan", "share", "unshare", "routers" }) do
  net[op] = function(...) return net.call(op, ...) end
end

-- net.receive([port [, timeout]]): the next message; text, who from, their port, the port
function net.receive(port, timeout)
  local timer = timeout and os.startTimer(timeout)
  while true do
    local e, from, to, text, back = os.pullEvent()
    if e == "net_message" and (port == nil or to == port) then return text, from, back, to end
    if e == "timer" and from == timer then return nil, "no answer" end
  end
end

-- net.request(host, port, text [, timeout]): sends, and waits for the answer (5 seconds)
local next_port = 49152
function net.request(host, port, text, timeout)
  next_port = next_port < 65000 and next_port + 1 or 49152
  local mine = next_port
  local ok, err = net.listen(mine)
  if not ok then return nil, err end
  ok, err = net.send(host, port, text, mine)
  if not ok then net.unlisten(mine); return nil, err end
  local answer, from = net.receive(mine, timeout or 5)
  net.unlisten(mine)
  return answer, from
end

-- net.remote(what, host, ...): "screen", "list" [, dir], "get", file, "put", file, text,
-- "key"/"char"/"paste", text: on another computer of yours, or shared with you
function net.remote(what, host, ...)
  local id, err = net.call("remote", what, host, ...)
  if not id then return nil, err end
  local timer = os.startTimer(30)
  while true do
    local e, a, ok, text = os.pullEvent()
    if e == "net_reply" and a == id then
      if ok then return text end
      return nil, text
    end
    if e == "timer" and a == timer then return nil, "no answer" end
  end
end

-- ── the AI ────────────────────────────────────────────────────────────
-- What your racks can run answers here (docs/computers/ai.org).
ai = {}
-- ai.start(text): asks; its number, or nil and why not.  Then come the events
-- ai_text (number, piece), and ai_done (number, cut short) or ai_failed (number, why)
-- (how: "look": it may only read)
function ai.start(text, how) return net.call("ai", "ask", text, how) end
function ai.stop(id) return net.call("ai", "stop", id) end
-- ai.info(): enabled, compute, racks, tier, next, nextCompute, requests, tokens, questions
function ai.info() return net.call("ai", "info") end

-- ai.crew(verb [, robot [, mode]]): list, screen, start, stop your robots (0.92);
-- the answer as text, or nil and why
function ai.crew(verb, robot, mode)
  local id, err = net.call("ai", "robots", verb, robot, mode)
  if not id then return nil, err end
  local timer = os.startTimer(10)
  while true do
    local e, a, ok, text = os.pullEventRaw()
    if e == "terminate" then return nil, "stopped" end
    if e == "timer" and a == timer then return nil, "no answer" end
    if e == "ai_crew" and a == id then
      if ok then return text end
      return nil, text
    end
  end
end
-- ai.robots(): your robots: id, x, y, z, battery, capacity, on, mode
function ai.robots()
  local text, err = ai.crew("list")
  if not text then return nil, err end
  local out = {}
  -- ID at X Y Z, battery B of C Wh, on, mode M; programs: ...
  for line in text:gmatch("[^\n]+") do
    local w = {}
    for one in line:gmatch("%S+") do w[#w + 1] = one end
    local function num(n) return tonumber(((w[n] or ""):gsub("[,;]", ""))) end
    if #w[1] == 16 and w[2] == "at" then
      out[#out + 1] = { id = w[1], x = num(3), y = num(4), z = num(5), battery = num(7), capacity = num(9), on = w[11] == "on,", mode = num(13) }
    end
  end
  return out
end
-- ai.ask(text [, on_text]): asks and waits: the whole answer, or nil and why
-- not.  on_text(piece) is called with each piece as it comes
function ai.ask(text, on_text, how)
  local id, err = ai.start(text, how)
  if not id then return nil, err end
  local all = {}
  while true do
    local e, a, b = os.pullEventRaw()
    if e == "terminate" then ai.stop(id); return nil, "stopped" end
    if a == id then
      if e == "ai_text" then
        all[#all + 1] = b
        if on_text then on_text(b) end
      elseif e == "ai_done" then
        return table.concat(all), b
      elseif e == "ai_failed" then
        return nil, b
      end
    end
  end
end

-- modem.receive(channel [, timeout]): the next message on a channel
function modem.receive(channel, timeout)
  local timer = timeout and os.startTimer(timeout)
  while true do
    local e, a, b, c, d = os.pullEvent()
    if e == "modem_message" and (channel == nil or a == channel) then return c, b, d end
    if e == "timer" and a == timer then return nil end
  end
end

-- ── boot ───────────────────────────────────────────────────────────────
term.clear()
term.setCursorPos(1, 1)
print(os.version())
local ok, err = pcall(dofile, "rom/shell.lua")
if not ok then printError(err) end
print("Press any key to turn off.")
os.pullEventRaw("char")
