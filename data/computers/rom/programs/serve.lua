-- serve <port> <folder>: answers "browse" with files of a folder
-- (index.txt when none is asked for).  Ctrl+T stops.
local port, dir = ...
port = tonumber(port)
if not port then print("serve <port> <folder>"); return end
dir = dir or ""
local ok, err = net.listen(port)
if not ok then print(err); return end
print("Serving on port " .. port .. " of " .. net.info().name)
while true do
  local path, from, back = net.receive(port)
  if back and back > 0 then
    -- only what is in the folder: no way up out of it
    if path == "" then path = "index.txt" end
    local text = not path:find("..", 1, true) and fs.read((dir ~= "" and dir .. "/" or "") .. path)
    net.send(from, back, text and text:sub(1, 32000) or ("There is no " .. path:sub(1, 40)), port)
    print(from .. "  " .. path:sub(1, 30))
  end
end
