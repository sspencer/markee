-- title: Jump Game
-- One-button runner game: press Space, Enter, tap the bezel, or click to jump.

local FPS = 30.0
local GRAVITY = 90.0
local JUMP = 35.0
local START_SPEED = 30.0
local MAX_SPEED = 70.0
local PLAYER_X = 8
local PLAYER_W = 3
local PLAYER_H = 4
local GAME_OVER_TUNE = "E5:90,C5:90,A4:90,F4:300"

local w, h = markee.size()
local ground = h - 2
math.randomseed(os.time() ~ math.floor(markee.now() * 1000))

local state = "ready"
local best = 0
local over_at = 0.0
local py, vy, speed, score, next_gap
local pillars = {}

local function reset()
    py = ground - PLAYER_H
    vy = 0.0
    speed = START_SPEED
    score = 0
    pillars = {}
    next_gap = w * 0.6
end

local function on_press()
    if state == "play" then
        if py >= ground - PLAYER_H then
            vy = -JUMP
        end
    elseif state == "ready" or (state == "over" and (markee.now() - over_at) > 0.8) then
        reset()
        state = "play"
    end
end

local function step(dt)
    if state ~= "play" then return false end
    vy = vy + GRAVITY * dt
    py = math.min(py + vy * dt, ground - PLAYER_H)
    if py >= ground - PLAYER_H then vy = 0.0 end

    local kept = {}
    for i = 1, #pillars do
        local p = pillars[i]
        p.x = p.x - speed * dt
        if not p.counted and (p.x + p.w) < PLAYER_X then
            p.counted = true
            score = score + 1
            speed = math.min(MAX_SPEED, START_SPEED + 2 * score)
        end
        if (p.x + p.w) > 0 then
            kept[#kept + 1] = p
        end
    end
    pillars = kept

    local last_x = (#pillars > 0) and pillars[#pillars].x or -1e9
    if (w - last_x) >= next_gap then
        pillars[#pillars + 1] = {
            x = w,
            w = math.random(2, 3),
            h = math.random(2, 5),
            counted = false,
        }
        local airtime = 2.0 * JUMP / GRAVITY
        local lo = math.max(16.0, speed * airtime * 0.9)
        local hi = speed * airtime * 1.8 + 12.0
        next_gap = lo + math.random() * (hi - lo)
    end

    local top, bottom = py, py + PLAYER_H
    for i = 1, #pillars do
        local p = pillars[i]
        if p.x < PLAYER_X + PLAYER_W and (p.x + p.w) > PLAYER_X and bottom > ground - p.h and top < ground then
            state = "over"
            over_at = markee.now()
            if score > best then best = score end
            return true
        end
    end
    return false
end

local function render()
    local ops = {
        { op = "clear" },
        { op = "rect", x = 0, y = ground, w = w, h = h - ground, fill = "#3a4a5a" },
    }
    for i = 1, #pillars do
        local p = pillars[i]
        ops[#ops + 1] = {
            op = "rect",
            x = math.floor(p.x + 0.5),
            y = ground - p.h,
            w = p.w,
            h = p.h,
            fill = "#22ee88",
        }
    end
    local runner = (state == "over") and "#ff4433" or "#ffb000"
    ops[#ops + 1] = {
        op = "rect",
        x = PLAYER_X,
        y = math.floor(py + 0.5),
        w = PLAYER_W,
        h = PLAYER_H,
        fill = runner,
    }
    if state == "ready" then
        ops[#ops + 1] = { op = "text", y = 2, text = "SPACE TO JUMP", font = "3x5", align = "center", color = "#c8d0dc" }
    elseif state == "over" then
        ops[#ops + 1] = { op = "rect", x = 0, y = 0, w = w, h = ground, fill = "#000000", alpha = 0.6 }
        ops[#ops + 1] = { op = "text", y = 0, text = "GAME OVER", align = "center", color = "#ff4433" }
        ops[#ops + 1] = { op = "text", y = 8, text = string.format("%d BEST %d", score, best), font = "3x5", align = "center", color = "#c8d0dc" }
    else
        ops[#ops + 1] = { op = "text", x = w - 1, y = 1, text = tostring(score), font = "3x5", align = "right", color = "#ffffff" }
    end
    markee.draw(ops)
end

reset()
local last = markee.now()

while markee.running() do
    local evs = markee.events(0)
    for i = 1, #evs do
        local e = evs[i]
        if (e.type == "button" or e.type == "click") and e.detail ~= "countdown_done" then
            on_press()
        end
    end

    local now = markee.now()
    local dt = math.min(now - last, 0.1)
    last = now
    local crashed = step(dt)
    render()
    if crashed then
        markee.melody(GAME_OVER_TUNE, 75)
    end

    local wait = (1.0 / FPS) - (markee.now() - now)
    if wait > 0 then
        if not markee.sleep(wait) then break end
    end
end
