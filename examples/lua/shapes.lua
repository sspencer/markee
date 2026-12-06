-- title: Random Shapes
-- Vivid randomly placed rectangles (some rounded) and ovals layered over time.
-- Click the display or press the action button to clear immediately.

local RATE = 8.0
local BATCH = 35

local w, h = markee.size()
math.randomseed(os.time() ~ math.floor(markee.now() * 1000))

local function random_shape()
    local sw = math.random(3, math.max(3, math.floor(w / 3)))
    local sh = math.random(3, math.max(3, h))
    local op = (math.random(1, 2) == 1) and "rect" or "oval"
    local shape = {
        op = op,
        x = math.random(-math.floor(sw / 2), w - math.floor(sw / 2)),
        y = math.random(-math.floor(sh / 2), h - math.floor(sh / 2)),
        w = sw,
        h = sh,
        fill = markee.hsv_hex(math.random(), 1.0, 1.0),
        color = markee.hsv_hex(math.random(), 1.0, 1.0),
    }
    if op == "rect" and math.random() < 0.4 then
        shape.radius = math.random(1, 3)
    end
    return shape
end

markee.clear()
local count = 0

while markee.running() do
    if count >= BATCH then
        markee.clear()
        count = 0
    end
    markee.draw({ random_shape() })
    count = count + 1

    local evs = markee.events(1.0 / RATE)
    for i = 1, #evs do
        local e = evs[i]
        if e.type == "click" or e.type == "button" then
            markee.clear()
            count = 0
        end
    end
end
