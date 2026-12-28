-- netmap: your machines and your peers'
local hosts, err = net.hosts()
if not hosts then print(err); return end
table.sort(hosts, function(a, b) return a.name < b.name end)
for n, h in ipairs(hosts) do
  print(string.format("%-20s %-11s %s%s", h.name:sub(1, 20), h.kind, h.address ~= "" and h.address or "-",
                      not h.awake and " (asleep)" or h.joined == false and " no line" or ""))
  if n % 17 == 0 and n < #hosts then write("-- any key --"); os.pullEvent("char"); print() end
end
for n, r in ipairs(net.routers()) do
  print(string.format("%s %d at %d %d %d%s%s", r.kind, n, r.x, r.y, r.z, r.running and "" or ", no electricity",
                      r.public ~= "" and (", " .. r.public) or ""))
end
