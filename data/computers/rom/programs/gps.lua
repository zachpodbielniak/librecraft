-- gps: "gps locate" prints where this computer is; "gps host x y z"
-- answers other computers' pings with that position (run it on four
-- computers or more, not all in one plane, ideally high up with radios).
local args = { ... }
if args[1] == "locate" then
  local x, y, z = gps.locate(2)
  if x then print(string.format("Position: %d %d %d", x, y, z)) else print("Could not find enough gps hosts.") end
elseif args[1] == "host" and #args == 4 then
  local x, y, z = tonumber(args[2]), tonumber(args[3]), tonumber(args[4])
  if not (x and y and z) then print("gps host <x> <y> <z>"); return end
  modem.open(gps.CHANNEL)
  print(string.format("Serving gps at %d %d %d (Ctrl+T stops)", x, y, z))
  while true do
    local e, channel, reply, message = os.pullEvent("modem_message")
    if channel == gps.CHANNEL and message == "PING" then
      modem.transmit(reply, gps.CHANNEL, string.format("GPS %d %d %d", x, y, z))
    end
  end
else
  print("gps locate | gps host <x> <y> <z>")
end
