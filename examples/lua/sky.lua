-- title: Sun & Moon
-- Sunrise, sunset, day length, daylight bar, and tonight's moon phase.
-- Uses sky_lat/sky_lon from config.ini, or geocodes weather_city if set.

local SYNODIC_MONTH = 29.530588853

local function julian(ts)
    return ts / 86400.0 + 2440587.5
end

local function unix_from_jd(jd)
    return (jd - 2440587.5) * 86400.0
end

local function round(v)
    return v >= 0 and math.floor(v + 0.5) or math.ceil(v - 0.5)
end

local function sun_times(lat, lon, now_sec)
    local t = os.date("*t", now_sec)
    local noon = os.time({ year = t.year, month = t.month, day = t.day, hour = 12, min = 0, sec = 0 })
    local n = round(julian(noon) - 2451545.0 + lon / 360.0)
    local j_star = n - lon / 360.0
    local m = math.rad((357.5291 + 0.98560028 * j_star) % 360.0)
    local c = 1.9148 * math.sin(m) + 0.02 * math.sin(2 * m) + 0.0003 * math.sin(3 * m)
    local lam = math.rad((math.deg(m) + c + 180.0 + 102.9372) % 360.0)
    local transit = 2451545.0 + j_star + 0.0053 * math.sin(m) - 0.0069 * math.sin(2 * lam)
    local dec = math.asin(math.sin(lam) * math.sin(math.rad(23.4397)))
    local phi = math.rad(lat)
    local cos_w = (math.sin(math.rad(-0.833)) - math.sin(phi) * math.sin(dec)) / (math.cos(phi) * math.cos(dec))
    if cos_w < -1.0 then return "day", nil, nil end
    if cos_w > 1.0 then return "night", nil, nil end
    local w_frac = math.deg(math.acos(cos_w)) / 360.0
    return "normal", unix_from_jd(transit - w_frac), unix_from_jd(transit + w_frac)
end

local function moon_age(ts)
    return (julian(ts) - 2451550.1) % SYNODIC_MONTH
end

local function add_moon_ops(ops, age, southern, x0, y0, size)
    local k = math.cos(2.0 * math.pi * age / SYNODIC_MONTH)
    local waxing = age < (SYNODIC_MONTH / 2.0)
    local r = size / 2.0
    for py = 0, size - 1 do
        for px = 0, size - 1 do
            local x = (px + 0.5 - r) / r
            local y = (py + 0.5 - r) / r
            if x * x + y * y <= 1.0 then
                local s = math.sqrt(math.max(0.0, 1.0 - y * y))
                local xs = southern and -x or x
                local lit = waxing and (xs > k * s) or (xs < -k * s)
                ops[#ops + 1] = {
                    op = "pixel",
                    x = x0 + px,
                    y = y0 + py,
                    color = lit and "#f0e8c8" or "#262a33",
                }
            end
        end
    end
end

local function render(lat, lon, status_msg)
    local w, h = markee.size()
    local top = math.max(0, math.floor((h - 16) / 2))
    local now_sec = os.time()
    local age = moon_age(now_sec)

    local ops = { { op = "clear" } }
    add_moon_ops(ops, age, (lat ~= nil and lat < 0), 1, top + 2, 12)
    ops[#ops + 1] = { op = "oval", x = 16, y = top + 1, w = 5, h = 5, fill = "#ffc23a" }

    if not lat or not lon then
        local pct = round((1.0 - math.cos(2.0 * math.pi * age / SYNODIC_MONTH)) * 50.0)
        ops[#ops + 1] = { op = "text", x = 23, y = top + 1, text = string.format("MOON %d%%", pct), font = "3x5", color = "#f0e8c8" }
        ops[#ops + 1] = { op = "text", x = 16, y = top + 9, text = status_msg or "SET LAT/LON", font = "3x5", color = "#9aa4b0" }
        markee.draw(ops)
        return
    end

    local kind, rise, sset = sun_times(lat, lon, now_sec)
    if kind ~= "normal" then
        local label = (kind == "day") and "MIDNIGHT SUN" or "POLAR NIGHT"
        ops[#ops + 1] = { op = "text", x = 23, y = top + 1, text = label, font = "3x5", color = "#ffc23a" }
        ops[#ops + 1] = { op = "progress", x = 16, y = top + 14, w = math.max(1, w - 18), h = 2, value = (kind == "day") and 1.0 or 0.0, color = "#ffb000" }
        markee.draw(ops)
        return
    end

    local rise_s = os.date("%H:%M", math.floor(rise))
    local set_s = os.date("%H:%M", math.floor(sset))
    local length = math.floor((sset - rise) / 60)
    local done = math.max(0.0, math.min(1.0, (now_sec - rise) / (sset - rise)))
    ops[#ops + 1] = { op = "text", x = 23, y = top + 1, text = rise_s .. "-" .. set_s, font = "3x5", color = "#ffc23a" }
    ops[#ops + 1] = { op = "text", x = 16, y = top + 8, text = string.format("DAY %dH%02dM", math.floor(length / 60), length % 60), font = "3x5", color = "#9aa4b0" }
    ops[#ops + 1] = { op = "progress", x = 16, y = top + 14, w = math.max(1, w - 18), h = 2, value = done, color = "#ffb000" }
    markee.draw(ops)
end

local cfg = markee.config()
local lat = cfg.sky_lat
local lon = cfg.sky_lon

if (not lat or not lon) and cfg.weather_city and cfg.weather_city ~= "" then
    render(nil, nil, "LOADING")
    local body = markee.http_get("https://geocoding-api.open-meteo.com/v1/search", {
        name = cfg.weather_city, count = "1", language = "en", format = "json",
    })
    if body then
        local root = markee.json_decode(body)
        if type(root) == "table" and type(root.results) == "table" and #root.results > 0 then
            local top = root.results[1]
            if type(top.latitude) == "number" and type(top.longitude) == "number" then
                lat, lon = top.latitude, top.longitude
            end
        end
    end
end

while markee.running() do
    render(lat, lon)
    local rem = 60.0 - (os.time() % 60)
    if rem <= 0 then rem = 60.0 end
    if not markee.sleep(rem) then break end
end
