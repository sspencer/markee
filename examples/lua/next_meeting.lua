-- title: Next Meeting
-- Shows your next meeting from an iCalendar (.ics) file or HTTPS/webcal URL
-- configured via meeting_ics in config.ini. Live countdown, 2-min bell, start chime.

local REFRESH_SEC = 300.0
local LOOKAHEAD_SEC = 8 * 86400

local w, h = markee.size()
local top = math.max(0, math.floor((h - 16) / 2))
local cfg = markee.config()

local function trim(s)
    return (s or ""):gsub("^%s+", ""):gsub("%s+$", "")
end

local function unescape_ics(s)
    return (s or ""):gsub("\\([nN,;\\])", function(c)
        return (c == "n" or c == "N") and " " or c
    end)
end

local function utc_offset_sec(ts)
    local l = os.date("*t", ts)
    local u = os.date("!*t", ts)
    u.isdst = l.isdst
    return os.difftime(os.time(l), os.time(u))
end

local function parse_dt(params, val)
    val = trim(val)
    if params["VALUE"] == "DATE" or #val == 8 then return nil end
    local y, mo, d, H, M, S, z = val:match("^(%d%d%d%d)(%d%d)(%d%d)T(%d%d)(%d%d)(%d%d)(Z?)$")
    if not y then return nil end
    local t = os.time({
        year = tonumber(y), month = tonumber(mo), day = tonumber(d),
        hour = tonumber(H), min = tonumber(M), sec = tonumber(S),
    })
    if not t then return nil end
    if z == "Z" then
        t = t + utc_offset_sec(t)
    end
    return t
end

local function parse_duration(val)
    val = trim(val)
    local sign = 1
    if val:sub(1, 1) == "-" then sign = -1; val = val:sub(2)
    elseif val:sub(1, 1) == "+" then val = val:sub(2) end
    local weeks = tonumber(val:match("(%d+)W")) or 0
    local days = tonumber(val:match("(%d+)D")) or 0
    local hours = tonumber(val:match("T.*(%d+)H")) or 0
    local mins = tonumber(val:match("T.*(%d+)M")) or 0
    local secs = tonumber(val:match("T.*(%d+)S")) or 0
    return sign * (weeks * 604800 + days * 86400 + hours * 3600 + mins * 60 + secs)
end

