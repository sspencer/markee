-- title: LED Clock
-- Big seven-segment LED clock for markee.
-- Click the display or press the action button to cycle colors.

local COLORS = { 0xff2a1a, 0x22ff44, 0xffb000, 0x2a7dff, 0xd8dce0 }
local DIGITS = {
    [0] = "abcdef", [1] = "bc",     [2] = "abdeg",  [3] = "abcdg",
    [4] = "bcfg",   [5] = "acdfg",  [6] = "acdefg", [7] = "abc",
    [8] = "abcdefg",[9] = "abcdfg", [10] = "",
}

local function hex(rgb)
    return string.format("#%06x", rgb)
end

local function dim_rgb(c, k)
    local r = math.floor(((c >> 16) & 0xff) * k + 0.5)
    local g = math.floor(((c >> 8) & 0xff) * k + 0.5)
    local b = math.floor((c & 0xff) * k + 0.5)
    return (r << 16) | (g << 8) | b
end

local function add_digit(ops, x, dw, dh, t, digit, on_hex, off_hex)
    local m = math.floor((dh - t) / 2)
    local lit_set = DIGITS[digit] or ""
    local segs = {
        { "a", x + t,      0,     dw - 2 * t, t },
        { "g", x + t,      m,     dw - 2 * t, t },
        { "d", x + t,      dh - t, dw - 2 * t, t },
        { "f", x,          t,     t,          m - t },
        { "b", x + dw - t, t,     t,          m - t },
        { "e", x,          m + t, t,          dh - 2 * t - m },
        { "c", x + dw - t, m + t, t,          dh - 2 * t - m },
    }
    for i = 1, #segs do
        local s = segs[i]
        local col = string.find(lit_set, s[1], 1, true) and on_hex or off_hex
        ops[#ops + 1] = { op = "rect", x = s[2], y = s[3], w = s[4], h = s[5], fill = col }
    end
end

local cfg = markee.config()
local h24 = cfg.clock_24h and true or false
local color_idx = 1

local function render()
    local w, h = markee.size()
    local on = COLORS[color_idx]
    local on_hex = hex(on)
    local off_hex = hex(dim_rgb(on, 0.12))

    local sec, nsec = markee.wall_time()
    local tm = os.date("*t", sec)
    local colon_on = nsec < 500000000
    local hour = tm.hour
    if not h24 then
        hour = hour % 12
        if hour == 0 then hour = 12 end
    end

    local t = math.max(1, math.floor(h / 8.0 + 0.5))
    local gap = t + 1
    local fixed = 5 * gap + 2 * t
    local dw = math.floor((w - fixed) / 4)
    local max_dw = math.floor(h * 0.65 + 0.5)
    if dw > max_dw then dw = max_dw end

    local ops = { { op = "clear" } }
    if dw < 3 or h < 5 then
        local txt = string.format("%d%s%02d", hour, colon_on and ":" or " ", tm.min)
        ops[#ops + 1] = { op = "text", y = 5, text = txt, font = "3x5", color = on_hex }
        markee.draw(ops)
        return
    end

    local x = math.floor((w - (4 * dw + fixed)) / 2)
    local dx = {
        x,
        x + dw + gap,
        0,
        0,
    }
    local colon_x = dx[2] + dw + gap
    dx[3] = colon_x + t + gap
    dx[4] = dx[3] + dw + gap
    local dot_x = dx[4] + dw + gap

    local d0 = math.floor(hour / 10)
    if not h24 and hour < 10 then d0 = 10 end
    local digits = { d0, hour % 10, math.floor(tm.min / 10), tm.min % 10 }

    for i = 1, 4 do
        add_digit(ops, dx[i], dw, h, t, digits[i], on_hex, off_hex)
    end
    local col_c = colon_on and on_hex or off_hex
    ops[#ops + 1] = { op = "rect", x = colon_x, y = math.floor(h * 0.3 + 0.5) - math.floor(t / 2), w = t, h = t, fill = col_c }
    ops[#ops + 1] = { op = "rect", x = colon_x, y = math.floor(h * 0.7 + 0.5) - math.floor(t / 2), w = t, h = t, fill = col_c }
    if not h24 then
        local pm_c = (tm.hour >= 12) and on_hex or off_hex
        ops[#ops + 1] = { op = "rect", x = dot_x, y = h - t, w = t, h = t, fill = pm_c }
    end
    markee.draw(ops)
end

while markee.running() do
    render()
    local evs = markee.events(0.1)
    for i = 1, #evs do
        local e = evs[i]
        if (e.type == "click" or e.type == "button") and e.detail ~= "countdown_done" then
            color_idx = (color_idx % #COLORS) + 1
        end
    end
end
