#ifndef MARKEE_INI_H
#define MARKEE_INI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "draw.h"
#include "renderer.h"

typedef struct {
    int width;
    int height;
    float zoom;
    MarkeePixelShape pixel_shape;
    bool mono_enabled;
    bool mono_accent;       /* macOS: follow NSColor.controlAccentColor (monochrome = accent) */
    MarkeeColor mono_color;
    char host[64];
    bool host_set;
    uint16_t port;
    char token[256];
    char label[64];
    bool advertise;
    char advertise_name[64];
    float override_dpi;
    bool always_on_top;
    bool borderless;
    bool has_position;
    bool center_x;
    bool center_y;
    bool from_right;
    bool from_bottom;
    int pos_x;
    int pos_y;
    MarkeeWindowCorner corner;
    MarkeeCaseTheme case_theme;
    double idle_dim_sec;
    uint8_t idle_brightness;
    bool wake_on_draw;
    bool start_demo;
    bool mute;
    bool headless;
    bool save_position;
    bool tray;              /* System tray / macOS menu bar icon; default true */
    bool dock_icon;         /* macOS: show Dock icon (false = menu-bar-only accessory app); default true */
    bool dock_icon_set;     /* True if dock_icon was explicitly specified in config.ini */
    bool live_dock_icon;    /* macOS: mirror live LED matrix onto the Dock icon; default true */
    bool all_spaces;        /* macOS: show window on all Spaces & over full-screen apps; default false */
    bool pin_to_desktop;    /* macOS: pin display to desktop level behind normal windows; default false */
    bool hide_from_capture; /* macOS: hide window from screen sharing and screenshots; default false */
    bool click_through;     /* macOS: pass mouse clicks through the display (hold Option to interact); default false */
    bool snap_to_edges;     /* macOS: snap borderless window to screen edges/corners after drag; default true */
    bool global_hotkeys;    /* macOS: register global shortcuts (Ctrl+Opt+M/G/Space/C); default false */
    uint8_t dark_mode_brightness; /* macOS: max brightness (1..100) in Dark Mode; 0 = disabled */
    MarkeeLayerShell layer_shell;  /* Wayland layer surface instead of a window; default off */
    char weather_city[96];  /* Built-in weather program: place to look up; default none */
    bool weather_fahrenheit;/* Built-in weather program: Fahrenheit instead of Celsius; default false */
    bool clock_24h;         /* Built-in LED clock: 24-hour time; default false (12-hour + PM dot) */
    bool has_sky_lat;       /* Built-in Sun & Moon: latitude was configured */
    bool has_sky_lon;       /* Built-in Sun & Moon: longitude was configured */
    double sky_lat;         /* Built-in Sun & Moon: latitude (-90..90) */
    double sky_lon;         /* Built-in Sun & Moon: longitude (-180..180) */
    char uptime_targets[256]; /* Built-in Uptime Monitor: comma-separated targets */
    char meeting_ics[256];    /* Built-in Next Meeting: .ics file path or URL */
    char git_repo[256];       /* Built-in Git Watcher / Carousel: local git repo path */
    char git_github[128];     /* Built-in Git Watcher: GitHub owner/repo for Actions */
    char pr_repo[128];        /* Built-in PR Watcher: GitHub owner/repo */
    char pr_number[32];       /* Built-in PR Watcher: PR number or branch */
    char log_path[256];       /* Built-in Log Watcher: log file path to follow */
    char log_match[128];      /* Built-in Log Watcher: Lua pattern to match */
} MarkeeConfig;

/* Parse a WxH matrix resolution string (each axis MARKEE_MIN_DIM..MARKEE_MAX_DIM). */
bool markee_parse_resolution(const char *s, int *out_w, int *out_h);

/* Populate cfg with compiled-in defaults. */
void markee_config_defaults(MarkeeConfig *cfg);

/* Resolve default config path: $XDG_CONFIG_HOME/markee/config.ini or ~/.config/markee/config.ini. */
bool markee_config_default_path(char *out, size_t out_size);

/* Parse INI key=value text into cfg (only keys present in text are modified).
 * Misconfigured properties are reset to their defaults and parsing continues for the rest of the text.
 * Returns false if any syntax/value error occurred and writes warnings into err_buf (if non-NULL). */
bool markee_config_parse_string(const char *text, MarkeeConfig *cfg,
                                char *err_buf, size_t err_size);

/* Load and parse an INI config file into cfg.
 * Returns true on success; on failure sets *out_not_found (if non-NULL) when file does not exist. */
bool markee_config_load_file(const char *path, MarkeeConfig *cfg,
                             bool *out_not_found, char *err_buf, size_t err_size);

/* Update or append `position = X,Y` in the given INI file, creating parent directories if needed
 * and preserving all other keys and comments. */
bool markee_config_save_position(const char *path, int pos_x, int pos_y);

/* Window state file for save_position: $XDG_STATE_HOME/markee/state.ini (falling back to
 * ~/.local/state/markee/state.ini), or state-<port>.ini for a non-default port so several
 * displays each remember their own place. Kept out of config.ini so markee never rewrites it. */
bool markee_state_default_path(uint16_t port, char *out, size_t out_size);

/* Read the absolute window position saved in a state file. False if none is saved. */
bool markee_state_load_position(const char *path, int *pos_x, int *pos_y);

/* Set `key = value` in the INI file, preserving comments and other keys. The first existing line
 * for key (or an alias) is replaced in place; otherwise it is added at the end of [section],
 * which is created if missing. value NULL removes the key. Keys in the NULL-terminated
 * remove_keys list are removed too. Refuses (returns false, reason in err_buf) an edit that
 * would make a valid file fail to parse. Writes atomically, keeping the file's mode (new: 0600). */
bool markee_config_set_key(const char *path, const char *section, const char *key,
                           const char *value, const char *const *remove_keys,
                           char *err_buf, size_t err_size);

#endif /* MARKEE_INI_H */
