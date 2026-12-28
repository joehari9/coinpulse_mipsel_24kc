local socket = require("socket")
local unix = require("socket.unix")
local path = assert(os.getenv("SSE_TEST_STATUSD_SOCKET"))
local state_file = assert(os.getenv("SSE_TEST_STATE_FILE"))
local count_file = assert(os.getenv("SSE_TEST_COUNT_FILE"))

os.remove(path)
local server, err = unix()
assert(server, err)
assert(server:bind(path))
assert(server:listen(8))
server:settimeout(0)

local function read_file(name)
    local f = assert(io.open(name, "r"))
    local value = f:read("*a")
    f:close()
    return value
end

while true do
    local client = server:accept()
    if client then
        client:settimeout(1)
        local request = client:receive("*l")
        if request == "STATUS" then
            local f = assert(io.open(count_file, "a"))
            f:write("1\n")
            f:close()
            client:send(read_file(state_file) .. "\n")
        end
        client:close()
    else
        socket.sleep(0.02)
    end
end
