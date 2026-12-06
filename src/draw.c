#define _POSIX_C_SOURCE 200809L

#include "draw.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "audio.h"
#include "gif.h"
#include "json.h"
#include <time.h>

/* --- Named + Hex Color Parsing --- */

typedef struct {
    const char *name;
    uint8_t r, g, b;
} NamedColor;

static const NamedColor NAMED_COLORS[] = {
    {"black",       0,   0,   0},
    {"white",     255, 255, 255},
    {"red",       255,   0,   0},
    {"green",       0, 255,   0},
    {"lime",        0, 255,   0},
    {"darkgreen",   0, 128,   0},
    {"blue",        0,   0, 255},
    {"yellow",    255, 255,   0},
    {"cyan",        0, 255, 255},
    {"aqua",        0, 255, 255},
    {"magenta",   255,   0, 255},
    {"fuchsia",   255,   0, 255},
    {"orange",    255, 128,   0},
    {"amber",     255, 191,   0},
    {"gold",      255, 215,   0},
    {"purple",    160,  32, 240},
    {"violet",    238, 130, 238},
    {"indigo",     75,   0, 130},
    {"pink",      255, 105, 180},
    {"coral",     255, 127,  80},
    {"crimson",   220,  20,  60},
    {"brown",     150,  75,   0},
    {"maroon",    128,   0,   0},
    {"olive",     128, 128,   0},
    {"navy",        0,   0, 128},
    {"teal",        0, 128, 128},
    {"turquoise",  64, 224, 208},
    {"gray",      128, 128, 128},
    {"grey",      128, 128, 128},
    {"silver",    192, 192, 192},
    {"warmwhite", 255, 244, 224},
};

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool draw_parse_color_string(const char *s, MarkeeColor *out) {
    if (!s || !*s || !out) return false;

    /* Accept "#rrggbb", "0xrrggbb", or bare "rrggbb" (and 3-digit forms). */
    const char *hex = s;
    if (*s == '#') {
        hex = s + 1;
    } else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        hex = s + 2;
    }
    size_t hlen = strlen(hex);
    if (hlen == 3) {
        int r = hex_nibble(hex[0]);
        int g = hex_nibble(hex[1]);
        int b = hex_nibble(hex[2]);
        if (r >= 0 && g >= 0 && b >= 0) {
            out->r = (uint8_t)(r * 17);
            out->g = (uint8_t)(g * 17);
            out->b = (uint8_t)(b * 17);
            return true;
        }
    } else if (hlen == 6) {
        int r1 = hex_nibble(hex[0]), r2 = hex_nibble(hex[1]);
        int g1 = hex_nibble(hex[2]), g2 = hex_nibble(hex[3]);
        int b1 = hex_nibble(hex[4]), b2 = hex_nibble(hex[5]);
        if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0) {
            out->r = (uint8_t)((r1 << 4) | r2);
            out->g = (uint8_t)((g1 << 4) | g2);
            out->b = (uint8_t)((b1 << 4) | b2);
            return true;
        }
    }

    const size_t count = sizeof(NAMED_COLORS) / sizeof(NAMED_COLORS[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcasecmp(s, NAMED_COLORS[i].name) == 0) {
            out->r = NAMED_COLORS[i].r;
            out->g = NAMED_COLORS[i].g;
            out->b = NAMED_COLORS[i].b;
            return true;
        }
    }
    return false;
}

/* Parse a JSON color value: string ("#FFF", "#00FF00", "red"), [r,g,b] array,
 * or "none"/"transparent"/null (sets *has_color = false). Returns false on invalid value. */
static bool parse_json_color(const JsonValue *val, bool *has_color, MarkeeColor *out) {
    if (!val || val->type == JSON_NULL) {
        *has_color = false;
        return true;
    }
    if (val->type == JSON_STRING) {
        const char *s = val->u.sval;
        if (strcasecmp(s, "none") == 0 || strcasecmp(s, "transparent") == 0) {
            *has_color = false;
            return true;
        }
        if (draw_parse_color_string(s, out)) {
            *has_color = true;
            return true;
        }
        return false;
    }
    if (val->type == JSON_ARRAY && val->u.arr.count == 3) {
        int r, g, b;
        if (json_as_int(val->u.arr.items[0], &r) &&
            json_as_int(val->u.arr.items[1], &g) &&
            json_as_int(val->u.arr.items[2], &b) &&
            r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255) {
            out->r = (uint8_t)r;
            out->g = (uint8_t)g;
            out->b = (uint8_t)b;
            *has_color = true;
            return true;
        }
        return false;
    }
    return false;
}

/* --- Built-in Balanced 5x9 Printable ASCII Bitmap Font (0x20..0x7E) ---
 * Each glyph is 5 columns (left to right), 9 bits per column (LSB = top row 0, bit 8 = bottom row 8).
 * Cap/ascender height is 7 px (rows 0..6, baseline row 6), lowercase x-height is 5 px (rows 2..6),
 * and descenders (g, j, p, q, y, ',', ';', '_') extend 2 px below the baseline (rows 7..8). */
static const uint16_t FONT5X7[95][5] = {
    {0x000, 0x000, 0x000, 0x000, 0x000}, /* 0x20 ' ' */
    {0x000, 0x000, 0x05F, 0x000, 0x000}, /* 0x21 '!' */
    {0x000, 0x007, 0x000, 0x007, 0x000}, /* 0x22 '"' */
    {0x014, 0x07F, 0x014, 0x07F, 0x014}, /* 0x23 '#' */
    {0x024, 0x02A, 0x07F, 0x02A, 0x012}, /* 0x24 '$' */
    {0x023, 0x013, 0x008, 0x064, 0x062}, /* 0x25 '%' */
    {0x036, 0x049, 0x055, 0x022, 0x050}, /* 0x26 '&' */
    {0x000, 0x005, 0x003, 0x000, 0x000}, /* 0x27 ''' */
    {0x000, 0x01C, 0x022, 0x041, 0x000}, /* 0x28 '(' */
    {0x000, 0x041, 0x022, 0x01C, 0x000}, /* 0x29 ')' */
    {0x014, 0x008, 0x03E, 0x008, 0x014}, /* 0x2A '*' */
    {0x008, 0x008, 0x03E, 0x008, 0x008}, /* 0x2B '+' */
    {0x000, 0x160, 0x0E0, 0x000, 0x000}, /* 0x2C ',' */
    {0x008, 0x008, 0x008, 0x008, 0x008}, /* 0x2D '-' */
    {0x000, 0x060, 0x060, 0x000, 0x000}, /* 0x2E '.' */
    {0x020, 0x010, 0x008, 0x004, 0x002}, /* 0x2F '/' */
    {0x03E, 0x051, 0x049, 0x045, 0x03E}, /* 0x30 '0' */
    {0x000, 0x042, 0x07F, 0x040, 0x000}, /* 0x31 '1' */
    {0x042, 0x061, 0x051, 0x049, 0x046}, /* 0x32 '2' */
    {0x021, 0x041, 0x045, 0x04B, 0x031}, /* 0x33 '3' */
    {0x018, 0x014, 0x012, 0x07F, 0x010}, /* 0x34 '4' */
    {0x027, 0x045, 0x045, 0x045, 0x039}, /* 0x35 '5' */
    {0x03C, 0x04A, 0x049, 0x049, 0x030}, /* 0x36 '6' */
    {0x001, 0x071, 0x009, 0x005, 0x003}, /* 0x37 '7' */
    {0x036, 0x049, 0x049, 0x049, 0x036}, /* 0x38 '8' */
    {0x006, 0x049, 0x049, 0x029, 0x01E}, /* 0x39 '9' */
    {0x000, 0x036, 0x036, 0x000, 0x000}, /* 0x3A ':' */
    {0x000, 0x166, 0x0E6, 0x000, 0x000}, /* 0x3B ';' */
    {0x008, 0x014, 0x022, 0x041, 0x000}, /* 0x3C '<' */
    {0x014, 0x014, 0x014, 0x014, 0x014}, /* 0x3D '=' */
    {0x000, 0x041, 0x022, 0x014, 0x008}, /* 0x3E '>' */
    {0x002, 0x001, 0x051, 0x009, 0x006}, /* 0x3F '?' */
    {0x032, 0x049, 0x079, 0x041, 0x03E}, /* 0x40 '@' */
    {0x07E, 0x011, 0x011, 0x011, 0x07E}, /* 0x41 'A' */
    {0x07F, 0x049, 0x049, 0x049, 0x036}, /* 0x42 'B' */
    {0x03E, 0x041, 0x041, 0x041, 0x022}, /* 0x43 'C' */
    {0x07F, 0x041, 0x041, 0x022, 0x01C}, /* 0x44 'D' */
    {0x07F, 0x049, 0x049, 0x049, 0x041}, /* 0x45 'E' */
    {0x07F, 0x009, 0x009, 0x009, 0x001}, /* 0x46 'F' */
    {0x03E, 0x041, 0x049, 0x049, 0x07A}, /* 0x47 'G' */
    {0x07F, 0x008, 0x008, 0x008, 0x07F}, /* 0x48 'H' */
    {0x000, 0x041, 0x07F, 0x041, 0x000}, /* 0x49 'I' */
    {0x020, 0x040, 0x041, 0x03F, 0x001}, /* 0x4A 'J' */
    {0x07F, 0x008, 0x014, 0x022, 0x041}, /* 0x4B 'K' */
    {0x07F, 0x040, 0x040, 0x040, 0x040}, /* 0x4C 'L' */
    {0x07F, 0x002, 0x00C, 0x002, 0x07F}, /* 0x4D 'M' */
    {0x07F, 0x004, 0x008, 0x010, 0x07F}, /* 0x4E 'N' */
    {0x03E, 0x041, 0x041, 0x041, 0x03E}, /* 0x4F 'O' */
    {0x07F, 0x009, 0x009, 0x009, 0x006}, /* 0x50 'P' */
    {0x03E, 0x041, 0x051, 0x021, 0x05E}, /* 0x51 'Q' */
    {0x07F, 0x009, 0x019, 0x029, 0x046}, /* 0x52 'R' */
    {0x046, 0x049, 0x049, 0x049, 0x031}, /* 0x53 'S' */
    {0x001, 0x001, 0x07F, 0x001, 0x001}, /* 0x54 'T' */
    {0x03F, 0x040, 0x040, 0x040, 0x03F}, /* 0x55 'U' */
    {0x01F, 0x020, 0x040, 0x020, 0x01F}, /* 0x56 'V' */
    {0x03F, 0x040, 0x038, 0x040, 0x03F}, /* 0x57 'W' */
    {0x063, 0x014, 0x008, 0x014, 0x063}, /* 0x58 'X' */
    {0x007, 0x008, 0x070, 0x008, 0x007}, /* 0x59 'Y' */
    {0x061, 0x051, 0x049, 0x045, 0x043}, /* 0x5A 'Z' */
    {0x000, 0x07F, 0x041, 0x041, 0x000}, /* 0x5B '[' */
    {0x002, 0x004, 0x008, 0x010, 0x020}, /* 0x5C '\' */
    {0x000, 0x041, 0x041, 0x07F, 0x000}, /* 0x5D ']' */
    {0x004, 0x002, 0x001, 0x002, 0x004}, /* 0x5E '^' */
    {0x080, 0x080, 0x080, 0x080, 0x080}, /* 0x5F '_' */
    {0x000, 0x001, 0x002, 0x004, 0x000}, /* 0x60 '`' */
    {0x020, 0x054, 0x054, 0x054, 0x078}, /* 0x61 'a' */
    {0x07F, 0x048, 0x044, 0x044, 0x038}, /* 0x62 'b' */
    {0x038, 0x044, 0x044, 0x044, 0x020}, /* 0x63 'c' */
    {0x038, 0x044, 0x044, 0x048, 0x07F}, /* 0x64 'd' */
    {0x038, 0x054, 0x054, 0x054, 0x018}, /* 0x65 'e' */
    {0x008, 0x07E, 0x009, 0x001, 0x002}, /* 0x66 'f' */
    {0x038, 0x144, 0x144, 0x144, 0x0FC}, /* 0x67 'g' */
    {0x07F, 0x008, 0x004, 0x004, 0x078}, /* 0x68 'h' */
    {0x000, 0x044, 0x07D, 0x040, 0x000}, /* 0x69 'i' */
    {0x080, 0x100, 0x104, 0x0FD, 0x000}, /* 0x6A 'j' */
    {0x07F, 0x010, 0x028, 0x044, 0x000}, /* 0x6B 'k' */
    {0x000, 0x041, 0x07F, 0x040, 0x000}, /* 0x6C 'l' */
    {0x07C, 0x004, 0x018, 0x004, 0x078}, /* 0x6D 'm' */
    {0x07C, 0x008, 0x004, 0x004, 0x078}, /* 0x6E 'n' */
    {0x038, 0x044, 0x044, 0x044, 0x038}, /* 0x6F 'o' */
    {0x1FC, 0x044, 0x044, 0x044, 0x038}, /* 0x70 'p' */
    {0x038, 0x044, 0x044, 0x044, 0x1FC}, /* 0x71 'q' */
    {0x07C, 0x008, 0x004, 0x004, 0x008}, /* 0x72 'r' */
    {0x048, 0x054, 0x054, 0x054, 0x020}, /* 0x73 's' */
    {0x004, 0x03F, 0x044, 0x040, 0x020}, /* 0x74 't' */
    {0x03C, 0x040, 0x040, 0x020, 0x07C}, /* 0x75 'u' */
    {0x01C, 0x020, 0x040, 0x020, 0x01C}, /* 0x76 'v' */
    {0x03C, 0x040, 0x030, 0x040, 0x03C}, /* 0x77 'w' */
    {0x044, 0x028, 0x010, 0x028, 0x044}, /* 0x78 'x' */
    {0x03C, 0x140, 0x140, 0x140, 0x0FC}, /* 0x79 'y' */
    {0x044, 0x064, 0x054, 0x04C, 0x044}, /* 0x7A 'z' */
    {0x000, 0x008, 0x036, 0x041, 0x000}, /* 0x7B '{' */
    {0x000, 0x000, 0x07F, 0x000, 0x000}, /* 0x7C '|' */
    {0x000, 0x041, 0x036, 0x008, 0x000}, /* 0x7D '}' */
    {0x010, 0x008, 0x008, 0x010, 0x008}, /* 0x7E '~' */
};

