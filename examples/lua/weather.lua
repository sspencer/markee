-- title: Weather
-- Live Open-Meteo weather with condition icon, 12-hour temperature sparkline, and rain bars.

local REFRESH_SEC = 600
local RETRY_SEC = 60
local HOURS = 13

local STOPS = {
    { -10,  80, 140, 255 },
    {   0, 120, 220, 255 },
    {  12, 120, 255, 140 },
    {  22, 255, 220,  60 },
    {  30, 255, 140,  30 },
    {  38, 255,  50,  30 },
}

local function round(v)
    return v >= 0 and math.floor(v + 0.5) or math.ceil(v - 0.5)
end

local function temp_hex(temp, fahrenheit)
    local c = fahrenheit and ((temp - 32.0) * 5.0 / 9.0) or temp
    local n = #STOPS
    local r, g, b = STOPS[n][2], STOPS[n][3], STOPS[n][4]
    if c <= STOPS[1][1] then
        r, g, b = STOPS[1][2], STOPS[1][3], STOPS[1][4]
    else
        for i = 1, n - 1 do
            if c <= STOPS[i + 1][1] then
                local f = (c - STOPS[i][1]) / (STOPS[i + 1][1] - STOPS[i][1])
                r = round(STOPS[i][2] + (STOPS[i + 1][2] - STOPS[i][2]) * f)
                g = round(STOPS[i][3] + (STOPS[i + 1][3] - STOPS[i][3]) * f)
                b = round(STOPS[i][4] + (STOPS[i + 1][4] - STOPS[i][4]) * f)
                break
            end
        end
    end
    return string.format("#%02x%02x%02x", r, g, b)
end

local function condition(code)
    if code == 0 then return "clear", "CLEAR" end
    if code == 1 or code == 2 then return "partly", "PARTLY" end
    if code == 45 or code == 48 then return "fog", "FOG" end
    if (code >= 51 and code <= 67) or (code >= 80 and code <= 82) then return "rain", "RAIN" end
    if (code >= 71 and code <= 77) or code == 85 or code == 86 then return "snow", "SNOW" end
    if code >= 95 then return "storm", "STORM" end
    return "cloud", "CLOUDY"
end

