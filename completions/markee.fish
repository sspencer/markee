# fish completion for markee

set -l __markee_subcommands say notify gif timer clock alert draw clear demo run info discover claude-hook claude-hooks codex-hook codex-hooks antigravity-hook antigravity-hooks
set -l __markee_positions nw n ne w c e sw s se center top-left top top-right left right bottom-left bottom bottom-right
set -l __markee_colors white warmwhite red green blue cyan magenta yellow amber orange purple pink black
set -l __markee_cases white charcoal orange retro auto
set -l __markee_sounds ding chime bell glass hero ping pop purr tink
set -l __markee_fonts 4x6 5x7 6x8 8x8 prop
set -l __markee_fits crop contain stretch
set -l __markee_transitions fade dip slide-left slide-right slide-up slide-down wipe wipe-left wipe-up wipe-down split center-out blinds dissolve
set -l __markee_formats 24h 24hm 12h 12hm

# Disable default file completions except where explicitly enabled
complete -c markee -f

# Top-level subcommands
complete -c markee -n "__fish_use_subcommand" -a say -d "Display text on a running markee server"
complete -c markee -n "__fish_use_subcommand" -a notify -d "Show a transient notification banner with TTL"
complete -c markee -n "__fish_use_subcommand" -a gif -d "Play an animated GIF on a running markee server"
complete -c markee -n "__fish_use_subcommand" -a timer -d "Start a live countdown timer widget"
complete -c markee -n "__fish_use_subcommand" -a clock -d "Display the built-in digital clock widget"
complete -c markee -n "__fish_use_subcommand" -a alert -d "Play a synthesized alert sound"
complete -c markee -n "__fish_use_subcommand" -a draw -d "Send a raw /draw JSON op list"
complete -c markee -n "__fish_use_subcommand" -a clear -d "Clear the LED matrix to black"
complete -c markee -n "__fish_use_subcommand" -a demo -d "Start or stop the built-in demo animation"
complete -c markee -n "__fish_use_subcommand" -a run -d "Run a built-in Lua applet or user script"
complete -c markee -n "__fish_use_subcommand" -a info -d "Show server status and capabilities JSON"
complete -c markee -n "__fish_use_subcommand" -a discover -d "Find mDNS/Bonjour markee displays on LAN"
complete -c markee -n "__fish_use_subcommand" -a claude-hook -d "Built-in Claude Code lifecycle hook (stdin JSON)"
complete -c markee -n "__fish_use_subcommand" -a codex-hook -d "Built-in OpenAI Codex lifecycle hook (stdin JSON)"
complete -c markee -n "__fish_use_subcommand" -a antigravity-hook -d "Built-in Google Antigravity lifecycle hook (stdin JSON)"