/* --- Built-in 8x11 Bold Printable ASCII Bitmap Font (0x20..0x7E) ---
 * Each glyph is 11 rows (top to bottom), 8 bits per row (LSB = leftmost pixel, bit 7 = rightmost).
 * Cap/ascender height is 9 px (rows 0..8, baseline row 8), lowercase x-height is 6 px (rows 3..8),
 * and descenders (g, j, p, q, y, ',', ';') extend 2 px below the baseline (rows 9..10; '_' on row 9). */
static const uint8_t FONT8X11[95][11] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x20 ' ' */
    {0x18, 0x3C, 0x3C, 0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00}, /* 0x21 '!' */
    {0x66, 0x66, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x22 '"' */
    {0x6C, 0x6C, 0xFF, 0x6C, 0x6C, 0x6C, 0xFF, 0x6C, 0x6C, 0x00, 0x00}, /* 0x23 '#' */
    {0x18, 0x7E, 0xDB, 0x1B, 0x3E, 0xD8, 0xDB, 0x7E, 0x18, 0x00, 0x00}, /* 0x24 '$' */
    {0xC6, 0x66, 0x30, 0x18, 0x18, 0x0C, 0x66, 0x63, 0x00, 0x00, 0x00}, /* 0x25 '%' */
    {0x3C, 0x66, 0x66, 0x3C, 0x76, 0xE3, 0x63, 0x73, 0xDE, 0x00, 0x00}, /* 0x26 '&' */
    {0x18, 0x18, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x27 ''' */
    {0x30, 0x18, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x18, 0x30, 0x00, 0x00}, /* 0x28 '(' */
    {0x0C, 0x18, 0x30, 0x30, 0x30, 0x30, 0x30, 0x18, 0x0C, 0x00, 0x00}, /* 0x29 ')' */
    {0x00, 0x18, 0x66, 0x3C, 0xFF, 0x3C, 0x66, 0x18, 0x00, 0x00, 0x00}, /* 0x2A '*' */
    {0x00, 0x18, 0x18, 0x18, 0xFF, 0x18, 0x18, 0x18, 0x00, 0x00, 0x00}, /* 0x2B '+' */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x0C}, /* 0x2C ',' */
    {0x00, 0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x2D '-' */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00}, /* 0x2E '.' */
    {0xC0, 0x60, 0x60, 0x30, 0x18, 0x0C, 0x06, 0x06, 0x03, 0x00, 0x00}, /* 0x2F '/' */
    {0x7E, 0xC3, 0xE3, 0xF3, 0xDB, 0xCF, 0xC7, 0xC3, 0x7E, 0x00, 0x00}, /* 0x30 '0' */
    {0x18, 0x1C, 0x1E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00, 0x00}, /* 0x31 '1' */
    {0x7E, 0xC3, 0xC0, 0x60, 0x3C, 0x06, 0x03, 0xC3, 0xFF, 0x00, 0x00}, /* 0x32 '2' */
    {0x7E, 0xC3, 0xC0, 0xC0, 0x7C, 0xC0, 0xC0, 0xC3, 0x7E, 0x00, 0x00}, /* 0x33 '3' */
    {0x70, 0x78, 0x6C, 0x66, 0x63, 0xFF, 0x60, 0x60, 0x60, 0x00, 0x00}, /* 0x34 '4' */
    {0xFF, 0x03, 0x03, 0x7F, 0xC0, 0xC0, 0xC0, 0xC3, 0x7E, 0x00, 0x00}, /* 0x35 '5' */
    {0x7C, 0x06, 0x03, 0x7F, 0xC3, 0xC3, 0xC3, 0xC3, 0x7E, 0x00, 0x00}, /* 0x36 '6' */
    {0xFF, 0xC3, 0x60, 0x30, 0x18, 0x18, 0x0C, 0x0C, 0x0C, 0x00, 0x00}, /* 0x37 '7' */
    {0x7E, 0xC3, 0xC3, 0xC3, 0x7E, 0xC3, 0xC3, 0xC3, 0x7E, 0x00, 0x00}, /* 0x38 '8' */
    {0x7E, 0xC3, 0xC3, 0xC3, 0xFE, 0xC0, 0x60, 0x30, 0x1E, 0x00, 0x00}, /* 0x39 '9' */
    {0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00}, /* 0x3A ':' */
    {0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x0C}, /* 0x3B ';' */
    {0x60, 0x30, 0x18, 0x0C, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x00, 0x00}, /* 0x3C '<' */
    {0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x00}, /* 0x3D '=' */
    {0x06, 0x0C, 0x18, 0x30, 0x60, 0x30, 0x18, 0x0C, 0x06, 0x00, 0x00}, /* 0x3E '>' */
    {0x7E, 0xC3, 0xC0, 0x60, 0x38, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00}, /* 0x3F '?' */
    {0x7E, 0xC3, 0xFB, 0xCF, 0xC7, 0xEF, 0x03, 0xC3, 0x7E, 0x00, 0x00}, /* 0x40 '@' */
    {0x3C, 0x66, 0xC3, 0xC3, 0xC3, 0xFF, 0xC3, 0xC3, 0xC3, 0x00, 0x00}, /* 0x41 'A' */
    {0x7F, 0xC3, 0xC3, 0xC3, 0x7F, 0xC3, 0xC3, 0xC3, 0x7F, 0x00, 0x00}, /* 0x42 'B' */
    {0x7E, 0xC3, 0x03, 0x03, 0x03, 0x03, 0x03, 0xC3, 0x7E, 0x00, 0x00}, /* 0x43 'C' */
    {0x3F, 0x63, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0x63, 0x3F, 0x00, 0x00}, /* 0x44 'D' */
    {0xFF, 0x03, 0x03, 0x03, 0x7F, 0x03, 0x03, 0x03, 0xFF, 0x00, 0x00}, /* 0x45 'E' */
    {0xFF, 0x03, 0x03, 0x03, 0x7F, 0x03, 0x03, 0x03, 0x03, 0x00, 0x00}, /* 0x46 'F' */
    {0x7E, 0xC3, 0x03, 0x03, 0xF3, 0xC3, 0xC3, 0xC3, 0x7E, 0x00, 0x00}, /* 0x47 'G' */
    {0xC3, 0xC3, 0xC3, 0xC3, 0xFF, 0xC3, 0xC3, 0xC3, 0xC3, 0x00, 0x00}, /* 0x48 'H' */
    {0x7E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00, 0x00}, /* 0x49 'I' */
    {0xF8, 0x60, 0x60, 0x60, 0x60, 0x60, 0x63, 0x63, 0x3E, 0x00, 0x00}, /* 0x4A 'J' */
    {0xC3, 0x63, 0x33, 0x1B, 0x0F, 0x1B, 0x33, 0x63, 0xC3, 0x00, 0x00}, /* 0x4B 'K' */
    {0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0xFF, 0x00, 0x00}, /* 0x4C 'L' */
    {0xC3, 0xE7, 0xFF, 0xDB, 0xDB, 0xC3, 0xC3, 0xC3, 0xC3, 0x00, 0x00}, /* 0x4D 'M' */
    {0xC3, 0xC7, 0xCF, 0xDB, 0xDB, 0xF3, 0xE3, 0xC3, 0xC3, 0x00, 0x00}, /* 0x4E 'N' */
    {0x7E, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0x7E, 0x00, 0x00}, /* 0x4F 'O' */
    {0x7F, 0xC3, 0xC3, 0xC3, 0x7F, 0x03, 0x03, 0x03, 0x03, 0x00, 0x00}, /* 0x50 'P' */
    {0x7E, 0xC3, 0xC3, 0xC3, 0xC3, 0xDB, 0xF3, 0x63, 0xBE, 0x00, 0x00}, /* 0x51 'Q' */
    {0x7F, 0xC3, 0xC3, 0xC3, 0x7F, 0x1B, 0x33, 0x63, 0xC3, 0x00, 0x00}, /* 0x52 'R' */
    {0x7E, 0xC3, 0x03, 0x07, 0x7E, 0xE0, 0xC0, 0xC3, 0x7E, 0x00, 0x00}, /* 0x53 'S' */
    {0xFF, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00}, /* 0x54 'T' */
    {0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0x7E, 0x00, 0x00}, /* 0x55 'U' */
    {0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0x66, 0x3C, 0x18, 0x00, 0x00}, /* 0x56 'V' */
    {0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xDB, 0xDB, 0xFF, 0x66, 0x00, 0x00}, /* 0x57 'W' */
    {0xC3, 0xC3, 0x66, 0x3C, 0x18, 0x3C, 0x66, 0xC3, 0xC3, 0x00, 0x00}, /* 0x58 'X' */
    {0xC3, 0xC3, 0x66, 0x3C, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00}, /* 0x59 'Y' */
    {0xFF, 0xC0, 0x60, 0x30, 0x18, 0x0C, 0x06, 0x03, 0xFF, 0x00, 0x00}, /* 0x5A 'Z' */
    {0x7C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x7C, 0x00, 0x00}, /* 0x5B '[' */
    {0x03, 0x06, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x60, 0xC0, 0x00, 0x00}, /* 0x5C '\' */
    {0x3E, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3E, 0x00, 0x00}, /* 0x5D ']' */
    {0x18, 0x3C, 0x66, 0xC3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x5E '^' */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00}, /* 0x5F '_' */
    {0x0C, 0x18, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x60 '`' */
    {0x00, 0x00, 0x00, 0x7E, 0xC0, 0xFE, 0xC3, 0xC3, 0xFE, 0x00, 0x00}, /* 0x61 'a' */
    {0x03, 0x03, 0x03, 0x7F, 0xC3, 0xC3, 0xC3, 0xC3, 0x7F, 0x00, 0x00}, /* 0x62 'b' */
    {0x00, 0x00, 0x00, 0x7E, 0xC3, 0x03, 0x03, 0xC3, 0x7E, 0x00, 0x00}, /* 0x63 'c' */
    {0xC0, 0xC0, 0xC0, 0xFE, 0xC3, 0xC3, 0xC3, 0xC3, 0xFE, 0x00, 0x00}, /* 0x64 'd' */
    {0x00, 0x00, 0x00, 0x7E, 0xC3, 0xFF, 0x03, 0xC3, 0x7E, 0x00, 0x00}, /* 0x65 'e' */
    {0x78, 0xCC, 0x0C, 0x7F, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x00, 0x00}, /* 0x66 'f' */
    {0x00, 0x00, 0x00, 0xFE, 0xC3, 0xC3, 0xC3, 0xC3, 0xFE, 0xC0, 0x7E}, /* 0x67 'g' */
    {0x03, 0x03, 0x03, 0x7F, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0x00, 0x00}, /* 0x68 'h' */
    {0x18, 0x18, 0x00, 0x1C, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00, 0x00}, /* 0x69 'i' */
    {0x60, 0x60, 0x00, 0x70, 0x60, 0x60, 0x60, 0x60, 0x60, 0x63, 0x3E}, /* 0x6A 'j' */
    {0x03, 0x03, 0x03, 0x63, 0x33, 0x1F, 0x33, 0x63, 0xC3, 0x00, 0x00}, /* 0x6B 'k' */
    {0x1C, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00, 0x00}, /* 0x6C 'l' */
    {0x00, 0x00, 0x00, 0x77, 0xFF, 0xDB, 0xDB, 0xDB, 0xC3, 0x00, 0x00}, /* 0x6D 'm' */
    {0x00, 0x00, 0x00, 0x7F, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0x00, 0x00}, /* 0x6E 'n' */
    {0x00, 0x00, 0x00, 0x7E, 0xC3, 0xC3, 0xC3, 0xC3, 0x7E, 0x00, 0x00}, /* 0x6F 'o' */
    {0x00, 0x00, 0x00, 0x7F, 0xC3, 0xC3, 0xC3, 0xC3, 0x7F, 0x03, 0x03}, /* 0x70 'p' */
    {0x00, 0x00, 0x00, 0xFE, 0xC3, 0xC3, 0xC3, 0xC3, 0xFE, 0xC0, 0xC0}, /* 0x71 'q' */
    {0x00, 0x00, 0x00, 0x7B, 0xC7, 0x03, 0x03, 0x03, 0x03, 0x00, 0x00}, /* 0x72 'r' */
    {0x00, 0x00, 0x00, 0x7E, 0x03, 0x7E, 0xC0, 0xC3, 0x7E, 0x00, 0x00}, /* 0x73 's' */
    {0x0C, 0x0C, 0x0C, 0x7F, 0x0C, 0x0C, 0x0C, 0xCC, 0x78, 0x00, 0x00}, /* 0x74 't' */
    {0x00, 0x00, 0x00, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xFE, 0x00, 0x00}, /* 0x75 'u' */
    {0x00, 0x00, 0x00, 0xC3, 0xC3, 0xC3, 0x66, 0x3C, 0x18, 0x00, 0x00}, /* 0x76 'v' */
    {0x00, 0x00, 0x00, 0xC3, 0xC3, 0xDB, 0xDB, 0xFF, 0x66, 0x00, 0x00}, /* 0x77 'w' */
    {0x00, 0x00, 0x00, 0xC3, 0x66, 0x3C, 0x3C, 0x66, 0xC3, 0x00, 0x00}, /* 0x78 'x' */
    {0x00, 0x00, 0x00, 0xC3, 0xC3, 0xC3, 0xC3, 0xC3, 0xFE, 0xC0, 0x7E}, /* 0x79 'y' */
    {0x00, 0x00, 0x00, 0xFF, 0x60, 0x30, 0x0C, 0x06, 0xFF, 0x00, 0x00}, /* 0x7A 'z' */
    {0x70, 0x18, 0x18, 0x18, 0x0E, 0x18, 0x18, 0x18, 0x70, 0x00, 0x00}, /* 0x7B '{' */
    {0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00}, /* 0x7C '|' */
    {0x0E, 0x18, 0x18, 0x18, 0x70, 0x18, 0x18, 0x18, 0x0E, 0x00, 0x00}, /* 0x7D '}' */
    {0x00, 0x00, 0xCE, 0x7B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x7E '~' */
};

/* Compact 3x5 uppercase/digit/symbol font for "4x6" / "small" mode (3 cols, LSB = row 0) */
static bool lookup_font3x5(char ch, uint8_t cols[3]) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    switch (ch) {
        case ' ': cols[0]=0x00; cols[1]=0x00; cols[2]=0x00; return true;
        case '!': cols[0]=0x00; cols[1]=0x17; cols[2]=0x00; return true;
        case '.': cols[0]=0x00; cols[1]=0x10; cols[2]=0x00; return true;
        case ':': cols[0]=0x00; cols[1]=0x0A; cols[2]=0x00; return true;
        case '-': cols[0]=0x04; cols[1]=0x04; cols[2]=0x04; return true;
        case '+': cols[0]=0x04; cols[1]=0x0E; cols[2]=0x04; return true;
        case '/': cols[0]=0x18; cols[1]=0x04; cols[2]=0x03; return true;
        case '"': cols[0]=0x03; cols[1]=0x00; cols[2]=0x03; return true;
        case '#': cols[0]=0x1F; cols[1]=0x0A; cols[2]=0x1F; return true;
        case '$': cols[0]=0x0A; cols[1]=0x1F; cols[2]=0x0A; return true;
        case '%': cols[0]=0x19; cols[1]=0x04; cols[2]=0x13; return true;
        case '&': cols[0]=0x0A; cols[1]=0x15; cols[2]=0x1A; return true;
        case '\'': cols[0]=0x00; cols[1]=0x03; cols[2]=0x00; return true;
        case '(': cols[0]=0x00; cols[1]=0x0E; cols[2]=0x11; return true;
        case ')': cols[0]=0x11; cols[1]=0x0E; cols[2]=0x00; return true;
        case '*': cols[0]=0x15; cols[1]=0x0E; cols[2]=0x15; return true;
        case ',': cols[0]=0x10; cols[1]=0x08; cols[2]=0x00; return true;
        case ';': cols[0]=0x10; cols[1]=0x0A; cols[2]=0x00; return true;
        case '<': cols[0]=0x04; cols[1]=0x0A; cols[2]=0x11; return true;
        case '=': cols[0]=0x0A; cols[1]=0x0A; cols[2]=0x0A; return true;
        case '>': cols[0]=0x11; cols[1]=0x0A; cols[2]=0x04; return true;
        case '?': cols[0]=0x01; cols[1]=0x15; cols[2]=0x02; return true;
        case '@': cols[0]=0x0E; cols[1]=0x15; cols[2]=0x17; return true;
        case '[': cols[0]=0x00; cols[1]=0x1F; cols[2]=0x11; return true;
        case '\\': cols[0]=0x03; cols[1]=0x04; cols[2]=0x18; return true;
        case ']': cols[0]=0x11; cols[1]=0x1F; cols[2]=0x00; return true;
        case '^': cols[0]=0x02; cols[1]=0x01; cols[2]=0x02; return true;
        case '_': cols[0]=0x10; cols[1]=0x10; cols[2]=0x10; return true;
        case '`': cols[0]=0x01; cols[1]=0x02; cols[2]=0x00; return true;
        case '{': cols[0]=0x04; cols[1]=0x0A; cols[2]=0x11; return true;
        case '|': cols[0]=0x00; cols[1]=0x1F; cols[2]=0x00; return true;
        case '}': cols[0]=0x11; cols[1]=0x0A; cols[2]=0x04; return true;
        case '~': cols[0]=0x04; cols[1]=0x02; cols[2]=0x04; return true;
        case '0': cols[0]=0x1F; cols[1]=0x11; cols[2]=0x1F; return true;
        case '1': cols[0]=0x12; cols[1]=0x1F; cols[2]=0x10; return true;
        case '2': cols[0]=0x1D; cols[1]=0x15; cols[2]=0x17; return true;
        case '3': cols[0]=0x15; cols[1]=0x15; cols[2]=0x1F; return true;
        case '4': cols[0]=0x07; cols[1]=0x04; cols[2]=0x1F; return true;
        case '5': cols[0]=0x17; cols[1]=0x15; cols[2]=0x1D; return true;
        case '6': cols[0]=0x1F; cols[1]=0x15; cols[2]=0x1D; return true;
        case '7': cols[0]=0x01; cols[1]=0x1D; cols[2]=0x03; return true;
        case '8': cols[0]=0x1F; cols[1]=0x15; cols[2]=0x1F; return true;
        case '9': cols[0]=0x17; cols[1]=0x15; cols[2]=0x1F; return true;
        case 'A': cols[0]=0x1E; cols[1]=0x05; cols[2]=0x1E; return true;
        case 'B': cols[0]=0x1F; cols[1]=0x15; cols[2]=0x0A; return true;
        case 'C': cols[0]=0x0E; cols[1]=0x11; cols[2]=0x11; return true;
        case 'D': cols[0]=0x1F; cols[1]=0x11; cols[2]=0x0E; return true;
        case 'E': cols[0]=0x1F; cols[1]=0x15; cols[2]=0x11; return true;
        case 'F': cols[0]=0x1F; cols[1]=0x05; cols[2]=0x01; return true;
        case 'G': cols[0]=0x0E; cols[1]=0x15; cols[2]=0x1D; return true;
        case 'H': cols[0]=0x1F; cols[1]=0x04; cols[2]=0x1F; return true;
        case 'I': cols[0]=0x11; cols[1]=0x1F; cols[2]=0x11; return true;
        case 'J': cols[0]=0x08; cols[1]=0x10; cols[2]=0x0F; return true;
        case 'K': cols[0]=0x1F; cols[1]=0x04; cols[2]=0x1B; return true;
        case 'L': cols[0]=0x1F; cols[1]=0x10; cols[2]=0x10; return true;
        case 'M': cols[0]=0x1F; cols[1]=0x02; cols[2]=0x1F; return true;
        case 'N': cols[0]=0x1F; cols[1]=0x0E; cols[2]=0x1F; return true;
        case 'O': cols[0]=0x0E; cols[1]=0x11; cols[2]=0x0E; return true;
        case 'P': cols[0]=0x1F; cols[1]=0x05; cols[2]=0x07; return true;
        case 'Q': cols[0]=0x0E; cols[1]=0x19; cols[2]=0x1E; return true;
        case 'R': cols[0]=0x1F; cols[1]=0x05; cols[2]=0x1A; return true;
        case 'S': cols[0]=0x12; cols[1]=0x15; cols[2]=0x09; return true;
        case 'T': cols[0]=0x01; cols[1]=0x1F; cols[2]=0x01; return true;
        case 'U': cols[0]=0x1F; cols[1]=0x10; cols[2]=0x1F; return true;
        case 'V': cols[0]=0x0F; cols[1]=0x10; cols[2]=0x0F; return true;
        case 'W': cols[0]=0x1F; cols[1]=0x08; cols[2]=0x1F; return true;
        case 'X': cols[0]=0x1B; cols[1]=0x04; cols[2]=0x1B; return true;
        case 'Y': cols[0]=0x03; cols[1]=0x1C; cols[2]=0x03; return true;
        case 'Z': cols[0]=0x19; cols[1]=0x15; cols[2]=0x13; return true;
        default: return false;
    }
}

typedef enum {
    FONT_4X6 = 0,
    FONT_6X8,
    FONT_8X8,
    FONT_PROP
} FontStyle;

static FontStyle resolve_font(const char *font) {
    if (!font || !*font) return FONT_6X8;
    if (strcasecmp(font, "4x6") == 0 || strcasecmp(font, "3x5") == 0 ||
        strcasecmp(font, "small") == 0) {
        return FONT_4X6;
    }
    if (strcasecmp(font, "8x11") == 0 || strcasecmp(font, "8x8") == 0 ||
        strcasecmp(font, "large") == 0 || strcasecmp(font, "bold") == 0) {
        return FONT_8X8;
    }
    if (strcasecmp(font, "prop") == 0 || strcasecmp(font, "proportional") == 0 ||
        strcasecmp(font, "compact") == 0) {
        return FONT_PROP;
    }
    return FONT_6X8; /* "6x8", "5x7", "medium", "default" */
}

/* Compute non-empty column span [first..last] of a medium glyph for proportional spacing. */
static void prop_glyph_bounds(unsigned char uc, int *first_col, int *last_col) {
    if (uc < 0x20 || uc > 0x7E) uc = '?';
    const uint16_t *cols = FONT5X7[uc - 0x20];
    int first = 5, last = -1;
    for (int cx = 0; cx < 5; cx++) {
        if (cols[cx] != 0) {
            if (cx < first) first = cx;
            if (cx > last) last = cx;
        }
    }
    *first_col = first;
    *last_col = last;
}

static void put_px_alpha(uint8_t *buf, int buf_w, int buf_h, int x, int y,
                         MarkeeColor c, uint8_t alpha) {
    if (x < 0 || x >= buf_w || y < 0 || y >= buf_h || alpha == 0) return;
    size_t idx = ((size_t)y * (size_t)buf_w + (size_t)x) * 3;
    if (alpha == 255) {
        buf[idx + 0] = c.r;
        buf[idx + 1] = c.g;
        buf[idx + 2] = c.b;
    } else {
        uint32_t a = alpha;
        uint32_t inv = 255U - a;
        buf[idx + 0] = (uint8_t)(((uint32_t)c.r * a + (uint32_t)buf[idx + 0] * inv + 127U) / 255U);
        buf[idx + 1] = (uint8_t)(((uint32_t)c.g * a + (uint32_t)buf[idx + 1] * inv + 127U) / 255U);
        buf[idx + 2] = (uint8_t)(((uint32_t)c.b * a + (uint32_t)buf[idx + 2] * inv + 127U) / 255U);
    }
}

static void put_px_buf(uint8_t *buf, int buf_w, int buf_h, int x, int y, MarkeeColor c) {
    put_px_alpha(buf, buf_w, buf_h, x, y, c, 255);
}

int draw_measure_text(const char *text, const char *font) {
    if (!text || !*text) return 0;
    FontStyle fs = resolve_font(font);
    if (fs == FONT_PROP) {
        int w = 0;
        for (const char *p = text; *p; p++) {
            unsigned char uc = (unsigned char)*p;
            if (uc == ' ') {
                w += 3;
            } else {
                int c0 = 0, c1 = -1;
                prop_glyph_bounds(uc, &c0, &c1);
                int gw = (c1 >= c0) ? (c1 - c0 + 1) : 2;
                w += gw + (p[1] ? 1 : 0);
            }
        }
        return w;
    }
    int advance = (fs == FONT_4X6) ? 4 : (fs == FONT_8X8 ? 9 : 6);
    int len = (int)strlen(text);
    return len * advance;
}

static void put_px_clipped(uint8_t *buf, int buf_w, int buf_h, int x, int y,
                           int clip_x0, int clip_y0, int clip_x1, int clip_y1,
                           MarkeeColor c) {
    if (x < clip_x0 || x >= clip_x1 || y < clip_y0 || y >= clip_y1) return;
    if (x < 0 || x >= buf_w || y < 0 || y >= buf_h) return;
    size_t idx = ((size_t)y * (size_t)buf_w + (size_t)x) * 3;
    buf[idx + 0] = c.r;
    buf[idx + 1] = c.g;
    buf[idx + 2] = c.b;
}

void draw_render_text_buf_clipped(uint8_t *buf, int buf_w, int buf_h,
                                  int x, int y, const char *text, const char *font,
                                  MarkeeColor color,
                                  int clip_x, int clip_y, int clip_w, int clip_h) {
    if (!buf || !text || clip_w <= 0 || clip_h <= 0) return;
    int cx0 = clip_x > 0 ? clip_x : 0;
    int cy0 = clip_y > 0 ? clip_y : 0;
    int64_t cx1_64 = (int64_t)clip_x + (int64_t)clip_w;
    int64_t cy1_64 = (int64_t)clip_y + (int64_t)clip_h;
    int cx1 = cx1_64 < (int64_t)buf_w ? (int)cx1_64 : buf_w;
    int cy1 = cy1_64 < (int64_t)buf_h ? (int)cy1_64 : buf_h;
    if (cx0 >= cx1 || cy0 >= cy1) return;

    FontStyle fs = resolve_font(font);
    int cursor_x = x;

    for (const char *p = text; *p; p++) {
        unsigned char uc = (unsigned char)*p;
        if (fs == FONT_4X6) {
            uint8_t cols[3];
            if (lookup_font3x5((char)uc, cols)) {
                for (int cx = 0; cx < 3; cx++) {
                    for (int cy = 0; cy < 5; cy++) {
                        if (cols[cx] & (1U << cy)) {
                            put_px_clipped(buf, buf_w, buf_h, cursor_x + cx, y + cy,
                                           cx0, cy0, cx1, cy1, color);
                        }
                    }
                }
            }
            cursor_x += 4;
        } else if (fs == FONT_PROP) {
            if (uc == ' ') {
                cursor_x += 3;
            } else {
                if (uc < 0x20 || uc > 0x7E) uc = '?';
                int c0 = 0, c1 = -1;
                prop_glyph_bounds(uc, &c0, &c1);
                if (c1 >= c0) {
                    const uint16_t *cols = FONT5X7[uc - 0x20];
                    for (int cx = c0; cx <= c1; cx++) {
                        uint16_t bits = cols[cx];
                        for (int cy = 0; cy < 9; cy++) {
                            if (bits & (1U << cy)) {
                                put_px_clipped(buf, buf_w, buf_h, cursor_x + (cx - c0), y + cy,
                                               cx0, cy0, cx1, cy1, color);
                            }
                        }
                    }
                    cursor_x += (c1 - c0 + 1) + 1;
                } else {
                    cursor_x += 3;
                }
            }
        } else if (fs == FONT_8X8) {
            if (uc < 0x20 || uc > 0x7E) uc = '?';
            const uint8_t *rows = FONT8X11[uc - 0x20];
            for (int cy = 0; cy < 11; cy++) {
                uint8_t bits = rows[cy];
                for (int cx = 0; cx < 8; cx++) {
                    if (bits & (1U << cx)) {
                        put_px_clipped(buf, buf_w, buf_h, cursor_x + cx, y + cy,
                                       cx0, cy0, cx1, cy1, color);
                    }
                }
            }
            cursor_x += 9;
        } else {
            if (uc < 0x20 || uc > 0x7E) uc = '?';
            const uint16_t *cols = FONT5X7[uc - 0x20];
            for (int cx = 0; cx < 5; cx++) {
                uint16_t bits = cols[cx];
                for (int cy = 0; cy < 9; cy++) {
                    if (bits & (1U << cy)) {
                        put_px_clipped(buf, buf_w, buf_h, cursor_x + cx, y + cy,
                                       cx0, cy0, cx1, cy1, color);
                    }
                }
            }
            cursor_x += 6;
        }
    }
}

void draw_render_text_buf(uint8_t *buf, int buf_w, int buf_h,
                          int x, int y, const char *text, const char *font,
                          MarkeeColor color) {
    draw_render_text_buf_clipped(buf, buf_w, buf_h, x, y, text, font, color, 0, 0, buf_w, buf_h);
}

typedef struct {
    const char *name;
    uint8_t rows[8]; /* 8x8 bitmap, bit 7 = leftmost pixel */
} BuiltinIcon;

static const BuiltinIcon BUILTIN_ICONS[] = {
    {"check",   {0x00, 0x01, 0x03, 0x86, 0xCC, 0x78, 0x30, 0x00}},
    {"cross",   {0x81, 0xC3, 0x66, 0x3C, 0x3C, 0x66, 0xC3, 0x81}},
    {"bell",    {0x18, 0x3C, 0x3C, 0x3C, 0x7E, 0xFF, 0x00, 0x18}},
    {"wifi",    {0x00, 0x7E, 0x81, 0x3C, 0x42, 0x18, 0x00, 0x18}},
    {"flame",   {0x10, 0x18, 0x3C, 0x3E, 0x7E, 0x76, 0x3C, 0x18}},
    {"play",    {0x40, 0x60, 0x70, 0x78, 0x78, 0x70, 0x60, 0x40}},
    {"pause",   {0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66}},
    {"battery", {0x00, 0xFE, 0x83, 0xBB, 0xBB, 0x83, 0xFE, 0x00}},
    {"heart",   {0x00, 0x66, 0xFF, 0xFF, 0xFF, 0x7E, 0x3C, 0x18}},
    {"star",    {0x18, 0x18, 0xFF, 0x7E, 0x3C, 0x66, 0xC3, 0x00}},
    {"clock",   {0x3C, 0x42, 0x91, 0x91, 0x9E, 0x81, 0x42, 0x3C}},
    {"sun",     {0x99, 0x42, 0x3C, 0xFF, 0xFF, 0x3C, 0x42, 0x99}},
    {"moon",    {0x1C, 0x30, 0x60, 0x60, 0x60, 0x62, 0x3C, 0x18}},
    {"mail",    {0x00, 0xFF, 0xC3, 0xA5, 0x99, 0x81, 0xFF, 0x00}},
    {"bolt",    {0x0C, 0x18, 0x30, 0x7E, 0x0C, 0x18, 0x30, 0x60}},
    {"music",   {0x0E, 0x0A, 0x0E, 0x0A, 0x6A, 0xEA, 0x6C, 0x00}},
};

static const BuiltinIcon *lookup_icon(const char *name) {
    if (!name || !*name) return NULL;
    size_t count = sizeof(BUILTIN_ICONS) / sizeof(BUILTIN_ICONS[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcasecmp(name, BUILTIN_ICONS[i].name) == 0) return &BUILTIN_ICONS[i];
    }
    return NULL;
}

static void draw_icon_buf(uint8_t *buf, int bw, int bh,
                          const BuiltinIcon *icon, int x, int y, int scale,
                          MarkeeColor c, uint8_t alpha) {
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    for (int ry = 0; ry < 8; ry++) {
        uint8_t row = icon->rows[ry];
        for (int rx = 0; rx < 8; rx++) {
            if (row & (0x80U >> rx)) {
                for (int sy = 0; sy < scale; sy++) {
                    for (int sx = 0; sx < scale; sx++) {
                        put_px_alpha(buf, bw, bh, x + rx * scale + sx, y + ry * scale + sy, c, alpha);
                    }
                }
            }
        }
    }
}

static void draw_gradient_buf(uint8_t *buf, int bw, int bh,
                              int x, int y, int w, int h,
                              MarkeeColor from_c, MarkeeColor to_c,
                              bool vertical, uint8_t alpha) {
    if (w <= 0 || h <= 0) return;
    int cx0 = x < 0 ? 0 : x;
    int cy0 = y < 0 ? 0 : y;
    int64_t ex = (int64_t)x + (int64_t)w;
    int64_t ey = (int64_t)y + (int64_t)h;
    if (ex <= 0 || ey <= 0 || cx0 >= bw || cy0 >= bh) return;
    int cx1 = ex > (int64_t)bw ? bw : (int)ex;
    int cy1 = ey > (int64_t)bh ? bh : (int)ey;
    int denom = vertical ? (h > 1 ? h - 1 : 1) : (w > 1 ? w - 1 : 1);

    for (int py = cy0; py < cy1; py++) {
        for (int px = cx0; px < cx1; px++) {
            double t = vertical ? ((double)((int64_t)py - (int64_t)y) / (double)denom)
                                : ((double)((int64_t)px - (int64_t)x) / (double)denom);
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            MarkeeColor c = {
                (uint8_t)lround((double)from_c.r * (1.0 - t) + (double)to_c.r * t),
                (uint8_t)lround((double)from_c.g * (1.0 - t) + (double)to_c.g * t),
                (uint8_t)lround((double)from_c.b * (1.0 - t) + (double)to_c.b * t)
            };
            put_px_alpha(buf, bw, bh, px, py, c, alpha);
        }
    }
}

/* --- Shape Rasterizers --- */

/* Liang-Barsky clip to [-1, bw] x [-1, bh] so Bresenham never overflows or spins on huge coords. */
static bool clip_line_to_bounds(double *x1, double *y1, double *x2, double *y2, int bw, int bh) {
    double min_x = -1.0, max_x = (double)bw;
    double min_y = -1.0, max_y = (double)bh;
    double dx = *x2 - *x1;
    double dy = *y2 - *y1;
    double p[4] = {-dx, dx, -dy, dy};
    double q[4] = {*x1 - min_x, max_x - *x1, *y1 - min_y, max_y - *y1};
    double t0 = 0.0, t1 = 1.0;

    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0) {
            if (q[i] < 0.0) return false;
        } else {
            double t = q[i] / p[i];
            if (p[i] < 0.0) {
                if (t > t1) return false;
                if (t > t0) t0 = t;
            } else {
                if (t < t0) return false;
                if (t < t1) t1 = t;
            }
        }
    }
    double nx1 = *x1 + t0 * dx;
    double ny1 = *y1 + t0 * dy;
    double nx2 = *x1 + t1 * dx;
    double ny2 = *y1 + t1 * dy;
    *x1 = nx1;
    *y1 = ny1;
    *x2 = nx2;
    *y2 = ny2;
    return true;
}

static void draw_line_buf_a(uint8_t *buf, int bw, int bh,
                            int x1, int y1, int x2, int y2, MarkeeColor c, uint8_t alpha) {
    if (bw <= 0 || bh <= 0) return;
    if (x1 < 0 || x1 >= bw || y1 < 0 || y1 >= bh ||
        x2 < 0 || x2 >= bw || y2 < 0 || y2 >= bh) {
        double fx1 = (double)x1, fy1 = (double)y1;
        double fx2 = (double)x2, fy2 = (double)y2;
        if (!clip_line_to_bounds(&fx1, &fy1, &fx2, &fy2, bw, bh)) return;
        x1 = (int)lround(fx1);
        y1 = (int)lround(fy1);
        x2 = (int)lround(fx2);
        y2 = (int)lround(fy2);
    }

    int64_t dx = (int64_t)x2 - (int64_t)x1;
    if (dx < 0) dx = -dx;
    int sx = (x1 < x2) ? 1 : -1;
    int64_t dy = (int64_t)y2 - (int64_t)y1;
    if (dy > 0) dy = -dy;
    int sy = (y1 < y2) ? 1 : -1;
    int64_t err = dx + dy;

    for (;;) {
        put_px_alpha(buf, bw, bh, x1, y1, c, alpha);
        if (x1 == x2 && y1 == y2) break;
        int64_t e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x1 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y1 += sy;
        }
    }
}

static void draw_line_buf(uint8_t *buf, int bw, int bh,
                          int x1, int y1, int x2, int y2, MarkeeColor c) {
    draw_line_buf_a(buf, bw, bh, x1, y1, x2, y2, c, 255);
}

static bool rect_contains(int px, int py, int x, int y, int w, int h, int radius) {
    int64_t x0 = (int64_t)x, y0 = (int64_t)y;
    int64_t x_end = x0 + (int64_t)w;
    int64_t y_end = y0 + (int64_t)h;
    if ((int64_t)px < x0 || (int64_t)px >= x_end || (int64_t)py < y0 || (int64_t)py >= y_end) {
        return false;
    }
    if (radius <= 0) return true;

    int64_t x1 = x_end - 1;
    int64_t y1 = y_end - 1;
    int64_t rad = (int64_t)radius;
    double r2 = (double)radius * (double)radius + 0.5;

    if ((int64_t)px < x0 + rad && (int64_t)py < y0 + rad) {
        double dx = (double)((int64_t)px - (x0 + rad));
        double dy = (double)((int64_t)py - (y0 + rad));
        return (dx * dx + dy * dy) <= r2;
    }
    if ((int64_t)px > x1 - rad && (int64_t)py < y0 + rad) {
        double dx = (double)((int64_t)px - (x1 - rad));
        double dy = (double)((int64_t)py - (y0 + rad));
        return (dx * dx + dy * dy) <= r2;
    }
    if ((int64_t)px < x0 + rad && (int64_t)py > y1 - rad) {
        double dx = (double)((int64_t)px - (x0 + rad));
        double dy = (double)((int64_t)py - (y1 - rad));
        return (dx * dx + dy * dy) <= r2;
    }
    if ((int64_t)px > x1 - rad && (int64_t)py > y1 - rad) {
        double dx = (double)((int64_t)px - (x1 - rad));
        double dy = (double)((int64_t)py - (y1 - rad));
        return (dx * dx + dy * dy) <= r2;
    }
    return true;
}

static void draw_rect_buf_a(uint8_t *buf, int bw, int bh,
                            int x, int y, int w, int h, int radius,
                            bool has_fill, MarkeeColor fill_c,
                            bool has_stroke, MarkeeColor stroke_c, uint8_t alpha) {
    if (w <= 0 || h <= 0) return;
    int max_r = (w < h ? w : h) / 2;
    if (radius < 0) radius = 0;
    if (radius > max_r) radius = max_r;

    int64_t ex = (int64_t)x + (int64_t)w - 1;
    int64_t ey = (int64_t)y + (int64_t)h - 1;
    if (ex < 0 || ey < 0 || x >= bw || y >= bh) return;
    int cx0 = x < 0 ? 0 : x;
    int cy0 = y < 0 ? 0 : y;
    int cx1 = ex >= (int64_t)bw ? bw - 1 : (int)ex;
    int cy1 = ey >= (int64_t)bh ? bh - 1 : (int)ey;

    for (int py = cy0; py <= cy1; py++) {
        for (int px = cx0; px <= cx1; px++) {
            if (!rect_contains(px, py, x, y, w, h, radius)) continue;

            bool on_edge = !rect_contains(px - 1, py, x, y, w, h, radius) ||
                           !rect_contains(px + 1, py, x, y, w, h, radius) ||
                           !rect_contains(px, py - 1, x, y, w, h, radius) ||
                           !rect_contains(px, py + 1, x, y, w, h, radius);

            if (has_stroke && on_edge) {
                put_px_alpha(buf, bw, bh, px, py, stroke_c, alpha);
            } else if (has_fill) {
                put_px_alpha(buf, bw, bh, px, py, fill_c, alpha);
            }
        }
    }
}

static void draw_rect_buf(uint8_t *buf, int bw, int bh,
                          int x, int y, int w, int h, int radius,
                          bool has_fill, MarkeeColor fill_c,
                          bool has_stroke, MarkeeColor stroke_c) {
    draw_rect_buf_a(buf, bw, bh, x, y, w, h, radius, has_fill, fill_c, has_stroke, stroke_c, 255);
}

static bool oval_contains(int px, int py, double cx, double cy, double rx, double ry) {
    double nx = ((double)px - cx) / rx;
    double ny = ((double)py - cy) / ry;
    return (nx * nx + ny * ny) <= 1.0 + 1e-9;
}

static void draw_oval_buf_a(uint8_t *buf, int bw, int bh,
                            int x, int y, int w, int h,
                            bool has_fill, MarkeeColor fill_c,
                            bool has_stroke, MarkeeColor stroke_c, uint8_t alpha) {
    if (w <= 0 || h <= 0) return;

    int64_t ex = (int64_t)x + (int64_t)w - 1;
    int64_t ey = (int64_t)y + (int64_t)h - 1;
    if (ex < 0 || ey < 0 || x >= bw || y >= bh) return;
    int cx0 = x < 0 ? 0 : x;
    int cy0 = y < 0 ? 0 : y;
    int cx1 = ex >= (int64_t)bw ? bw - 1 : (int)ex;
    int cy1 = ey >= (int64_t)bh ? bh - 1 : (int)ey;

    double cx = (double)x + ((double)w - 1.0) * 0.5;
    double cy = (double)y + ((double)h - 1.0) * 0.5;
    double rx = (double)w * 0.5;
    double ry = (double)h * 0.5;

    for (int py = cy0; py <= cy1; py++) {
        for (int px = cx0; px <= cx1; px++) {
            if (!oval_contains(px, py, cx, cy, rx, ry)) continue;

            bool on_edge = !oval_contains(px - 1, py, cx, cy, rx, ry) ||
                           !oval_contains(px + 1, py, cx, cy, rx, ry) ||
                           !oval_contains(px, py - 1, cx, cy, rx, ry) ||
                           !oval_contains(px, py + 1, cx, cy, rx, ry);

            if (has_stroke && on_edge) {
                put_px_alpha(buf, bw, bh, px, py, stroke_c, alpha);
            } else if (has_fill) {
                put_px_alpha(buf, bw, bh, px, py, fill_c, alpha);
            }
        }
    }
}

typedef struct {
    int x;
    int y;
} IntPoint;

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static void draw_polygon_buf_a(uint8_t *buf, int bw, int bh,
                               const IntPoint *pts, size_t n,
                               bool has_fill, MarkeeColor fill_c,
                               bool has_stroke, MarkeeColor stroke_c, uint8_t alpha) {
    if (!pts || n < 2) return;

    /* 1. Scanline polygon fill (even-odd rule at pixel centers) */
    if (has_fill && n >= 3) {
        int min_y = pts[0].y, max_y = pts[0].y;
        for (size_t i = 1; i < n; i++) {
            if (pts[i].y < min_y) min_y = pts[i].y;
            if (pts[i].y > max_y) max_y = pts[i].y;
        }
        if (min_y < 0) min_y = 0;
        if (max_y >= bh) max_y = bh - 1;

        double *nodes = malloc(n * sizeof(double));
        if (nodes) {
            for (int py = min_y; py <= max_y; py++) {
                double sy = (double)py + 0.5;
                size_t node_count = 0;
                for (size_t i = 0, j = n - 1; i < n; j = i++) {
                    double y1 = (double)pts[i].y + 0.5;
                    double y2 = (double)pts[j].y + 0.5;
                    if ((y1 <= sy && y2 > sy) || (y2 <= sy && y1 > sy)) {
                        double x1 = (double)pts[i].x + 0.5;
                        double x2 = (double)pts[j].x + 0.5;
                        nodes[node_count++] = x1 + ((sy - y1) / (y2 - y1)) * (x2 - x1);
                    }
                }
                qsort(nodes, node_count, sizeof(double), cmp_double);
                for (size_t i = 0; i + 1 < node_count; i += 2) {
                    int x_start = (int)ceil(nodes[i] - 0.5);
                    int x_end = (int)floor(nodes[i + 1] - 0.5);
                    if (x_start < 0) x_start = 0;
                    if (x_end >= bw) x_end = bw - 1;
                    for (int px = x_start; px <= x_end; px++) {
                        put_px_alpha(buf, bw, bh, px, py, fill_c, alpha);
                    }
                }
            }
            free(nodes);
        }
    }

    /* 2. Crisp polygon edges */
    if (has_stroke) {
        for (size_t i = 0; i < n; i++) {
            size_t next = (i + 1) % n;
            draw_line_buf_a(buf, bw, bh, pts[i].x, pts[i].y, pts[next].x, pts[next].y, stroke_c, alpha);
        }
    }
}

/* --- JSON Operation Executor --- */

static int opt_int(const JsonValue *obj, const char *key, int def) {
    int v = def;
    const JsonValue *jv = json_obj_get(obj, key);
    if (jv) json_as_int(jv, &v);
    return v;
}

static bool extract_stroke_and_fill(const JsonValue *obj,
                                    bool *has_stroke, MarkeeColor *stroke_c,
                                    bool *has_fill, MarkeeColor *fill_c,
                                    char *err_buf, size_t err_size) {
    *has_stroke = false;
    *has_fill = false;
    *stroke_c = (MarkeeColor){0, 0, 0};
    *fill_c = (MarkeeColor){0, 0, 0};

    const JsonValue *jcol = json_obj_get(obj, "color");
    if (jcol) {
        if (!parse_json_color(jcol, has_stroke, stroke_c)) {
            snprintf(err_buf, err_size, "invalid 'color' value");
            return false;
        }
    }

    const JsonValue *jfill = json_obj_get(obj, "fill");
    if (jfill) {
        if (jfill->type == JSON_BOOL) {
            if (jfill->u.bval) {
                *has_fill = true;
                *fill_c = *has_stroke ? *stroke_c : (MarkeeColor){255, 255, 255};
            } else {
                *has_fill = false;
            }
        } else {
            if (!parse_json_color(jfill, has_fill, fill_c)) {
                snprintf(err_buf, err_size, "invalid 'fill' value");
                return false;
            }
        }
    }

    /* Support optional standalone r,g,b numeric channels if color/fill not provided */
    const JsonValue *jr = json_obj_get(obj, "r");
    const JsonValue *jg = json_obj_get(obj, "g");
    const JsonValue *jb = json_obj_get(obj, "b");
    if (!*has_stroke && !*has_fill && (jr || jg || jb)) {
        int r = opt_int(obj, "r", 0);
        int g = opt_int(obj, "g", 0);
        int b = opt_int(obj, "b", 0);
        if (r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255) {
            snprintf(err_buf, err_size, "r, g, b must be in 0..255");
            return false;
        }
        *has_stroke = true;
        *stroke_c = (MarkeeColor){(uint8_t)r, (uint8_t)g, (uint8_t)b};
    }

    return true;
}

/* True if the op names any color at all (color, fill, or r/g/b), even an explicit "none". */
static bool op_specifies_color(const JsonValue *obj) {
    return json_obj_get(obj, "color") || json_obj_get(obj, "fill") ||
           json_obj_get(obj, "r") || json_obj_get(obj, "g") || json_obj_get(obj, "b");
}

/* For outline shapes: when no color keys are given at all, default to a white outline
 * (matching line/text), instead of silently drawing nothing. */
static void default_white_stroke(const JsonValue *obj, bool *has_stroke, MarkeeColor *stroke_c) {
    if (!op_specifies_color(obj)) {
        *has_stroke = true;
        *stroke_c = (MarkeeColor){255, 255, 255};
    }
}

/* Base64 decoder for embedded GIF payloads in /draw.
 * Accepts optional "data:...;base64," URI prefix, standard (+/) or URL-safe (-_) alphabet,
 * and ignores ASCII whitespace. Caller frees *out_buf. */
static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static bool decode_base64(const char *s, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (!s || !*s) return false;

    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    if (strncasecmp(s, "data:", 5) == 0) {
        const char *comma = strchr(s, ',');
        if (!comma) return false;
        s = comma + 1;
    }

    size_t slen = strlen(s);
    size_t max_out = (slen / 4 + 1) * 3;
    if (max_out == 0) return false;
    uint8_t *buf = malloc(max_out);
    if (!buf) return false;

    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    bool seen_pad = false;

    for (size_t i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') {
            seen_pad = true;
            continue;
        }
        if (seen_pad) {
            free(buf);
            return false;
        }
        int v = b64_val(c);
        if (v < 0) {
            free(buf);
            return false;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= MARKEE_MAX_BODY_BYTES) {
                free(buf);
                return false;
            }
            buf[n++] = (uint8_t)((acc >> bits) & 0xFFU);
        }
    }

    /* A single dangling base64 sextet (6 bits) is never valid. */
    if (n == 0 || bits == 6) {
        free(buf);
        return false;
    }

    *out_buf = buf;
    *out_len = n;
    return true;
}

/* Composite an RGBA32 image onto an RGB24 buffer at (place_x, place_y), clipped to (bw, bh).
 * If has_fill is true, alpha is blended against fill_c; otherwise against the existing pixel. */
static void blit_rgba_buf(uint8_t *buf, int bw, int bh,
                          const uint8_t *rgba, int iw, int ih,
                          int place_x, int place_y,
                          bool has_fill, MarkeeColor fill_c) {
    int64_t ex = (int64_t)place_x + (int64_t)iw;
    int64_t ey = (int64_t)place_y + (int64_t)ih;
    int clip_x0 = place_x > 0 ? place_x : 0;
    int clip_y0 = place_y > 0 ? place_y : 0;
    int clip_x1 = ex < (int64_t)bw ? (int)ex : bw;
    int clip_y1 = ey < (int64_t)bh ? (int)ey : bh;
    if (ex <= 0 || ey <= 0 || clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return;

    for (int dy = clip_y0; dy < clip_y1; dy++) {
        int sy = dy - place_y;
        const uint8_t *src_row = rgba + (size_t)sy * (size_t)iw * 4;
        uint8_t *dst_row = buf + (size_t)dy * (size_t)bw * 3;
        for (int dx = clip_x0; dx < clip_x1; dx++) {
            int sx = dx - place_x;
            uint32_t sr = src_row[(size_t)sx * 4 + 0];
            uint32_t sg = src_row[(size_t)sx * 4 + 1];
            uint32_t sb = src_row[(size_t)sx * 4 + 2];
            uint32_t sa = src_row[(size_t)sx * 4 + 3];
            uint8_t *dp = dst_row + (size_t)dx * 3;
            if (sa == 255U) {
                dp[0] = (uint8_t)sr;
                dp[1] = (uint8_t)sg;
                dp[2] = (uint8_t)sb;
            } else if (has_fill) {
                uint32_t inv = 255U - sa;
                dp[0] = (uint8_t)((sr * sa + (uint32_t)fill_c.r * inv + 127U) / 255U);
                dp[1] = (uint8_t)((sg * sa + (uint32_t)fill_c.g * inv + 127U) / 255U);
                dp[2] = (uint8_t)((sb * sa + (uint32_t)fill_c.b * inv + 127U) / 255U);
            } else if (sa > 0U) {
                uint32_t inv = 255U - sa;
                dp[0] = (uint8_t)((sr * sa + (uint32_t)dp[0] * inv + 127U) / 255U);
                dp[1] = (uint8_t)((sg * sa + (uint32_t)dp[1] * inv + 127U) / 255U);
                dp[2] = (uint8_t)((sb * sa + (uint32_t)dp[2] * inv + 127U) / 255U);
            }
        }
    }
}

typedef struct {
    MarkeeGif *gifs[MARKEE_MAX_GIF_LAYERS];
    size_t count;
} StagedGifs;

static void staged_gifs_clear(StagedGifs *sg) {
    for (size_t i = 0; i < sg->count; i++) {
        gif_free(sg->gifs[i]);
        sg->gifs[i] = NULL;
    }
    sg->count = 0;
}

static bool extract_alpha(const JsonValue *obj, uint8_t *out_alpha,
                          char *err_buf, size_t err_size) {
    *out_alpha = 255;
    const JsonValue *ja = json_obj_get(obj, "alpha");
    if (!ja || ja->type == JSON_NULL) return true;
    double a = 1.0;
    if (!json_as_double(ja, &a) || a < 0.0 || a > 1.0) {
        snprintf(err_buf, err_size, "'alpha' must be a number between 0.0 and 1.0");
        return false;
    }
    *out_alpha = (uint8_t)lround(a * 255.0);
    return true;
}

typedef struct {
    MarkeeDisplay *disp;
    uint8_t *buf;
    uint8_t *static_bg;
    int bw;
    int bh;
    size_t frame_bytes;
    MarkeeScrollState *scroll_state;
    MarkeeWidgetState *widget_state;
    StagedGifs *staged_gifs;
} DrawStage;

static bool exec_op_text(DrawStage *st, const JsonValue *obj, char *err_buf, size_t err_size) {
    const char *text = json_as_string(json_obj_get(obj, "text"));
    if (!text) {
        snprintf(err_buf, err_size, "'text' op requires string field 'text'");
        return false;
    }
    const JsonValue *jx = json_obj_get(obj, "x");
    const JsonValue *jw = json_obj_get(obj, "w");
    int x = opt_int(obj, "x", 0);
    int y = opt_int(obj, "y", 0);
    int box_w = opt_int(obj, "w", 0);
    const char *font = json_as_string(json_obj_get(obj, "font"));
    if (!font || !*font) font = "6x8";

    const char *align = json_as_string(json_obj_get(obj, "align"));
    int align_mode = 0; /* 0 = left, 1 = center, 2 = right */
    if (align && *align) {
        if (strcasecmp(align, "left") == 0) align_mode = 0;
        else if (strcasecmp(align, "center") == 0 || strcasecmp(align, "middle") == 0) align_mode = 1;
        else if (strcasecmp(align, "right") == 0) align_mode = 2;
        else {
            snprintf(err_buf, err_size,
                     "'text' op 'align' must be 'left', 'center', or 'right'");
            return false;
        }
    }

    /* scroll: true = forever, false/0 = static, N = N passes then rest left-aligned */
    bool scroll = false;
    int scroll_loops = 0;
    const JsonValue *jscroll = json_obj_get(obj, "scroll");
    if (jscroll && jscroll->type == JSON_BOOL) {
        scroll = jscroll->u.bval;
    } else if (jscroll && jscroll->type != JSON_NULL) {
        double n = jscroll->type == JSON_NUMBER ? jscroll->u.nval : -1.0;
        /* in range (NaN fails) and whole: no fractional part above floor(n) */
        if (!(n >= 0.0 && n <= MARKEE_SCROLL_MAX_LOOPS) || n > floor(n)) {
            snprintf(err_buf, err_size,
                     "'text' op 'scroll' must be true, false, or a whole number of passes 0..%d",
                     MARKEE_SCROLL_MAX_LOOPS);
            return false;
        }
        scroll_loops = (int)n;
        scroll = scroll_loops > 0;
    }

    double speed = 24.0;
    const JsonValue *jspeed = json_obj_get(obj, "speed");
    if (jspeed && (!json_as_double(jspeed, &speed) || !(speed > 0.0 && speed <= MARKEE_SCROLL_MAX_SPEED))) {
        snprintf(err_buf, err_size, "'text' op 'speed' must be a number in (0, %d] px/s",
                 (int)MARKEE_SCROLL_MAX_SPEED);
        return false;
    }

    bool has_clip = false;
    int clip_x = 0, clip_y = 0, clip_w = st->bw, clip_h = st->bh;
    const JsonValue *jclip = json_obj_get(obj, "clip");
    if (jclip && jclip->type != JSON_NULL) {
        if (jclip->type != JSON_ARRAY || jclip->u.arr.count != 4 ||
            !json_as_int(jclip->u.arr.items[0], &clip_x) ||
            !json_as_int(jclip->u.arr.items[1], &clip_y) ||
            !json_as_int(jclip->u.arr.items[2], &clip_w) ||
            !json_as_int(jclip->u.arr.items[3], &clip_h) ||
            clip_w <= 0 || clip_h <= 0) {
            snprintf(err_buf, err_size,
                     "'text' op 'clip' must be a [x, y, w, h] array with w > 0 and h > 0");
            return false;
        }
        has_clip = true;
    }

    int tw = draw_measure_text(text, font);
    if (align_mode == 1) {
        if (has_clip) x = clip_x + (clip_w - tw) / 2;
        else if (jw && box_w > 0) x = x + (box_w - tw) / 2;
        else if (!jx) x = (st->bw - tw) / 2;
        else x = x - tw / 2;
    } else if (align_mode == 2) {
        if (has_clip) x = clip_x + clip_w - tw;
        else if (jw && box_w > 0) x = x + box_w - tw;
        else if (!jx) x = st->bw - tw;
        else x = x - tw;
    }

    bool hs = false, hf = false;
    MarkeeColor sc, fc;
    if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
    MarkeeColor c = hs ? sc : (hf ? fc : (MarkeeColor){255, 255, 255});

    if (scroll && strlen(text) >= sizeof(st->scroll_state->text)) {
        snprintf(err_buf, err_size, "'text' op with 'scroll' allows at most %zu bytes of text",
                 sizeof(st->scroll_state->text) - 1);
        return false;
    }

    if (scroll) {
        /* Snapshot current staged framebuffer so prior shapes stay underneath scrolling text */
        if (st->scroll_state->bg_pixels) {
            memcpy(st->scroll_state->bg_pixels, st->buf, st->frame_bytes);
        }
        st->scroll_state->active = true;
        st->scroll_state->has_start_time = false;
        snprintf(st->scroll_state->text, sizeof(st->scroll_state->text), "%s", text);
        snprintf(st->scroll_state->font, sizeof(st->scroll_state->font), "%s", font);
        st->scroll_state->start_x = x;
        st->scroll_state->y = y;
        st->scroll_state->text_w = draw_measure_text(text, font);
        st->scroll_state->r = c.r;
        st->scroll_state->g = c.g;
        st->scroll_state->b = c.b;
        st->scroll_state->speed = speed;
        st->scroll_state->loops = scroll_loops;
        st->scroll_state->has_clip = has_clip;
        st->scroll_state->clip_x = clip_x;
        st->scroll_state->clip_y = clip_y;
        st->scroll_state->clip_w = clip_w;
        st->scroll_state->clip_h = clip_h;
    } else {
        st->scroll_state->active = false;
        st->scroll_state->has_start_time = false;
        draw_render_text_buf_clipped(st->static_bg, st->bw, st->bh, x, y, text, font, c,
                                     clip_x, clip_y, clip_w, clip_h);
    }

    draw_render_text_buf_clipped(st->buf, st->bw, st->bh, x, y, text, font, c,
                                 clip_x, clip_y, clip_w, clip_h);
    return true;
}

static bool exec_op_image(DrawStage *st, const JsonValue *obj, char *err_buf, size_t err_size) {
    const char *b64 = json_as_string(json_obj_get(obj, "data"));
    if (!b64 || !*b64) {
        snprintf(err_buf, err_size, "'image' op requires base64 string field 'data'");
        return false;
    }

    int x = opt_int(obj, "x", 0);
    int y = opt_int(obj, "y", 0);

    bool has_fill = false;
    MarkeeColor fill_c = {0, 0, 0};
    const JsonValue *jfill = json_obj_get(obj, "fill");
    if (jfill && !parse_json_color(jfill, &has_fill, &fill_c)) {
        snprintf(err_buf, err_size, "invalid 'fill' value for 'image' op");
        return false;
    }

    uint8_t *img_bytes = NULL;
    size_t img_len = 0;
    if (!decode_base64(b64, &img_bytes, &img_len)) {
        snprintf(err_buf, err_size, "'image' op contains invalid base64 in 'data'");
        return false;
    }

    if (display_has_png_magic(img_bytes, img_len)) {
        /* Static PNG: 'loop' is safely ignored if specified. */
        uint8_t *rgba = NULL;
        int iw = 0, ih = 0;
        bool ok_png = display_decode_png_rgba(st->disp, img_bytes, img_len, &rgba, &iw, &ih);
        free(img_bytes);
        if (!ok_png) {
            snprintf(err_buf, err_size, "invalid PNG data in 'image' op");
            return false;
        }
        blit_rgba_buf(st->buf, st->bw, st->bh, rgba, iw, ih, x, y, has_fill, fill_c);
        blit_rgba_buf(st->static_bg, st->bw, st->bh, rgba, iw, ih, x, y, has_fill, fill_c);
        free(rgba);
        return true;
    }

    if (gif_has_magic(img_bytes, img_len)) {
        int loop_override = -1;
        const JsonValue *jloop = json_obj_get(obj, "loop");
        if (jloop && jloop->type != JSON_NULL) {
            if (jloop->type == JSON_BOOL) {
                loop_override = jloop->u.bval ? 0 : 1;
            } else if (jloop->type == JSON_NUMBER) {
                double d = jloop->u.nval;
                if (d != (double)(long)d || d < 0.0 || d > 2147483647.0) {
                    free(img_bytes);
                    snprintf(err_buf, err_size,
                             "'image' op 'loop' must be a non-negative integer (0 = infinite)");
                    return false;
                }
                loop_override = (int)d;
            } else {
                free(img_bytes);
                snprintf(err_buf, err_size,
                         "'image' op 'loop' must be a non-negative integer (0 = infinite)");
                return false;
            }
        }

        MarkeeGif *gif = NULL;
        bool decoded = gif_decode_placed(img_bytes, img_len, st->bw, st->bh, x, y,
                                         has_fill, fill_c.r, fill_c.g, fill_c.b,
                                         &gif, err_buf, err_size);
        free(img_bytes);
        if (!decoded) {
            return false;
        }

        if (loop_override >= 0) {
            gif->loop_count = (gif->frame_count <= 1) ? 1 : loop_override;
        }

        gif_blit_frame(gif, 0, st->buf, st->bw, st->bh);

        if (gif->frame_count > 1 && gif->width > 0 && gif->height > 0) {
            if (st->staged_gifs->count >= MARKEE_MAX_GIF_LAYERS) {
                gif_free(gif);
                snprintf(err_buf, err_size,
                         "at most %d animated 'image' ops are supported per /draw batch",
                         MARKEE_MAX_GIF_LAYERS);
                return false;
            }
            st->staged_gifs->gifs[st->staged_gifs->count++] = gif;
        } else {
            /* Static 1-frame GIF (or completely off-screen): bake into static background. */
            gif_blit_frame(gif, 0, st->static_bg, st->bw, st->bh);
            gif_free(gif);
        }
        return true;
    }

    free(img_bytes);
    snprintf(err_buf, err_size, "'image' op 'data' must be a valid PNG or GIF image");
    return false;
}

static bool exec_op_progress(DrawStage *st, const JsonValue *obj, char *err_buf, size_t err_size) {
    int x = opt_int(obj, "x", 0);
    int y = opt_int(obj, "y", st->bh > 4 ? st->bh - 4 : 0);
    int w = opt_int(obj, "w", st->bw);
    int h = opt_int(obj, "h", 4);
    double val = 0.0;
    const JsonValue *jval = json_obj_get(obj, "value");
    if (!jval || !json_as_double(jval, &val)) {
        snprintf(err_buf, err_size, "'progress' op requires numeric field 'value'");
        return false;
    }
    double maxv = 1.0;
    const JsonValue *jmax = json_obj_get(obj, "max");
    if (jmax && json_as_double(jmax, &maxv) && maxv <= 0.0) maxv = 1.0;
    if (!jmax && val > 1.0) maxv = 100.0; /* auto-accept 0..100 percentage if max omitted */
    double frac = val / maxv;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;

    bool hs = false, hf = false;
    MarkeeColor sc, fc;
    if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
    MarkeeColor bar_c = hs ? sc : (hf ? fc : (MarkeeColor){0, 220, 90});

    bool has_bg = false;
    MarkeeColor bg_c = {24, 26, 32};
    const JsonValue *jbg = json_obj_get(obj, "bg");
    if (jbg && !parse_json_color(jbg, &has_bg, &bg_c)) {
        snprintf(err_buf, err_size, "invalid 'bg' color for 'progress' op");
        return false;
    }
    if (!jbg) has_bg = true;

    bool has_border = false;
    MarkeeColor border_c = {0, 0, 0};
    const JsonValue *jbdr = json_obj_get(obj, "border");
    if (jbdr && !parse_json_color(jbdr, &has_border, &border_c)) {
        snprintf(err_buf, err_size, "invalid 'border' color for 'progress' op");
        return false;
    }

    if (w > 0 && h > 0) {
        if (has_bg) {
            draw_rect_buf(st->buf, st->bw, st->bh, x, y, w, h, 0, true, bg_c, false, bg_c);
            draw_rect_buf(st->static_bg, st->bw, st->bh, x, y, w, h, 0, true, bg_c, false, bg_c);
        }
        int ix = has_border ? x + 1 : x;
        int iy = has_border ? y + 1 : y;
        int iw = has_border ? w - 2 : w;
        int ih = has_border ? h - 2 : h;
        int fill_w = (iw > 0) ? (int)lround(frac * (double)iw) : 0;
        if (fill_w > 0 && ih > 0) {
            draw_rect_buf(st->buf, st->bw, st->bh, ix, iy, fill_w, ih, 0, true, bar_c, false, bar_c);
            draw_rect_buf(st->static_bg, st->bw, st->bh, ix, iy, fill_w, ih, 0, true, bar_c, false, bar_c);
        }
        if (has_border) {
            draw_rect_buf(st->buf, st->bw, st->bh, x, y, w, h, 0, false, border_c, true, border_c);
            draw_rect_buf(st->static_bg, st->bw, st->bh, x, y, w, h, 0, false, border_c, true, border_c);
        }
    }
    return true;
}

static bool exec_op_sparkline(DrawStage *st, const JsonValue *obj, char *err_buf, size_t err_size) {
    const JsonValue *jvals = json_obj_get(obj, "values");
    if (!jvals || jvals->type != JSON_ARRAY || jvals->u.arr.count == 0) {
        snprintf(err_buf, err_size, "'sparkline' requires non-empty numeric 'values' array");
        return false;
    }
    size_t n = jvals->u.arr.count;
    if (n > 256) {
        snprintf(err_buf, err_size, "'sparkline' supports at most 256 values");
        return false;
    }
    double vals[256];
    double vmin = 0.0, vmax = 0.0;
    for (size_t i = 0; i < n; i++) {
        if (!json_as_double(jvals->u.arr.items[i], &vals[i])) {
            snprintf(err_buf, err_size, "all 'sparkline' values must be numbers");
            return false;
        }
        if (i == 0 || vals[i] < vmin) vmin = vals[i];
        if (i == 0 || vals[i] > vmax) vmax = vals[i];
    }
    const JsonValue *jmin = json_obj_get(obj, "min");
    const JsonValue *jmax = json_obj_get(obj, "max");
    if (jmin) json_as_double(jmin, &vmin);
    if (jmax) json_as_double(jmax, &vmax);
    double span = vmax - vmin;
    if (span <= 1e-9) span = 1.0;

    int x = opt_int(obj, "x", 0);
    int y = opt_int(obj, "y", 0);
    int w = opt_int(obj, "w", st->bw);
    int h = opt_int(obj, "h", st->bh);

    bool hs = false, hf = false;
    MarkeeColor sc, fc;
    if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
    MarkeeColor line_c = hs ? sc : (hf ? fc : (MarkeeColor){0, 220, 255});

    const char *style = json_as_string(json_obj_get(obj, "style"));
    bool bars = (style && strcasecmp(style, "bars") == 0);

    if (w > 0 && h > 0) {
        int prev_px = 0, prev_py = 0;
        for (size_t i = 0; i < n; i++) {
            double norm = (vals[i] - vmin) / span;
            if (norm < 0.0) norm = 0.0;
            if (norm > 1.0) norm = 1.0;
            int px = (n == 1) ? x : x + (int)lround((double)i * (double)(w - 1) / (double)(n - 1));
            int py = y + h - 1 - (int)lround(norm * (double)(h - 1));
            if (bars) {
                draw_line_buf(st->buf, st->bw, st->bh, px, y + h - 1, px, py, line_c);
                draw_line_buf(st->static_bg, st->bw, st->bh, px, y + h - 1, px, py, line_c);
            } else {
                if (hf) {
                    draw_line_buf(st->buf, st->bw, st->bh, px, y + h - 1, px, py, fc);
                    draw_line_buf(st->static_bg, st->bw, st->bh, px, y + h - 1, px, py, fc);
                }
                if (i > 0) {
                    draw_line_buf(st->buf, st->bw, st->bh, prev_px, prev_py, px, py, line_c);
                    draw_line_buf(st->static_bg, st->bw, st->bh, prev_px, prev_py, px, py, line_c);
                } else {
                    put_px_buf(st->buf, st->bw, st->bh, px, py, line_c);
                    put_px_buf(st->static_bg, st->bw, st->bh, px, py, line_c);
                }
            }
            prev_px = px;
            prev_py = py;
        }
    }
    return true;
}

static bool exec_op_widget(DrawStage *st, bool is_countdown, const JsonValue *obj,
                           char *err_buf, size_t err_size) {
    double duration = 0.0;
    if (is_countdown) {
        const JsonValue *jsec = json_obj_get(obj, "seconds");
        if (!jsec || !json_as_double(jsec, &duration) || !(duration > 0.0) || duration > 359999.0) {
            snprintf(err_buf, err_size, "'countdown' requires numeric 'seconds' > 0");
            return false;
        }
    }

    const JsonValue *jx = json_obj_get(obj, "x");
    int x = opt_int(obj, "x", 0);
    const char *font = json_as_string(json_obj_get(obj, "font"));
    if (!font || !*font) font = "6x8";
    FontStyle wfs = resolve_font(font);
    int glyph_h = (wfs == FONT_4X6) ? 5 : (wfs == FONT_8X8 ? 9 : 7);
    int def_y = (st->bh - glyph_h) / 2;
    if (def_y < 0) def_y = 0;
    int y = opt_int(obj, "y", def_y);

    int align_mode = jx ? 0 : 1; /* default centered if x omitted */
    const char *align = json_as_string(json_obj_get(obj, "align"));
    if (align && *align) {
        if (strcasecmp(align, "left") == 0) align_mode = 0;
        else if (strcasecmp(align, "center") == 0 || strcasecmp(align, "middle") == 0) align_mode = 1;
        else if (strcasecmp(align, "right") == 0) align_mode = 2;
        else {
            snprintf(err_buf, err_size, "invalid 'align' (expected left, center, or right)");
            return false;
        }
    }

    bool hs = false, hf = false;
    MarkeeColor sc, fc;
    if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
    MarkeeColor col = hs ? sc : (hf ? fc : (is_countdown ? (MarkeeColor){255, 191, 0}
                                                         : (MarkeeColor){255, 244, 224}));

    MarkeeColor done_c = {0, 255, 120};
    bool has_done_c = false;
    const JsonValue *jdc = json_obj_get(obj, "done_color");
    if (jdc && !parse_json_color(jdc, &has_done_c, &done_c)) {
        snprintf(err_buf, err_size, "invalid 'done_color' for 'countdown'");
        return false;
    }

    MarkeeColor bar_c = col;
    bool has_bar_c = false;
    const JsonValue *jbc = json_obj_get(obj, "bar_color");
    if (jbc && !parse_json_color(jbc, &has_bar_c, &bar_c)) {
        snprintf(err_buf, err_size, "invalid 'bar_color' for 'countdown'");
        return false;
    }

    bool show_bar = false;
    const JsonValue *jbar = json_obj_get(obj, "bar");
    if (jbar) json_as_bool(jbar, &show_bar);

    int done_sound_id = 0;
    const JsonValue *jsnd = json_obj_get(obj, "sound");
    if (jsnd && jsnd->type != JSON_NULL) {
        if (jsnd->type == JSON_NUMBER) {
            int sid = (int)jsnd->u.nval;
            if (sid >= 1 && sid <= MARKEE_ALERT_COUNT) done_sound_id = sid;
        } else if (jsnd->type == JSON_STRING) {
            done_sound_id = audio_parse_alert_id(jsnd->u.sval);
        }
        if (done_sound_id <= 0) {
            snprintf(err_buf, err_size, "invalid 'sound' (valid: 1..3 or ding, chime, bell)");
            return false;
        }
    }

    const char *fmt = json_as_string(json_obj_get(obj, "format"));
    const char *dtxt = json_as_string(json_obj_get(obj, "done_text"));

    MarkeeWidgetState *W = st->widget_state;
    W->type = is_countdown ? MARKEE_WIDGET_COUNTDOWN : MARKEE_WIDGET_CLOCK;
    W->x = x;
    W->y = y;
    W->has_x = (jx != NULL);
    W->align = align_mode;
    snprintf(W->font, sizeof(W->font), "%s", font);
    snprintf(W->format, sizeof(W->format), "%s", (fmt && *fmt) ? fmt : "24h");
    W->r = col.r;
    W->g = col.g;
    W->b = col.b;
    W->done_r = done_c.r;
    W->done_g = done_c.g;
    W->done_b = done_c.b;
    snprintf(W->done_text, sizeof(W->done_text), "%s", (dtxt && *dtxt) ? dtxt : "00:00");
    W->duration_sec = duration;
    W->has_start_time = false;
    W->show_bar = show_bar;
    W->bar_r = bar_c.r;
    W->bar_g = bar_c.g;
    W->bar_b = bar_c.b;
    W->done_sound_id = done_sound_id;
    W->done_fired = false;

    /* Render immediate initial frame onto staged buf */
    char initial[32] = {0};
    if (is_countdown) {
        int total_sec = (int)ceil(duration);
        int hrs = total_sec / 3600;
        int mins = (total_sec % 3600) / 60;
        int secs = total_sec % 60;
        if (hrs > 0) snprintf(initial, sizeof(initial), "%d:%02d:%02d", hrs, mins, secs);
        else snprintf(initial, sizeof(initial), "%02d:%02d", mins, secs);
    } else {
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        if (strcmp(W->format, "24hm") == 0) strftime(initial, sizeof(initial), "%H:%M", &lt);
        else if (strcmp(W->format, "12h") == 0) strftime(initial, sizeof(initial), "%I:%M:%S", &lt);
        else if (strcmp(W->format, "12hm") == 0) strftime(initial, sizeof(initial), "%I:%M", &lt);
        else strftime(initial, sizeof(initial), "%H:%M:%S", &lt);
    }
    int tw = draw_measure_text(initial, font);
    int tx = x;
    if (align_mode == 1) tx = jx ? (x - tw / 2) : ((st->bw - tw) / 2);
    else if (align_mode == 2) tx = jx ? (x - tw) : (st->bw - tw);
    draw_render_text_buf(st->buf, st->bw, st->bh, tx, y, initial, font, col);
    if (is_countdown && show_bar && st->bh >= 2) {
        draw_rect_buf(st->buf, st->bw, st->bh, 0, st->bh - 2, st->bw, 2, 0, true, bar_c, false, bar_c);
    }
    return true;
}

static bool exec_single_op_buf(DrawStage *st, const JsonValue *obj,
                               char *err_buf, size_t err_size) {
    uint8_t *buf = st->buf;
    uint8_t *static_bg = st->static_bg;
    int bw = st->bw;
    int bh = st->bh;

    if (!obj || obj->type != JSON_OBJECT) {
        snprintf(err_buf, err_size, "each draw operation must be a JSON object");
        return false;
    }

    const char *op = json_as_string(json_obj_get(obj, "op"));
    if (!op || !*op) {
        snprintf(err_buf, err_size, "missing required string field 'op'");
        return false;
    }

    uint8_t alpha = 255;
    if (!extract_alpha(obj, &alpha, err_buf, err_size)) return false;

    if (strcasecmp(op, "clear") == 0) {
        bool has_c = false;
        MarkeeColor c = {0, 0, 0};
        const JsonValue *jcol = json_obj_get(obj, "color");
        if (!jcol) jcol = json_obj_get(obj, "fill");
        if (jcol && !parse_json_color(jcol, &has_c, &c)) {
            snprintf(err_buf, err_size, "invalid color for 'clear'");
            return false;
        }
        st->scroll_state->active = false;
        st->scroll_state->has_start_time = false;
        st->widget_state->type = MARKEE_WIDGET_NONE;
        st->widget_state->has_start_time = false;
        staged_gifs_clear(st->staged_gifs);
        for (size_t i = 0; i < st->frame_bytes; i += 3) {
            buf[i + 0] = c.r;
            buf[i + 1] = c.g;
            buf[i + 2] = c.b;
            static_bg[i + 0] = c.r;
            static_bg[i + 1] = c.g;
            static_bg[i + 2] = c.b;
        }
        return true;
    }

    if (strcasecmp(op, "pixel") == 0) {
        int x = opt_int(obj, "x", 0);
        int y = opt_int(obj, "y", 0);
        bool hs = false, hf = false;
        MarkeeColor sc, fc;
        if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
        if (hs) {
            put_px_alpha(buf, bw, bh, x, y, sc, alpha);
            put_px_alpha(static_bg, bw, bh, x, y, sc, alpha);
        } else if (hf) {
            put_px_alpha(buf, bw, bh, x, y, fc, alpha);
            put_px_alpha(static_bg, bw, bh, x, y, fc, alpha);
        } else if (!op_specifies_color(obj)) {
            MarkeeColor w = {255, 255, 255};
            put_px_alpha(buf, bw, bh, x, y, w, alpha);
            put_px_alpha(static_bg, bw, bh, x, y, w, alpha);
        } /* else: explicit "none"/null color -> nothing to draw */
        return true;
    }

    if (strcasecmp(op, "line") == 0) {
        int x1 = opt_int(obj, "x1", 0);
        int y1 = opt_int(obj, "y1", 0);
        int x2 = opt_int(obj, "x2", 0);
        int y2 = opt_int(obj, "y2", 0);
        bool hs = false, hf = false;
        MarkeeColor sc, fc;
        if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
        MarkeeColor c = hs ? sc : (hf ? fc : (MarkeeColor){255, 255, 255});
        draw_line_buf_a(buf, bw, bh, x1, y1, x2, y2, c, alpha);
        draw_line_buf_a(static_bg, bw, bh, x1, y1, x2, y2, c, alpha);
        return true;
    }

    if (strcasecmp(op, "rect") == 0) {
        int x = opt_int(obj, "x", 0);
        int y = opt_int(obj, "y", 0);
        int w = opt_int(obj, "w", 0);
        int h = opt_int(obj, "h", 0);
        int radius = opt_int(obj, "radius", 0);
        bool hs = false, hf = false;
        MarkeeColor sc, fc;
        if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
        default_white_stroke(obj, &hs, &sc);
        draw_rect_buf_a(buf, bw, bh, x, y, w, h, radius, hf, fc, hs, sc, alpha);
        draw_rect_buf_a(static_bg, bw, bh, x, y, w, h, radius, hf, fc, hs, sc, alpha);
        return true;
    }

    if (strcasecmp(op, "oval") == 0) {
        int x = opt_int(obj, "x", 0);
        int y = opt_int(obj, "y", 0);
        int w = opt_int(obj, "w", 0);
        int h = opt_int(obj, "h", 0);
        bool hs = false, hf = false;
        MarkeeColor sc, fc;
        if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
        default_white_stroke(obj, &hs, &sc);
        draw_oval_buf_a(buf, bw, bh, x, y, w, h, hf, fc, hs, sc, alpha);
        draw_oval_buf_a(static_bg, bw, bh, x, y, w, h, hf, fc, hs, sc, alpha);
        return true;
    }

    if (strcasecmp(op, "polygon") == 0) {
        const JsonValue *jpts = json_obj_get(obj, "points");
        if (!jpts || jpts->type != JSON_ARRAY || jpts->u.arr.count < 2) {
            snprintf(err_buf, err_size, "'polygon' requires 'points' array with at least 2 [x,y] pairs");
            return false;
        }
        size_t n = jpts->u.arr.count;
        if (n > 256) {
            snprintf(err_buf, err_size, "'polygon' supports at most 256 points");
            return false;
        }

        IntPoint *pts = malloc(n * sizeof(IntPoint));
        if (!pts) {
            snprintf(err_buf, err_size, "out of memory");
            return false;
        }
        for (size_t i = 0; i < n; i++) {
            const JsonValue *pair = jpts->u.arr.items[i];
            if (!pair || pair->type != JSON_ARRAY || pair->u.arr.count != 2 ||
                !json_as_int(pair->u.arr.items[0], &pts[i].x) ||
                !json_as_int(pair->u.arr.items[1], &pts[i].y)) {
                free(pts);
                snprintf(err_buf, err_size, "each polygon point must be a [x, y] number pair");
                return false;
            }
        }

        bool hs = false, hf = false;
        MarkeeColor sc, fc;
        if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) {
            free(pts);
            return false;
        }
        default_white_stroke(obj, &hs, &sc);
        draw_polygon_buf_a(buf, bw, bh, pts, n, hf, fc, hs, sc, alpha);
        draw_polygon_buf_a(static_bg, bw, bh, pts, n, hf, fc, hs, sc, alpha);
        free(pts);
        return true;
    }

    if (strcasecmp(op, "text") == 0) {
        return exec_op_text(st, obj, err_buf, err_size);
    }
    if (strcasecmp(op, "image") == 0) {
        return exec_op_image(st, obj, err_buf, err_size);
    }
    if (strcasecmp(op, "progress") == 0) {
        return exec_op_progress(st, obj, err_buf, err_size);
    }
    if (strcasecmp(op, "sparkline") == 0) {
        return exec_op_sparkline(st, obj, err_buf, err_size);
    }
    if (strcasecmp(op, "clock") == 0 || strcasecmp(op, "countdown") == 0) {
        return exec_op_widget(st, strcasecmp(op, "countdown") == 0, obj, err_buf, err_size);
    }

    if (strcasecmp(op, "icon") == 0) {
        const char *name = json_as_string(json_obj_get(obj, "name"));
        const BuiltinIcon *icon = lookup_icon(name);
        if (!icon) {
            snprintf(err_buf, err_size,
                     "unknown icon '%s' (supported: check, cross, bell, wifi, flame, play, pause, battery, heart, star, clock, sun, moon, mail, bolt, music)",
                     name ? name : "");
            return false;
        }
        int x = opt_int(obj, "x", 0);
        int y = opt_int(obj, "y", 0);
        int scale = opt_int(obj, "scale", 1);
        if (scale < 1 || scale > 4) {
            snprintf(err_buf, err_size, "'icon' op 'scale' must be an integer 1..4");
            return false;
        }
        bool hs = false, hf = false;
        MarkeeColor sc, fc;
        if (!extract_stroke_and_fill(obj, &hs, &sc, &hf, &fc, err_buf, err_size)) return false;
        MarkeeColor c = hs ? sc : (hf ? fc : (MarkeeColor){255, 255, 255});
        draw_icon_buf(buf, bw, bh, icon, x, y, scale, c, alpha);
        draw_icon_buf(static_bg, bw, bh, icon, x, y, scale, c, alpha);
        return true;
    }

    if (strcasecmp(op, "gradient") == 0) {
        int x = opt_int(obj, "x", 0);
        int y = opt_int(obj, "y", 0);
        int w = opt_int(obj, "w", bw);
        int h = opt_int(obj, "h", bh);

        bool has_from = false, has_to = false;
        MarkeeColor from_c = {0, 0, 0}, to_c = {255, 255, 255};
        const JsonValue *jfrom = json_obj_get(obj, "from");
        const JsonValue *jto = json_obj_get(obj, "to");
        if (!jfrom || !parse_json_color(jfrom, &has_from, &from_c) || !has_from ||
            !jto || !parse_json_color(jto, &has_to, &to_c) || !has_to) {
            snprintf(err_buf, err_size, "'gradient' op requires valid 'from' and 'to' colors");
            return false;
        }

        bool vertical = false;
        const char *dir = json_as_string(json_obj_get(obj, "direction"));
        if (dir && *dir) {
            if (strcasecmp(dir, "vertical") == 0 || strcasecmp(dir, "v") == 0) vertical = true;
            else if (strcasecmp(dir, "horizontal") == 0 || strcasecmp(dir, "h") == 0) vertical = false;
            else {
                snprintf(err_buf, err_size, "'gradient' 'direction' must be 'horizontal' or 'vertical'");
                return false;
            }
        }

        draw_gradient_buf(buf, bw, bh, x, y, w, h, from_c, to_c, vertical, alpha);
        draw_gradient_buf(static_bg, bw, bh, x, y, w, h, from_c, to_c, vertical, alpha);
        return true;
    }

    snprintf(err_buf, err_size,
             "unknown op '%s' (supported: line, rect, oval, polygon, text, pixel, clear, image, progress, sparkline, clock, countdown, icon, gradient)",
             op);
    return false;
}

bool draw_exec_json_ex(MarkeeDisplay *disp, const char *json_body, size_t json_len,
                       double ttl_sec, double clear_after_sec,
                       int *out_ops_executed, char *err_buf, size_t err_size) {
    if (out_ops_executed) *out_ops_executed = 0;
    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!disp || !disp->pixels) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "display not initialized");
        return false;
    }

    JsonValue *root = json_parse(json_body, json_len, err_buf, err_size);
    if (!root) return false;

    if (root->type != JSON_ARRAY || root->u.arr.count == 0) {
        snprintf(err_buf, err_size, "JSON body must be an array of one or more draw operations");
        json_free(root);
        return false;
    }

    const size_t frame_bytes = disp->frame_bytes;
    uint8_t *stage = malloc(frame_bytes);
    uint8_t *static_bg = malloc(frame_bytes);
    uint8_t *stage_bg = malloc(frame_bytes);
    if (!stage || !static_bg || !stage_bg) {
        free(stage);
        free(static_bg);
        free(stage_bg);
        json_free(root);
        snprintf(err_buf, err_size, "out of memory");
        return false;
    }

    MarkeeScrollState next_scroll;
    memset(&next_scroll, 0, sizeof(next_scroll));
    next_scroll.bg_pixels = stage_bg;

    MarkeeWidgetState next_widget;
    memset(&next_widget, 0, sizeof(next_widget));

    StagedGifs staged_gifs;
    memset(&staged_gifs, 0, sizeof(staged_gifs));

    const int bw = disp->width;
    const int bh = disp->height;

    /* Serialize batches from snapshot to commit so concurrent draws never drop each other's
     * pixels; the display tick only takes disp->lock and keeps running meanwhile. */
    static pthread_mutex_t draw_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&draw_lock);

    pthread_mutex_lock(&disp->lock);
    memcpy(stage, disp->pixels, frame_bytes);
    memcpy(static_bg, disp->pixels, frame_bytes);
    pthread_mutex_unlock(&disp->lock);

    DrawStage draw_stage = {
        .disp = disp,
        .buf = stage,
        .static_bg = static_bg,
        .bw = bw,
        .bh = bh,
        .frame_bytes = frame_bytes,
        .scroll_state = &next_scroll,
        .widget_state = &next_widget,
        .staged_gifs = &staged_gifs
    };

    bool ok = true;
    int executed = 0;
    for (size_t i = 0; i < root->u.arr.count; i++) {
        if (!exec_single_op_buf(&draw_stage, root->u.arr.items[i], err_buf, err_size)) {
            ok = false;
            break;
        }
        executed++;
    }

    if (ok) {
        pthread_mutex_lock(&disp->lock);
        if (ttl_sec > 0.0) {
            display_notify_begin_unlocked(disp, ttl_sec);
        } else {
            display_notify_cancel_unlocked(disp);
        }
        if (clear_after_sec > 0.0) {
            display_clear_after_begin_unlocked(disp, clear_after_sec);
        } else {
            display_clear_after_cancel_unlocked(disp);
        }
        display_stop_gif_unlocked(disp);
        disp->trans.type = MARKEE_TRANS_NONE;
        disp->trans.has_start_time = false;
        memcpy(disp->pixels, stage, frame_bytes);
        uint8_t *existing_bg = disp->scroll.bg_pixels;
        disp->scroll = next_scroll;
        disp->scroll.bg_pixels = existing_bg;
        if (next_scroll.active && existing_bg) {
            memcpy(existing_bg, stage_bg, frame_bytes);
        }
        uint8_t *existing_wbg = disp->widget.bg_pixels;
        disp->widget = next_widget;
        disp->widget.bg_pixels = existing_wbg;
        if (next_widget.type != MARKEE_WIDGET_NONE && existing_wbg) {
            /* the whole batch's static layer, so ops after the widget op survive its ticks */
            memcpy(existing_wbg, static_bg, frame_bytes);
        }
        if (staged_gifs.count > 0) {
            if (disp->gif.bg_pixels) {
                memcpy(disp->gif.bg_pixels, static_bg, frame_bytes);
            }
            for (size_t i = 0; i < staged_gifs.count; i++) {
                disp->gif.layers[i].gif = staged_gifs.gifs[i];
                disp->gif.layers[i].current_frame = 0;
                disp->gif.layers[i].loops_done = 0;
                disp->gif.layers[i].finished = false;
                disp->gif.layers[i].accum_ms = 0.0;
                staged_gifs.gifs[i] = NULL;
            }
            disp->gif.count = staged_gifs.count;
            disp->gif.active = true;
            disp->gif.has_last_time = false;
            disp->gif.last_time = 0.0;
            staged_gifs.count = 0;
        }
        disp->demo_active = false;
        {
            char a11y[256] = {0};
            size_t alen = 0;
            bool only_clear = true;
            for (size_t i = 0; i < root->u.arr.count; i++) {
                const JsonValue *item = root->u.arr.items[i];
                if (!item || item->type != JSON_OBJECT) continue;
                const char *op = json_as_string(json_obj_get(item, "op"));
                if (!op) continue;
                if (strcmp(op, "clear") != 0) only_clear = false;
                if (strcmp(op, "text") == 0) {
                    const char *t = json_as_string(json_obj_get(item, "text"));
                    if (t && *t) {
                        int n = snprintf(a11y + alen, sizeof(a11y) - alen, "%s%s",
                                         alen > 0 ? " — " : "", t);
                        if (n > 0) {
                            size_t avail = sizeof(a11y) - 1 - alen;
                            alen += (size_t)n < avail ? (size_t)n : avail;
                        }
                    }
                }
            }
            if (!a11y[0]) {
                if (disp->widget.type == MARKEE_WIDGET_CLOCK) {
                    snprintf(a11y, sizeof(a11y), "Clock");
                } else if (disp->widget.type == MARKEE_WIDGET_COUNTDOWN) {
                    snprintf(a11y, sizeof(a11y), "Timer");
                } else if (disp->gif.active) {
                    snprintf(a11y, sizeof(a11y), "Animated GIF");
                } else if (only_clear) {
                    snprintf(a11y, sizeof(a11y), "Blank");
                } else {
                    snprintf(a11y, sizeof(a11y), "Graphics");
                }
            }
            display_set_accessible_text_unlocked(disp, a11y);
        }
        disp->frames_received++;
        display_push_event_unlocked(disp, MARKEE_EVT_FRAME, -1, -1,
                                    ttl_sec > 0.0 ? "notify" : "draw");
        pthread_mutex_unlock(&disp->lock);
    } else {
        staged_gifs_clear(&staged_gifs);
    }
    pthread_mutex_unlock(&draw_lock);

    free(stage);
    free(static_bg);
    free(stage_bg);
    json_free(root);
    if (out_ops_executed) *out_ops_executed = ok ? executed : 0;
    return ok;
}

bool draw_exec_json_ttl(MarkeeDisplay *disp, const char *json_body, size_t json_len,
                        double ttl_sec, int *out_ops_executed, char *err_buf, size_t err_size) {
    return draw_exec_json_ex(disp, json_body, json_len, ttl_sec, 0.0,
                             out_ops_executed, err_buf, err_size);
}

bool draw_exec_json(MarkeeDisplay *disp, const char *json_body, size_t json_len,
                    int *out_ops_executed, char *err_buf, size_t err_size) {
    return draw_exec_json_ttl(disp, json_body, json_len, 0.0,
                              out_ops_executed, err_buf, err_size);
}

bool draw_render_json_buf(MarkeeDisplay *disp, const char *json_body, size_t json_len, uint8_t *buf,
                          char *err_buf, size_t err_size) {
    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!disp || !buf) return false;

    JsonValue *root = json_parse(json_body, json_len, err_buf, err_size);
    if (!root) return false;
    if (root->type != JSON_ARRAY) {
        snprintf(err_buf, err_size, "JSON body must be an array of draw operations");
        json_free(root);
        return false;
    }
    uint8_t *static_bg = malloc(disp->frame_bytes);
    if (!static_bg) {
        json_free(root);
        snprintf(err_buf, err_size, "out of memory");
        return false;
    }
    memcpy(static_bg, buf, disp->frame_bytes);

    /* Live ops (scroll, widgets, GIFs) have nowhere to run here; they are staged and dropped. */
    MarkeeScrollState scroll;
    MarkeeWidgetState widget;
    StagedGifs gifs;
    memset(&scroll, 0, sizeof(scroll));
    memset(&widget, 0, sizeof(widget));
    memset(&gifs, 0, sizeof(gifs));
    DrawStage st = {
        .disp = disp,
        .buf = buf,
        .static_bg = static_bg,
        .bw = disp->width,
        .bh = disp->height,
        .frame_bytes = disp->frame_bytes,
        .scroll_state = &scroll,
        .widget_state = &widget,
        .staged_gifs = &gifs
    };
    bool ok = true;
    for (size_t i = 0; i < root->u.arr.count && ok; i++) {
        ok = exec_single_op_buf(&st, root->u.arr.items[i], err_buf, err_size);
    }
    staged_gifs_clear(&gifs);
    free(static_bg);
    json_free(root);
    return ok;
}
