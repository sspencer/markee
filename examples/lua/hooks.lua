-- Built-in Claude Code, Codex & Google Antigravity lifecycle hooks for Markee.
-- Embedded at build time into the markee binary and executed by `src/hooks.c`
-- for `markee claude-hook`, `markee codex-hook` and `markee antigravity-hook`.
--
-- Expects the C host shim to provide a global `hook_host` table with:
--   measure_text(text, font) -> integer pixel width
--   json_decode(str) -> Lua value or nil
--   wall_time() -> number (epoch seconds)
--   tmp_dir(override_dir) -> string
--   read_file(path, max_bytes) -> string or nil
--   write_file(path, data) -> boolean (atomic write)
--   tail_file(path, offset, max_tail, max_read) -> chunk, new_offset, skip_partial
--   get_info() -> body_str or nil (handles mDNS cache retry)
--   post(path, body) -> boolean

local M = {}

local DEFAULT_SCROLL_SPEED = 26
local DEFAULT_MAX_CHARS    = 140
local MAX_TRANSCRIPT_TAIL  = 65536
local MAX_TRANSCRIPT_READ  = 4 * 1024 * 1024
local RECENT_FILES_MAX     = 24
local TEXT_BUF_LIMIT       = 511

-- ---------------------------------------------------------------------------
-- Small string & UTF-8 helpers
-- ---------------------------------------------------------------------------

local TRANSLITERATE = {
    [0x2018] = "'",
    [0x2019] = "'",
    [0x201C] = '"',
    [0x201D] = '"',
    [0x2013] = "-",
    [0x2014] = "-",
    [0x2022] = "-",
    [0x2026] = "...",
    [0x00A0] = " ",
}

local function is_ascii_space(b)
    return b == 0x20 or b == 0x09 or b == 0x0A or b == 0x0D or b == 0x0B or b == 0x0C
end

local function is_allowed_3x5(ch)
    local b = string.byte(ch)
    if not b then return false end
    return (b >= 0x41 and b <= 0x5A)
        or (b >= 0x30 and b <= 0x39)
        or ch == " " or ch == "!" or ch == "." or ch == ":"
        or ch == "-" or ch == "+" or ch == "/"
end

-- Decode one UTF-8 codepoint starting at 1-based byte index `i` in `s`.
-- Always advances by at least 1 byte; invalid sequences yield U+FFFD.
local function utf8_next(s, i, len)
    local b0 = string.byte(s, i)
    if b0 < 0x80 then
        return b0, i + 1
    end
    if (b0 & 0xE0) == 0xC0 and i + 1 <= len then
        local b1 = string.byte(s, i + 1)
        if (b1 & 0xC0) == 0x80 then
            local cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F)
            return (cp >= 0x80) and cp or 0xFFFD, i + 2
        end
    elseif (b0 & 0xF0) == 0xE0 and i + 2 <= len then
        local b1, b2 = string.byte(s, i + 1, i + 2)
        if (b1 & 0xC0) == 0x80 and (b2 & 0xC0) == 0x80 then
            local cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F)
            return (cp >= 0x800) and cp or 0xFFFD, i + 3
        end
    elseif (b0 & 0xF8) == 0xF0 and i + 3 <= len then
        local b1, b2, b3 = string.byte(s, i + 1, i + 3)
        if (b1 & 0xC0) == 0x80 and (b2 & 0xC0) == 0x80 and (b3 & 0xC0) == 0x80 then
            local cp = ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F)
            return (cp >= 0x10000 and cp <= 0x10FFFF) and cp or 0xFFFD, i + 4
        end
    end
    return 0xFFFD, i + 1
end

local function trim_ws(s)
    if not s or s == "" then return "" end
    local i, j = 1, #s
    while i <= j and is_ascii_space(string.byte(s, i)) do i = i + 1 end
    while j >= i and is_ascii_space(string.byte(s, j)) do j = j - 1 end
    if i > j then return "" end
    return string.sub(s, i, j)
end

local function rstrip_dash_space(s)
    local j = #s
    while j > 0 do
        local ch = string.sub(s, j, j)
        if ch == "-" or ch == " " then
            j = j - 1
        else
            break
        end
    end
    return string.sub(s, 1, j)
end

local function extract_basename(path)
    if type(path) ~= "string" or path == "" then return "" end
    local len = #path
    while len > 0 do
        local ch = string.sub(path, len, len)
        if ch == "/" or ch == "\\" then
            len = len - 1
        else
            break
        end
    end
    if len == 0 then return "" end
    local start = len
    while start > 0 do
        local ch = string.sub(path, start, start)
        if ch == "/" or ch == "\\" then
            break
        end
        start = start - 1
    end
    return string.sub(path, start + 1, len)
end

