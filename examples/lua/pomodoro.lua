-- title: Pomodoro Timer
-- Focus / Pomodoro timer: 25m focus, 5m short break, 15m long break after 4 cycles.
-- Click the display or press Space/Enter to skip to the next phase.

local WORK_SEC = 25 * 60
local SHORT_BREAK_SEC = 5 * 60
local LONG_BREAK_SEC = 15 * 60
local CYCLES = 4

local w, h = markee.size()
local top = math.max(0, math.floor((h - 16) / 2))

local function fmt_mmss(sec)
    local s = math.max(0, math.ceil(sec))
    local m = math.floor(s / 60)
    return string.format("%02d:%02d", m, s % 60)
end

local function render_phase(phase, remaining, total, cycle)
    local is_focus = (phase == "focus")
    local frac = (total > 0) and math.max(0.0, math.min(1.0, remaining / total)) or 0.0
    local color, icon_color, icon, tag
    if is_focus then
        if frac <= 0.15 then
            color, icon_color = "#ff4422", "#ff5533"
        elseif frac <= 0.35 then
            color, icon_color = "#ff9922", "orange"
        else
            color, icon_color = "amber", "orange"
        end
        icon = "flame"
        tag = string.format("F%d", cycle)
    else
        color = "#38e8b0"
        icon_color = "#44ccff"
        icon = "sun"
        tag = (phase == "long_break") and "LB" or "BR"
    end

    local ops = {
        { op = "clear" },
        { op = "icon", name = icon, x = 2, y = top + 3, color = icon_color },
        { op = "text", x = 12, y = top + 4, text = tag, color = "#8899aa", font = "3x5" },
        { op = "text", x = w - 2, y = top + 4, align = "right", text = fmt_mmss(remaining), color = color, font = "prop" },
        { op = "progress", x = 0, y = h - 2, w = w, h = 2, value = 1.0 - frac, color = color },
    }
    local max_dots = math.max(1, math.floor((w - 2) / 3))
    local ndots = math.min(CYCLES, 8, max_dots)
    for i = 1, ndots do
        local dot_color = (i <= cycle) and color or "#222830"
        ops[#ops + 1] = { op = "rect", x = 2 + (i - 1) * 3, y = top, w = 2, h = 1, fill = dot_color }
    end
    markee.draw(ops)
end

local function run_phase(phase, duration, cycle)
    local deadline = markee.now() + duration
    while markee.running() do
        local remaining = deadline - markee.now()
        if remaining <= 0 then return true end
        render_phase(phase, remaining, duration, cycle)
        local evs = markee.events(math.min(0.25, remaining))
        for i = 1, #evs do
            local e = evs[i]
            if (e.type == "button" or e.type == "click") and e.detail ~= "countdown_done" then
                return true
            end
        end
    end
    return false
end

while markee.running() do
    for cycle = 1, CYCLES do
        if not run_phase("focus", WORK_SEC, cycle) then return end
        markee.melody("C5:110,E5:110,G5:220", 75)

        local is_last = (cycle == CYCLES)
        local brk = is_last and "long_break" or "break"
        local dur = is_last and LONG_BREAK_SEC or SHORT_BREAK_SEC
        if not run_phase(brk, dur, cycle) then return end
        markee.sound(is_last and "bell" or "chime", 75)
    end

    markee.draw({
        { op = "clear", color = "#04160c" },
        { op = "icon", name = "check", x = 4, y = top + 4, color = "green" },
        { op = "text", x = 15, y = top + 4, text = "DONE!", color = "warmwhite" },
    })
    -- Wait for a click/button press to start another session.
    while markee.running() do
        local evs = markee.events(1.0)
        for i = 1, #evs do
            local e = evs[i]
            if e.type == "button" or e.type == "click" then
                goto restart
            end
        end
    end
    ::restart::
end
