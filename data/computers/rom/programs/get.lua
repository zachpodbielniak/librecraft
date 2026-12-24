-- get <host> <file> [as]: a file from another computer of yours
local host, from, to = ...
if not from then print("get <host> <file> [as]"); return end
local text, err = net.remote("get", host, from)
if not text then print(err); return end
local ok
ok, err = fs.write(to or from, text, false)
print(ok and ("got " .. (to or from) .. ", " .. #text .. " bytes") or err)
