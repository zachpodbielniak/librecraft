-- put <host> <file> [as]: a file to another computer of yours
local host, from, to = ...
if not from then print("put <host> <file> [as]"); return end
local text, err = fs.read(from)
if not text then print(err); return end
local ok
ok, err = net.remote("put", host, to or from, text)
print(ok and "done" or err)
