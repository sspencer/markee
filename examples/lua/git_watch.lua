-- title: Git Watcher
-- Watches a local git repo (git_repo) or GitHub Actions latest run (git_github) from config.ini.

local INTERVAL = 5.0
local w, h = markee.size()
local text_x = 13
local top = math.max(1, math.floor((h - 12) / 2))
local max_chars = math.max(1, math.floor((w - text_x - 1) / 4))
local cfg = markee.config()

local PALETTE = {
    pass    = { "check", "#22ee88", "#04160c", "#1b5e3c" },
    fail    = { "cross", "#ff4433", "#1a0404", "#661818" },
    running = { "bolt",  "amber",   "#161004", "#553b10" },
    clean   = { "check", "#38e8b0", "#041214", "#18464c" },
    dirty   = { "flame", "amber",   "#140e04", "#4a3310" },
    unknown = { "bell",  "#8899aa", "#080a0e", "#26303d" },
}

local function trim(s)
    return (s or ""):gsub("^%s+", ""):gsub("%s+$", "")
end

local function render_state(state, line1, line2)
    local p = PALETTE[state] or PALETTE.unknown
    markee.draw({
        { op = "clear", color = p[3] },
        { op = "rect", x = 0, y = 0, w = w, h = h, color = p[4], radius = 2 },
        { op = "icon", name = p[1], x = 3, y = math.max(0, math.floor((h - 8) / 2)), color = p[2] },
        { op = "text", x = text_x, y = top, text = string.sub(string.upper(line1), 1, max_chars),
          color = "warmwhite", font = "3x5" },
        { op = "text", x = text_x, y = top + 7, text = string.sub(string.upper(line2), 1, max_chars),
          color = p[2], font = "3x5" },
    })
end

local gh_slug = trim(cfg.git_github)
local repo = trim(cfg.git_repo)

if gh_slug == "" and repo == "" then
    render_state("unknown", "GIT WATCH", "SET REPO")
    while markee.running() do
        if not markee.sleep(1.0) then break end
    end
    return
end

render_state("unknown", gh_slug ~= "" and (gh_slug:match("[^/]+$") or gh_slug) or "GIT", "LOADING")
local last_key = nil

while markee.running() do
    if gh_slug ~= "" then
        local url = "https://api.github.com/repos/" .. gh_slug .. "/actions/runs"
        local body = markee.http_get(url, { per_page = "1" })
        if body then
            local data = markee.json_decode(body)
            local runs = (type(data) == "table" and type(data.workflow_runs) == "table") and data.workflow_runs or {}
            local kind, label, run_id = "unknown", "NO RUNS", ""
            if #runs > 0 then
                local run = runs[1]
                run_id = tostring(run.id or "")
                local status = tostring(run.status or "")
                local concl = tostring(run.conclusion or "")
                local br = tostring(run.head_branch or "ci")
                if status ~= "completed" then
                    kind, label = "running", "CI " .. br
                elseif concl == "success" then
                    kind, label = "pass", "OK " .. br
                else
                    kind, label = "fail", "FAIL " .. br
                end
            end
            local key = kind .. ":" .. run_id
            local name = gh_slug:match("[^/]+$") or gh_slug
            render_state(kind, name, label)
            if last_key and key ~= last_key and (kind == "pass" or kind == "fail") then
                local col = (kind == "pass") and "green" or "red"
                markee.notify({
                    text = (kind == "pass") and "CI PASSED" or "CI FAILED",
                    color = col, border = col, ttl = 4.0,
                    sound = (kind == "pass") and "chime" or "bell",
                })
            end
            last_key = key
        else
            render_state("unknown", gh_slug:match("[^/]+$") or "CI", "OFFLINE")
        end
        if not markee.sleep(math.max(15.0, INTERVAL)) then break end
    else
        local br, brc = markee.exec({ "git", "-C", repo, "rev-parse", "--abbrev-ref", "HEAD" })
        if not br or brc ~= 0 then
            render_state("unknown", "GIT WATCH", "NO REPO")
        else
            br = trim(br)
            local st, src = markee.exec({ "git", "-C", repo, "status", "--porcelain" })
            local dirty = 0
            if st and src == 0 then
                for line in st:gmatch("[^\r\n]+") do
                    if trim(line) ~= "" then dirty = dirty + 1 end
                end
            end
            local state = (dirty > 0) and "dirty" or "clean"
            local sub = (dirty > 0) and string.format("%d MODIFIED", dirty) or "CLEAN"
            render_state(state, br, sub)
        end
        if not markee.sleep(INTERVAL) then break end
    end
end
