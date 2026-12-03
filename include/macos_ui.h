#ifndef MARKEE_MACOS_UI_H
#define MARKEE_MACOS_UI_H

#include <stdbool.h>
#include <stdint.h>

#include "commands.h"

typedef struct {
    void *user;
    /* Run a menu command; false means it failed (the menu shows an alert for Save as Default). */
    bool (*run)(MarkeeCommand cmd, int arg, void *user);
    void (*state)(MarkeeAppState *out, void *user);
    /* Called after the Settings window writes `key` (its canonical config.ini name). */
    void (*setting_changed)(const char *key, void *user);
    /* Called on the main thread when macOS opens a markee:// URL. */
    void (*open_url)(const char *url, void *user);
    const char *config_path;  /* "" or NULL: no Settings window, no Save as Default (--no-config) */
    const char *host;
    uint16_t port;
    const char *token;        /* NULL or "" when the API is open */
} MarkeeMacUI;

/* Register the markee:// Apple Event handler before InitWindow so cold-launch URLs are queued
 * and delivered once macos_ui_install() runs. */
void macos_ui_register_url_handler(void);

/* Add Settings…, View, Controls and Help menus to the macOS menu bar. Call once after the raylib
 * window exists (GLFW builds the menu bar then). ui must outlive the window. */
void macos_ui_install(const MarkeeMacUI *ui);

/* True when running as a Dock app from Markee.app (not from a terminal, not LSUIElement):
 * then ⌘Q quits and the bare Q / Esc shortcuts are off, as Mac users expect. */
bool macos_ui_is_native_app(void);

#endif /* MARKEE_MACOS_UI_H */
