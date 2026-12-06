-- title: Plasma
-- Smooth 30 Hz 24-bit RGB plasma animation streamed as raw frames.

local FPS = 30.0
local w, h = markee.size()
local t0 = markee.now()
local frames = 0

while markee.running() do
    local t = markee.now() - t0
    local bytes = {}
    local k = 1
    for y = 0, h - 1 do
        local v2 = math.sin(y * 0.35 - t * 1.8)
        for x = 0, w - 1 do
            local v1 = math.sin(x * 0.14 + t * 2.4)
            local v3 = math.sin((x * 0.09 + y * 0.22) + t * 1.5)
            local hue = (((v1 + v2 + v3 + 3.0) / 6.0) + t * (40.0 / 360.0)) % 1.0
            local val = 0.35 + 0.65 * (0.5 + 0.5 * math.sin(x * 0.18 - y * 0.3 + t * 3.0))
            local r, g, b = markee.hsv(hue, 0.92, val)
            bytes[k] = string.char(r, g, b)
            k = k + 1
        end
    end
    markee.frame(table.concat(bytes))

    frames = frames + 1
    local wait = t0 + frames / FPS - markee.now()
    if wait > 0 then
        if not markee.sleep(wait) then break end
    end
end
