-- traceroute <host>: every router on the way
local host = ...
if not host then print("traceroute <name or address>"); return end
local way, err = net.trace(host)
if not way then print(err); return end
for n, hop in ipairs(way) do
  print(string.format("%2d %5.0f ms  %s", n, hop[2], hop[1]))
  print("            " .. (n < #way and "by " or "") .. hop[3])
end
