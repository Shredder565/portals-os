local t = {}
for i = 1, 5 do t[#t + 1] = i * i end
print(_VERSION, table.concat(t, ","), string.format("%.3f %5d|%-5s|", 3.14159, 42, "ab"))
print(pcall(function() error({ code = 7 }) end))
local f = assert(io.popen("echo popen works")); print(f:read("l")); f:close()
print(#os.date("%Y-%m-%d"), os.getenv("COMSPEC") ~= nil, io.open("nosuchfile"))
