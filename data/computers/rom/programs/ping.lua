-- ping <host>: whether a machine answers, and how fast
local host = ...
if not host then print("ping <name or address>"); return end
for n = 1, 4 do
  local ms, err = net.ping(host)
  if ms then print(string.format("answer from %s: %.0f ms", host, ms)) else print(err); return end
  sleep(0.5)
end
