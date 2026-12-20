local socket = require("socket")
local tcp = assert(socket.tcp())
local pidfile = os.tmpname()
local statefile = os.tmpname()
local countfile = os.tmpname()
local sockfile = os.tmpname()
local port = 18761

local function write(path, value)
    local f = assert(io.open(path, "w"))
    f:write(value)
    f:close()
end

local function read(path)
    local f = io.open(path, "r")
    if not f then return "" end
    local value = f:read("*a")
    f:close()
    return value
end

local function count()
    local n = 0
    for _ in read(countfile):gmatch("1") do n = n + 1 end
    return n
end

local function spawn(command)
    local p = assert(io.popen(command .. " & echo $!"))
    local pid = tonumber(p:read("*l"))
    p:close()
    assert(pid and pid > 0, "failed to start test process")
    return pid
end

local function stop(pid)
    os.execute("kill " .. tostring(pid) .. " >/dev/null 2>&1")
end

local function wait_for(fn, timeout, message)
    local deadline = socket.gettime() + timeout
    repeat
        if fn() then return true end
        socket.sleep(0.05)
    until socket.gettime() >= deadline
    error(message or "timeout")
end

local function connect_sse()
    local c = assert(socket.tcp())
    c:settimeout(2)
    assert(c:connect("127.0.0.1", port))
    assert(c:send("GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n"))
    local header = ""
    while not header:find("\r\n\r\n", 1, true) do
        local ch = assert(c:receive(1))
        header = header .. ch
        assert(#header < 4096, "oversized HTTP header")
    end
    assert(header:find("200 OK", 1, true), "SSE endpoint did not return 200")
    assert(header:find("Content-Type: text/event-stream", 1, true),
        "SSE response has the wrong content type")
    assert(header:find("Access-Control-Allow-Origin: *", 1, true),
        "cross-origin EventSource access is not allowed")
    assert(header:find("Cache-Control: no-cache", 1, true),
        "SSE response must not be cached")
    return c
end

local function next_frame(c, timeout)
    c:settimeout(timeout or 2)
    local lines = {}
    while true do
        local line, err = c:receive("*l")
        if not line then return nil, err end
        if line == "" and #lines > 0 then
            local frame = table.concat(lines, "\n")
            if frame:find("event: status", 1, true)
                or frame:find(": heartbeat", 1, true) then
                return frame
            end
            lines = {}
        else
            lines[#lines + 1] = line
        end
    end
end

local function next_status_event(c, timeout)
    local deadline = socket.gettime() + timeout
    repeat
        local remaining = deadline - socket.gettime()
        local frame = next_frame(c, math.min(0.5, remaining))
        if frame and frame:find("event: status", 1, true) then
            return frame
        end
    until socket.gettime() >= deadline
    return nil, "status event timeout"
end

local mock_pid, sse_pid, client
local ok, failure = pcall(function()
    os.remove(countfile)
    os.remove(sockfile)
    write(statefile,
        '{"success":true,"active":0,"balance":0,"last_event_id":0,"ready":true}')
    local lua = os.getenv("LUA") or "lua5.1"
    local mock_command = "SSE_TEST_STATUSD_SOCKET=" .. sockfile ..
        " SSE_TEST_STATE_FILE=" .. statefile ..
        " SSE_TEST_COUNT_FILE=" .. countfile ..
        " " .. lua .. " tests/mock-statusd.lua"
    mock_pid = spawn(mock_command)
    wait_for(function()
        return os.execute("test -S " .. sockfile .. " >/dev/null 2>&1") == 0
    end, 2, "mock statusd socket did not appear")

    local server_command = "SSE_HOST=127.0.0.1 SSE_PORT=" .. port ..
        " SSE_STATUSD_SOCKET=" .. sockfile ..
        " SSE_POLL_INTERVAL=0.15 SSE_HEARTBEAT_INTERVAL=0.6 " ..
        lua .. " sse-server-paymentd.lua"
    sse_pid = spawn(server_command)
    wait_for(function()
        local c = socket.tcp()
        c:settimeout(0.1)
        local connected = c:connect("127.0.0.1", port)
        c:close()
        return connected == 1
    end, 3, "SSE server did not listen")

    socket.sleep(0.4)
    assert(count() == 0, "statusd was polled with no SSE clients")

    client = connect_sse()
    local first = assert(next_frame(client, 3), "missing initial status event")
    assert(first:find('data: {"changed":true}', 1, true),
        "initial status event payload mismatch")
    local before = count()
    assert(before > 0, "statusd was not queried for an active SSE client")

    write(statefile,
        '{"success":true,"active":1,"balance":500,"last_event_id":1,"ready":true}')
    local changed = assert(next_frame(client, 3), "missing status-change event")
    assert(changed:find("event: status", 1, true),
        "status change did not produce status event")

    write(statefile,
        '{"success":true,"active":1,"balance":500,"last_event_id":1,"ready":false}')
    local deadline = socket.gettime() + 0.5
    local unexpected_status = false
    while socket.gettime() < deadline do
        local frame = next_frame(client, 0.1)
        if frame and frame:find("event: status", 1, true) then
            unexpected_status = true
            break
        end
    end
    assert(not unexpected_status,
        "readiness-only change incorrectly emitted a transaction event")

    local heartbeat = assert(next_frame(client, 2), "missing heartbeat")
    assert(heartbeat:find(": heartbeat", 1, true),
        "heartbeat frame malformed")

    -- statusd may disappear temporarily; the SSE client must survive and
    -- receive the next changed snapshot after statusd returns.
    stop(mock_pid)
    socket.sleep(0.4)
    mock_pid = spawn(mock_command)
    socket.sleep(0.25)
    write(statefile,
        '{"success":true,"active":1,"balance":1000,"last_event_id":2,"ready":true}')
    local recovered = assert(next_status_event(client, 3),
        "SSE did not recover after statusd returned")
    assert(recovered:find("event: status", 1, true),
        "statusd recovery produced an unexpected frame")

    client:shutdown("both")
    client:close()
    client = nil

    -- Allow one already-running STATUS request to finish, then require a
    -- sustained quiet window longer than several normal poll intervals.
    local last_count = count()
    local stable_since = socket.gettime()
    local stop_deadline = stable_since + 2.5
    while socket.gettime() < stop_deadline
        and socket.gettime() - stable_since < 0.65 do
        socket.sleep(0.1)
        local current_count = count()
        if current_count ~= last_count then
            last_count = current_count
            stable_since = socket.gettime()
        end
    end
    assert(socket.gettime() - stable_since >= 0.65,
        "statusd polling continued after the last SSE client disconnected")

    client = connect_sse()
    local reconnected = assert(next_frame(client, 3),
        "reconnected client did not receive current status")
    assert(reconnected:find("event: status", 1, true),
        "reconnected client received an unexpected frame")

    -- A browser EventSource retries after the SSE process restarts. The
    -- integration test models the new TCP connection and verifies that a
    -- fresh server sends the current snapshot immediately.
    client:close()
    client = nil
    stop(sse_pid)
    sse_pid = nil
    wait_for(function()
        local c = socket.tcp()
        c:settimeout(0.1)
        local connected = c:connect("127.0.0.1", port)
        c:close()
        return not connected
    end, 3, "old SSE server did not stop")

    sse_pid = spawn(server_command)
    wait_for(function()
        local c = socket.tcp()
        c:settimeout(0.1)
        local connected = c:connect("127.0.0.1", port)
        c:close()
        return connected == 1
    end, 3, "restarted SSE server did not listen")

    client = connect_sse()
    local after_restart = assert(next_frame(client, 3),
        "new SSE server did not send an initial status event")
    assert(after_restart:find('data: {"changed":true}', 1, true),
        "restarted SSE server did not send the current snapshot notification")

    print("PASS: no-client idle, initial event, change notification, readiness filtering, heartbeat, statusd recovery, disconnect cleanup, client reconnect, SSE server restart recovery")
end)

if client then client:close() end
if sse_pid then stop(sse_pid) end
if mock_pid then stop(mock_pid) end
os.remove(sockfile)
os.remove(statefile)
os.remove(countfile)
os.remove(pidfile)

if not ok then
    io.stderr:write("FAIL: " .. tostring(failure) .. "\n")
    os.exit(1)
end
