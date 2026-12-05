#ifndef MARKEE_MACOS_UI_H
#define MARKEE_MACOS_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "audio.h"
#include "commands.h"
#include "display.h"

typedef struct {
    void *user;
    /* Run a menu command; false means it failed (the menu shows an alert for Save as Default). */
    bool (*run)(MarkeeCommand cmd, int arg, void *user);
    void (*state)(MarkeeAppState *out, void *user);
    /* Called after the Settings window writes `key` (its canonical config.ini name). */
    void (*setting_changed)(const char *key, void *user);
    /* Called on the main thread when macOS opens a markee:// URL. */
    void (*open_url)(const char *url, void *user);
    /* Called on the main thread for trackpad pinch-to-zoom gestures. */
    float (*get_zoom)(void *user);
    void (*set_zoom)(float zoom, void *user);
    /* Called on the main thread when macOS system accent color changes. */
    void (*accent_changed)(uint8_t r, uint8_t g, uint8_t b, void *user);
    MarkeeDisplay *display;   /* Thread-safe display state for clipboard, drag-and-drop, and save panels */
    MarkeeAudio *audio;       /* Audio engine for macOS NSSound system sounds and screen-lock mute */
    void *window_handle;      /* Underlying NSWindow* from mk_win_get_native_handle() */
    const char *config_path;  /* "" or NULL: no Settings window, no Save as Default (--no-config) */
    const char *host;
    uint16_t port;
    const char *token;        /* NULL or "" when the API is open */
    bool borderless;
    bool show_tray;           /* Show NSStatusItem icon in the macOS menu bar */
    bool show_dock;           /* Show Dock icon (false = accessory/menu-bar-only app) */
    bool dock_explicit;       /* True if dock_icon was explicitly set by CLI or config.ini */
    bool always_on_top;
    bool all_spaces;          /* Join all Mission Control Spaces & float over full-screen apps */
    bool pin_to_desktop;      /* Pin display behind normal windows at desktop level */
    bool hide_from_capture;   /* Set NSWindowSharingNone to hide from screen sharing/screenshots */
    bool click_through;       /* Set ignoresMouseEvents (temporarily lifted while holding Option) */
    bool global_hotkeys;      /* Register Carbon global hotkeys (Ctrl+Opt+M/G/Space/C) */
    bool live_dock_icon;      /* Mirror live LED matrix onto NSApp.dockTile */
} MarkeeMacUI;

/* Register the markee:// Apple Event handler before InitWindow so cold-launch URLs are queued
 * and delivered once macos_ui_install() runs. */
void macos_ui_register_url_handler(void);

/* When launched from Finder inside Markee.app (cwd "/"), switch cwd to ~/Desktop (or $HOME)
 * so relative writes work without needing a shell launcher wrapper. */
void macos_ui_prepare_app_cwd(void);

/* Install macOS native UI: Edit/View/Controls/Help menus, Settings…, NSStatusItem menu bar icon,
 * Dock menu, drag-and-drop & clipboard integration, and NSWindow Spaces/level behavior.
 * Call once after the display window exists. ui must outlive the window. */
void macos_ui_install(const MarkeeMacUI *ui);

/* Clean up NSStatusItem and native UI observers before exit. */
void macos_ui_shutdown(void);

/* True when running from Markee.app (not from a bare terminal binary):
 * then Cmd-Q quits and the bare Q / Esc shortcuts are off, as Mac users expect. */
bool macos_ui_is_native_app(void);

/* Apply macOS NSWindow level and NSWindowCollectionBehavior (always-on-top, all Spaces, desktop pin). */
void macos_ui_apply_window_behavior(bool always_on_top, bool all_spaces, bool pin_to_desktop, bool borderless);

/* Apply runtime Dock icon (NSApp.activationPolicy) and menu bar NSStatusItem visibility.
 * Ensures at least one of Dock or menu bar stays visible. */
void macos_ui_apply_app_mode(bool show_dock, bool show_tray);

/* Update the menu bar status icon appearance (e.g. recording indicator). */
void macos_ui_update_status_item(bool recording);

/* Pop up a native context menu at the current mouse cursor (for bezel right-click / Ctrl-click). */
void macos_ui_show_context_menu(void);

/* Copy the current display frame as PNG + TIFF to the system pasteboard. */
bool macos_ui_copy_frame(void);

/* Paste a file URL, GIF, image, draw JSON, markee:// URL, or text from the system pasteboard. */
bool macos_ui_paste_clipboard(void);

/* Load a dropped/opened image (.gif, .png, .jpg, .heic, ...), .json draw ops, or text file onto the display. */
bool macos_ui_open_file(const char *path);

/* Capture the current frame as PNG and present a native NSSavePanel. */
bool macos_ui_save_snapshot_panel(void);

/* Present a native NSSavePanel to save an encoded animated GIF buffer. */
bool macos_ui_save_gif_panel(const uint8_t *gif_data, size_t gif_len);

/* Query current macOS Dark Mode state and system accent color (sRGB). */
bool macos_ui_is_dark_mode(void);
void macos_ui_get_accent_color(uint8_t *r, uint8_t *g, uint8_t *b);

/* Trigger a subtle Force Touch trackpad haptic tap (e.g. bezel click). */
void macos_ui_haptic_tap(void);

/* Apply screen-sharing privacy (NSWindowSharingNone) and click-through ghost mode (with Option bypass). */
void macos_ui_apply_privacy_and_input(bool hide_from_capture, bool click_through);

/* Register or unregister macOS Carbon global hotkeys (Ctrl+Opt+M/G/Space/C). */
void macos_ui_set_global_hotkeys(bool enabled);

/* Show or hide the main display window (for global hotkey & menu bar toggle). */
void macos_ui_toggle_display_visibility(void);

/* True when the display window is completely occluded or the Mac screen is locked (skip 60 Hz redraws). */
bool macos_ui_is_power_saving(void);

/* Snap the borderless enclosure to nearby screen edges/corners respecting menu bar & Dock visibleFrame. */
void macos_ui_snap_to_edges(float body_x, float body_y, float body_w, float body_h);

/* Play a named macOS system alert sound (e.g. "Glass", "Ping") via NSSound. */
void macos_ui_play_system_sound(const char *name, uint8_t volume, void *user);

/* Enable or disable live LED matrix rendering on NSApp.dockTile. */
void macos_ui_set_live_dock_icon(bool enabled);

/* Per-frame lightweight sync for VoiceOver accessibility notifications and throttled live Dock tile updates. */
void macos_ui_sync_frame(const uint8_t *rgb, int w, int h, uint8_t brightness,
                         bool recording, double now_sec);

/* Direct Cocoa view/delegate callbacks invoked by backend_macos.m (no ObjC runtime swizzling). */
bool macos_ui_can_accept_pasteboard(void *nspasteboard);
bool macos_ui_handle_pasteboard(void *nspasteboard);
bool macos_ui_can_copy(void);
void macos_ui_handle_magnify(void *nsevent);
void macos_ui_get_accessibility_value(char *buf, size_t buf_size);
void *macos_ui_dock_menu(void);
bool macos_ui_handle_open_files(void *nsarray_paths);

#endif /* MARKEE_MACOS_UI_H */