# Server flags (when no client subcommand is active)
set -l __markee_no_sub "not __fish_seen_subcommand_from $__markee_subcommands"
complete -c markee -n "$__markee_no_sub" -s r -l resolution -x -a "72x16 128x32 64x32 64x64 32x8" -d "LED matrix resolution WxH"
complete -c markee -n "$__markee_no_sub" -s z -l zoom -x -a "0.5 0.75 1.0 1.25 1.5 2.0" -d "Window zoom multiplier"
complete -c markee -n "$__markee_no_sub" -l square -d "Render LEDs as squares"
complete -c markee -n "$__markee_no_sub" -l circle -d "Render LEDs as circles"
complete -c markee -n "$__markee_no_sub" -s s -l shape -x -a "square circle smd bulb lcd vfd incandescent plasma crt flipdot" -d "Pixel shape"
complete -c markee -n "$__markee_no_sub" -s m -l monochrome -l mono -x -a "$__markee_colors" -d "Monochrome phosphor tint color"
complete -c markee -n "$__markee_no_sub" -s H -l host -x -d "Bind address (default 127.0.0.1)"
complete -c markee -n "$__markee_no_sub" -s p -l port -x -d "TCP listen port (default 7433)"
complete -c markee -n "$__markee_no_sub" -l token -x -d "Require Bearer auth token"
complete -c markee -n "$__markee_no_sub" -l label -x -d "Preferred machine/sender label"
complete -c markee -n "$__markee_no_sub" -l no-label -d "Ignore label from env or config.ini"
complete -c markee -n "$__markee_no_sub" -l advertise -l bonjour -l mdns -d "Broadcast on LAN via mDNS/Bonjour"
complete -c markee -n "$__markee_no_sub" -l advertise-name -l bonjour-name -x -d "Custom mDNS/Bonjour display name"
complete -c markee -n "$__markee_no_sub" -l no-advertise -l no-bonjour -d "Disable mDNS/Bonjour broadcast"
complete -c markee -n "$__markee_no_sub" -l dpi -x -d "Override monitor logical DPI"
complete -c markee -n "$__markee_no_sub" -l always-on-top -l topmost -d "Keep window above other windows"
complete -c markee -n "$__markee_no_sub" -l no-always-on-top -d "Disable always-on-top"
complete -c markee -n "$__markee_no_sub" -l all-spaces -d "macOS: show on all Spaces and over full-screen apps"
complete -c markee -n "$__markee_no_sub" -l no-all-spaces -d "macOS: stay on the current Space"
complete -c markee -n "$__markee_no_sub" -l pin-to-desktop -d "macOS: pin to desktop level behind normal windows"
complete -c markee -n "$__markee_no_sub" -l no-pin-to-desktop -d "macOS: do not pin to desktop"
complete -c markee -n "$__markee_no_sub" -l hide-from-capture -d "macOS: hide from screen sharing and screenshots"
complete -c markee -n "$__markee_no_sub" -l no-hide-from-capture -d "macOS: allow screen sharing and screenshots"
complete -c markee -n "$__markee_no_sub" -l click-through -d "macOS: click-through ghost mode (hold Option to interact)"
complete -c markee -n "$__markee_no_sub" -l no-click-through -d "macOS: disable click-through mode"
complete -c markee -n "$__markee_no_sub" -l snap-to-edges -d "macOS: magnetically snap borderless window to screen edges"
complete -c markee -n "$__markee_no_sub" -l no-snap-to-edges -d "macOS: disable screen-edge snapping"
complete -c markee -n "$__markee_no_sub" -l dark-mode-brightness -x -d "macOS: max LED brightness in Dark Mode (0=off)"
complete -c markee -n "$__markee_no_sub" -l global-hotkeys -d "macOS: enable global shortcuts (Ctrl+Opt+M/G/Space/C)"
complete -c markee -n "$__markee_no_sub" -l no-global-hotkeys -d "macOS: disable global shortcuts"
complete -c markee -n "$__markee_no_sub" -l borderless -l frameless -d "Floating borderless widget mode"
complete -c markee -n "$__markee_no_sub" -l no-borderless -d "Disable borderless mode"
complete -c markee -n "$__markee_no_sub" -l position -l pos -x -a "$__markee_positions" -d "Window placement (compass, anchor, or X,Y)"
complete -c markee -n "$__markee_no_sub" -l corner -x -a "$__markee_positions" -d "Named window anchor"
complete -c markee -n "$__markee_no_sub" -l case -x -a "$__markee_cases" -d "Enclosure color theme"
complete -c markee -n "$__markee_no_sub" -l idle-dim -x -d "Dim brightness after N idle seconds"
complete -c markee -n "$__markee_no_sub" -l idle-brightness -x -d "Dimmed brightness level (0..100)"
complete -c markee -n "$__markee_no_sub" -l wake-on-draw -d "Reset screensaver/idle timer on draw events"
complete -c markee -n "$__markee_no_sub" -l no-wake-on-draw -d "Do not reset screensaver/idle timer on draw events"
complete -c markee -n "$__markee_no_sub" -l demo -d "Start with built-in demo animation"
complete -c markee -n "$__markee_no_sub" -l blank -d "Start with blank display"
complete -c markee -n "$__markee_no_sub" -l mute -l no-audio -d "Disable alert sound playback"
complete -c markee -n "$__markee_no_sub" -l headless -d "Run API server without GUI window"
complete -c markee -n "$__markee_no_sub" -l fake-time -d "Freeze the clock; advance via POST /debug/tick"
complete -c markee -n "$__markee_no_sub" -l log-debug -d "Log HTTP, IPC, app-queue and Lua traces to stderr"
complete -c markee -n "$__markee_no_sub" -l layer-shell -d "Show as a Wayland layer surface (=background|bottom|top|overlay)"
complete -c markee -n "$__markee_no_sub" -l no-layer-shell -d "Use a normal window"
complete -c markee -n "$__markee_no_sub" -l tray -d "Show tray / macOS menu bar icon"
complete -c markee -n "$__markee_no_sub" -l no-tray -d "Hide tray / macOS menu bar icon"
complete -c markee -n "$__markee_no_sub" -l dock -d "macOS: show Dock icon"
complete -c markee -n "$__markee_no_sub" -l no-dock -d "macOS: hide Dock icon (menu-bar-only mode)"
complete -c markee -n "$__markee_no_sub" -l live-dock-icon -d "macOS: show live LED preview in Dock icon"
complete -c markee -n "$__markee_no_sub" -l no-live-dock-icon -d "macOS: use static app icon in Dock"
complete -c markee -n "$__markee_no_sub" -l config -r -F -d "Load INI configuration file"
complete -c markee -n "$__markee_no_sub" -l no-config -d "Skip default config file"
complete -c markee -n "$__markee_no_sub" -l save-position -d "Remember window position on exit (state.ini)"
complete -c markee -n "$__markee_no_sub" -s h -l help -d "Show usage and exit"

