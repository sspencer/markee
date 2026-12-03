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
    MARKEE_CMD_SHAPE,         /* arg: MarkeePixelShape, or -1 for the next one */
    MARKEE_CMD_RECORD,        /* start/stop GIF recording */
    MARKEE_CMD_SNAPSHOT,
    MARKEE_CMD_ON_TOP,        /* toggle */
    MARKEE_CMD_BRIGHTER,
    MARKEE_CMD_DIMMER,
    MARKEE_CMD_SAVE_DEFAULTS  /* write the live look to config.ini */
} MarkeeCommand;

/* Live state the macOS menus and Settings window show. */
typedef struct {
    MarkeePixelShape shape;
    MarkeeCaseTheme case_theme;
    bool mono;
    uint8_t mono_r, mono_g, mono_b;
    bool on_top;
    bool demo;
    bool recording;
} MarkeeAppState;

#endif /* MARKEE_COMMANDS_H */
