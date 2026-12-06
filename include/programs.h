#ifndef MARKEE_PROGRAMS_H
#define MARKEE_PROGRAMS_H

#include <stdbool.h>
#include <stddef.h>

#include "display.h"

/* Built-in programs: native versions of some examples/ scripts that markee runs itself
 * (Run menu, `markee run`, POST /run). One runs at a time, in the display's demo slot, so any
 * API write stops it and a notification pauses it. */
typedef enum {
    MARKEE_PROG_DEMO = 0,  /* the startup demo animation */
    MARKEE_PROG_CLOCK,     /* big seven-segment LED clock (examples/led_clock.py) */
    MARKEE_PROG_WEATHER,   /* Open-Meteo weather, fetched with the system curl (examples/weather.py) */
    MARKEE_PROG_COUNT
} MarkeeProgram;

typedef struct {
    char weather_city[96];   /* empty: the weather program asks for a city */
    bool weather_fahrenheit;
    bool clock_24h;
} MarkeeProgramOptions;

const char *programs_name(int program);   /* "demo", "clock", "weather"; NULL if out of range */
const char *programs_title(int program);  /* menu title, e.g. "LED Clock" */
int programs_parse(const char *name);     /* program id, or -1 if unknown */

/* Options used when a run does not pass its own (from config.ini). */
void programs_set_defaults(const MarkeeProgramOptions *opts);
void programs_get_defaults(MarkeeProgramOptions *out);

/* Start a program on disp, replacing whatever is shown. opts NULL uses the defaults.
 * Thread-safe; returns false for an unknown program. */
bool programs_run(MarkeeDisplay *disp, int program, const MarkeeProgramOptions *opts);

/* Stop background work (the weather fetch thread). Call before display_destroy(). */
void programs_shutdown(void);

#endif /* MARKEE_PROGRAMS_H */