# Shared client subcommand connection flags
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -s H -l host -x -d "Server host"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -s p -l port -x -d "Server TCP port"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -l token -x -d "Bearer auth token"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -l label -x -d "Preferred machine/sender label"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -l no-label -d "Ignore label from env or config.ini"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -l discover -d "Auto-discover LAN display via mDNS/Bonjour"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -l timeout -x -d "mDNS discovery timeout (ms)"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -l config -r -F -d "Read host/port/token from INI file"
complete -c markee -n "__fish_seen_subcommand_from $__markee_subcommands" -l no-config -d "Ignore config.ini"

# say
complete -c markee -n "__fish_seen_subcommand_from say" -s c -l color -x -a "$__markee_colors" -d "Text color"
complete -c markee -n "__fish_seen_subcommand_from say" -l bg -x -a "$__markee_colors" -d "Background color"
complete -c markee -n "__fish_seen_subcommand_from say" -l font -x -a "$__markee_fonts" -d "Bitmap font"
complete -c markee -n "__fish_seen_subcommand_from say" -l scroll -d "Scroll text horizontally"
complete -c markee -n "__fish_seen_subcommand_from say" -l speed -x -d "Scroll speed (px/s)"
complete -c markee -n "__fish_seen_subcommand_from say" -l transition -x -a "$__markee_transitions" -d "Transition effect"
complete -c markee -n "__fish_seen_subcommand_from say" -l transition-ms -x -a "250 500 800 1000 2000" -d "Transition duration (50..5000 ms)"
complete -c markee -n "__fish_seen_subcommand_from say" -l sound -x -a "$__markee_sounds" -d "Alert sound"
complete -c markee -n "__fish_seen_subcommand_from say" -l ding -d "Play ding sound"
complete -c markee -n "__fish_seen_subcommand_from say" -l chime -d "Play chime sound"
complete -c markee -n "__fish_seen_subcommand_from say" -l bell -d "Play bell sound"
complete -c markee -n "__fish_seen_subcommand_from say" -l volume -x -d "Alert volume (0..100)"

# notify
complete -c markee -n "__fish_seen_subcommand_from notify" -l ttl -x -d "Duration in seconds"
complete -c markee -n "__fish_seen_subcommand_from notify" -s c -l color -x -a "$__markee_colors" -d "Text color"
complete -c markee -n "__fish_seen_subcommand_from notify" -l bg -x -a "$__markee_colors" -d "Background color"
complete -c markee -n "__fish_seen_subcommand_from notify" -l border -x -a "$__markee_colors" -d "Border color"
complete -c markee -n "__fish_seen_subcommand_from notify" -l font -x -a "$__markee_fonts" -d "Bitmap font"
complete -c markee -n "__fish_seen_subcommand_from notify" -l sound -x -a "$__markee_sounds" -d "Alert sound"
complete -c markee -n "__fish_seen_subcommand_from notify" -l ding -d "Play ding sound"
complete -c markee -n "__fish_seen_subcommand_from notify" -l chime -d "Play chime sound"
complete -c markee -n "__fish_seen_subcommand_from notify" -l bell -d "Play bell sound"

# gif (allow file completion)
complete -c markee -n "__fish_seen_subcommand_from gif" -F
complete -c markee -n "__fish_seen_subcommand_from gif" -l fill -x -a "$__markee_colors" -d "Transparent background fill color"
complete -c markee -n "__fish_seen_subcommand_from gif" -l fit -x -a "$__markee_fits" -d "Scaling mode"
complete -c markee -n "__fish_seen_subcommand_from gif" -l speed -x -d "Playback speed multiplier"
complete -c markee -n "__fish_seen_subcommand_from gif" -l loop -x -d "Loop count (0 = infinite)"

# timer
complete -c markee -n "__fish_seen_subcommand_from timer" -a "30s 1m 5m 10m 15m 25m 1h" -d "Countdown duration"
complete -c markee -n "__fish_seen_subcommand_from timer" -s c -l color -x -a "$__markee_colors" -d "Timer color"
complete -c markee -n "__fish_seen_subcommand_from timer" -l bg -x -a "$__markee_colors" -d "Background color"
complete -c markee -n "__fish_seen_subcommand_from timer" -l font -x -a "$__markee_fonts" -d "Bitmap font"
complete -c markee -n "__fish_seen_subcommand_from timer" -l no-bar -d "Hide bottom progress bar"
complete -c markee -n "__fish_seen_subcommand_from timer" -l sound -x -a "$__markee_sounds" -d "Completion alert sound"
complete -c markee -n "__fish_seen_subcommand_from timer" -l ding -d "Play ding on finish"
complete -c markee -n "__fish_seen_subcommand_from timer" -l chime -d "Play chime on finish"
complete -c markee -n "__fish_seen_subcommand_from timer" -l bell -d "Play bell on finish"

