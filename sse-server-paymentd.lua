local socket = require("socket")
local unix = require("socket.unix")
io.stdout:setvbuf("no")

local HOST = "10.10.10.1"
local PORT = 8080
local MAX_CLIENTS = 32
local HEADER_TIMEOUT = 10
local STATUSD_SOCKET = "/tmp/paymentd.sock"

local clients = {}
local server, err = socket.bind(HOST, PORT)

if not server then
    print("GAGAL BIND:", err)
    os.exit(1)
end

server:settimeout(0)

local function remove_client(c, reason)
    if clients[c.sock] then
        clients[c.sock] = nil
        c.sock:close()
        print("CLIENT TERPUTUS:", reason or "unknown")
    end
end

local function queue(c, data)
    if #c.out + #data > 8192 then
        remove_client(c, "output queue penuh")
        return false
    end

    c.out = c.out .. data
    return true
end

-- Membaca STATUS melalui socket read-only statusd.
-- Tidak menjalankan START, COMMIT, ACK, atau CANCEL.
local function read_statusd()
    local c, err = unix()

    if not c then
        return nil, err
    end

    c:settimeout(0.5)

    local ok, ce = c:connect(STATUSD_SOCKET)
    if not ok then
        c:close()
        return nil, ce
    end

    local sent, se = c:send("STATUS\n")
    if not sent then
        c:close()
        return nil, se
    end

    local response, re = c:receive("*l")
    c:close()

    if not response then
        return nil, re
    end

    if not response:match('^%s*{"success":true') then
        return nil, "respons STATUS tidak valid"
    end

    return response
end

local function signature(data)
    -- Kolom readiness bukan perubahan transaksi; abaikan agar SSE
    -- hanya memberi notifikasi saat snapshot pembayaran berubah.
    local normalized, count = data:gsub(',"ready":%a+}', '}')
    if count == 1 then
        return normalized
    end
    return data
end

-- SSE hanya memberi tahu bahwa status berubah.
-- Detail saldo dan identitas hanya diambil melalui AJAX STATUS yang tervalidasi.
local function send_status(c)
    return queue(c,
        "event: status\n" ..
        'data: {"changed":true}\n\n'
    )
end

local function process_headers(c)
    local finish = c.input:find("\r\n\r\n", 1, true)
        or c.input:find("\n\n", 1, true)

    if not finish then
        if #c.input > 8192 then
            remove_client(c, "header terlalu besar")
        end
        return
    end

    local request = c.input:match("^([^\r\n]+)")
    c.input = ""

    if request and request:match("^GET%s+/events[%s?]") then
        c.stage = "sse"

        queue(c,
            "HTTP/1.1 200 OK\r\n" ..
            "Content-Type: text/event-stream\r\n" ..
            "Cache-Control: no-cache\r\n" ..
            "Connection: keep-alive\r\n" ..
            "Access-Control-Allow-Origin: *\r\n" ..
            "X-Accel-Buffering: no\r\n\r\n"
        )

        local data = read_statusd()
        if data then
            c.last_signature = signature(data)
            send_status(c)
        end

        print("CLIENT SSE TERHUBUNG")

    elseif request and request:match("^GET%s+/health[%s?]") then
        local body = '{"success":true,"server":"lua-sse-paymentd"}'

        c.stage = "closing"
        queue(c,
            "HTTP/1.1 200 OK\r\n" ..
            "Content-Type: application/json\r\n" ..
            "Content-Length: " .. #body .. "\r\n" ..
            "Connection: close\r\n\r\n" .. body
        )
    else
        local body = "Not Found"

        c.stage = "closing"
        queue(c,
            "HTTP/1.1 404 Not Found\r\n" ..
            "Content-Length: " .. #body .. "\r\n" ..
            "Connection: close\r\n\r\n" .. body
        )
    end
end

local function read_client(c)
    if c.stage == "sse" then
        -- EventSource normalnya tidak mengirim body. receive(1) dipakai
        -- hanya untuk mendeteksi FIN/close dari browser dengan cepat.
        local data, err = c.sock:receive(1)
        if err == "closed" then
            remove_client(c, "klien SSE menutup koneksi")
        end
        return
    end

    if c.stage ~= "headers" then return end

    local data, err, partial = c.sock:receive(4096)
    local chunk = data or partial

    if chunk and #chunk > 0 then
        c.input = c.input .. chunk

        if #c.input > 8192 then
            remove_client(c, "header terlalu besar")
            return
        end

        process_headers(c)
    end

    if err == "closed" then
        remove_client(c, "klien menutup saat header")
    end
