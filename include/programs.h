#ifndef MARKEE_PROGRAMS_H
#define MARKEE_PROGRAMS_H

#include <stdbool.h>
#include <stddef.h>

#include "audio.h"
#include "display.h"

/* Built-in programs run directly by markee (Run menu, `markee run`, POST /run).
 * Except for MARKEE_PROG_DEMO (the built-in C startup animation), every built-in program runs
 * on Markee's embedded Lua 5.4 runtime. One runs at a time in the display's demo slot, so any
 * API write stops it and a transient notification pauses it. */
typedef enum {
    MARKEE_PROG_DEMO = 0,     /* built-in startup demo animation */
    MARKEE_PROG_CLOCK,        /* big seven-segment LED clock (examples/lua/clock.lua) */
    MARKEE_PROG_WEATHER,      /* Open-Meteo weather (examples/lua/weather.lua) */
    MARKEE_PROG_LIFE,         /* Conway's Game of Life (examples/lua/life.lua) */
    MARKEE_PROG_SHAPES,       /* Random colored shapes (examples/lua/shapes.lua) */
    MARKEE_PROG_PLASMA,       /* 24-bit RGB plasma animation (examples/lua/plasma.lua) */
    MARKEE_PROG_JUMP,         /* One-button runner game (examples/lua/jump.lua) */
    MARKEE_PROG_POMODORO,     /* Focus / Pomodoro timer (examples/lua/pomodoro.lua) */
    MARKEE_PROG_SKY,          /* Sunrise, sunset and moon phase (examples/lua/sky.lua) */
    MARKEE_PROG_SYSMON,       /* Live CPU/MEM/NET monitor (examples/lua/sysmon.lua) */
    MARKEE_PROG_CAROUSEL,     /* Rotating status carousel (examples/lua/carousel.lua) */
    MARKEE_PROG_NOW_PLAYING,  /* Media player + transport controls (examples/lua/now_playing.lua) */
    MARKEE_PROG_UPTIME,       /* HTTP/TCP uptime monitor (examples/lua/uptime.lua) */
    MARKEE_PROG_NEXT_MEETING, /* Next meeting from .ics calendar (examples/lua/next_meeting.lua) */
    MARKEE_PROG_GIT_WATCH,    /* Local git & GitHub Actions watcher (examples/lua/git_watch.lua) */
    MARKEE_PROG_PR_WATCH,     /* GitHub PR & CI watcher via gh (examples/lua/pr_watch.lua) */
    MARKEE_PROG_LOG_WATCH,    /* Log file pattern watcher (examples/lua/log_watch.lua) */
    MARKEE_PROG_COUNT
} MarkeeProgram;

/* Sentinel program id stored on display while a user Lua script file is running. */
#define MARKEE_PROG_SCRIPT MARKEE_PROG_COUNT

typedef struct {
    char weather_city[96];   /* empty: the weather program asks for a city */
    bool weather_fahrenheit;
    bool clock_24h;
    bool has_sky_coords;     /* true when sky_lat/sky_lon are configured */
    double sky_lat;          /* -90..90 */
    double sky_lon;          /* -180..180 */
    char uptime_targets[256];/* comma-separated URL or host:port targets */
    char meeting_ics[256];   /* .ics file path or URL */
    char git_repo[256];      /* local git repo path */
    char git_github[128];    /* GitHub owner/repo */
    char pr_repo[128];       /* GitHub owner/repo for PR watcher */
    char pr_number[32];      /* PR number or branch */
    char log_path[256];      /* log file path to follow */
    char log_match[128];     /* Lua pattern for log watcher */
} MarkeeProgramOptions;

typedef struct {
    char name[64];           /* script stem without .lua, e.g. "ticker" */
    char title[96];          /* display title from "-- title:" comment or prettified stem */
    char path[512];          /* absolute path to the .lua file */
} MarkeeUserScript;

const char *programs_name(int program);   /* "demo", "clock", ...; NULL if out of range */
const char *programs_title(int program);  /* menu title, e.g. "LED Clock" */
int programs_parse(const char *name);     /* built-in program id, or -1 if unknown */

/* Attach optional audio engine so Lua applets can trigger sounds and melodies. */
void programs_set_audio(MarkeeAudio *audio);

/* Options used when a run does not pass its own (from config.ini). */
void programs_set_defaults(const MarkeeProgramOptions *opts);
void programs_get_defaults(MarkeeProgramOptions *out);

/* Resolve the user Lua scripts directory ($XDG_CONFIG_HOME/markee/scripts or
 * ~/.config/markee/scripts). Returns false if HOME is unset or out is too small. */
bool programs_user_scripts_dir(char *out, size_t out_size);

/* List valid *.lua files in the user scripts directory, sorted by name.
 * Returns number of scripts written to out (at most max_out). */
size_t programs_list_user_scripts(MarkeeUserScript *out, size_t max_out);

/* Start a built-in program on disp, replacing whatever is shown. opts NULL uses the defaults.
 * Thread-safe; returns false for an unknown program. */
bool programs_run(MarkeeDisplay *disp, int program, const MarkeeProgramOptions *opts);

/* Run a Lua script file from disk (used by Run Script..., drag-and-drop, user scripts menu).
 * Thread-safe; on failure writes a short message into err_buf (if non-NULL). */
bool programs_run_file(MarkeeDisplay *disp, const char *path, const MarkeeProgramOptions *opts,
                       char *err_buf, size_t err_size);

/* Run either a built-in program by name OR a user script stem from ~/.config/markee/scripts/.
 * Rejects path separators and traversal; safe for HTTP /run?app=<name>. */
bool programs_run_name(MarkeeDisplay *disp, const char *name, const MarkeeProgramOptions *opts,
                       char *err_buf, size_t err_size);

/* Write the name of the currently running built-in program or user script into out.
 * Returns false if no program or script is active. */
bool programs_get_running_name(MarkeeDisplay *disp, char *out, size_t out_size);

/* Write the active user script's full path into out (only when MARKEE_PROG_SCRIPT is running). */
bool programs_get_running_path(MarkeeDisplay *disp, char *out, size_t out_size);

/* Stop background Lua worker and free its resources. Call before display_destroy(). */
/* Wakes applets sleeping on the fake clock after POST /debug/tick. */
void programs_notify_tick(void);

void programs_shutdown(void);

#endif /* MARKEE_PROGRAMS_H */
