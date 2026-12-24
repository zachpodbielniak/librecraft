-- browse <host>[:port] [file]: reads what "serve" serves (port 80).  The
-- public net has weather.net, time.net and market.net.
local host, path = ...
if not host then print("browse <host>[:port] [file]"); return end
local name, port = host:match("^(.-):(%d+)$")
local text, err = net.request(name or host, tonumber(port or 80), path or "")
print(text or err)
