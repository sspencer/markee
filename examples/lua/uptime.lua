-- title: Uptime Monitor
-- Monitors HTTP/HTTPS URLs and TCP host:port targets from uptime_targets in config.ini.
-- Shows N/M UP, average latency or down names, a green/red target strip, and alerts on changes.

local INTERVAL = 30.0
local TIMEOUT = 5.0

local w, h = markee.size()
local cfg = markee.config()

local function trim(s)
    return (s or ""):gsub("^%s+", ""):gsub("%s+$", "")
end

local function parse_targets(raw)
    local out = {}
    for item in (raw or ""):gmatch("[^,%s]+") do
        local spec = trim(item)
        if spec ~= "" then
            local name, target = spec:match("^([A-Za-z0-9_.-]+)=(.+)$")
            if not name then
                target = spec
                local host = spec:match("://([^/:]+)") or spec:match("^([^:]+):") or spec
                host = host:gsub("^www%.", "")
                name = host:match("^([^.]+)") or host
            end
            out[#out + 1] = { name = string.upper(name), target = target }
        end
    end
    return out
end

local function check_target(target)
    if string.find(target, "://", 1, true) then
        return markee.http_probe(target, TIMEOUT)
    end
    local host, port_s = target:match("^%[?([^%]]+)%]?:(%d+)$")
    local port = tonumber(port_s)
    if not host or not port then
        return false, 0.0, "bad_target"
    end
    return markee.tcp_probe(host, port, TIMEOUT)
end

local function render_status(sub)
    markee.draw({
        { op = "clear" },
        { op = "text", y = 1, text = "UPTIME", font = "6x8", color = "#c8d0dc" },
        { op = "text", y = 10, text = sub, font = "3x5", color = "#9aa4b0" },
    })
end

local function render_results(targets, results)
    local up_count = 0
    local sum_ms = 0.0
    local down_names = {}
    for i = 1, #targets do
        if results[i].up then
            up_count = up_count + 1
            sum_ms = sum_ms + results[i].ms
        else
            down_names[#down_names + 1] = targets[i].name
        end
    end
    local all_ok = (#down_names == 0)
    local color = all_ok and "#22ee88" or "#ff4433"
    local headline = all_ok
        and string.format("%d/%d UP", up_count, #targets)
        or string.format("%d DOWN", #down_names)
    local detail = all_ok
        and string.format("AVG %dMS", math.floor(sum_ms / #targets + 0.5))
        or table.concat(down_names, " ")

    local ops = {
        { op = "clear", color = all_ok and "#04100a" or "#1a0404" },
        { op = "icon", name = all_ok and "check" or "cross", x = 2, y = 0, color = color },
        { op = "text", x = 12, y = 0, text = headline, color = color },
        { op = "text", x = 12, y = 9, text = detail, font = "3x5",
          color = all_ok and "#9aa4b0" or "#ff8877", clip = { 12, 9, math.max(1, w - 13), 5 } },
    }
    local n = #targets
    local strip_w = w - 4
    local gap = (math.floor(strip_w / n) >= 3) and 1 or 0
    for i = 1, n do
        local x0 = 2 + math.floor((i - 1) * strip_w / n)
        local x1 = 2 + math.floor(i * strip_w / n)
        ops[#ops + 1] = {
            op = "rect",
            x = x0, y = h - 2, w = math.max(1, x1 - x0 - gap), h = 2,
            fill = results[i].up and "#22ee88" or "#ff4433",
        }
    end
    markee.draw(ops)
end

local targets = parse_targets(cfg.uptime_targets)
if #targets == 0 then
    render_status("SET TARGETS")
    while markee.running() do
        if not markee.sleep(1.0) then break end
    end
    return
end

render_status("CHECKING")
local last_up = nil

while markee.running() do
    local results = {}
    for i = 1, #targets do
        if not markee.running() then return end
        local up, ms, detail = check_target(targets[i].target)
        results[i] = { up = up, ms = ms or 0.0, detail = detail }
    end
    render_results(targets, results)

    if last_up then
        local went_down, came_up = {}, {}
        for i = 1, #targets do
            if last_up[i] and not results[i].up then
                went_down[#went_down + 1] = targets[i].name
            elseif not last_up[i] and results[i].up then
                came_up[#came_up + 1] = targets[i].name
            end
        end
        if #went_down > 0 then
            markee.notify({ text = table.concat(went_down, " ") .. " DOWN", color = "#ff4433", border = "#ff4433", ttl = 4.0, sound = "bell" })
        elseif #came_up > 0 then
            markee.notify({ text = table.concat(came_up, " ") .. " UP", color = "#22ee88", border = "#22ee88", ttl = 4.0, sound = "chime" })
        end
    end
    last_up = {}
    for i = 1, #targets do last_up[i] = results[i].up end

    if not markee.sleep(INTERVAL) then break end
end