local function parse_events(text)
    local lines = {}
    for raw in (text or ""):gmatch("[^\r\n]+") do
        local first_ch = raw:sub(1, 1)
        if (first_ch == " " or first_ch == "\t") and #lines > 0 then
            lines[#lines] = lines[#lines] .. raw:sub(2)
        else
            lines[#lines + 1] = raw
        end
    end
    local events, cur, depth = {}, nil, 0
    for i = 1, #lines do
        local line = lines[i]
        if line == "BEGIN:VEVENT" then
            cur, depth = {}, 0
        elseif line == "END:VEVENT" and cur then
            events[#events + 1] = cur
            cur = nil
        elseif cur then
            if line:sub(1, 6) == "BEGIN:" then
                depth = depth + 1
            elseif line:sub(1, 4) == "END:" then
                depth = depth - 1
            elseif depth == 0 then
                local colon = string.find(line, ":", 1, true)
                if colon then
                    local head = line:sub(1, colon - 1)
                    local val = line:sub(colon + 1)
                    local name = nil
                    local params = {}
                    for part in head:gmatch("[^;]+") do
                        if not name then
                            name = string.upper(part)
                        else
                            local eq = string.find(part, "=", 1, true)
                            if eq then
                                local k = string.upper(part:sub(1, eq - 1))
                                local v = part:sub(eq + 1):gsub('^"', ""):gsub('"$', "")
                                params[k] = v
                            end
                        end
                    end
                    if name then
                        cur[name] = cur[name] or {}
                        cur[name][#cur[name] + 1] = { params = params, val = val }
                    end
                end
            end
        end
    end
    return events
end

local DAY_NUM = { SU = 1, MO = 2, TU = 3, WE = 4, TH = 5, FR = 6, SA = 7 }

local function expand_rrule(start_ts, rule, limit_ts)
    local r = {}
    for part in string.upper(rule):gmatch("[^;]+") do
        local k, v = part:match("^([^=]+)=(.+)$")
        if k then r[k] = v end
    end
    local freq = r.FREQ
    local interval = math.max(1, tonumber(r.INTERVAL) or 1)
    local count = tonumber(r.COUNT)
    local until_ts = limit_ts
    if r.UNTIL then
        local u = parse_dt({}, r.UNTIL)
        if not u then
            local y, mo, d = r.UNTIL:match("^(%d%d%d%d)(%d%d)(%d%d)")
            if y then u = os.time({ year = tonumber(y), month = tonumber(mo), day = tonumber(d), hour = 23, min = 59, sec = 59 }) end
        end
        if u and u < until_ts then until_ts = u end
    end
    if freq ~= "DAILY" and freq ~= "WEEKLY" then return { start_ts } end

    local out = {}
    if freq == "DAILY" then
        local t = start_ts
        local steps = 0
        while t <= until_ts and steps < 4000 do
            out[#out + 1] = t
            if count and #out >= count then break end
            t = t + interval * 86400
            steps = steps + 1
        end
    else
        local st = os.date("*t", start_ts)
        local byday = {}
        if r.BYDAY then
            for tok in r.BYDAY:gmatch("[^,]+") do
                local d2 = tok:sub(-2)
                if DAY_NUM[d2] then byday[DAY_NUM[d2]] = true end
            end
        else
            byday[st.wday] = true
        end
        local week0 = start_ts - (st.wday - 1) * 86400
        local wk = 0
        while wk < 1000 do
            local base = week0 + wk * 7 * interval * 86400
            if base > until_ts + 7 * 86400 then break end
            for d = 1, 7 do
                if byday[d] then
                    local t = base + (d - 1) * 86400
                    if t >= start_ts then
                        if t > until_ts or (count and #out >= count) then return out end
                        out[#out + 1] = t
                    end
                end
            end
            wk = wk + 1
        end
    end
    return out
end

local function upcoming_meetings(events, now_ts)
    local limit_ts = now_ts + LOOKAHEAD_SEC
    local out = {}
    for i = 1, #events do
        local ev = events[i]
        local status = ev.STATUS and string.upper(trim(ev.STATUS[1].val)) or ""
        if status ~= "CANCELLED" and ev.DTSTART then
            local start_ts = parse_dt(ev.DTSTART[1].params, ev.DTSTART[1].val)
            if start_ts then
                local len = 0
                if ev.DTEND then
                    local e = parse_dt(ev.DTEND[1].params, ev.DTEND[1].val)
                    if e and e > start_ts then len = e - start_ts end
                elseif ev.DURATION then
                    len = math.max(0, parse_duration(ev.DURATION[1].val))
                end
                local summary = ev.SUMMARY and unescape_ics(ev.SUMMARY[1].val) or "(NO TITLE)"
                local excluded = {}
                if ev.EXDATE then
                    for j = 1, #ev.EXDATE do
                        for tok in ev.EXDATE[j].val:gmatch("[^,]+") do
                            local xt = parse_dt(ev.EXDATE[j].params, tok)
                            if xt then excluded[xt] = true end
                        end
                    end
                end
                local times = ev.RRULE and expand_rrule(start_ts, ev.RRULE[1].val, limit_ts) or { start_ts }
                for j = 1, #times do
                    local ts = times[j]
                    if not excluded[ts] and (ts + len) > now_ts and ts < limit_ts then
                        out[#out + 1] = { start_ts = ts, end_ts = ts + len, title = summary }
                    end
                end
            end
        end
    end
    table.sort(out, function(a, b) return a.start_ts < b.start_ts end)
    return out
end

local function fmt_cd(sec)
    local s = math.max(0, math.floor(sec + 0.5))
    return string.format("%02d:%02d", math.floor(s / 60), s % 60)
end

local function render_status(sub)
    markee.draw({
        { op = "clear" },
        { op = "text", y = top + 1, text = "MEETINGS", font = "6x8", color = "#c8d0dc" },
        { op = "text", y = top + 10, text = sub, font = "3x5", color = "#9aa4b0" },
    })
end

local function render_meeting(m, now_ts)
    if not m then
        markee.draw({
            { op = "clear" },
            { op = "icon", name = "clock", x = 2, y = top + 4, color = "#4a5260" },
            { op = "text", x = 12, y = top + 4, text = "NO MEETINGS", font = "3x5", color = "#9aa4b0" },
        })
        return
    end
    local mode, color
    if m.start_ts <= now_ts then
        mode, color = "now", "#22ee88"
    else
        local left = m.start_ts - now_ts
        if left <= 300 then mode, color = "urgent", "#ff4433"
        elseif left < 3600 then mode, color = "soon", "#ffb000"
        else mode, color = "later", "#c8d0dc" end
    end
    local line2
    if mode == "later" then
        local same_day = (os.date("%Y%m%d", m.start_ts) == os.date("%Y%m%d", now_ts))
        line2 = same_day and os.date("AT %H:%M", m.start_ts) or string.upper(os.date("%a %H:%M", m.start_ts))
    else
        local target = (mode == "now") and m.end_ts or m.start_ts
        line2 = fmt_cd(target - now_ts)
    end
    markee.draw({
        { op = "clear" },
        { op = "icon", name = "clock", x = 2, y = top + 4, color = color },
        { op = "text", x = 12, y = top + 1, text = string.upper(m.title), font = "3x5", color = "#c8d0dc",
          clip = { 12, top + 1, math.max(1, w - 13), 5 } },
        { op = "text", x = 12, y = top + 8, text = line2, color = color },
    })
end

local function load_ics(source)
    if source:match("^webcal://") then
        source = "https://" .. source:sub(10)
    end
    if source:match("^https://") then
        return markee.http_get(source)
    end
    local data, _, _ = markee.read_file(source)
    return data
end

local src = trim(cfg.meeting_ics)
if src == "" then
    render_status("SET ICS")
    while markee.running() do
        if not markee.sleep(1.0) then break end
    end
    return
end

render_status("LOADING")
local events = nil
local loaded_at = -9999.0
local warned = {}
local chimed = {}

while markee.running() do
    local now_mono = markee.now()
    if not events or (now_mono - loaded_at) >= REFRESH_SEC then
        local text = load_ics(src)
        if text then
            events = parse_events(text)
            loaded_at = now_mono
        elseif not events then
            render_status("LOAD FAILED")
            if not markee.sleep(30.0) then break end
        else
            loaded_at = now_mono
        end
    end
    if events then
        local now_ts = os.time()
        local list = upcoming_meetings(events, now_ts)
        local m = list[1]
        render_meeting(m, now_ts)
        if m then
            local key = tostring(m.start_ts) .. ":" .. m.title
            local left = m.start_ts - now_ts
            if left > 0 and left <= 120 and not warned[key] then
                warned[key] = true
                markee.notify({ text = "IN 2 MIN", color = "#ffb000", border = "#ffb000", ttl = 5.0, sound = "bell" })
            elseif left <= 0 and left > -10 and not chimed[key] then
                chimed[key] = true
                markee.sound("chime", 75)
            end
        end
        if not markee.sleep(1.0) then break end
    end
end
