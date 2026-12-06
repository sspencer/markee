-- title: PR Watcher
-- Shows a GitHub pull request and its CI check strip using `gh` CLI.
-- Configure pr_repo (owner/name) and optional pr_number in config.ini.

local INTERVAL = 30.0
local PR_FIELDS = "number,title,state,isDraft,reviewDecision,mergeable,headRefName,statusCheckRollup"
local CHECK_COLORS = { pass = "#22ee88", fail = "#ff4433", pending = "#ffb000", skip = "#3a4450" }
local STATES = {
    merged  = { "check", "#b07cff", "#0c0614" },
    closed  = { "cross", "#8899aa", "#08090c" },
    failing = { "cross", "#ff4433", "#1a0404" },
    changes = { "flame", "#ff8833", "#160a02" },
    running = { "bolt",  "#ffb000", "#161004" },
    draft   = { "bell",  "#8899aa", "#080a0e" },
    ready   = { "check", "#22ee88", "#04160c" },
    waiting = { "bell",  "#38c8ff", "#03101a" },
}

local w, h = markee.size()
local cfg = markee.config()

local function trim(s)
    return (s or ""):gsub("^%s+", ""):gsub("%s+$", "")
end

local function render_status(sub)
    markee.draw({
        { op = "clear" },
        { op = "text", y = 1, text = "PR WATCH", font = "6x8", color = "#c8d0dc" },
        { op = "text", y = 10, text = sub, font = "3x5", color = "#9aa4b0" },
    })
end

local function check_result(c)
    if type(c) ~= "table" then return "pending" end
    if c.__typename == "StatusContext" then
        local st = string.upper(tostring(c.state or ""))
        if st == "SUCCESS" then return "pass" end
        if st == "FAILURE" or st == "ERROR" then return "fail" end
        return "pending"
    end
    if string.upper(tostring(c.status or "")) ~= "COMPLETED" then return "pending" end
    local concl = string.upper(tostring(c.conclusion or ""))
    if concl == "SUCCESS" then return "pass" end
    if concl == "NEUTRAL" or concl == "SKIPPED" or concl == "STALE" then return "skip" end
    return "fail"
end

local function summarize(pr)
    local checks = {}
    local passed, failed, pending, skipped = 0, 0, 0, 0
    local rollup = type(pr.statusCheckRollup) == "table" and pr.statusCheckRollup or {}
    for i = 1, #rollup do
        local r = check_result(rollup[i])
        checks[#checks + 1] = r
        if r == "pass" then passed = passed + 1
        elseif r == "fail" then failed = failed + 1
        elseif r == "pending" then pending = pending + 1
        else skipped = skipped + 1 end
    end
    local counted = #checks - skipped
    local rev_map = { APPROVED = "LGTM", CHANGES_REQUESTED = "CHGS", REVIEW_REQUIRED = "REVW" }
    local review = rev_map[tostring(pr.reviewDecision or "")] or ""
    local state = string.upper(tostring(pr.state or ""))
    local overall
    if state == "MERGED" then overall = "merged"
    elseif state == "CLOSED" then overall = "closed"
    elseif failed > 0 then overall = "failing"
    elseif review == "CHGS" then overall = "changes"
    elseif pending > 0 then overall = "running"
    elseif pr.isDraft then overall = "draft"
    elseif (review == "LGTM" or review == "") and pr.mergeable ~= "CONFLICTING" then overall = "ready"
    else overall = "waiting" end

    local ci
    if #checks == 0 then ci = "NO CI"
    elseif failed > 0 then ci = string.format("CI %dX", failed)
    elseif pending > 0 then ci = string.format("CI %d/%d", passed, counted)
    else ci = "CI OK" end

    local label = ({ merged = "MERGED", closed = "CLOSED", draft = "DRAFT" })[overall] or review
    if pr.mergeable == "CONFLICTING" and overall ~= "merged" and overall ~= "closed" then
        label = "CONFL"
    end
    local status = (overall == "merged" or overall == "closed") and label or trim(label .. " " .. ci)
    return {
        number = pr.number or 0,
        title = tostring(pr.title or ""),
        overall = overall,
        status = status,
        checks = checks,
    }
end

local ORDER = { fail = 1, pending = 2, pass = 3, skip = 4 }

local function render_pr(s)
    local st = STATES[s.overall] or STATES.waiting
    local icon, accent, bg = st[1], st[2], st[3]
    local text_x = 12
    local text_w = math.max(1, w - text_x - 1)
    local title = string.sub(string.upper(string.format("PR%s %s", tostring(s.number), s.title)), 1, 200)
    local ops = {
        { op = "clear", color = bg },
        { op = "icon", name = icon, x = 2, y = math.max(0, math.floor((h - 8) / 2) - 1), color = accent },
        { op = "text", x = text_x, y = 1, text = title, color = "warmwhite", font = "3x5",
          clip = { text_x, 1, text_w, 5 } },
        { op = "text", x = text_x, y = 7, text = s.status, color = accent, font = "3x5",
          clip = { text_x, 7, text_w, 6 } },
    }
    if #s.checks > 0 and h >= 15 then
        local sorted = {}
        for i = 1, #s.checks do sorted[i] = s.checks[i] end
        table.sort(sorted, function(a, b) return (ORDER[a] or 5) < (ORDER[b] or 5) end)
        local strip_w = w - text_x - 1
        local n = #sorted
        local gap = (math.floor(strip_w / n) >= 3) and 1 or 0
        for i = 1, n do
            local x0 = text_x + math.floor((i - 1) * strip_w / n)
            local x1 = text_x + math.floor(i * strip_w / n)
            ops[#ops + 1] = {
                op = "rect", x = x0, y = h - 2, w = math.max(1, x1 - x0 - gap), h = 2,
                fill = CHECK_COLORS[sorted[i]] or "#3a4450",
            }
        end
    end
    markee.draw(ops)
end

local repo = trim(cfg.pr_repo)
local pr_num = trim(cfg.pr_number)
if repo == "" and pr_num == "" then
    render_status("SET PR REPO")
    while markee.running() do
        if not markee.sleep(1.0) then break end
    end
    return
end

render_status("LOADING")
local last_overall = nil

while markee.running() do
    local argv = { "gh", "pr", "view" }
    if pr_num ~= "" then argv[#argv + 1] = pr_num end
    argv[#argv + 1] = "--json"
    argv[#argv + 1] = PR_FIELDS
    if repo ~= "" then
        argv[#argv + 1] = "--repo"
        argv[#argv + 1] = repo
    end
    local out, rc = markee.exec(argv)
    if out and rc == 0 then
        local pr = markee.json_decode(out)
        if type(pr) == "table" then
            local s = summarize(pr)
            render_pr(s)
            if last_overall and s.overall ~= last_overall then
                local alerts = {
                    merged  = { "MERGED!", "#b07cff", "chime" },
                    failing = { "CI FAILED", "red", "bell" },
                    changes = { "CHANGES REQ", "orange", "bell" },
                    ready   = { "READY TO MERGE", "green", "chime" },
                    closed  = { "PR CLOSED", "gray", "ding" },
                }
                local a = alerts[s.overall]
                if a then
                    markee.notify({ text = a[1], color = a[2], border = a[2], ttl = 4.0, sound = a[3] })
                end
            end
            last_overall = s.overall
        end
    elseif not last_overall then
        render_status("GH FAILED")
    end
    if not markee.sleep(INTERVAL) then break end
end