local function add_cloud(ops, x, y, c)
    ops[#ops + 1] = { op = "oval", x = x,     y = y + 3, w = 6, h = 5, fill = c }
    ops[#ops + 1] = { op = "oval", x = x + 3, y = y,     w = 7, h = 7, fill = c }
    ops[#ops + 1] = { op = "oval", x = x + 7, y = y + 2, w = 6, h = 6, fill = c }
    ops[#ops + 1] = { op = "rect", x = x + 2, y = y + 5, w = 9, h = 3, fill = c }
end

local function add_sun(ops, cx, cy, r)
    local dirs = { {1,0}, {-1,0}, {0,1}, {0,-1}, {1,1}, {1,-1}, {-1,1}, {-1,-1} }
    ops[#ops + 1] = { op = "oval", x = cx - r, y = cy - r, w = 2 * r + 1, h = 2 * r + 1, fill = "#ffd23c" }
    for i = 1, #dirs do
        local dx, dy = dirs[i][1], dirs[i][2]
        local d = (dx ~= 0 and dy ~= 0) and (r + 1) or (r + 2)
        ops[#ops + 1] = {
            op = "line",
            x1 = cx + dx * d,       y1 = cy + dy * d,
            x2 = cx + dx * (d + 1), y2 = cy + dy * (d + 1),
            color = "#ffb000",
        }
    end
end

local function add_moon(ops, x, y, size)
    ops[#ops + 1] = { op = "oval", x = x, y = y, w = size, h = size, fill = "#f0e6b0" }
    ops[#ops + 1] = { op = "oval", x = x + math.floor(size / 3), y = y - math.floor(size / 5), w = size, h = size, fill = "#000000" }
end

local function add_picture(ops, kind, day)
    if kind == "clear" then
        if day then add_sun(ops, 7, 7, 3) else add_moon(ops, 2, 2, 11) end
        return
    elseif kind == "partly" then
        if day then add_sun(ops, 10, 4, 2) else add_moon(ops, 7, 0, 7) end
        add_cloud(ops, 0, 6, "#c8d0dc")
        return
    elseif kind == "cloud" then
        add_cloud(ops, 2, 1, "#5a6474")
        add_cloud(ops, 0, 5, "#c8d0dc")
        return
    elseif kind == "fog" then
        local rows = { {1, 4}, {3, 7}, {0, 10}, {2, 13} }
        for i = 1, #rows do
            ops[#ops + 1] = { op = "line", x1 = rows[i][1], y1 = rows[i][2], x2 = rows[i][1] + 10, y2 = rows[i][2], color = "#9aa4b0" }
        end
        return
    end
    add_cloud(ops, 1, 1, kind == "storm" and "#7a8494" or "#b8c0cc")
    if kind == "rain" then
        for x = 4, 12, 4 do
            ops[#ops + 1] = { op = "line", x1 = x, y1 = 11, x2 = x - 1, y2 = 14, color = "#3c8cff" }
        end
    elseif kind == "snow" then
        local flakes = { {3,11}, {7,12}, {11,11}, {5,14}, {9,14}, {13,14} }
        for i = 1, #flakes do
            ops[#ops + 1] = { op = "rect", x = flakes[i][1], y = flakes[i][2], w = 1, h = 1, fill = "#ffffff" }
        end
    else
        ops[#ops + 1] = {
            op = "polygon",
            points = { {9,8}, {5,12}, {7,12}, {5,15}, {10,11}, {8,11}, {10,8} },
            fill = "#ffd23c",
        }
    end
end

local function render_status(status)
    markee.draw({
        { op = "clear" },
        { op = "text", y = 1, text = "WEATHER", font = "6x8", color = "#c8d0dc" },
        { op = "text", y = 10, text = status, font = "3x5", color = "#9aa4b0" },
    })
end

local function render_weather(wx, fahrenheit)
    local w, h = markee.size()
    local kind, label = condition(wx.code)
    local ops = { { op = "clear" } }
    add_picture(ops, kind, wx.day)
    local temp_str = string.format("%d%s", round(wx.temp), fahrenheit and "F" or "C")
    ops[#ops + 1] = { op = "text", x = 17, y = 1, text = temp_str, font = "6x8", color = temp_hex(wx.temp, fahrenheit) }
    ops[#ops + 1] = { op = "text", x = 17, y = 10, text = label, font = "3x5", color = "#9aa4b0" }

    local gx = 45
    local gw = w - 45
    if gw >= 8 and #wx.temps >= 2 then
        local hi = wx.temps[1]
        for i = 2, #wx.temps do
            if wx.temps[i] > hi then hi = wx.temps[i] end
        end
        ops[#ops + 1] = {
            op = "sparkline",
            values = wx.temps,
            x = gx, y = 0, w = gw, h = h - 6,
            color = temp_hex(hi, fahrenheit),
        }
        ops[#ops + 1] = { op = "rect", x = gx, y = h - 1, w = gw, h = 1, fill = "#0a1a30" }
        local nrain = #wx.rain
        for i = 1, nrain do
            local bar = round(wx.rain[i] / 100.0 * 5.0)
            if bar > 0 then
                local x0 = gx + math.floor((i - 1) * gw / nrain)
                local bw = gx + math.floor(i * gw / nrain) - x0 - 1
                ops[#ops + 1] = { op = "rect", x = x0, y = h - bar, w = bw > 1 and bw or 1, h = bar, fill = "#3c8cff" }
            end
        end
    end
    markee.draw(ops)
end

local function geocode(city)
    local body, err = markee.http_get("https://geocoding-api.open-meteo.com/v1/search", {
        name = city, count = "1", language = "en", format = "json",
    })
    if not body then return nil, nil, err end
    local root = markee.json_decode(body)
    if type(root) ~= "table" or type(root.results) ~= "table" or #root.results == 0 then
        return nil, nil, "not_found"
    end
    local top = root.results[1]
    if type(top.latitude) ~= "number" or type(top.longitude) ~= "number" then
        return nil, nil, "not_found"
    end
    return top.latitude, top.longitude, nil
end

local function fetch_forecast(lat, lon, fahrenheit)
    local body, err = markee.http_get("https://api.open-meteo.com/v1/forecast", {
        latitude = string.format("%.4f", lat),
        longitude = string.format("%.4f", lon),
        timezone = "auto",
        forecast_days = "2",
        current = "temperature_2m,weather_code,is_day",
        hourly = "temperature_2m,precipitation_probability",
        temperature_unit = fahrenheit and "fahrenheit" or "celsius",
    })
    if not body then return nil, err end
    local root = markee.json_decode(body)
    if type(root) ~= "table" or type(root.current) ~= "table" then return nil, "offline" end
    local cur = root.current
    if type(cur.temperature_2m) ~= "number" or type(cur.weather_code) ~= "number" then
        return nil, "offline"
    end
    local code = (cur.weather_code >= 0 and cur.weather_code <= 999) and math.floor(cur.weather_code) or 3
    local wx = {
        temp = cur.temperature_2m,
        code = code,
        day = (cur.is_day == nil) or (cur.is_day ~= 0),
        temps = {},
        rain = {},
    }
    local hourly = type(root.hourly) == "table" and root.hourly or {}
    local times = type(hourly.time) == "table" and hourly.time or {}
    local temps = type(hourly.temperature_2m) == "table" and hourly.temperature_2m or {}
    local rain = type(hourly.precipitation_probability) == "table" and hourly.precipitation_probability or {}
    local now = type(cur.time) == "string" and cur.time or ""
    local start = 1
    if #now >= 13 then
        local prefix = string.sub(now, 1, 13) .. ":00"
        for i = 1, #times do
            if times[i] == prefix then
                start = i
                break
            end
        end
    end
    for i = start, math.min(#temps, start + HOURS - 1) do
        if type(temps[i]) == "number" then wx.temps[#wx.temps + 1] = temps[i] end
    end
    for i = start, math.min(#rain, start + HOURS - 1) do
        local v = type(rain[i]) == "number" and rain[i] or 0
        if v < 0 then v = 0 elseif v > 100 then v = 100 end
        wx.rain[#wx.rain + 1] = math.floor(v)
    end
    return wx, nil
end

local cfg = markee.config()
local city = cfg.weather_city or ""
local fahrenheit = cfg.weather_fahrenheit and true or false

if city == "" then
    render_status("SET CITY")
    while markee.running() do
        if not markee.sleep(1.0) then break end
    end
    return
end

render_status("LOADING")

local lat, lon = nil, nil
local last_wx = nil

while markee.running() do
    local wait_sec = RETRY_SEC
    local err = nil
    if not lat then
        lat, lon, err = geocode(city)
    end
    if not err then
        local wx, ferr = fetch_forecast(lat, lon, fahrenheit)
        if wx then
            last_wx = wx
            render_weather(wx, fahrenheit)
            wait_sec = REFRESH_SEC
        else
            err = ferr
        end
    end
    if err and not last_wx then
        if err == "not_found" then
            render_status("CITY NOT FOUND")
            wait_sec = REFRESH_SEC
        elseif err == "no_curl" then
            render_status("NEEDS CURL")
            wait_sec = REFRESH_SEC
        elseif err ~= "cancelled" then
            render_status("OFFLINE")
        end
    end
    if not markee.sleep(wait_sec) then break end
end
