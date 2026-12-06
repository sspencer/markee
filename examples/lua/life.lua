-- title: Game of Life
-- Conway's Game of Life with aging color trails and automatic loop detection.
-- Click the display or press the action button to sow a fresh soup.

local FPS = 15.0
local DENSITY = 0.33
local MAX_SEEN = 48

local w, h = markee.size()
local n = w * h

math.randomseed(os.time() ~ math.floor(markee.now() * 1000))

local cells = {}
local age = {}
local heat = {}
local hue = {}
local seen = {}
local seen_set = {}
local base_hue = math.random()

local function sow()
    for i = 1, n do
        cells[i] = (math.random() < DENSITY) and 1 or 0
        age[i] = 0
        heat[i] = heat[i] or 0.0
        hue[i] = hue[i] or base_hue
    end
    seen = {}
    seen_set = {}
end

local function state_key()
    local t = {}
    for i = 1, n do
        t[i] = cells[i] == 1 and "1" or "0"
    end
    return table.concat(t)
end

local function step_grid()
    local out = {}
    local alive = 0
    for y = 0, h - 1 do
        local up = ((y - 1) % h) * w
        local row = y * w
        local down = ((y + 1) % h) * w
        for x = 0, w - 1 do
            local l = (x - 1) % w
            local r = (x + 1) % w
            local nb = cells[up + l + 1] + cells[up + x + 1] + cells[up + r + 1]
                     + cells[row + l + 1] + cells[row + r + 1]
                     + cells[down + l + 1] + cells[down + x + 1] + cells[down + r + 1]
            local idx = row + x + 1
            if nb == 3 or (nb == 2 and cells[idx] == 1) then
                out[idx] = 1
                alive = alive + 1
            else
                out[idx] = 0
            end
        end
    end
    return out, alive
end

sow()
local start = markee.now()
local gen = 0

while markee.running() do
    local bytes = {}
    local k = 1
    for i = 1, n do
        if cells[i] == 1 then
            age[i] = age[i] + 1
            heat[i] = 1.0
            local a = age[i] < 60 and age[i] or 60
            hue[i] = (base_hue + a * 0.012) % 1.0
        else
            age[i] = 0
            heat[i] = heat[i] * 0.72
        end
        local v = heat[i]
        if v > 0.03 then
            local sat = (age[i] == 1) and 0.25 or 0.90
            local val = (cells[i] == 1) and v or (v * 0.6)
            local r, g, b = markee.hsv(hue[i], sat, val)
            bytes[k] = string.char(r, g, b)
        else
            bytes[k] = "\0\0\0"
        end
        k = k + 1
    end
    markee.frame(table.concat(bytes))

    local key = state_key()
    local next_cells, alive = step_grid()
    if alive < 3 or seen_set[key] then
        sow()
        base_hue = (base_hue + 0.3) % 1.0
    else
        seen[#seen + 1] = key
        seen_set[key] = true
        if #seen > MAX_SEEN then
            local old = table.remove(seen, 1)
            seen_set[old] = nil
        end
        cells = next_cells
    end
    base_hue = (base_hue + 0.001) % 1.0

    local evs = markee.events(0)
    for i = 1, #evs do
        local e = evs[i]
        if e.type == "click" or e.type == "button" then
            sow()
            base_hue = (base_hue + 0.3) % 1.0
        end
    end

    gen = gen + 1
    local delay = start + gen / FPS - markee.now()
    if delay > 0 then
        if not markee.sleep(delay) then break end
    end
end
