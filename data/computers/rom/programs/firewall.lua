-- firewall: the rules of your routers.  firewall <n> add allow|deny <from> to
-- <to> [port <n>], firewall <n> del <rule>
local args = { ... }
local list, err
if #args >= 3 then
  list, err = net.routers(tonumber(args[1]), args[2], table.concat(args, " ", 3))
else
  list, err = net.routers()
end
if not list then print(err); return end
if #list == 0 then print("You have no routers.") end
for n, r in ipairs(list) do
  print(string.format("%d: %s at %d %d %d", n, r.kind, r.x, r.y, r.z))
  if #r.rules == 0 then print("   no rules: all you and your peers send passes") end
  for k, rule in ipairs(r.rules) do print(string.format("   %d. %s", k, rule)) end
end