# clock
complete -c markee -n "__fish_seen_subcommand_from clock" -s c -l color -x -a "$__markee_colors" -d "Clock color"
complete -c markee -n "__fish_seen_subcommand_from clock" -l bg -x -a "$__markee_colors" -d "Background color"
complete -c markee -n "__fish_seen_subcommand_from clock" -l font -x -a "$__markee_fonts" -d "Bitmap font"
complete -c markee -n "__fish_seen_subcommand_from clock" -l format -x -a "$__markee_formats" -d "Clock format"

# alert
complete -c markee -n "__fish_seen_subcommand_from alert" -a "$__markee_sounds" -d "Built-in alert sound"
complete -c markee -n "__fish_seen_subcommand_from alert" -l volume -x -d "Volume (0..100)"
complete -c markee -n "__fish_seen_subcommand_from alert" -l ding -d "Play ding sound"
complete -c markee -n "__fish_seen_subcommand_from alert" -l chime -d "Play chime sound"
complete -c markee -n "__fish_seen_subcommand_from alert" -l bell -d "Play bell sound"

# draw (ops JSON file, - for stdin, or inline JSON)
complete -c markee -n "__fish_seen_subcommand_from draw" -F
complete -c markee -n "__fish_seen_subcommand_from draw" -l transition -x -a "$__markee_transitions" -d "Transition effect"
complete -c markee -n "__fish_seen_subcommand_from draw" -l transition-ms -x -a "250 500 800 1000 2000" -d "Transition duration (50..5000 ms)"

# demo
complete -c markee -n "__fish_seen_subcommand_from demo" -a "on off" -d "Demo state"

# run
complete -c markee -n "__fish_seen_subcommand_from run" -a "demo clock weather life shapes plasma jump pomodoro sky sysmon carousel now_playing uptime next_meeting git_watch pr_watch log_watch" -d "Built-in program"
complete -c markee -n "__fish_seen_subcommand_from run" -l city -x -d "City for the weather program"
complete -c markee -n "__fish_seen_subcommand_from run" -l units -x -a "c f" -d "Temperature units"
complete -c markee -n "__fish_seen_subcommand_from run" -l 24h -d "24-hour LED clock"
complete -c markee -n "__fish_seen_subcommand_from run" -l 12h -d "12-hour LED clock"
complete -c markee -n "__fish_seen_subcommand_from run" -l lat -x -d "Latitude for Sun & Moon (-90..90)"
complete -c markee -n "__fish_seen_subcommand_from run" -l lon -x -d "Longitude for Sun & Moon (-180..180)"
complete -c markee -n "__fish_seen_subcommand_from run" -l targets -x -d "Targets for uptime monitor"
complete -c markee -n "__fish_seen_subcommand_from run" -l ics -x -d "iCalendar file or URL for next_meeting"
complete -c markee -n "__fish_seen_subcommand_from run" -l repo -x -d "Repo path or owner/name"
complete -c markee -n "__fish_seen_subcommand_from run" -l github -x -d "GitHub owner/repo for Actions"
complete -c markee -n "__fish_seen_subcommand_from run" -l pr -x -d "PR number or branch for pr_watch"
complete -c markee -n "__fish_seen_subcommand_from run" -l path -r -d "Log file path for log_watch"
complete -c markee -n "__fish_seen_subcommand_from run" -l match -x -d "Lua pattern for log_watch"

# discover
complete -c markee -n "__fish_seen_subcommand_from discover" -l json -d "Output discovered displays as JSON"

# claude-hook / antigravity-hook
complete -c markee -n "__fish_seen_subcommand_from claude-hook claude-hooks codex-hook codex-hooks antigravity-hook antigravity-hooks" -l url -x -d "Full markee base URL"
complete -c markee -n "__fish_seen_subcommand_from claude-hook claude-hooks codex-hook codex-hooks antigravity-hook antigravity-hooks" -l mute -d "Disable alert sounds"
complete -c markee -n "__fish_seen_subcommand_from claude-hook claude-hooks codex-hook codex-hooks antigravity-hook antigravity-hooks" -l speed -x -d "Single-pass scroll speed (px/s)"
complete -c markee -n "__fish_seen_subcommand_from claude-hook claude-hooks codex-hook codex-hooks antigravity-hook antigravity-hooks" -l max-chars -x -d "Maximum characters per status line"
complete -c markee -n "__fish_seen_subcommand_from claude-hook claude-hooks codex-hook codex-hooks antigravity-hook antigravity-hooks" -l clear-after -x -d "Auto-clear Stop screen after N seconds (0 disables)"
complete -c markee -n "__fish_seen_subcommand_from claude-hook claude-hooks codex-hook codex-hooks antigravity-hook antigravity-hooks" -s h -l help -d "Show hook help and exit"
