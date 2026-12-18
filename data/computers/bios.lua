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

function print(...)
  local parts = {}
  for i = 1, select("#", ...) do parts[#parts + 1] = tostring((select(i, ...))) end
  local n = write(table.concat(parts, "\t"))
  newline()
  return n + 1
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