end

local function write_client(c)
    if #c.out == 0 then return end

    local last, err, partial = c.sock:send(c.out, c.sent)

    if last then
        c.sent = last + 1
    elseif err == "timeout" then
        if partial and partial >= c.sent then
            c.sent = partial + 1
        end
    else
        remove_client(c, "send error: " .. tostring(err))
        return
    end

    if c.sent > #c.out then
        c.out = ""
        c.sent = 1

        if c.stage == "closing" then
            remove_client(c, "respons selesai")
        end
    end
end

print("SSE PAYMENTD LISTEN:", HOST, PORT)

local last_heartbeat = socket.gettime()
local next_poll = socket.gettime()
local polling_active = false
local statusd_available = nil

while true do
    local readable = {server}
    local writable = {}

    for sock, c in pairs(clients) do
        readable[#readable + 1] = sock

        if #c.out > 0 then
            writable[#writable + 1] = sock
        end
    end

    local r, w = socket.select(readable, writable, 0.1)

    for _, sock in ipairs(r) do
        if sock == server then
            local client = server:accept()

            if client then
                local count_clients = 0
                for _ in pairs(clients) do
                    count_clients = count_clients + 1
                end

                if count_clients >= MAX_CLIENTS then
                    client:close()
                else
                    client:settimeout(0)

                    clients[client] = {
                        sock = client,
                        input = "",
                        out = "",
                        sent = 1,
                        stage = "headers",
                        accepted_at = socket.gettime()
                    }
                end
            end
        else
            local c = clients[sock]
            if c then read_client(c) end
        end
    end

    for _, sock in ipairs(w) do
        local c = clients[sock]
        if c then write_client(c) end
    end

    local now = socket.gettime()

    -- Slow/incomplete HTTP headers must not occupy a client slot forever.
    for _, c in pairs(clients) do
        if c.stage == "headers"
            and now - c.accepted_at >= HEADER_TIMEOUT then
            remove_client(c, "header timeout")
        end
    end

    local count = 0

    for _, c in pairs(clients) do
        if c.stage == "sse" then
            count = count + 1
        end
    end

    if count > 0 then
        if not polling_active then
            print("POLLING STATUSD AKTIF")
            polling_active = true
        end

        if now >= next_poll then
            next_poll = now + 0.5

            local data, err = read_statusd()

            if data then
                if statusd_available ~= true then
                    print("STATUSD TERHUBUNG KEMBALI")
                end
                statusd_available = true

                local sig = signature(data)

                for _, c in pairs(clients) do
                    if c.stage == "sse"
                        and c.last_signature ~= sig then
                        c.last_signature = sig
                        send_status(c)
                    end
                end
            else
                if statusd_available ~= false then
                    print("STATUSD BELUM TERSEDIA:", tostring(err))
                end
                statusd_available = false
            end
        end

        if now - last_heartbeat >= 15 then
            last_heartbeat = now

            for _, c in pairs(clients) do
                if c.stage == "sse" then
                    queue(c, ": heartbeat\n\n")
                end
            end
        end
    else
        if polling_active then
            print("POLLING STATUSD BERHENTI")
            polling_active = false
        end

        next_poll = now
        last_heartbeat = now
    end
end
, '}')
    if count == 1 then
        return normalized
    end
    return data
end

-- SSE hanya memberi tahu bahwa status berubah.
-- Detail saldo dan identitas hanya diambil melalui AJAX STATUS yang tervalidasi.
local function send_status(c)
    return queue(c,
        "event: status\n" ..
        'data: {"changed":true}\n\n'
    )
end

local function process_headers(c)
    local finish = c.input:find("\r\n\r\n", 1, true)
        or c.input:find("\n\n", 1, true)

    if not finish then
        if #c.input > 8192 then
            remove_client(c, "header terlalu besar")
        end
        return
    end

    local request = c.input:match("^([^\r\n]+)")
    c.input = ""

    if request and request:match("^GET%s+/events[%s?]") then
        c.stage = "sse"

        queue(c,
            "HTTP/1.1 200 OK\r\n" ..
            "Content-Type: text/event-stream\r\n" ..
            "Cache-Control: no-cache\r\n" ..
            "Connection: keep-alive\r\n" ..
            "Access-Control-Allow-Origin: *\r\n" ..
            "X-Accel-Buffering: no\r\n\r\n"
        )

        local data = read_statusd()
        if data then
            c.last_signature = signature(data)
            send_status(c)
        end

        print("CLIENT SSE TERHUBUNG")

    elseif request and request:match("^GET%s+/health[%s?]") then
        local body = '{"success":true,"server":"lua-sse-paymentd"}'

        c.stage = "closing"
        queue(c,
            "HTTP/1.1 200 OK\r\n" ..
            "Content-Type: application/json\r\n" ..
            "Content-Length: " .. #body .. "\r\n" ..
            "Connection: close\r\n\r\n" .. body
        )
    else
        local body = "Not Found"

        c.stage = "closing"
        queue(c,
            "HTTP/1.1 404 Not Found\r\n" ..
            "Content-Length: " .. #body .. "\r\n" ..
            "Connection: close\r\n\r\n" .. body
        )
    end
end

local function read_client(c)
    if c.stage == "sse" then
        -- EventSource normalnya tidak mengirim body. receive(1) dipakai
        -- hanya untuk mendeteksi FIN/close dari browser dengan cepat.
        local data, err = c.sock:receive(1)
        if err == "closed" then
            remove_client(c, "klien SSE menutup koneksi")
        end
        return
    end

    if c.stage ~= "headers" then return end

    local data, err, partial = c.sock:receive(4096)
    local chunk = data or partial

    if chunk and #chunk > 0 then
        c.input = c.input .. chunk

        if #c.input > 8192 then
            remove_client(c, "header terlalu besar")
            return
        end

        process_headers(c)
    end

    if err == "closed" then
        remove_client(c, "klien menutup saat header")
    end
end

local function write_client(c)
    if #c.out == 0 then return end

    local last, err, partial = c.sock:send(c.out, c.sent)

    if last then
        c.sent = last + 1
    elseif err == "timeout" then
        if partial and partial >= c.sent then
            c.sent = partial + 1
        end
    else
        remove_client(c, "send error: " .. tostring(err))
        return
    end

    if c.sent > #c.out then
        c.out = ""
        c.sent = 1

        if c.stage == "closing" then
            remove_client(c, "respons selesai")
        end
    end
end

print("SSE PAYMENTD LISTEN:", HOST, PORT)

local last_heartbeat = socket.gettime()
local next_poll = socket.gettime()
local polling_active = false
local statusd_available = nil

while true do
    local readable = {server}
    local writable = {}

    for sock, c in pairs(clients) do
        readable[#readable + 1] = sock

        if #c.out > 0 then
            writable[#writable + 1] = sock
        end
    end

    local r, w = socket.select(readable, writable, 0.1)

    for _, sock in ipairs(r) do
        if sock == server then
            local client = server:accept()

            if client then
                local count_clients = 0
                for _ in pairs(clients) do
                    count_clients = count_clients + 1
                end

                if count_clients >= MAX_CLIENTS then
                    client:close()
                else
                    client:settimeout(0)

                    clients[client] = {
                        sock = client,
                        input = "",
                        out = "",
                        sent = 1,
                        stage = "headers",
                        accepted_at = socket.gettime()
                    }
                end
            end
        else
            local c = clients[sock]
            if c then read_client(c) end
        end
    end

    for _, sock in ipairs(w) do
        local c = clients[sock]
        if c then write_client(c) end
    end

    local now = socket.gettime()

    -- Slow/incomplete HTTP headers must not occupy a client slot forever.
    for _, c in pairs(clients) do
        if c.stage == "headers"
            and now - c.accepted_at >= HEADER_TIMEOUT then
            remove_client(c, "header timeout")
        end
    end

    local count = 0

    for _, c in pairs(clients) do
        if c.stage == "sse" then
            count = count + 1
        end
    end

    if count > 0 then
        if not polling_active then
            print("POLLING STATUSD AKTIF")
            polling_active = true
        end

        if now >= next_poll then
            next_poll = now + 0.5

            local data, err = read_statusd()

            if data then
                if statusd_available ~= true then
                    print("STATUSD TERHUBUNG KEMBALI")
                end
                statusd_available = true

                local sig = signature(data)

                for _, c in pairs(clients) do
                    if c.stage == "sse"
                        and c.last_signature ~= sig then
                        c.last_signature = sig
                        send_status(c)
                    end
                end
            else
                if statusd_available ~= false then
                    print("STATUSD BELUM TERSEDIA:", tostring(err))
                end
                statusd_available = false
            end
        end

        if now - last_heartbeat >= 15 then
            last_heartbeat = now

            for _, c in pairs(clients) do
                if c.stage == "sse" then
                    queue(c, ": heartbeat\n\n")
                end
            end
        end
    else
        if polling_active then
            print("POLLING STATUSD BERHENTI")
            polling_active = false
        end

        next_poll = now
        last_heartbeat = now
    end
end
