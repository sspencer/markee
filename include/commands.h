#ifndef MARKEE_COMMANDS_H
#define MARKEE_COMMANDS_H

#include <stdbool.h>
#include <stdint.h>

#include "renderer.h"

/* Runtime actions shared by the keyboard shortcuts and the macOS menus. */
typedef enum {
    MARKEE_CMD_ACTION,        /* Space/Enter: "action" button event */
    MARKEE_CMD_SOUND,         /* arg: alert sound 1..3 */
    MARKEE_CMD_CLEAR,
    MARKEE_CMD_DEMO,          /* toggle */
    MARKEE_CMD_CASE,          /* arg: MarkeeCaseTheme, or -1 for the next one */
    MARKEE_CMD_MONO,          /* toggle */
    MARKEE_CMD_SHAPE,         /* arg: MarkeePixelShape, -1 for next, -2 for previous */
    MARKEE_CMD_RECORD,        /* start/stop GIF recording */
    MARKEE_CMD_SNAPSHOT,
    MARKEE_CMD_ON_TOP,        /* toggle */
    MARKEE_CMD_ALL_SPACES,    /* toggle: show on all Spaces & over full-screen apps (macOS) */
    MARKEE_CMD_PIN_TO_DESKTOP,/* toggle: pin behind normal windows at desktop level (macOS) */
    MARKEE_CMD_HIDE_CAPTURE,  /* toggle: hide from screen sharing & screenshots (macOS) */
    MARKEE_CMD_CLICK_THROUGH, /* toggle: click-through ghost mode (macOS) */
    MARKEE_CMD_TOGGLE_VISIBILITY, /* show/hide display window (macOS) */
    MARKEE_CMD_BRIGHTER,
    MARKEE_CMD_DIMMER,
    MARKEE_CMD_SAVE_DEFAULTS, /* write the live look to config.ini */
    MARKEE_CMD_COPY_FRAME,    /* copy current display frame to clipboard (macOS) */
    MARKEE_CMD_PASTE,         /* paste image/GIF/text/JSON from clipboard to display (macOS) */
    MARKEE_CMD_RUN            /* arg = MarkeeProgram; runs it, or stops it if it is running */
} MarkeeCommand;

/* Live state the macOS menus and Settings window show. */
typedef struct {
    MarkeePixelShape shape;
    MarkeeCaseTheme case_theme;
    bool mono;
    uint8_t mono_r, mono_g, mono_b;
    bool on_top;
    bool all_spaces;
    bool pin_to_desktop;
    bool hide_from_capture;
    bool click_through;
    bool demo;
    int program; /* running MarkeeProgram, -1 if none */
    bool recording;
} MarkeeAppState;

#endif /* MARKEE_COMMANDS_H */
