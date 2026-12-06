-- title: Now Playing
-- Shows Spotify / Apple Music (macOS) or MPRIS via playerctl (Linux) with clickable
-- play/pause and next-track controls on the right edge.

local ACCENT = "#1db954"
local POLL_SEC = 1.5
local w, h = markee.size()
local plat = markee.platform()
local btn_x = w - 6
local text_w = math.max(1, btn_x - 2)
local active_app = ""

local function trim(s)
    return (s or ""):gsub("^%s+", ""):gsub("%s+$", "")
end

local function ascii_clean(s)
    s = (s or ""):gsub("[^\x20-\x7e]", " "):gsub("%s+", " ")
    return trim(s)
end

local function to_num(s)
    if not s then return nil end
    return tonumber((trim(s):gsub(",", ".")))
end

local function split_delim(s, sep)
    local out = {}
    local start = 1
    while true do
        local a, b = string.find(s, sep, start, true)
        if not a then
            out[#out + 1] = string.sub(s, start)
            break
        end
        out[#out + 1] = string.sub(s, start, a - 1)
        start = b + 1
    end
    return out
end

local function poll_macos()
    local apps = { "Spotify", "Music" }
    for i = 1, #apps do
        local app = apps[i]
        local script =
            'if application "' .. app .. '" is running then\n' ..
            '  tell application "' .. app .. '"\n' ..
            '    set pstate to (player state as text)\n' ..
            '    if pstate is "playing" or pstate is "paused" then\n' ..
            '      set tname to ""\n' ..
            '      set tartist to ""\n' ..
            '      set talbum to ""\n' ..
            '      set tpos to ""\n' ..
            '      set tdur to ""\n' ..
            '      try\n        set tname to (name of current track) as text\n      end try\n' ..
            '      try\n        set tartist to (artist of current track) as text\n      end try\n' ..
            '      try\n        set talbum to (album of current track) as text\n      end try\n' ..
            '      try\n        set tpos to (player position) as text\n      end try\n' ..
            '      try\n        set tdur to (duration of current track) as text\n      end try\n' ..
            '      return pstate & "|||" & tname & "|||" & tartist & "|||" & talbum & "|||" & tpos & "|||" & tdur\n' ..
            '    end if\n' ..
            '  end tell\n' ..
            'end if\n' ..
            'return ""'
        local out, rc = markee.exec({ "osascript", "-e", script })
        if out and rc == 0 and string.find(out, "|||", 1, true) then
            local p = split_delim(trim(out), "|||")
            local title = ascii_clean(p[2])
            if title ~= "" then
                local dur = to_num(p[6])
                if dur and app == "Spotify" then dur = dur / 1000.0 end
                active_app = app
                return {
                    state = string.lower(trim(p[1])),
                    app = app,
                    title = title,
                    artist = ascii_clean(p[3]),
                    album = ascii_clean(p[4]),
                    pos = to_num(p[5]),
                    dur = (dur and dur > 0) and dur or nil,
                    polled_at = markee.now(),
                }
            end
        end
    end
    return { state = "idle" }
end

local function poll_linux()
    local st, rc = markee.exec({ "playerctl", "status" })
    if not st or rc ~= 0 then return { state = "idle" } end
    st = string.lower(trim(st))
    if st ~= "playing" and st ~= "paused" then return { state = "idle" } end
    local fmt = "{{title}}|||{{artist}}|||{{album}}|||{{position}}|||{{mpris:length}}"
    local out, mrc = markee.exec({ "playerctl", "metadata", "--format", fmt })
    if not out or mrc ~= 0 or not string.find(out, "|||", 1, true) then return { state = "idle" } end
    local p = split_delim(trim(out), "|||")
    local title = ascii_clean(p[1])
    if title == "" then return { state = "idle" } end
    local pos = to_num(p[4])
    local dur = to_num(p[5])
    active_app = "mpris"
    return {
        state = st,
        app = "mpris",
        title = title,
        artist = ascii_clean(p[2]),
        album = ascii_clean(p[3]),
        pos = pos and (pos / 1e6) or nil,
        dur = (dur and dur > 0) and (dur / 1e6) or nil,
        polled_at = markee.now(),
    }
end

local function poll_player()
    return (plat == "macos") and poll_macos() or poll_linux()
end

local function control_player(action)
    if plat == "macos" then
        if active_app == "" then return end
        local verb = (action == "playpause") and "playpause" or "next track"
        markee.exec({ "osascript", "-e", 'tell application "' .. active_app .. '" to ' .. verb })
    else
        markee.exec({ "playerctl", (action == "playpause") and "play-pause" or "next" })
    end
end

local function add_controls(ops, playing)
    ops[#ops + 1] = { op = "line", x1 = btn_x - 1, y1 = 1, x2 = btn_x - 1, y2 = h - 2, color = "#242c36" }
    local top_y = 2
    if playing then
        ops[#ops + 1] = { op = "rect", x = btn_x + 1, y = top_y, w = 1, h = 5, fill = "#c8d0dc" }
        ops[#ops + 1] = { op = "rect", x = btn_x + 3, y = top_y, w = 1, h = 5, fill = "#c8d0dc" }
    else
        ops[#ops + 1] = { op = "rect", x = btn_x + 1, y = top_y,     w = 1, h = 5, fill = ACCENT }
        ops[#ops + 1] = { op = "rect", x = btn_x + 2, y = top_y + 1, w = 1, h = 3, fill = ACCENT }
        ops[#ops + 1] = { op = "rect", x = btn_x + 3, y = top_y + 2, w = 1, h = 1, fill = ACCENT }
    end
    local bot_y = h - 7
    ops[#ops + 1] = { op = "rect", x = btn_x + 1, y = bot_y,     w = 1, h = 5, fill = "#8899aa" }
    ops[#ops + 1] = { op = "rect", x = btn_x + 2, y = bot_y + 1, w = 1, h = 3, fill = "#8899aa" }
    ops[#ops + 1] = { op = "rect", x = btn_x + 4, y = bot_y,     w = 1, h = 5, fill = "#8899aa" }
end

local function render(track)
    if not track or track.state == "idle" then
        markee.draw({
            { op = "clear" },
            { op = "icon", name = "music", x = 3, y = math.max(0, math.floor((h - 8) / 2)), color = "#55687d" },
            { op = "text", x = 14, y = 2, text = "NOW PLAYING", font = "3x5", color = "#9aa4b0" },
            { op = "text", x = 14, y = 9, text = "IDLE", font = "3x5", color = "#55687d" },
        })
        return
    end

    local sub = track.artist
    if track.album ~= "" then
        sub = (sub ~= "") and (sub .. " - " .. track.album) or track.album
    end
    local frac = 0.0
    if track.pos and track.dur and track.dur > 0 then
        local p = track.pos + ((track.state == "playing") and (markee.now() - track.polled_at) or 0.0)
        frac = math.max(0.0, math.min(1.0, p / track.dur))
    end
    -- Both lines share one font; color tells them apart. Clip heights include descenders.
    local font, fh, ty, sy, py, ph, title
    if h >= 28 then
        font, fh, ty, sy, py, ph = "prop", 9, 2, 13, h - 3, 2
        title = track.title
    else
        -- 3x5 is uppercase-only; prop (9 rows) is too tall for two lines plus progress in 16.
        font, fh, ty, sy, py, ph = "3x5", 5, 1, 8, h - 2, 2
        title, sub = string.upper(track.title), string.upper(sub)
    end
    local ops = {
        { op = "clear", color = "#04060a" },
        { op = "text", x = 1, y = ty, text = title, font = font, color = "warmwhite",
          clip = { 1, ty, text_w, fh } },
        { op = "text", x = 1, y = sy, text = sub, font = font, color = "#9aa4b0",
          clip = { 1, sy, text_w, fh } },
        { op = "progress", x = 1, y = py, w = text_w, h = ph, value = frac,
          color = (track.state == "playing") and ACCENT or "#55687d", bg = "#18202a" },
    }
    add_controls(ops, track.state == "playing")
    markee.draw(ops)
end

-- Draw initial idle frame immediately so menu launch never waits on osascript/playerctl.
local track = { state = "idle" }
render(track)

local next_poll = 0.0
while markee.running() do
    local now = markee.now()
    if now >= next_poll then
        track = poll_player()
        next_poll = markee.now() + POLL_SEC
    end
    render(track)

    local evs = markee.events(0.25)
    for i = 1, #evs do
        local e = evs[i]
        if e.type == "button" and e.detail ~= "countdown_done" then
            control_player("playpause")
            next_poll = 0.0
        elseif e.type == "click" then
            if e.x >= btn_x - 1 then
                control_player((e.y < math.floor(h / 2)) and "playpause" or "next")
                next_poll = 0.0
            end
        end
    end
end
