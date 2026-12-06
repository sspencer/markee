-- title: Log Watcher
-- Follows a log file (log_path in config.ini), handling rotation and truncation,
-- and flashes matching lines as scrolling notifications with a bell.

local POLL_SEC = 0.5
local COOLDOWN_SEC = 10.0

local w, h = markee.size()
local top = math.max(0, math.floor((h - 16) / 2))
local cfg = markee.config()

local function trim(s)
    return (s or ""):gsub("^%s+", ""):gsub("%s+$", "")
end

local function clean_line(s)
    s = (s or ""):gsub("[^\x20-\x7e]", " "):gsub("%s+", " ")
    s = trim(s)
    if #s > 200 then s = s:sub(1, 200) end
    return (s ~= "") and s or "(empty line)"
end

local function matches(line, pat)
    if pat ~= "" then
        local ok, hit = pcall(string.find, line, pat)
        return ok and hit ~= nil
    end
    local lo = string.lower(line)
    return lo:find("error", 1, true) ~= nil
        or lo:find("fatal", 1, true) ~= nil
        or lo:find("exception", 1, true) ~= nil
        or lo:find("traceback", 1, true) ~= nil
end

local function render_status(sub)
    markee.draw({
        { op = "clear" },
        { op = "text", y = top + 1, text = "LOG WATCH", font = "6x8", color = "#c8d0dc" },
        { op = "text", y = top + 10, text = sub, font = "3x5", color = "#9aa4b0" },
    })
end

local function render_counter(name, count, last_at)
    local color = (count > 0) and "#ff4433" or "#22ee88"
    local unit = (count == 1) and "MATCH" or "MATCHES"
    local status = string.format("%d %s", count, unit) .. (last_at and (" " .. last_at) or "")
    markee.draw({
        { op = "clear" },
        { op = "icon", name = (count > 0) and "bell" or "check", x = 2, y = top + 4, color = color },
        { op = "text", x = 12, y = top + 2, text = string.upper(name), font = "3x5", color = "#8899aa",
          clip = { 12, top + 2, math.max(1, w - 13), 5 } },
        { op = "text", x = 12, y = top + 9, text = status, font = "3x5", color = color,
          clip = { 12, top + 9, math.max(1, w - 13), 5 } },
    })
end

local log_path = trim(cfg.log_path)
local match_pat = trim(cfg.log_match)

if log_path == "" then
    render_status("SET LOG PATH")
    while markee.running() do
        if not markee.sleep(1.0) then break end
    end
    return
end

local name = log_path:match("[^/]+$") or log_path
local count = 0
local last_at = nil
local last_sound = -9999.0
local inode = nil
local pos = 0
local partial = ""

-- Start tailing from the end of the existing file if present.
local _, init_size, init_ino = markee.read_file(log_path, 0, 0)
if init_size then
    pos = init_size
    inode = init_ino
end

render_counter(name, count, last_at)

while markee.running() do
    local _, cur_size, cur_ino = markee.read_file(log_path, 0, 0)
    if cur_size then
        if inode ~= cur_ino or cur_size < pos then
            -- Rotated or truncated: read new file from the beginning.
            inode = cur_ino
            pos = 0
            partial = ""
        end
        if cur_size > pos then
            local chunk = markee.read_file(log_path, pos, 65536)
            if chunk and #chunk > 0 then
                pos = pos + #chunk
                local buf = partial .. chunk
                local last_nl = buf:match(".*()\n")
                if last_nl then
                    local complete = buf:sub(1, last_nl - 1)
                    partial = buf:sub(last_nl + 1)
                    local newest = nil
                    for line in complete:gmatch("[^\r\n]+") do
                        if matches(line, match_pat) then
                            count = count + 1
                            last_at = os.date("%H:%M")
                            newest = line
                        end
                    end
                    if newest then
                        render_counter(name, count, last_at)
                        local now = markee.now()
                        local snd = nil
                        if (now - last_sound) >= COOLDOWN_SEC then
                            snd = "bell"
                            last_sound = now
                        end
                        markee.notify({
                            text = clean_line(newest),
                            color = "#ff4433",
                            border = "#ff4433",
                            ttl = 6.0,
                            scroll = true,
                            speed = 30,
                            sound = snd,
                        })
                    end
                else
                    partial = buf
                end
            end
        end
    end
    if not markee.sleep(POLL_SEC) then break end
end
