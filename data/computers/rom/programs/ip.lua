-- ip: where this computer is on the net.  ip name <name>, ip address
-- <a.b.c.d>|auto, ip vlan <0-63>, ip share <player>, ip unshare <player>
local args = { ... }
if #args >= 2 then
  local op = net[args[1]]
  if not op or args[1] == "call" then print("ip name|address|vlan|share|unshare <value>"); return end
  local ok, err = op(args[2])
  print(ok and "Done." or err)
  return
end
local i, err = net.info()
if not i then print(err); return end
print("name     " .. i.name .. "." .. i.owner:lower())
print("address  " .. (i.address ~= "" and i.address or "none") .. (i.fixed and " (fixed)" or ""))
print("range    " .. i.range)
if i.vlan ~= 0 then print("vlan     " .. i.vlan) end
if i.wireless then print("wireless") end
if not i.online then
  print(i.wireless and "Not connected: no wireless point in reach." or "Not connected: no network cable touches it.")
end
if #i.ports > 0 then print("listens  " .. table.concat(i.ports, " ")) end
