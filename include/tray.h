#ifndef MARKEE_TRAY_H
#define MARKEE_TRAY_H

#include <stdbool.h>
#include <stdint.h>

#include "appq.h"
#include "commands.h"

/* System tray icon for Linux desktops: a StatusNotifierItem with a com.canonical.dbusmenu menu
 * (Waybar, KDE Plasma, Quickshell, GNOME with the AppIndicator extension, ...).
 *
 * It runs on its own thread with a private session-bus connection (libdbus-1, loaded with
 * dlopen, so there is no build dependency). Menu clicks are posted to the main thread through
 * the action queue; the main loop reports the live state back with tray_set_state() so check
 * marks stay current. Without a session bus or tray host it does nothing. Elsewhere than
 * Linux, tray_start() returns NULL. */

typedef struct MarkeeTray MarkeeTray;

typedef struct {
    MarkeeAppQueue *appq;     /* where menu actions go (required) */
    const char *host;         /* bound address, for the Web Playground link */
    uint16_t port;
    const char *token;        /* may be NULL */
    const char *config_path;  /* may be "" (--no-config) */
    int width, height;        /* matrix size, for the tooltip */
} MarkeeTrayConfig;

MarkeeTray *tray_start(const MarkeeTrayConfig *cfg);
/* Publish the live state (called every frame; cheap when nothing changed). */
void tray_set_state(MarkeeTray *tray, const MarkeeAppState *state);
void tray_stop(MarkeeTray *tray);

#endif /* MARKEE_TRAY_H */
