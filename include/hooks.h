#ifndef MARKEE_HOOKS_H
#define MARKEE_HOOKS_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    MARKEE_HOOK_CLAUDE = 0,
    MARKEE_HOOK_CODEX,
    MARKEE_HOOK_ANTIGRAVITY
} MarkeeHookKind;

typedef struct {
    MarkeeHookKind kind;
    const char *host;
    const char *port;
    const char *token;
    const char *label;
    const char *state_dir;       /* NULL -> $TMPDIR or /tmp */
    bool mute;
    bool allow_ipc;              /* Try local Unix control socket for loopback targets */
    bool mdns_retry;             /* Invalidate cache & rediscover once if GET /info fails */
    const char *discover_filter; /* Optional mDNS name filter for mdns_retry */
    int discover_timeout_ms;     /* mDNS timeout for mdns_retry */
    int scroll_speed;            /* Default: 26 (clamped 5..120) */
    int max_chars;               /* Default: 140 (clamped 16..400) */
    double clear_after;          /* Default: 30.0 (0 disables, capped at 86400) */
    double now_override;         /* <= 0 uses real wall-clock time */
} HookRunOpts;

/* CLI entry point for `markee claude-hook` / `markee codex-hook` / `markee antigravity-hook` (and plural aliases).
 * Reads a hook event JSON object from stdin, updates the running markee display,
 * writes the required agent JSON response to stdout (Antigravity only), and always exits 0. */
int hooks_run(MarkeeHookKind kind, int argc, char **argv);

/* Process a single hook JSON payload against opts->host:opts->port.
 * Writes Antigravity hook JSON response into resp_buf when kind == MARKEE_HOOK_ANTIGRAVITY.
 * Returns true if the display update succeeded (or no draw was needed), false if an HTTP call failed. */
bool hook_handle_event_json(const char *stdin_json, size_t stdin_len,
                            const HookRunOpts *opts,
                            char *resp_buf, size_t resp_size);

/* Pure formatting & layout helpers (also exercised by unit tests) */
void hook_elapsed_text(double seconds, bool upper, char *out, size_t out_size);
void hook_sanitize_3x5(const char *in, char *out, size_t out_size);
void hook_sanitize_ascii(const char *in, char *out, size_t out_size);
void hook_truncate_text(const char *in, int max_chars, char *out, size_t out_size);
void hook_clean_prose(const char *in, int max_chars, bool last_paragraph, bool strip_xml,
                      char *out, size_t out_size);
void hook_wrap_two_lines(const char *text, int max_px,
                         char *line1, size_t line1_size,
                         char *line2, size_t line2_size);
void hook_build_header(const char *project, const char *label, const char *counts_tag,
                       int clip_w, char *out, size_t out_size);
bool hook_build_screen_json(const char *project, const char *label, const char *counts_tag,
                            const char *icon, const char *color,
                            const char *primary, const char *detail,
                            int width, int height, int small_h, int prop_h,
                            int scroll_speed, int max_chars,
                            char **out_json, size_t *out_len);

#endif /* MARKEE_HOOKS_H */
