-- title: System Monitor
-- Live CPU sparkline, memory meter, and network throughput dashboard.

local INTERVAL = 1.0

local function level_color(pct)
    if pct >= 85.0 then return "#ff3b30" end
    if pct >= 60.0 then return "amber" end
    return "#34e89e"
end

local function round(v)
    return math.floor(v + 0.5)
end

local w, h = markee.size()
w = math.max(16, w)
h = math.max(16, h)
local div = math.floor(w / 2) + 3
local spark_w = math.max(2, math.min(256, div - 3))
local spark_h = h - 8
local right_x = div + 3
local right_w = math.max(1, w - 1 - right_x)
local net_bar_x = right_x + 14
local net_bar_w = math.max(1, w - 1 - net_bar_x)

local history = {}
for i = 1, spark_w do history[i] = 0.0 end

while markee.running() do
    local st = markee.sys_stats()
    local cpu = st.cpu or 0.0
    local mem = st.mem or 0.0
    local net = st.net_kbps or 0.0

    table.remove(history, 1)
    history[#history + 1] = math.floor(cpu * 10.0 + 0.5) / 10.0

    local c_col = level_color(cpu)
    local m_col = level_color(mem)
    local net_bar = math.min(100.0, (net / 512.0) * 100.0)

    markee.draw({
        { op = "clear", color = "#05070a" },
        { op = "text", x = 1, y = 1, text = "CPU", color = "#7b8a9e", font = "3x5" },
        { op = "text", x = 15, y = 1, w = math.max(1, div - 17), align = "right",
          text = string.format("%d%%", round(cpu)), color = c_col, font = "3x5" },
        {
            op = "sparkline",
            x = 1, y = 7, w = spark_w, h = spark_h,
            values = history, min = 0, max = 100,
            color = c_col, fill = (cpu < 60.0) and "#0d221c" or "#281408",
        },
        { op = "line", x1 = div, y1 = 1, x2 = div, y2 = h - 2, color = "#1c2430" },
        { op = "text", x = right_x, y = 1, text = "MEM", color = "#7b8a9e", font = "3x5" },
        { op = "text", x = right_x + 13, y = 1, w = math.max(1, right_w - 13), align = "right",
          text = string.format("%d%%", round(mem)), color = m_col, font = "3x5" },
        { op = "progress", x = right_x, y = 7, w = right_w, h = 3,
          value = mem, max = 100, color = m_col, bg = "#151a22" },
        { op = "text", x = right_x, y = h - 5, text = "NET", color = "#55687d", font = "3x5" },
        { op = "progress", x = net_bar_x, y = h - 4, w = net_bar_w, h = 3,
          value = net_bar, max = 100, color = "#38bdf8", bg = "#151a22" },
    })

    if not markee.sleep(INTERVAL) then break end
end
