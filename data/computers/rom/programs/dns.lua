-- dns <name>: the address of a machine
local name = ...
if not name then print("dns <name>, <name>.<player> or <name>.net"); return end
print((select(1, net.lookup(name))) or select(2, net.lookup(name)))
