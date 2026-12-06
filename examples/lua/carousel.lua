-- title: Carousel
-- Rotating status carousel: clock, date, system load, git status, and weather.
-- Click the display or press Space/Enter to advance to the next card immediately.

local INTERVAL = 6.0
local TEXT_X = 14

local w, h = markee.size()
local top = math.max(0, math.floor((h - 16) / 2))
local max_chars = math.max(1, math.floor((w - TEXT_X - 1) / 4))
local cfg = markee.config()

local function trim(s)
    return (s or ""):gsub("^%s+", ""):gsub("%s+$", "")
end

local function round(v)
    return math.floor(v + 0.5)
end

local function add_dots(ops, idx, total)
    if total <= 1 then return ops end
    local span = total * 4 - 2
    local x0 = math.max(2, math.floor((w - span) / 2))
    for i = 1, total do
        ops[#ops + 1] = {
            op = "rect",
            x = x0 + (i - 1) * 4, y = h - 1, w = 2, h = 1,
            fill = (i == idx) and "#ffffff" or "#2c3440",
        }
    end
    return ops
end

local function card_clock()
    local fmt = cfg.clock_24h and "%H:%M:%S" or "%I:%M %p"
    local txt = string.upper(os.date(fmt))
    return {
        { op = "clear", color = "#04060c" },
        { op = "icon", name = "clock", x = 3, y = top + 3, color = "amber" },
        { op = "text", x = math.floor((w + 12) / 2), y = top + 4, align = "center", text = txt, color = "warmwhite" },
    }
end

local function card_date()
    local txt = string.upper(os.date("%a %b %d"))
    return {
        { op = "gradient", x = 0, y = 0, w = w, h = h, from = "#060c1a", to = "#10081a", direction = "horizontal" },
        { op = "icon", name = "star", x = 3, y = top + 3, color = "#ffbf00" },
        { op = "text", x = TEXT_X, y = top + 4, text = txt, color = "warmwhite", font = "prop" },
    }
end

local function card_sys()
    local st = markee.sys_stats()
    local cpu = st.cpu or 0.0
    local col = (cpu >= 85) and "#ff4433" or ((cpu >= 60) and "amber" or "#34e89e")
    return {
        { op = "clear", color = "#05070a" },
        { op = "icon", name = "bolt", x = 3, y = top + 3, color = col },
        { op = "text", x = TEXT_X, y = top + 2, text = string.format("CPU %d%%", round(cpu)), color = "warmwhite", font = "3x5" },
        { op = "progress", x = TEXT_X, y = top + 9, w = math.max(1, w - TEXT_X - 4), h = 4,
          value = cpu, max = 100, color = col, bg = "#18202a" },
    }
end

local function card_git()
    local repo = (cfg.git_repo and cfg.git_repo ~= "") and cfg.git_repo or "."
    local br, rc = markee.exec({ "git", "-C", repo, "rev-parse", "--abbrev-ref", "HEAD" })
    local dirty = 0
    if not br or rc ~= 0 then
        br = "NO GIT"
    else
        br = trim(br)
        local st, src = markee.exec({ "git", "-C", repo, "status", "--porcelain" })
        if st and src == 0 then
            for line in st:gmatch("[^\r\n]+") do
                if trim(line) ~= "" then dirty = dirty + 1 end
            end
        end
    end
    local col = (dirty > 0) and "amber" or "#38e8b0"
    local icon = (dirty > 0) and "flame" or "check"
    local sub = (dirty > 0) and string.format("%d MOD", dirty) or "CLEAN"
    return {
        { op = "clear", color = "#060a0e" },
        { op = "icon", name = icon, x = 3, y = top + 3, color = col },
        { op = "text", x = TEXT_X, y = top + 2, text = string.sub(br, 1, max_chars), color = "warmwhite", font = "3x5" },
        { op = "text", x = TEXT_X, y = top + 9, text = string.sub(sub, 1, max_chars), color = col, font = "3x5" },
    }
end

local wx_cache = { ts = -9999.0, temp = "--", cond = "WEATHER" }
local function card_weather()
    local city = cfg.weather_city or ""
    local now = markee.now()
    if city ~= "" and (now - wx_cache.ts > 600.0) then
        local gb = markee.http_get("https://geocoding-api.open-meteo.com/v1/search", {
            name = city, count = "1", language = "en", format = "json",
        })
        if gb then
            local gr = markee.json_decode(gb)
            if type(gr) == "table" and type(gr.results) == "table" and #gr.results > 0 then
                local r = gr.results[1]
                local fb = markee.http_get("https://api.open-meteo.com/v1/forecast", {
                    latitude = string.format("%.4f", r.latitude),
                    longitude = string.format("%.4f", r.longitude),
                    current = "temperature_2m,weather_code",
                    temperature_unit = cfg.weather_fahrenheit and "fahrenheit" or "celsius",
                })
                if fb then
                    local fr = markee.json_decode(fb)
                    if type(fr) == "table" and type(fr.current) == "table" and type(fr.current.temperature_2m) == "number" then
                        local u = cfg.weather_fahrenheit and "F" or "C"
                        wx_cache.temp = string.format("%d%s", round(fr.current.temperature_2m), u)
                        local c = fr.current.weather_code or 3
                        if c == 0 then wx_cache.cond = "CLEAR"
                        elseif c <= 2 then wx_cache.cond = "PARTLY"
                        elseif c >= 95 then wx_cache.cond = "STORM"
                        elseif (c >= 51 and c <= 67) or (c >= 80 and c <= 82) then wx_cache.cond = "RAIN"
                        elseif c >= 71 and c <= 86 then wx_cache.cond = "SNOW"
                        else wx_cache.cond = "CLOUDY" end
                        wx_cache.ts = now
                    end
                end
            end
        end
    end
    local icon = (wx_cache.cond == "CLEAR" or wx_cache.cond == "PARTLY") and "sun" or "moon"
    local label = string.sub(string.upper(city ~= "" and city or "LOCAL"), 1, max_chars)
    local line = string.sub(wx_cache.temp .. " " .. wx_cache.cond, 1, max_chars)
    return {
        { op = "clear", color = "#050a14" },
        { op = "icon", name = icon, x = 3, y = top + 3, color = "#ffcc33" },
        { op = "text", x = TEXT_X, y = top + 2, text = label, color = "#88aacc", font = "3x5" },
        { op = "text", x = TEXT_X, y = top + 9, text = line, color = "warmwhite", font = "3x5" },
    }
end

local cards = { card_clock, card_date, card_sys }
if cfg.git_repo and cfg.git_repo ~= "" then
    cards[#cards + 1] = card_git
end
if cfg.weather_city and cfg.weather_city ~= "" then
    cards[#cards + 1] = card_weather
end

local idx = 1
while markee.running() do
    local deadline = markee.now() + INTERVAL
    local is_clock = (cards[idx] == card_clock)
    while markee.running() do
        local ops = add_dots(cards[idx](), idx, #cards)
        markee.draw(ops)

        local rem = deadline - markee.now()
        if rem <= 0 then break end
        local slice = is_clock and math.min(0.5, rem) or math.min(0.25, rem)
        local evs = markee.events(slice)
        local skip = false
        for i = 1, #evs do
            local e = evs[i]
            if (e.type == "button" or e.type == "click") and e.detail ~= "countdown_done" then
                skip = true
                break
            end
        end
        if skip then break end
    end
    idx = (idx % #cards) + 1
end