local function json_str(s)
    s = tostring(s or "")
    local out = { '"' }
    for i = 1, #s do
        local b = string.byte(s, i)
        if b == 0x22 then
            out[#out + 1] = '\\"'
        elseif b == 0x5C then
            out[#out + 1] = '\\\\'
        elseif b == 0x08 then
            out[#out + 1] = '\\b'
        elseif b == 0x0C then
            out[#out + 1] = '\\f'
        elseif b == 0x0A then
            out[#out + 1] = '\\n'
        elseif b == 0x0D then
            out[#out + 1] = '\\r'
        elseif b == 0x09 then
            out[#out + 1] = '\\t'
        elseif b < 0x20 then
            out[#out + 1] = string.format("\\u%04x", b)
        else
            out[#out + 1] = string.char(b)
        end
    end
    out[#out + 1] = '"'
    return table.concat(out)
end

local function json_str_array(arr)
    local parts = {}
    if type(arr) == "table" then
        for i = 1, #arr do
            parts[#parts + 1] = json_str(arr[i])
        end
    end
    return "[" .. table.concat(parts, ",") .. "]"
end

local function as_string(v)
    if type(v) == "string" then return v end
    return nil
end

local function as_int(v)
    if type(v) == "number" then
        return math.floor(v)
    end
    return nil
end

local function as_number(v)
    if type(v) == "number" then return v end
    return nil
end

local function clamp_buf(s, limit)
    limit = limit or TEXT_BUF_LIMIT
    if #s > limit then
        return string.sub(s, 1, limit)
    end
    return s
end

-- ---------------------------------------------------------------------------
-- Public pure text & layout helpers
-- ---------------------------------------------------------------------------

function M.elapsed_text(seconds, upper)
    local s = (type(seconds) == "number" and seconds > 0.0) and math.floor(seconds) or 0
    if s < 60 then
        return string.format("%d%s", s, upper and "S" or "s")
    elseif s < 3600 then
        return string.format("%d%s%02d%s",
            s // 60, upper and "M" or "m",
            s % 60,  upper and "S" or "s")
    else
        return string.format("%d%s%02d%s",
            s // 3600, upper and "H" or "h",
            (s % 3600) // 60, upper and "M" or "m")
    end
end

function M.sanitize_3x5(input)
    if type(input) ~= "string" or input == "" then return "" end
    local out = {}
    local i, len = 1, #input
    while i <= len do
        local cp
        cp, i = utf8_next(input, i, len)
        local rep = TRANSLITERATE[cp]
        if rep then
            for k = 1, #rep do
                local ch = string.sub(rep, k, k)
                if ch == "_" then ch = "-" else ch = string.upper(ch) end
                out[#out + 1] = is_allowed_3x5(ch) and ch or "-"
            end
        elseif cp < 0x80 then
            local ch = string.char(cp)
            if ch == "_" then ch = "-" else ch = string.upper(ch) end
            out[#out + 1] = is_allowed_3x5(ch) and ch or "-"
        else
            out[#out + 1] = "-"
        end
    end
    local s = table.concat(out)
    local a, b = 1, #s
    while a <= b and string.sub(s, a, a) == " " do a = a + 1 end
    while b >= a and string.sub(s, b, b) == " " do b = b - 1 end
    if a > b then return "" end
    return string.sub(s, a, b)
end

function M.sanitize_ascii(input)
    if type(input) ~= "string" or input == "" then return "" end
    local out = {}
    local in_ws = true
    local i, len = 1, #input
    while i <= len do
        local cp
        cp, i = utf8_next(input, i, len)
        if cp == 0x00A0 or (cp < 0x80 and is_ascii_space(cp)) then
            if not in_ws then
                out[#out + 1] = " "
                in_ws = true
            end
        else
            in_ws = false
            local rep = TRANSLITERATE[cp]
            if rep then
                out[#out + 1] = rep
            elseif cp >= 0x20 and cp <= 0x7E then
                out[#out + 1] = string.char(cp)
            else
                out[#out + 1] = "?"
            end
        end
    end
    if #out > 0 and out[#out] == " " then
        out[#out] = nil
    end
    return table.concat(out)
end

function M.truncate_text(input, max_chars)
    if type(input) ~= "string" or input == "" then return "" end
    local clean = clamp_buf(M.sanitize_ascii(input), TEXT_BUF_LIMIT)
    local limit = tonumber(max_chars) or DEFAULT_MAX_CHARS
    if limit < 16 then limit = 16 end
    if limit > 400 then limit = 400 end
    limit = math.floor(limit)

    if #clean <= limit then
        return clean
    end

    local cut = limit - 3
    local last_sp = nil
    for idx = 1, cut do
        if string.byte(clean, idx) == 0x20 then
            last_sp = idx - 1
        end
    end
    if last_sp and last_sp >= (limit // 2) then
        cut = last_sp
    end
    while cut > 0 do
        local ch = string.sub(clean, cut, cut)
        if ch == " " or ch == "," or ch == ";" or ch == ":" or ch == "-" then
            cut = cut - 1
        else
            break
        end
    end
    return string.sub(clean, 1, cut) .. "..."
end

local function is_xml_wrapper_tag(s, len, pos)
    -- Matches </?[A-Z][A-Z0-9_]*>
    if pos > len or string.byte(s, pos) ~= 0x3C then return nil end
    local i = pos + 1
    if i <= len and string.byte(s, i) == 0x2F then i = i + 1 end
    if i > len then return nil end
    local b = string.byte(s, i)
    if not (b >= 0x41 and b <= 0x5A) then return nil end
    i = i + 1
    while i <= len do
        b = string.byte(s, i)
        if (b >= 0x41 and b <= 0x5A) or (b >= 0x30 and b <= 0x39) or b == 0x5F then
            i = i + 1
        else
            break
        end
    end
    if i <= len and string.byte(s, i) == 0x3E then
        return i + 1
    end
    return nil
end

local function is_divider_line(s)
    for i = 1, #s do
        local ch = string.sub(s, i, i)
        if ch ~= "-" and ch ~= "=" and ch ~= "_" and ch ~= "*"
           and ch ~= "|" and ch ~= " " and ch ~= ":" then
            return false
        end
    end
    return true
end

local function strip_md_line_prefix(s)
    local len = #s
    if len == 0 then return s end
    local c0 = string.sub(s, 1, 1)
    -- #{1,6}\s+
    if c0 == "#" then
        local h = 1
        while h <= len and h <= 6 and string.sub(s, h, h) == "#" do
            h = h + 1
        end
        if h <= len and is_ascii_space(string.byte(s, h)) then
            while h <= len and is_ascii_space(string.byte(s, h)) do h = h + 1 end
            return string.sub(s, h)
        end
        return s
    end
    -- [-*+>]\s+
    if (c0 == "-" or c0 == "*" or c0 == "+" or c0 == ">") and len >= 2 and is_ascii_space(string.byte(s, 2)) then
        local i = 2
        while i <= len and is_ascii_space(string.byte(s, i)) do i = i + 1 end
        return string.sub(s, i)
    end
    -- \d+\.\s+
    local b0 = string.byte(s, 1)
    if b0 >= 0x30 and b0 <= 0x39 then
        local i = 1
        while i <= len do
            local bi = string.byte(s, i)
            if bi >= 0x30 and bi <= 0x39 then i = i + 1 else break end
        end
        if i + 1 <= len and string.sub(s, i, i) == "." and is_ascii_space(string.byte(s, i + 1)) then
            i = i + 1
            while i <= len and is_ascii_space(string.byte(s, i)) do i = i + 1 end
            return string.sub(s, i)
        end
    end
    return s
end

function M.clean_prose(input, max_chars, last_paragraph, strip_xml)
    if type(input) ~= "string" or input == "" then return "" end
    local src = input
    if strip_xml then
        local s_open = string.find(src, "<USER_REQUEST>", 1, true)
        if s_open then
            local inner_start = s_open + 14
            local s_close = string.find(src, "</USER_REQUEST>", inner_start, true)
            if s_close then
                src = trim_ws(string.sub(src, inner_start, s_close - 1))
            end
        end
    end

    -- Pass 1: strip ```...``` code blocks, optional XML wrapper tags, and [label](url) links
    local stage_parts = {}
    local i, slen = 1, #src
    while i <= slen do
        local ch = string.sub(src, i, i)
        if ch == "`" and i + 2 <= slen and string.sub(src, i, i + 2) == "```" then
            local close_pos = string.find(src, "```", i + 3, true)
            if close_pos then
                stage_parts[#stage_parts + 1] = " "
                i = close_pos + 3
            else
                stage_parts[#stage_parts + 1] = ch
                i = i + 1
            end
        elseif strip_xml and ch == "<" then
            local tag_end = is_xml_wrapper_tag(src, slen, i)
            if tag_end then
                stage_parts[#stage_parts + 1] = "\n"
                i = tag_end
            else
                stage_parts[#stage_parts + 1] = ch
                i = i + 1
            end
        elseif ch == "[" then
            local rb = string.find(src, "]", i + 1, true)
            if rb and rb > i + 1 and rb + 1 <= slen and string.sub(src, rb + 1, rb + 1) == "(" then
                local rp = string.find(src, ")", rb + 2, true)
                if rp and rp > rb + 2 then
                    stage_parts[#stage_parts + 1] = string.sub(src, i + 1, rb - 1)
                    i = rp + 1
                else
                    stage_parts[#stage_parts + 1] = ch
                    i = i + 1
                end
            else
                stage_parts[#stage_parts + 1] = ch
                i = i + 1
            end
        else
            stage_parts[#stage_parts + 1] = ch
            i = i + 1
        end
    end

    local stage = table.concat(stage_parts)
    local stage_len = #stage

    -- Pass 2: split paragraphs on blank lines, clean markdown markers, pick first or last
    local cur_para = {}
    local chosen_para = nil
    local have_first = false

    local pos = 1
    while pos <= stage_len + 1 do
        local nl = string.find(stage, "\n", pos, true)
        local line_end = nl and (nl - 1) or stage_len
        local line = trim_ws(string.sub(stage, pos, line_end))
        pos = nl and (nl + 1) or (stage_len + 2)

        if line == "" then
            if #cur_para > 0 then
                local joined = table.concat(cur_para, " ")
                if not last_paragraph then
                    if not have_first then
                        chosen_para = joined
                        have_first = true
                        break
                    end
                else
                    chosen_para = joined
                end
                cur_para = {}
            end
        elseif not is_divider_line(line) then
            local stripped = strip_md_line_prefix(line)
            -- Strip **, __, and `
            local cleaned_buf = {}
            local k, llen = 1, #stripped
            while k <= llen do
                local c = string.sub(stripped, k, k)
                if k + 1 <= llen and ((c == "*" and string.sub(stripped, k + 1, k + 1) == "*") or
                                      (c == "_" and string.sub(stripped, k + 1, k + 1) == "_")) then
                    k = k + 2
                elseif c == "`" then
                    k = k + 1
                else
                    cleaned_buf[#cleaned_buf + 1] = c
                    k = k + 1
                end
            end
            local raw_line = table.concat(cleaned_buf)
            if raw_line ~= "" then
                local cleaned_line = clamp_buf(M.sanitize_ascii(raw_line), TEXT_BUF_LIMIT)
                if cleaned_line ~= "" then
                    cur_para[#cur_para + 1] = cleaned_line
                end
            end
        end
    end

    if #cur_para > 0 and (not have_first or last_paragraph) then
        chosen_para = table.concat(cur_para, " ")
    end

    if chosen_para and chosen_para ~= "" then
        return M.truncate_text(chosen_para, max_chars)
    end
    return ""
end

function M.wrap_two_lines(text, max_px)
    if type(text) ~= "string" or text == "" then
        return "", ""
    end
    if hook_host.measure_text(text, "prop") <= max_px then
        return text, ""
    end

    local l1, l2 = "", ""
    local wrapped = false
    for word in string.gmatch(text, "%S+") do
        if not wrapped then
            local cand = (l1 ~= "") and (l1 .. " " .. word) or word
            if l1 ~= "" and hook_host.measure_text(cand, "prop") > max_px then
                wrapped = true
                l2 = word
            else
                l1 = cand
            end
        else
            l2 = (l2 ~= "") and (l2 .. " " .. word) or word
        end
    end

    if not wrapped then
        return text, ""
    end
    return l1, l2
end

function M.build_header(project, label, counts_tag, clip_w)
    local proj = M.sanitize_3x5(project or "")
    local lbl  = M.sanitize_3x5(label or "")
    local tag  = M.sanitize_3x5(counts_tag or "")

    local max_chars = math.floor((clip_w or 0) / 4)
    if max_chars < 1 then max_chars = 1 end

    local base
    if lbl ~= "" and proj ~= "" then
        base = lbl .. ":" .. proj
    elseif lbl ~= "" then
        base = lbl
    else
        base = proj
    end

    if tag ~= "" and base ~= "" then
        local combined = base .. " " .. tag
        if #combined <= max_chars then
            return combined
        end
        if lbl ~= "" and proj ~= "" then
            local prefix_len = #lbl + 1 -- "LBL:"
            local avail = max_chars - prefix_len - #tag - 1
            if avail >= 3 then
                local cut = rstrip_dash_space(string.sub(proj, 1, avail))
                return lbl .. ":" .. cut .. " " .. tag
            end
            if #base <= max_chars then
                return base
            end
            local avail_no_tag = max_chars - prefix_len
            if avail_no_tag >= 3 then
                local cut = rstrip_dash_space(string.sub(proj, 1, avail_no_tag))
                return lbl .. ":" .. cut
            end
            return lbl
        end
        local avail = max_chars - #tag - 1
        if avail >= 4 then
            local cut = rstrip_dash_space(string.sub(base, 1, avail))
            return cut .. " " .. tag
        end
    end

    return (base ~= "") and base or tag
end

local function format_text_op(op, with_scroll, scroll_speed)
    local s = string.format(
        ',{"op":"text","x":%d,"y":%d,"text":%s,"font":"prop","color":%s,"clip":[%d,%d,%d,%d]',
        op.x, op.y, json_str(op.text), json_str(op.color),
        op.x, op.y, op.clip_w, op.clip_h
    )
    if with_scroll then
        local sp = scroll_speed or DEFAULT_SCROLL_SPEED
        if sp < 5 then sp = 5 end
        if sp > 120 then sp = 120 end
        s = s .. string.format(',"scroll":1,"speed":%d', math.floor(sp))
    end
    return s .. "}"
end

function M.build_screen_json(project, label, counts_tag, icon, color, primary, detail,
                             width, height, small_h, prop_h, scroll_speed, max_chars)
    width   = (width and width > 0) and math.floor(width) or 72
    height  = (height and height > 0) and math.floor(height) or 16
    small_h = (small_h and small_h > 0) and math.floor(small_h) or 5
    prop_h  = (prop_h and prop_h > 0) and math.floor(prop_h) or 9
    icon    = (icon and icon ~= "") and icon or "bolt"
    color   = (color and color ~= "") and color or "#ffb000"

    local clip_x = 12
    local clip_w = width - clip_x - 1
    if clip_w < 8 then clip_w = 8 end

    local hdr_y = 1
    local line2_y = hdr_y + small_h + 1
    local line3_y = line2_y + prop_h + 1
    local band2_h = line2_y + prop_h
    local band3_h = line3_y + prop_h
    local three_line = (height >= band3_h)
    local band_h = three_line and band3_h or band2_h
    local icon_y = (band_h - 8) // 2
    if icon_y < 0 then icon_y = 0 end
    local top = (height - band_h) // 2
    if top < 0 then top = 0 end

    local parts = {
        '[{"op":"clear"},{"op":"icon","name":' .. json_str(icon) ..
        string.format(',"x":2,"y":%d,"color":%s}', icon_y + top, json_str(color))
    }

    local hdr = M.build_header(project, label, counts_tag, clip_w)
    if hdr ~= "" then
        parts[#parts + 1] = string.format(
            ',{"op":"text","x":%d,"y":%d,"text":%s,"font":"3x5","color":"#8899aa","clip":[%d,%d,%d,%d]}',
            clip_x, hdr_y + top, json_str(hdr), clip_x, hdr_y + top, clip_w, small_h
        )
    end

    local msg = M.truncate_text(primary or "", max_chars)
    local extra = (detail and detail ~= "") and M.truncate_text(detail, max_chars) or ""

    local ops = {}
    if three_line then
        local l2, l3
        local l3_color = color
        if extra ~= "" then
            l2 = msg
            l3 = extra
            l3_color = "#d8e2ec"
        else
            l2, l3 = M.wrap_two_lines(msg, clip_w)
        end
        ops[#ops + 1] = {
            x = clip_x, y = line2_y + top, clip_w = clip_w, clip_h = prop_h,
            text = l2, color = color,
            overflows = hook_host.measure_text(l2, "prop") > clip_w,
        }
        if l3 ~= "" then
            ops[#ops + 1] = {
                x = clip_x, y = line3_y + top, clip_w = clip_w, clip_h = prop_h,
                text = l3, color = l3_color,
                overflows = hook_host.measure_text(l3, "prop") > clip_w,
            }
        end
    else
        ops[#ops + 1] = {
            x = clip_x, y = line2_y + top, clip_w = clip_w, clip_h = prop_h,
            text = msg, color = color,
            overflows = hook_host.measure_text(msg, "prop") > clip_w,
        }
    end

    local scroll_idx = nil
    for i = 1, #ops do
        if ops[i].overflows then scroll_idx = i end
    end
    for i = 1, #ops do
        if i ~= scroll_idx then
            parts[#parts + 1] = format_text_op(ops[i], false, scroll_speed)
        end
    end
    if scroll_idx then
        parts[#parts + 1] = format_text_op(ops[scroll_idx], true, scroll_speed)
    end

    parts[#parts + 1] = "]"
    return table.concat(parts)
end

-- ---------------------------------------------------------------------------
-- Per-session state persistence (shared by all agents)
-- ---------------------------------------------------------------------------

local function state_init_empty(is_ag)
    return {
        turn_start        = 0.0,
        last_think_start  = 0.0,
        transcript_offset = 0,
        last_user_step    = is_ag and -1 or 0,
        last_user_input   = "",
        reads             = 0,
        read_files        = {},
        edits             = 0,
        edit_files        = {},
        cmds              = 0,
        last_cmd          = "",
        last_action       = "",
        last_thought      = "",
        last_thought_seq  = is_ag and -1 or 0,
        shown_thought_seq = is_ag and -1 or 0,
        last_note         = "",
        last_note_seq     = is_ag and -1 or 0,
        shown_note_seq    = is_ag and -1 or 0,
        seq               = 0,
        current_step      = "",
    }
end

local function state_reset_turn(st, is_ag, now)
    st.turn_start       = now
    st.last_think_start = 0.0
    st.reads            = 0
    st.read_files       = {}
    st.edits            = 0
    st.edit_files       = {}
    st.cmds             = 0
    st.last_cmd         = ""
    st.last_action      = ""
    st.last_thought     = ""
    st.last_note        = ""
    st.current_step     = ""
    if is_ag then
        st.last_thought_seq  = -1
        st.shown_thought_seq = -1
        st.last_note_seq     = -1
        st.shown_note_seq    = -1
    else
        st.last_thought_seq  = 0
        st.last_note_seq     = 0
    end
end

local function state_file_path(kind, session_id, state_dir)
    local safe = {}
    if type(session_id) == "string" then
        for i = 1, #session_id do
            if #safe >= 64 then break end
            local ch = string.sub(session_id, i, i)
            if ch:match("^[A-Za-z0-9_%-]$") then
                safe[#safe + 1] = ch
            end
        end
    end
    local sid = (#safe > 0) and table.concat(safe) or "default"
    local prefix = "markee-" .. kind
    return hook_host.tmp_dir(state_dir) .. "/" .. prefix .. "-" .. sid .. ".json"
end

local function push_recent_file(items, item)
    if not item or item == "" then return end
    local existing = nil
    for i = 1, #items do
        if items[i] == item then
            existing = i
            break
        end
    end
    if existing == 1 then return end
    if existing then
        table.remove(items, existing)
    elseif #items >= RECENT_FILES_MAX then
        table.remove(items, RECENT_FILES_MAX)
    end
    table.insert(items, 1, item)
end

local function format_file_list(items)
    local n = #items
    if n == 0 then return "" end
    if n == 1 then return items[1] end
    if n == 2 then return items[1] .. ", " .. items[2] end
    return string.format("%s, %s, +%d", items[1], items[2], n - 2)
end

local function format_counts_header(st)
    local parts = {}
    if st.reads > 0 then parts[#parts + 1] = st.reads .. "R" end
    if st.edits > 0 then parts[#parts + 1] = st.edits .. "E" end
    if st.cmds > 0  then parts[#parts + 1] = st.cmds  .. "C" end
    return table.concat(parts, " ")
end

local function format_turn_summary(st)
    local parts = {}
    if st.reads > 0 then parts[#parts + 1] = st.reads .. " read" end
    if st.edits > 0 then parts[#parts + 1] = st.edits .. " edit" end
    if st.cmds > 0  then parts[#parts + 1] = st.cmds  .. " cmd"  end
    return table.concat(parts, ", ")
end

local function best_detail(st)
    if st.last_note ~= "" and st.last_note_seq >= st.last_thought_seq then
        return st.last_note
    end
    if st.last_thought ~= "" then return st.last_thought end
    if st.last_note ~= ""    then return st.last_note end
    if st.current_step ~= "" then return st.current_step end
    return st.last_user_input
end

local function copy_str_array(arr)
    local out = {}
    if type(arr) == "table" then
        for i = 1, math.min(#arr, RECENT_FILES_MAX) do
            if type(arr[i]) == "string" and arr[i] ~= "" then
                out[#out + 1] = arr[i]
            end
        end
    end
    return out
end

local function state_load(path, is_ag)
    local st = state_init_empty(is_ag)
    local raw = hook_host.read_file(path, 256 * 1024)
    if not raw or raw == "" then return st end
    local root = hook_host.json_decode(raw)
    if type(root) ~= "table" then return st end

    local dv
    dv = as_number(root.turn_start);       if dv then st.turn_start = dv end
    dv = as_number(root.last_think_start); if dv then st.last_think_start = dv end
    dv = as_number(root.transcript_offset)
    if dv and dv >= 0 then st.transcript_offset = math.floor(dv + 0.5) end

    local iv
    iv = as_int(root.last_user_step); if iv then st.last_user_step = iv end
    if type(root.last_user_input) == "string" then st.last_user_input = root.last_user_input end
    iv = as_int(root.reads); if iv then st.reads = iv end
    st.read_files = copy_str_array(root.read_files)
    iv = as_int(root.edits); if iv then st.edits = iv end
    st.edit_files = copy_str_array(root.edit_files)
    iv = as_int(root.cmds);  if iv then st.cmds = iv end
    if type(root.last_cmd)     == "string" then st.last_cmd     = root.last_cmd end
    if type(root.last_action)  == "string" then st.last_action  = root.last_action end
    if type(root.last_thought) == "string" then st.last_thought = root.last_thought end
    if type(root.last_note)    == "string" then st.last_note    = root.last_note end
    if type(root.current_step) == "string" then st.current_step = root.current_step end

    if is_ag then
        iv = as_int(root.last_thought_step);  if iv then st.last_thought_seq  = iv end
        iv = as_int(root.shown_thought_step); if iv then st.shown_thought_seq = iv end
        iv = as_int(root.last_note_step);     if iv then st.last_note_seq     = iv end
        iv = as_int(root.shown_note_step);    if iv then st.shown_note_seq    = iv end
    else
        iv = as_int(root.last_thought_seq);   if iv then st.last_thought_seq  = iv end
        iv = as_int(root.last_note_seq);      if iv then st.last_note_seq     = iv end
        iv = as_int(root.seq);                if iv then st.seq               = iv end
    end
    return st
end

local function state_save(path, is_ag, st)
    local parts = {
        string.format('{"turn_start":%.6f,"transcript_offset":%d',
                      st.turn_start, math.floor(st.transcript_offset))
    }
    if is_ag then
        parts[#parts + 1] = string.format(',"last_think_start":%.6f,"last_user_step":%d',
                                          st.last_think_start, math.floor(st.last_user_step))
    end
    parts[#parts + 1] = ',"last_user_input":' .. json_str(st.last_user_input)
    parts[#parts + 1] = string.format(',"reads":%d,"read_files":%s', st.reads, json_str_array(st.read_files))
    parts[#parts + 1] = string.format(',"edits":%d,"edit_files":%s', st.edits, json_str_array(st.edit_files))
    parts[#parts + 1] = string.format(',"cmds":%d,"last_cmd":%s', st.cmds, json_str(st.last_cmd))
    parts[#parts + 1] = ',"last_action":'  .. json_str(st.last_action)
    parts[#parts + 1] = ',"last_thought":' .. json_str(st.last_thought)
    parts[#parts + 1] = ',"last_note":'    .. json_str(st.last_note)
    parts[#parts + 1] = ',"current_step":' .. json_str(st.current_step)
    if is_ag then
        parts[#parts + 1] = string.format(
            ',"last_thought_step":%d,"shown_thought_step":%d,"last_note_step":%d,"shown_note_step":%d}',
            st.last_thought_seq, st.shown_thought_seq, st.last_note_seq, st.shown_note_seq
        )
    else
        parts[#parts + 1] = string.format(
            ',"last_thought_seq":%d,"last_note_seq":%d,"seq":%d}',
            st.last_thought_seq, st.last_note_seq, st.seq
        )
    end
    hook_host.write_file(path, table.concat(parts))
end

-- ---------------------------------------------------------------------------
-- Incremental JSONL transcript tailing
-- ---------------------------------------------------------------------------

local function claude_transcript_entry(entry, st, max_chars)
    local msg = entry.message
    if type(msg) ~= "table" then return end

    local role = as_string(msg.role)
    if not role or role == "" then role = as_string(entry.type) end
    if role ~= "assistant" then return end

    local content = msg.content
    if type(content) == "string" then
        local cleaned = M.clean_prose(content, max_chars, false, false)
        if cleaned ~= "" then
            st.seq = st.seq + 1
            st.last_note = cleaned
            st.last_note_seq = st.seq
        end
    elseif type(content) == "table" then
        for i = 1, #content do
            local block = content[i]
            if type(block) == "table" then
                local btype = as_string(block.type)
                if btype == "thinking" then
                    local th = as_string(block.thinking)
                    if th and th ~= "" then
                        local cleaned = M.clean_prose(th, max_chars, true, false)
                        if cleaned ~= "" then
                            st.seq = st.seq + 1
                            st.last_thought = cleaned
                            st.last_thought_seq = st.seq
                        end
                    end
                elseif btype == "text" then
                    local tx = as_string(block.text)
                    if tx and tx ~= "" then
                        local cleaned = M.clean_prose(tx, max_chars, false, false)
                        if cleaned ~= "" then
                            st.seq = st.seq + 1
                            st.last_note = cleaned
                            st.last_note_seq = st.seq
                        end
                    end
                end
            end
        end
    end
end

local function antigravity_transcript_entry(entry, st, max_chars, ctx)
    local step_idx = as_int(entry.step_index) or -1
    local etype = as_string(entry.type)
    if not etype then return end

    if etype == "USER_INPUT" and step_idx > st.last_user_step then
        st.last_user_step = step_idx
        ctx.saw_new_user_turn = true
        st.last_thought = ""
        st.last_thought_seq = -1
        st.last_note = ""
        st.last_note_seq = -1
        local content = as_string(entry.content)
        if content and content ~= "" then
            local snippet = M.clean_prose(content, max_chars, false, true)
            if snippet ~= "" then
                st.last_user_input = snippet
            end
        end
    elseif etype == "PLANNER_RESPONSE" then
        local thinking = as_string(entry.thinking)
        if thinking and thinking ~= "" then
            local cleaned = M.clean_prose(thinking, max_chars, true, true)
            if cleaned ~= "" then
                st.last_thought = cleaned
                st.last_thought_seq = step_idx
            end
        end
        local content = as_string(entry.content)
        if content and content ~= "" then
            local cleaned = M.clean_prose(content, max_chars, false, true)
            if cleaned ~= "" then
                st.last_note = cleaned
                st.last_note_seq = step_idx
            end
        end
    end
end

local function sync_transcript(is_ag, event, st, max_chars)
    local path = as_string(event[is_ag and "transcriptPath" or "transcript_path"])
    if not path or path == "" then return false end

    local chunk, new_offset, skip_partial = hook_host.tail_file(
        path, st.transcript_offset, MAX_TRANSCRIPT_TAIL, MAX_TRANSCRIPT_READ
    )
    if not chunk then return false end
    st.transcript_offset = new_offset

    local ctx = { saw_new_user_turn = false }
    local first_line = true
    local pos = 1
    local clen = #chunk
    while pos <= clen do
        local nl = string.find(chunk, "\n", pos, true)
        if not nl then break end
        local raw_line = string.sub(chunk, pos, nl - 1)
        pos = nl + 1

        if first_line and skip_partial then
            first_line = false
        else
            first_line = false
            local line = trim_ws(raw_line)
            if line ~= "" then
                local entry = hook_host.json_decode(line)
                if type(entry) == "table" then
                    if is_ag then
                        antigravity_transcript_entry(entry, st, max_chars, ctx)
                    else
                        claude_transcript_entry(entry, st, max_chars)
                    end
                end
            end
        end
    end
    return ctx.saw_new_user_turn
end

-- ---------------------------------------------------------------------------
-- Tool classification & self-markee detection
-- ---------------------------------------------------------------------------

local function is_word_char(b)
    if not b then return false end
    return (b >= 0x41 and b <= 0x5A)
        or (b >= 0x61 and b <= 0x7A)
        or (b >= 0x30 and b <= 0x39)
        or b == 0x5F
end

local MARKEE_DRAW_SUBS = {
    say = true, notify = true, draw = true, gif = true,
    timer = true, clock = true, clear = true,
}

local function cmd_invokes_markee_draw(cmd)
    if not cmd or cmd == "" then return false end
    if string.find(cmd, "update_status.py", 1, true) then return true end

    local len = #cmd
    local search_from = 1
    while true do
        local p = string.find(cmd, "markee", search_from, true)
        if not p then break end
        local left_ok = (p == 1) or not is_word_char(string.byte(cmd, p - 1))
        local q = p + 6
        if left_ok and q <= len and is_ascii_space(string.byte(cmd, q)) then
            while q <= len and is_ascii_space(string.byte(cmd, q)) do q = q + 1 end
            local wend = q
            while wend <= len and is_word_char(string.byte(cmd, wend)) do wend = wend + 1 end
            local sub = string.sub(cmd, q, wend - 1)
            if MARKEE_DRAW_SUBS[sub] then
                return true
            end
        end
        search_from = p + 6
    end
    return false
end

local function unquote_arg_value(val)
    if type(val) ~= "string" then return "" end
    local s = trim_ws(val)
    if #s >= 2 and string.sub(s, 1, 1) == '"' and string.sub(s, -1) == '"' then
        local dec = hook_host.json_decode(s)
        if type(dec) == "string" then
            return dec
        end
    end
    return s
end

local function extract_arg_str(args, key, unquote)
    if type(args) ~= "table" then return "" end
    local v = args[key]
    if type(v) ~= "string" then return "" end
    if unquote then
        return unquote_arg_value(v)
    end
    return trim_ws(v)
end

local function extract_target(args, keys, basename_only, unquote)
    if type(args) ~= "table" then return "" end
    for i = 1, #keys do
        local val = extract_arg_str(args, keys[i], unquote)
        if val ~= "" then
            if basename_only then
                local base = extract_basename(val)
                return (base ~= "") and base or val
            end
            return val
        end
    end
    return ""
end

local function is_self_markee_tool(is_ag, tname, targs)
    if not tname or tname == "" then return false end
    if string.sub(tname, 1, 7) == "markee_" or string.sub(tname, 1, 13) == "mcp__markee__" then
        return true
    end
    if not is_ag and tname == "Bash" then
        return cmd_invokes_markee_draw(extract_arg_str(targs, "command", false))
    end
    if is_ag and tname == "run_command" then
        return cmd_invokes_markee_draw(extract_arg_str(targs, "CommandLine", true))
    end
    return false
end

local CLAUDE_EXPLORE = {
    Read = true, Glob = true, Grep = true, LS = true, WebFetch = true, WebSearch = true,
    ListMcpResourcesTool = true, ReadMcpResourceTool = true,
}
local CLAUDE_EDIT = {
    Edit = true, MultiEdit = true, Write = true, NotebookEdit = true,
}
local CLAUDE_CMD   = { Bash = true }
local CLAUDE_AGENT = { Task = true, Agent = true }

local AG_EXPLORE = {
    read_file = true, view_file = true, view_file_outline = true, view_code_item = true,
    grep_search = true, find_by_name = true, list_dir = true, codegraph_explore = true,
    search_web = true, read_url_content = true, list_resources = true, read_resource = true,
}
local AG_EDIT = {
    edit_file = true, write_file = true, replace_file_content = true,
    multi_replace_file_content = true, write_to_file = true,
}
local AG_CMD   = { run_command = true, send_command_input = true, command_status = true }
local AG_AGENT = { invoke_subagent = true, run_workflow = true }

local C_PATH_KEYS = { "file_path", "path", "notebook_path" }
local C_RAW_KEYS  = { "pattern", "query", "url" }
local A_PATH_KEYS = { "Path", "AbsolutePath", "File", "DirectoryPath", "SearchPath", "Uri" }
local A_RAW_KEYS  = { "Query", "query", "Pattern", "Url" }
local C_EDIT_KEYS = { "file_path", "notebook_path", "path" }
local A_EDIT_KEYS = { "Path", "TargetFile", "AbsolutePath" }

local function record_tool_activity(is_ag, tname, targs, err, st, max_chars)
    local explore_tools = is_ag and AG_EXPLORE or CLAUDE_EXPLORE
    local edit_tools    = is_ag and AG_EDIT    or CLAUDE_EDIT
    local cmd_tools     = is_ag and AG_CMD     or CLAUDE_CMD
    local agent_tools   = is_ag and AG_AGENT   or CLAUDE_AGENT

    if err and err ~= "" then
        local primary = (tname and tname ~= "") and (tname .. ": failed") or "Tool failed"
        st.last_action = primary
        return {
            icon = "cross",
            color = "#ff6644",
            primary = primary,
            detail = M.truncate_text(err, max_chars),
            sound = nil,
        }
    end

    if explore_tools[tname] then
        st.reads = st.reads + 1
        local target = extract_target(targs, is_ag and A_PATH_KEYS or C_PATH_KEYS, true, is_ag)
        if target == "" then
            target = extract_target(targs, is_ag and A_RAW_KEYS or C_RAW_KEYS, false, is_ag)
        end
        push_recent_file(st.read_files, target)
        local fstr = format_file_list(st.read_files)
        local primary = (fstr ~= "") and string.format("Read %d: %s", st.reads, fstr)
                                      or string.format("Explored %d", st.reads)
        st.last_action = primary
        return {
            icon = "bolt",
            color = "#55ccff",
            primary = primary,
            detail = best_detail(st),
            sound = nil,
        }
    end

    if edit_tools[tname] then
        st.edits = st.edits + 1
        local target = extract_target(targs, is_ag and A_EDIT_KEYS or C_EDIT_KEYS, true, is_ag)
        push_recent_file(st.edit_files, target)
        local fstr = format_file_list(st.edit_files)
        local primary = (fstr ~= "") and string.format("Edit %d: %s", st.edits, fstr)
                                      or string.format("Edited %d", st.edits)
        st.last_action = primary
        return {
            icon = "bolt",
            color = "#ffb000",
            primary = primary,
            detail = best_detail(st),
            sound = nil,
        }
    end

    if cmd_tools[tname] then
        st.cmds = st.cmds + 1
        local cmd  = extract_arg_str(targs, is_ag and "CommandLine" or "command", is_ag)
        local desc = extract_arg_str(targs, is_ag and "toolSummary" or "description", is_ag)
        local shown = (cmd ~= "") and cmd or ((desc ~= "") and desc or tname)
        st.last_cmd = M.truncate_text(shown, max_chars)
        local primary = "Ran: " .. string.sub(shown, 1, 480)
        st.last_action = primary
        local detail
        if cmd ~= "" and desc ~= "" and string.lower(cmd) ~= string.lower(desc) then
            detail = desc
        else
            detail = best_detail(st)
        end
        return {
            icon = "play",
            color = "#44aaff",
            primary = primary,
            detail = detail,
            sound = nil,
        }
    end

    -- Checklist updates: TodoWrite (Claude) / update_steps (Antigravity)
    if (not is_ag and tname == "TodoWrite") or (is_ag and tname == "update_steps") then
        local list = type(targs) == "table" and targs[is_ag and "steps" or "todos"] or nil
        local active = nil
        if type(list) == "table" then
            for i = 1, #list do
                local item = list[i]
                if type(item) == "table" and as_string(item.status) == "in_progress" then
                    if is_ag then
                        active = as_string(item.title)
                    else
                        active = as_string(item.activeForm)
                        if not active or active == "" then active = as_string(item.content) end
                    end
                    if active and active ~= "" then break end
                end
            end
            if not active or active == "" then
                local done_val = is_ag and "done" or "completed"
                for i = #list, 1, -1 do
                    local item = list[i]
                    if type(item) == "table" and as_string(item.status) == done_val then
                        active = as_string(item[is_ag and "title" or "content"])
                        if active and active ~= "" then break end
                    end
                end
            end
        end
        if active and active ~= "" then
            st.current_step = M.truncate_text(active, max_chars)
            local primary = is_ag and active or st.current_step
            st.last_action = primary
            return {
                icon = "bolt",
                color = "#ffb000",
                primary = primary,
                detail = best_detail(st),
                sound = nil,
            }
        end
    end

    if agent_tools[tname] then
        local role = extract_arg_str(targs, is_ag and "Role" or "description", is_ag)
        if role == "" then
            role = extract_arg_str(targs, is_ag and "Description" or "subagent_type", is_ag)
        end
        local primary = "Agent: " .. string.sub((role ~= "") and role or tname, 1, 480)
        st.last_action = primary
        return {
            icon = "star",
            color = "#33ddff",
            primary = primary,
            detail = best_detail(st),
            sound = nil,
        }
    end

    local clean_name = tname or ""
    if not is_ag and clean_name ~= "" then
        local last_after = nil
        local from = 1
        while true do
            local p = string.find(clean_name, "__", from, true)
            if not p then break end
            last_after = p + 2
            from = p + 2
        end
        if last_after then
            clean_name = string.sub(clean_name, last_after)
        end
    end
    local primary = (clean_name ~= "") and ("Ran " .. clean_name) or "Working"
    st.last_action = primary
    return {
        icon = "bolt",
        color = "#ffb000",
        primary = primary,
        detail = best_detail(st),
        sound = nil,
    }
end

-- ---------------------------------------------------------------------------
-- Core event handler
-- ---------------------------------------------------------------------------

local function project_name_from_event(kind, event)
    local path = as_string(event.cwd)
    if (not path or path == "") and kind == "antigravity" and type(event.workspacePaths) == "table" then
        path = as_string(event.workspacePaths[1])
    end
    local base = extract_basename(path)
    if base ~= "" then return base end
    return string.upper(kind)
end

local function antigravity_tool_call(event)
    local call = event.toolCall
    if type(call) ~= "table" then return "", nil end
    local name = as_string(call.name) or ""
    local args = (type(call.args) == "table") and call.args or nil
    return name, args
end

local function build_antigravity_response(event)
    local name = as_string(event.hookEventName)
    if name == "Stop" then
        return '{"decision": "allow"}'
    end
    if name == "PreToolUse" then
        local tname = antigravity_tool_call(event)
        if tname == "ask_question" then
            return '{"decision": "allow"}'
        end
        return '{"decision": "ask"}'
    end
    return "{}"
end

local function extract_first_question(targs, max_chars, strip_xml)
    if type(targs) ~= "table" then return "" end
    local qs = targs.questions
    if type(qs) ~= "table" or #qs == 0 then return "" end
    local q0 = qs[1]
    if type(q0) ~= "table" then return "" end
    local qstr = as_string(q0.question)
    if qstr and qstr ~= "" then
        return M.clean_prose(qstr, max_chars, false, strip_xml)
    end
    return ""
end

local function parse_info_metrics(info_body)
    local w, h, small_h, prop_h = 72, 16, 5, 9
    if not info_body or info_body == "" then
        return w, h, small_h, prop_h
    end
    local info = hook_host.json_decode(info_body)
    if type(info) ~= "table" then
        return w, h, small_h, prop_h
    end
    local iw = as_int(info.width)
    local ih = as_int(info.height)
    if iw and iw > 0 then w = iw end
    if ih and ih > 0 then h = ih end

    local fonts = info.fonts
    if type(fonts) == "table" then
        if type(fonts.small) == "table" then
            local fh = as_int(fonts.small.height)
            if fh and fh > 0 then small_h = fh end
        end
        local pr = (type(fonts.prop) == "table") and fonts.prop or fonts.medium
        if type(pr) == "table" then
            local fh = as_int(pr.height)
            if fh and fh > 0 then prop_h = fh end
        end
    end
    return w, h, small_h, prop_h
end

function M.handle_event(stdin_json, opts)
    local is_ag = (opts and opts.kind == "antigravity")
    local resp = is_ag and "{}" or ""

    if not opts or type(stdin_json) ~= "string" or stdin_json == "" then
        return true, resp
    end

    local event = hook_host.json_decode(stdin_json)
    if type(event) ~= "table" then
        return true, resp
    end

    if is_ag then
        resp = build_antigravity_response(event)
    end

    if not opts.has_target then
        return true, resp
    end

    local ename = as_string(event[is_ag and "hookEventName" or "hook_event_name"])
    if not ename or ename == "" then
        return true, resp
    end

    local max_chars    = (opts.max_chars and opts.max_chars > 0) and opts.max_chars or DEFAULT_MAX_CHARS
    local scroll_speed = (opts.scroll_speed and opts.scroll_speed > 0) and opts.scroll_speed or DEFAULT_SCROLL_SPEED
    local now          = (opts.now_override and opts.now_override > 0.0) and opts.now_override or hook_host.wall_time()

    local project = project_name_from_event(opts.kind, event)
    local sid = as_string(event[is_ag and "conversationId" or "session_id"]) or ""
    local spath = state_file_path(opts.kind, sid, opts.state_dir)
    local st = state_load(spath, is_ag)

    local view = nil
    local counts_tag = ""
    local is_stop = false

    if not is_ag then
        -- Codex shares Claude's event envelope, but uses a different transcript format.
        if opts.kind == "codex" then
            event.transcript_path = nil
            if ename == "PermissionRequest" then
                ename = "Notification"
                event.message = "Approve " .. (as_string(event.tool_name) or "tool")
            elseif event.tool_name == "apply_patch" then
                local args = event.tool_input
                local patch = type(args) == "table" and args.patch or args
                event.tool_name = "Edit"
                event.tool_input = { file_path = (as_string(patch) or ""):match("%*%*%* %a+ File: ([^\r\n]+)") }
            elseif event.tool_name == "spawn_agent" then
                event.tool_name = "Agent"
            end
        end
        if ename == "SessionStart" then
            st = state_init_empty(false)
            state_save(spath, false, st)
            view = { icon = "star", color = "#44aaff", primary = "READY", detail = "", sound = nil }
        elseif ename == "UserPromptSubmit" then
            sync_transcript(false, event, st, max_chars)
            state_reset_turn(st, false, now)
            local prompt = M.clean_prose(as_string(event.prompt) or "", max_chars, false, false)
            if prompt ~= "" then st.last_user_input = prompt end
            state_save(spath, false, st)
            view = { icon = "clock", color = "#ffb000", primary = "Thinking...", detail = prompt, sound = nil }
        elseif ename == "PreToolUse" then
            if as_string(event.tool_name) == "AskUserQuestion" then
                local detail = extract_first_question(event.tool_input, max_chars, false)
                counts_tag = format_counts_header(st)
                view = { icon = "bell", color = "#ff8833", primary = "NEEDS YOU", detail = detail, sound = "chime" }
            end
        elseif ename == "PostToolUse" or ename == "PostToolUseFailure" then
            local tname = as_string(event.tool_name) or ""
            local targs = (type(event.tool_input) == "table") and event.tool_input or nil
            if not is_self_markee_tool(false, tname, targs) then
                sync_transcript(false, event, st, max_chars)
                if st.turn_start <= 0.0 then st.turn_start = now end
                local err = as_string(event.error) or ""
                if err == "" and ename == "PostToolUseFailure" then
                    err = "Tool failed"
                end
                view = record_tool_activity(false, tname, targs, err, st, max_chars)
                state_save(spath, false, st)
                counts_tag = format_counts_header(st)
            end
        elseif ename == "Notification" then
            local raw = as_string(event.message)
            if not raw or raw == "" then raw = as_string(event.title) end
            local detail = M.clean_prose(raw or "", max_chars, false, false)
            counts_tag = format_counts_header(st)
            view = { icon = "bell", color = "#ff8833", primary = "NEEDS YOU", detail = detail, sound = "chime" }
        elseif ename == "Stop" then
            sync_transcript(false, event, st, max_chars)
            local took = ""
            if st.turn_start > 0.0 then
                took = " " .. M.elapsed_text(now - st.turn_start, true)
            end
            counts_tag = format_counts_header(st)
            local summary = format_turn_summary(st)
            if summary == "" then
                local last_msg = as_string(event.last_assistant_message)
                if last_msg and last_msg ~= "" then
                    summary = M.clean_prose(last_msg, max_chars, false, false)
                end
            end
            if summary == "" and st.last_note ~= "" then
                summary = st.last_note
            end
            view = { icon = "check", color = "#22ee88", primary = "DONE" .. took, detail = summary, sound = "ding" }
            state_reset_turn(st, false, 0.0)
            state_save(spath, false, st)
            is_stop = true
        end
    else
        -- ---------- Antigravity event adapter ----------
        if ename == "SessionStart" then
            st = state_init_empty(true)
            state_save(spath, true, st)
            view = { icon = "star", color = "#44aaff", primary = "READY", detail = "", sound = nil }
        elseif ename == "PreInvocation" then
            local new_user_turn = sync_transcript(true, event, st, max_chars)
            local raw_in = as_string(event.lastUserInput)
            local clean_in = (raw_in and raw_in ~= "") and M.clean_prose(raw_in, max_chars, false, true) or ""
            if new_user_turn or st.turn_start <= 0.0 or
               (clean_in ~= "" and st.last_user_input ~= "" and clean_in ~= st.last_user_input) then
                state_reset_turn(st, true, now)
            end
            if clean_in ~= "" then st.last_user_input = clean_in end
            if st.turn_start <= 0.0 then st.turn_start = now end
            st.last_think_start = now
            state_save(spath, true, st)

            local elapsed = now - st.turn_start
            counts_tag = format_counts_header(st)
            local primary = (elapsed >= 2.0) and ("Thinking " .. M.elapsed_text(elapsed, false)) or "Thinking..."
            view = { icon = "clock", color = "#ffb000", primary = primary, detail = best_detail(st), sound = nil }
        elseif ename == "PreToolUse" then
            local tname, targs = antigravity_tool_call(event)
            if tname == "ask_question" then
                local detail = extract_first_question(targs, max_chars, true)
                counts_tag = format_counts_header(st)
                view = { icon = "bell", color = "#ff8833", primary = "NEEDS YOU", detail = detail, sound = "chime" }
            end
        elseif ename == "PostToolUse" then
            local tname, targs = antigravity_tool_call(event)
            if not is_self_markee_tool(true, tname, targs) then
                sync_transcript(true, event, st, max_chars)
                if st.turn_start <= 0.0 then st.turn_start = now end
                local err = as_string(event.error) or ""
                view = record_tool_activity(true, tname, targs, err, st, max_chars)
                state_save(spath, true, st)
                counts_tag = format_counts_header(st)
            end
        elseif ename == "PostInvocation" then
            sync_transcript(true, event, st, max_chars)
            local think_dur = (st.last_think_start > 0.0) and (now - st.last_think_start) or 0.0
            counts_tag = format_counts_header(st)

            local has_unshown_note    = (st.last_note_seq > st.shown_note_seq) and st.last_note ~= ""
            local has_unshown_thought = (st.last_thought_seq > st.shown_thought_seq) and st.last_thought ~= ""

            if has_unshown_note then
                local primary
                if st.last_action ~= "" then
                    primary = st.last_action
                elseif think_dur >= 2.0 then
                    primary = "Thought " .. M.elapsed_text(think_dur, false)
                else
                    primary = "Working"
                end
                view = { icon = "bolt", color = "#ffb000", primary = primary, detail = st.last_note, sound = nil }
                st.shown_note_seq = st.last_note_seq
                if st.last_thought_seq > st.shown_thought_seq then
                    st.shown_thought_seq = st.last_thought_seq
                end
                state_save(spath, true, st)
            elseif has_unshown_thought then
                local primary
                if st.last_action ~= "" then
                    primary = st.last_action
                elseif think_dur >= 2.0 then
                    primary = "Thought " .. M.elapsed_text(think_dur, false)
                else
                    primary = "Thought"
                end
                view = { icon = "clock", color = "#ffb000", primary = primary, detail = st.last_thought, sound = nil }
                st.shown_thought_seq = st.last_thought_seq
                state_save(spath, true, st)
            else
                state_save(spath, true, st)
            end
        elseif ename == "Stop" then
            sync_transcript(true, event, st, max_chars)
            local took = ""
            if st.turn_start > 0.0 then
                took = " " .. M.elapsed_text(now - st.turn_start, true)
            end
            counts_tag = format_counts_header(st)
            local summary = format_turn_summary(st)
            if summary == "" and st.last_note ~= "" then
                summary = st.last_note
            end
            local reason = as_string(event.terminationReason)
            local err = as_string(event.error)
            if reason == "ERROR" or (err and err ~= "") then
                view = { icon = "cross", color = "#ff4455", primary = "ERROR",
                         detail = (err and err ~= "") and err or summary, sound = "bell" }
            elseif reason == "USER_CANCELED" then
                view = { icon = "pause", color = "#8899aa", primary = "CANCELED" .. took,
                         detail = summary, sound = nil }
            else
                view = { icon = "check", color = "#22ee88", primary = "DONE" .. took,
                         detail = summary, sound = "ding" }
            end
            state_reset_turn(st, true, 0.0)
            state_save(spath, true, st)
            is_stop = true
        end
    end

    if not view then
        return true, resp
    end

    local info_body = hook_host.get_info()
    if not info_body then
        return false, resp
    end

    local w, h, small_h, prop_h = parse_info_metrics(info_body)

    if is_ag then
        local three_line_min = 1 + small_h + 1 + prop_h + 1 + prop_h
        local has_three_lines = (h >= three_line_min)

        if (ename == "PostToolUse" or ename == "PreInvocation") and has_three_lines and view.detail ~= "" then
            local dirty = false
            if view.detail == st.last_note and st.last_note_seq > st.shown_note_seq then
                st.shown_note_seq = st.last_note_seq
                if st.last_thought_seq > st.shown_thought_seq then
                    st.shown_thought_seq = st.last_thought_seq
                end
                dirty = true
            elseif view.detail == st.last_thought and st.last_thought_seq > st.shown_thought_seq then
                st.shown_thought_seq = st.last_thought_seq
                dirty = true
            end
            if dirty then
                state_save(spath, true, st)
            end
        end

        if ename == "PostInvocation" and not has_three_lines and view.detail ~= "" then
            view.primary = view.detail
            view.detail = ""
        end
    end

    local ops_json = M.build_screen_json(
        project, opts.label or "", counts_tag,
        view.icon, view.color, view.primary, view.detail,
        w, h, small_h, prop_h, scroll_speed, max_chars
    )

    local draw_path = "/draw"
    if is_stop and opts.clear_after and opts.clear_after > 0.0 then
        local clamped = opts.clear_after > 86400.0 and 86400.0 or opts.clear_after
        draw_path = string.format("/draw?clear_after=%.6g", clamped)
    end

    local ok = hook_host.post(draw_path, ops_json)
    if ok and view.sound and not opts.mute then
        hook_host.post("/alert/" .. view.sound, "{}")
    end
    return ok, resp
end

return M
