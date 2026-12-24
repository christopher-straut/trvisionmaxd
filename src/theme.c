/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * theme.c: see theme.h.
 *
 * Grammar (docs/theme-format.md):
 *   full-line "# ..." comments anywhere
 *   one `background = color #RRGGBB | gradient #A #B [axis] |
 *                       image background.jpg | video <path>`
 *   one `font = <file>` line (optional; a font file in the theme dir)
 *   one `[widgets]` line
 *   widget lines: `name = key=value ...` (values with spaces quoted)
 *
 * Percent boxes: x/y/w/h are % of the 480x854 portrait screen. `w`,`h`
 * > 0 and `x+w`,`y+h` <= 100 (checked here -> TRVM_ERR_THEME_STRUCTURE).
 * ------------------------------------------------------------------ */
#include "theme.h"
#include "fields.h"      /* trvm_field_valid_name: validates field names  */
#include "font.h"
#include "errors.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Defaults */
static struct trvm_color kFgDefault    = { 0xE6, 0xE9, 0xF2 }; /* #e6e9f2 */
static struct trvm_color kFillDefault  = { 0x4C, 0xD7, 0x87 }; /* #4cd787 */
static struct trvm_color kTrackDefault = { 0x1B, 0x22, 0x33 }; /* #1b2233 */
static struct trvm_color kBgDefault    = { 0x0D, 0x11, 0x17 }; /* #0d1117 */
static struct trvm_color kWarnDefault  = { 0xF0, 0xB4, 0x29 }; /* #f0b429 */
static struct trvm_color kCritDefault  = { 0xEF, 0x44, 0x44 }; /* #ef4444 */

#define MAX_WIDGETS 128

/* ------------------------------------------------------------------ */
/* Small string helpers                                                */
/* ------------------------------------------------------------------ */

static void str_trim(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    while (s[0] && isspace((unsigned char)s[0]))
        memmove(s, s + 1, n--);
}

/* Whole-string number: "12", "3.5", with no trailing garbage ("10abc"),
 * no NaN/inf. Returns 0 or -1. */
static int parse_number(const char *s, double *out)
{
    char *end;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !isfinite(v))
        return -1;
    *out = v;
    return 0;
}

/* "#RRGGBB" -> color. Returns 0 or -1. */
static int parse_color(const char *s, struct trvm_color *c)
{
    if (!s || s[0] != '#' || strlen(s) != 7)
        return -1;
    for (int i = 1; i < 7; i++)
        if (!isxdigit((unsigned char)s[i]))
            return -1;
    unsigned r, g, b;
    if (sscanf(s + 1, "%2x%2x%2x", &r, &g, &b) != 3)
        return -1;
    c->r = (uint8_t)r;
    c->g = (uint8_t)g;
    c->b = (uint8_t)b;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Background                                                          */
/* ------------------------------------------------------------------ */

/* `rhs` is the text after "background =". Accepted forms:
 *   color #RRGGBB
 *   gradient #A #B [vertical|horizontal]
 *   image background.jpg
 *   video <path>   (any path; video.c opens the file when the background
 *                   is built, so the file isn't checked here)
 * Returns 0 or a TRVM_ERR_* code. */
static int parse_background(const char *rhs, struct trvm_bg *bg)
{
    char kind[16];
    if (sscanf(rhs, "%15s", kind) != 1)
        return TRVM_ERR_THEME_STRUCTURE;

    if (strcmp(kind, "color") == 0) {
        const char *p = rhs + strlen("color");
        str_trim((char *)p);
        if (parse_color(p, &bg->c1) != 0)
            return TRVM_ERR_COLOR_BAD;
        bg->kind = TRVM_BG_COLOR;
        bg->horizontal = 0;
    } else if (strcmp(kind, "gradient") == 0) {
        const char *p = rhs + strlen("gradient");
        str_trim((char *)p);
        char c1[16], c2[16], axis[16];
        int n = sscanf(p, "%15s %15s %15s", c1, c2, axis);
        if (n < 2)
            return TRVM_ERR_THEME_STRUCTURE;
        if (parse_color(c1, &bg->c1) != 0 ||
            parse_color(c2, &bg->c2) != 0)
            return TRVM_ERR_COLOR_BAD;
        /* axis defaults to vertical when absent; reject unknown words */
        if (n == 3) {
            if (strcmp(axis, "vertical") == 0)
                bg->horizontal = 0;
            else if (strcmp(axis, "horizontal") == 0)
                bg->horizontal = 1;
            else
                return TRVM_ERR_THEME_STRUCTURE;
        } else {
            bg->horizontal = 0;
        }
        bg->kind = TRVM_BG_GRADIENT;
    } else if (strcmp(kind, "image") == 0) {
        const char *p = rhs + strlen("image");
        str_trim((char *)p);
        if (strcmp(p, "background.jpg") != 0) {
            snprintf(bg->image, sizeof bg->image, "%s", p);
            return TRVM_ERR_BG_IMAGE;   /* wrong fixed name */
        }
        snprintf(bg->image, sizeof bg->image, "%s", p);
        bg->kind = TRVM_BG_IMAGE;
    } else if (strcmp(kind, "video") == 0) {
        const char *p = rhs + strlen("video");
        str_trim((char *)p);
        if (!p[0])
            return TRVM_ERR_THEME_STRUCTURE;  /* no path given */
        if (strlen(p) >= sizeof bg->path)
            return TRVM_ERR_THEME_STRUCTURE;  /* path too long */
        snprintf(bg->path, sizeof bg->path, "%s", p);
        bg->kind = TRVM_BG_VIDEO;
        /* The file's existence/decodability is NOT checked here (a
         * background video may be added after the theme is parsed);
         * video.c reports the problem via TRVM_ERR_VIDEO at build time. */
    } else {
        return TRVM_ERR_THEME_STRUCTURE;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Target playback rate (`fps = <value>`)                              */
/* ------------------------------------------------------------------ */

/*
 * Parse the `fps` value: a number from 1 to 100 (int or float), stored
 * into `bg->fps`. The kind check is deferred to the end of the parse (like
 * `clip =`), because a theme may list `fps =` before `background =`.
 * The range is generous; the engine caps the presentation rate at
 * TRVM_VIDEO_MAX_FPS and clamps higher values down to the source rate.
 * Below 1 the setting would stop being a frame rate cap and turn a video
 * into a slide show, so the low end stops at 1.
 */
static int parse_fps(const char *rhs, struct trvm_bg *bg)
{
    char *end;
    errno = 0;
    double f = strtod(rhs, &end);
    if (errno != 0 || end == rhs || *end != '\0')
        return TRVM_ERR_THEME_STRUCTURE;
    if (!(f >= 1.0 && f <= 100.0))
        return TRVM_ERR_THEME_STRUCTURE;
    bg->fps = f;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Video segments (`clip = start - end`, repeatable)                   */
/* ------------------------------------------------------------------ */

/*
 * Validate that `d` is a fully numeric integer field (all digits, no
 * other characters) and return the value. `max_digits` bounds the length so
 * e.g. a 3-digit "120" is rejected where only 2 are allowed.
 */
static int parse_int_field(const char *d, size_t max_digits, int *out)
{
    size_t len = strlen(d);
    if (len == 0 || len > max_digits)
        return -1;
    for (size_t i = 0; i < len; i++)
        if (d[i] < '0' || d[i] > '9')
            return -1;
    *out = atoi((char *)d);
    return 0;
}

/*
 * Validate that `d` is a fully numeric seconds field (one or more
 * digits, optionally with a single '.' between two digit runs) and
 * return its value. Rejects any garbage (strtof's prefix parsing is
 * deliberately NOT relied on): "x", "9x", "1.x", "-" all fail.
 */
static int parse_seconds_field(const char *d, double *out_s)
{
    int digits = 0, dots = 0;
    for (const char *q = d; *q; q++) {
        if (*q == '.')
            dots++;
        else if (*q >= '0' && *q <= '9')
            digits++;
        else
            return -1;
    }
    if (digits == 0 || dots > 1)
        return -1;
    double v = strtod(d, NULL);
    if (!isfinite(v) || v < 0)
        return -1;
    *out_s = v;
    return 0;
}

/*
 * Parse a clip time as seconds. Accepted forms:
 *   "90"  "90s"      plain seconds (or with trailing "s")
 *   "1:30"           minutes:seconds
 *   "1:30.5"         minutes:seconds(.frac)
 *   "1:30:00.5"      hours:minutes:seconds(.frac)
 * Any other token (including trailing garbage like "9x") is an error.
 */
static int parse_clip_time(const char *tok, double *out_s)
{
    char buf[64];
    size_t n = strlen(tok);
    if (n == 0 || n >= sizeof buf)
        return -1;
    snprintf(buf, sizeof buf, "%s", tok);

    /* Optional trailing "s" (case-insensitive). */
    if (buf[n - 1] == 's' || buf[n - 1] == 'S')
        buf[n - 1] = '\0';
    if (buf[0] == '\0')
        return -1;

    double secs = 0.0;
    if (strchr(buf, ':')) {
        char *p1 = strchr(buf, ':');
        *p1 = '\0';
        const char *rest = p1 + 1;
        char *p2 = strchr(rest, ':');
        /* Note: after *p1 = '\0' (and *p2 = '\0' below), the value before
         * the colon lives in `buf` (the string is split at the colon
         * that p1/p2 points at). */
        if (p2) {                            /* hours:minutes:seconds */
            *p2 = '\0';
            int hh, mm;
            if (parse_int_field(buf, 2, &hh) != 0)
                return -1;
            if (parse_int_field(rest, 2, &mm) != 0 || mm > 59)
                return -1;
            if (parse_seconds_field(p2 + 1, &secs) != 0)
                return -1;
            *out_s = hh * 3600.0 + mm * 60.0 + secs;
        } else {                              /* minutes:seconds */
            int mm;
            if (parse_int_field(buf, 2, &mm) != 0)
                return -1;
            if (parse_seconds_field(rest, &secs) != 0)
                return -1;
            *out_s = mm * 60.0 + secs;
        }
    } else {                                  /* plain seconds */
        if (parse_seconds_field(buf, &secs) != 0)
            return -1;
        *out_s = secs;
    }
    if (*out_s < 0 || !isfinite(*out_s))
        return -1;
    return 0;
}

/* Parse one `clip = <start> - <end>` line and append the segment to the
 * background's segment list. */
static int parse_clip(const char *rhs, struct trvm_bg *bg)
{
    if (bg->n_segs >= TRVM_MAX_CLIPS) {
        fprintf(stderr, "theme: too many clip lines (max %d)\n",
                TRVM_MAX_CLIPS);
        return TRVM_ERR_THEME_STRUCTURE;
    }
    const char *dash = strchr(rhs, '-');
    if (!dash)
        return TRVM_ERR_THEME_STRUCTURE;
    char start[32], end[32];
    size_t sn = (size_t)(dash - rhs);
    if (sn == 0 || sn >= sizeof start)
        return TRVM_ERR_THEME_STRUCTURE;
    snprintf(start, sizeof start, "%.*s", (int)sn, rhs);
    str_trim(start);
    const char *eraw = dash + 1;
    size_t en = strlen(eraw);
    if (en == 0 || en >= sizeof end)
        return TRVM_ERR_THEME_STRUCTURE;
    snprintf(end, sizeof end, "%s", eraw);
    str_trim(end);

    double t0, t1;
    if (parse_clip_time(start, &t0) != 0) {
        fprintf(stderr, "theme: bad clip start \"%s\"\n", start);
        return TRVM_ERR_THEME_STRUCTURE;
    }
    if (parse_clip_time(end, &t1) != 0) {
        fprintf(stderr, "theme: bad clip end \"%s\"\n", end);
        return TRVM_ERR_THEME_STRUCTURE;
    }
    if (t1 <= t0) {
        fprintf(stderr, "theme: clip end must be after start\n");
        return TRVM_ERR_THEME_STRUCTURE;
    }
    bg->seg_start[bg->n_segs] = t0;
    bg->seg_end[bg->n_segs] = t1;
    bg->n_segs++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Widgets                                                             */
/* ------------------------------------------------------------------ */

static int parse_widget(const char *line, struct trvm_widget *w)
{
    memset(w, 0, sizeof *w);
    w->scale = 0;                  /* auto: largest that fits            */
    w->align = TRVM_ALIGN_CENTER;
    w->fill = kFillDefault;
    w->track = kTrackDefault;
    w->fg = kFgDefault;
    w->fg_bar = kFgDefault;          /* over fill: default = fg          */
    w->fg_bar_track = kFgDefault;   /* over track: default = fg         */
    w->fallback = TRVM_FB_HIDE;    /* hide a widget with no value        */
    w->window = 60;                /* graph: one minute of history       */
    w->line_px = 2;                /* graph: line thickness (px)         */
    w->warn_color = kWarnDefault;
    w->crit_color = kCritDefault;

    /* `name = rest` */
    const char *eq = strchr(line, '=');
    if (!eq)
        return TRVM_ERR_THEME_STRUCTURE;
    size_t n = (size_t)(eq - line);
    while (n > 0 && isspace((unsigned char)line[n - 1]))
        n--;
    if (n == 0 || n >= sizeof w->name)
        return TRVM_ERR_THEME_STRUCTURE;
    memcpy(w->name, line, n);
    w->name[n] = '\0';
    str_trim(w->name);
    if (w->name[0] == '\0')
        return TRVM_ERR_THEME_STRUCTURE;

    const char *p = eq + 1;
    str_trim((char *)p);

    int have_type = 0;
    int have_field = 0, have_text = 0;

    /* Walk the `key=value` tokens. */
    const char *cur = p;
    while (*cur) {
        while (*cur == ' ')
            cur++;
        if (!*cur)
            break;

        const char *key = cur;
        const char *eq2 = strchr(cur, '=');
        if (!eq2)
            return TRVM_ERR_THEME_STRUCTURE;
        size_t klen = (size_t)(eq2 - cur);
        const char *val = eq2 + 1;
        int quoted = 0;
        const char *val_end;
        if (*val == '"') {
            const char *q = strchr(val + 1, '"');
            if (!q)
                return TRVM_ERR_THEME_STRUCTURE;
            val = val + 1;
            val_end = q;
            quoted = 1;
        } else {
            const char *sp = strpbrk(val, " \t");
            val_end = sp ? sp : val + strlen(val);
        }

        char kbuf[24];
        if (klen >= sizeof kbuf)
            return TRVM_ERR_THEME_STRUCTURE;
        memcpy(kbuf, key, klen);
        kbuf[klen] = '\0';

        char vbuf[128];
        size_t vlen = (size_t)(val_end - val);
        if (vlen >= sizeof vbuf)
            return TRVM_ERR_THEME_STRUCTURE;
        memcpy(vbuf, val, vlen);
        vbuf[vlen] = '\0';

        if (strcmp(kbuf, "type") == 0) {
            if (strcmp(vbuf, "text") == 0) {
                w->wtype = TRVM_W_TEXT;
                have_type = 1;
            } else if (strcmp(vbuf, "bar") == 0) {
                w->wtype = TRVM_W_BAR;
                have_type = 1;
            } else if (strcmp(vbuf, "rect") == 0) {
                w->wtype = TRVM_W_RECT;
                have_type = 1;
            } else if (strcmp(vbuf, "graph") == 0) {
                w->wtype = TRVM_W_GRAPH;
                have_type = 1;
            } else {
                return TRVM_ERR_THEME_STRUCTURE;
            }
        }
        else if (strcmp(kbuf, "x") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 0 || d > 100)
                return TRVM_ERR_THEME_STRUCTURE;
            w->bx = d;
        }
        else if (strcmp(kbuf, "y") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 0 || d > 100)
                return TRVM_ERR_THEME_STRUCTURE;
            w->by = d;
        }
        else if (strcmp(kbuf, "w") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 0 || d > 100)
                return TRVM_ERR_THEME_STRUCTURE;
            w->bw = d;
        }
        else if (strcmp(kbuf, "h") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 0 || d > 100)
                return TRVM_ERR_THEME_STRUCTURE;
            w->bh = d;
        }
        else if (strcmp(kbuf, "field") == 0) {
            if (have_field)
                return TRVM_ERR_WIDGET_PROP;
            if (strlen(vbuf) >= sizeof w->field)
                return TRVM_ERR_WIDGET_PROP;
            strcpy(w->field, vbuf);
            have_field = 1;
        }
        else if (strcmp(kbuf, "text") == 0) {
            if (have_text)
                return TRVM_ERR_WIDGET_PROP;
            if (strlen(vbuf) >= sizeof w->text)
                return TRVM_ERR_WIDGET_PROP;
            strcpy(w->text, vbuf);
            have_text = 1;
        }
        else if (strcmp(kbuf, "format") == 0) {
            if (strlen(vbuf) >= sizeof w->format)
                return TRVM_ERR_WIDGET_PROP;
            strcpy(w->format, vbuf);
            w->format_set = 1;
        }
        else if (strcmp(kbuf, "fg") == 0) {
            if (parse_color(vbuf, &w->fg) != 0)
                return TRVM_ERR_COLOR_BAD;
            w->fg_set = 1;
        }
        else if (strcmp(kbuf, "bg") == 0) {
            if (parse_color(vbuf, &w->bg) != 0)
                return TRVM_ERR_COLOR_BAD;
            w->bg_set = 1;
        }
        else if (strcmp(kbuf, "fg_bar") == 0) {
            /* Color of the value text where the text sits over the FILL. */
            if (parse_color(vbuf, &w->fg_bar) != 0)
                return TRVM_ERR_COLOR_BAD;
            w->fg_bar_set = 1;
        }
        else if (strcmp(kbuf, "fg_bar_track") == 0) {
            /* Color of the value text where the text sits over the TRACK
             * (the unfilled part). A bar's fill and track differ, so a
             * single color can't read on both; this splits the overlay. */
            if (parse_color(vbuf, &w->fg_bar_track) != 0)
                return TRVM_ERR_COLOR_BAD;
            w->fg_bar_track_set = 1;
        }
        else if (strcmp(kbuf, "scale") == 0) {
            if (strlen(vbuf) != 1 || vbuf[0] < '1' || vbuf[0] > '4')
                return TRVM_ERR_WIDGET_PROP;
            w->scale = vbuf[0] - '0';
        }
        else if (strcmp(kbuf, "align") == 0) {
            if (strcmp(vbuf, "left") == 0)
                w->align = TRVM_ALIGN_LEFT;
            else if (strcmp(vbuf, "right") == 0)
                w->align = TRVM_ALIGN_RIGHT;
            else if (strcmp(vbuf, "center") == 0)
                w->align = TRVM_ALIGN_CENTER;
            else
                return TRVM_ERR_WIDGET_PROP;
        }
        else if (strcmp(kbuf, "unit") == 0) {
            /* Display unit for a numeric rate field (see fields.h
             * trvm_format_rate). Fixed names only; anything else (a typo
             * like "mBs") is a widget property error, not a silent no-op. */
            static const char *kUnits[] = {
                "auto", "kb", "mb", "gb", "mbit", "gbit", "kib", "mib", "gib"
            };
            int matched = 0;
            for (size_t i = 0; i < sizeof kUnits / sizeof kUnits[0]; i++)
                if (strcmp(vbuf, kUnits[i]) == 0)
                    matched = 1;
            if (!matched)
                return TRVM_ERR_WIDGET_PROP;
            if (strlen(vbuf) >= sizeof w->unit)
                return TRVM_ERR_WIDGET_PROP;
            strcpy(w->unit, vbuf);
            w->unit_set = 1;
        }
        else if (strcmp(kbuf, "min") == 0) {
            if (parse_number(vbuf, &w->min) != 0)
                return TRVM_ERR_WIDGET_PROP;
            w->min_set = 1;
        }
        else if (strcmp(kbuf, "max") == 0) {
            if (parse_number(vbuf, &w->max) != 0)
                return TRVM_ERR_WIDGET_PROP;
            w->max_set = 1;
        }
        else if (strcmp(kbuf, "fill") == 0) {
            if (parse_color(vbuf, &w->fill) != 0)
                return TRVM_ERR_COLOR_BAD;
            w->fill_set = 1;
        }
        else if (strcmp(kbuf, "track") == 0) {
            if (parse_color(vbuf, &w->track) != 0)
                return TRVM_ERR_COLOR_BAD;
            w->track_set = 1;
        }
        else if (strcmp(kbuf, "ampm") == 0) {
            if (strcmp(vbuf, "small") == 0)
                w->ampm_small = 1;
            else if (strcmp(vbuf, "same") == 0)
                w->ampm_small = 0;
            else
                return TRVM_ERR_WIDGET_PROP;
        }
        else if (strcmp(kbuf, "overlay") == 0) {
            if (strcmp(vbuf, "yes") == 0)
                w->overlay = 1;
            else if (strcmp(vbuf, "no") == 0)
                w->overlay = 0;
            else
                return TRVM_ERR_WIDGET_PROP;
        }
        else if (strcmp(kbuf, "size") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 6 || d > 400)
                return TRVM_ERR_WIDGET_PROP;
            w->size = (int)(d + 0.5);
        }
        else if (strcmp(kbuf, "font") == 0) {
            if (!vbuf[0] || strlen(vbuf) >= sizeof w->font)
                return TRVM_ERR_WIDGET_PROP;
            strcpy(w->font, vbuf);
        }
        else if (strcmp(kbuf, "shadow") == 0) {
            if (parse_color(vbuf, &w->shadow) != 0)
                return TRVM_ERR_COLOR_BAD;
            w->shadow_set = 1;
        }
        else if (strcmp(kbuf, "opacity") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 0 || d > 100)
                return TRVM_ERR_WIDGET_PROP;
            w->opacity = (int)(d + 0.5);
            w->opacity_set = 1;
        }
        else if (strcmp(kbuf, "window") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 5 || d > 600)
                return TRVM_ERR_WIDGET_PROP;
            w->window = (int)(d + 0.5);
        }
        else if (strcmp(kbuf, "line") == 0) {
            double d;
            if (parse_number(vbuf, &d) != 0 || d < 1 || d > 8)
                return TRVM_ERR_WIDGET_PROP;
            w->line_px = (int)(d + 0.5);
        }
        else if (strcmp(kbuf, "warn") == 0) {
            if (parse_number(vbuf, &w->warn) != 0)
                return TRVM_ERR_WIDGET_PROP;
            w->warn_set = 1;
        }
        else if (strcmp(kbuf, "crit") == 0) {
            if (parse_number(vbuf, &w->crit) != 0)
                return TRVM_ERR_WIDGET_PROP;
            w->crit_set = 1;
        }
        else if (strcmp(kbuf, "warn_color") == 0) {
            if (parse_color(vbuf, &w->warn_color) != 0)
                return TRVM_ERR_COLOR_BAD;
        }
        else if (strcmp(kbuf, "crit_color") == 0) {
            if (parse_color(vbuf, &w->crit_color) != 0)
                return TRVM_ERR_COLOR_BAD;
        }
        else if (strcmp(kbuf, "fallback") == 0) {
            if (strcmp(vbuf, "hide") == 0)
                w->fallback = TRVM_FB_HIDE;
            else if (strcmp(vbuf, "n/a") == 0)
                w->fallback = TRVM_FB_NA;
            else
                return TRVM_ERR_WIDGET_PROP;
            w->fallback_set = 1;
        }
        else {
            return TRVM_ERR_WIDGET_PROP;   /* unknown key */
        }

        cur = quoted ? val_end + 1 : val_end;
    }

    if (!have_type)
        return TRVM_ERR_THEME_STRUCTURE;

    /* Per-type required / forbidden checks. */
    if (w->wtype == TRVM_W_TEXT) {
        if (have_field == have_text)      /* both or neither is invalid */
            return TRVM_ERR_WIDGET_PROP;
        if (have_field && !trvm_field_valid_name(w->field))
            return TRVM_ERR_FIELD_UNKNOWN;
    } else if (w->wtype == TRVM_W_BAR) {
        if (!have_field)
            return TRVM_ERR_WIDGET_PROP;
        if (!trvm_field_valid_name(w->field))
            return TRVM_ERR_FIELD_UNKNOWN;
    } else if (w->wtype == TRVM_W_RECT) {
        if (!w->fill_set)
            return TRVM_ERR_WIDGET_PROP;
    } else if (w->wtype == TRVM_W_GRAPH) {
        /* A graph plots a numeric field's history. */
        if (!have_field)
            return TRVM_ERR_WIDGET_PROP;
        if (!trvm_field_valid_name(w->field))
            return TRVM_ERR_FIELD_UNKNOWN;
        if (trvm_field_kind_of(w->field) != TRVM_FIELD_NUM)
            return TRVM_ERR_WIDGET_PROP;
    }
    /* ampm=small only applies to a text widget that shows the time. */
    if (w->ampm_small &&
        (w->wtype != TRVM_W_TEXT || strcmp(w->field, "time") != 0))
        return TRVM_ERR_WIDGET_PROP;
    /* Thresholds only make sense on a numeric field. */
    if ((w->warn_set || w->crit_set) &&
        trvm_field_kind_of(w->field) != TRVM_FIELD_NUM)
        return TRVM_ERR_WIDGET_PROP;

    /* A numeric field's format= goes to printf with one double, so the format
     * must hold exactly one floating conversion (no %s / %d / %n). The
     * `time` field's format is strftime (always safe); `uptime` and
     * literal text ignore format. */
    if (w->format_set && (w->wtype == TRVM_W_TEXT || w->wtype == TRVM_W_BAR) &&
        trvm_field_kind_of(w->field) == TRVM_FIELD_NUM &&
        !trvm_format_valid_number(w->format))
        return TRVM_ERR_WIDGET_PROP;

    /* Box geometry: w/h > 0; x+w, y+h <= 100; nothing negative. */
    /* A small tolerance on the right / bottom edge: 33.3 + 66.7 must
     * count as 100, not 100.00000000000001. */
    if (w->bx < 0 || w->by < 0 || w->bw <= 0 || w->bh <= 0 ||
        w->bx + w->bw > 100 + 1e-9 || w->by + w->bh > 100 + 1e-9)
        return TRVM_ERR_THEME_STRUCTURE;

    return 0;
}

/* ------------------------------------------------------------------ */
/* Top-level load                                                      */
/* ------------------------------------------------------------------ */

static int theme_load_into(const char *dir, struct trvm_theme *th,
                           char *err, size_t err_len)
{
    memset(th, 0, sizeof *th);
    th->bg.kind = TRVM_BG_COLOR;
    th->bg.c1 = kBgDefault;

    /* locate theme.txt */
    char path[PATH_MAX];
    int plen = snprintf(path, sizeof path, "%s/theme.txt", dir);
    FILE *f = (plen > 0 && (size_t)plen < sizeof path) ? fopen(path, "r")
                                                       : NULL;
    if (!f) {
        snprintf(err, err_len,
                 "theme directory %s has no theme.txt", dir);
        return TRVM_ERR_THEME_MISSING;
    }
    snprintf(th->dir, sizeof th->dir, "%s", dir); /* fits: path did */

    /* Widgets are stored in a growable array (bounded by MAX_WIDGETS). */
    th->widgets = calloc(MAX_WIDGETS, sizeof *th->widgets);
    if (!th->widgets) {
        fclose(f);
        snprintf(err, err_len,
                 "out of memory while loading theme %s", dir);
        return TRVM_ERR_NO_MEM;
    }

    char line[1024];
    int lineno = 0;
    int in_widgets = 0;
    int have_bg = 0;

    /* On any error path, release the widget array before returning. */
#define LOAD_ERR(rc) do { \
        fclose(f); \
        free(th->widgets); \
        th->widgets = NULL; \
        return (rc); \
    } while (0)

    while (fgets(line, sizeof line, f)) {
        lineno++;
        /* fgets splits an over-long line; refuse the line rather than parse the
         * tail as a separate line. (The last line may lack a newline.) */
        if (!strchr(line, '\n') && !feof(f)) {
            snprintf(err, err_len, "line %d: longer than %zu characters",
                     lineno, sizeof line - 2);
            LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
        }
        str_trim(line);
        if (line[0] == '\0' || line[0] == '#')
            continue;

        if (!in_widgets) {
            if (strncmp(line, "[widgets]", 9) == 0) {
                in_widgets = 1;
                continue;
            }
            if (strncmp(line, "background", 10) == 0 &&
                (line[10] == ' ' || line[10] == '=')) {
                const char *eq = strchr(line, '=');
                if (!eq) {
                    snprintf(err, err_len,
                             "line %d: malformed background line",
                             lineno);
                    LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
                }
                const char *rhs = eq + 1;
                str_trim((char *)rhs);
                int rc = parse_background(rhs, &th->bg);
                if (rc != 0) {
                    snprintf(err, err_len,
                             "line %d: bad background: %s",
                             lineno, rhs);
                    LOAD_ERR(rc);
                }
                have_bg = 1;
                continue;
            }
            if (strncmp(line, "font", 4) == 0 &&
                (line[4] == ' ' || line[4] == '=')) {
                const char *eq = strchr(line, '=');
                if (!eq) {
                    snprintf(err, err_len,
                             "line %d: malformed font line",
                             lineno);
                    LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
                }
                char *rhs = (char *)eq + 1;
                str_trim(rhs);
                size_t rl = strlen(rhs);     /* font = "DejaVu Sans:bold" */
                if (rl >= 2 && rhs[0] == '"' && rhs[rl - 1] == '"') {
                    rhs[rl - 1] = '\0';
                    rhs++;
                }
                if (strnlen(rhs, sizeof th->font) >= sizeof th->font) {
                    snprintf(err, err_len,
                             "line %d: font name too long",
                             lineno);
                    LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
                }
                snprintf(th->font, sizeof th->font, "%s", rhs);
                th->font_set = 1;
                continue;
            }
            if (strncmp(line, "clip", 4) == 0 &&
                (line[4] == ' ' || line[4] == '=')) {
                const char *eq = strchr(line, '=');
                if (!eq) {
                    snprintf(err, err_len, "line %d: malformed clip line",
                             lineno);
                    LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
                }
                const char *rhs = eq + 1;
                str_trim((char *)rhs);
                int rc = parse_clip(rhs, &th->bg);
                if (rc != 0) {
                    snprintf(err, err_len, "line %d: bad clip: %s",
                             lineno, rhs);
                    LOAD_ERR(rc);
                }
                continue;
            }
            if (strncmp(line, "fps", 3) == 0 &&
                (line[3] == ' ' || line[3] == '=')) {
                const char *eq = strchr(line, '=');
                if (!eq) {
                    snprintf(err, err_len,
                             "line %d: malformed fps line",
                             lineno);
                    LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
                }
                const char *rhs = eq + 1;
                str_trim((char *)rhs);
                int rc = parse_fps(rhs, &th->bg);
                if (rc != 0) {
                    snprintf(err, err_len,
                             "line %d: bad fps: %s (use a number "
                             "from 1 to 100)",
                             lineno, rhs);
                    LOAD_ERR(rc);
                }
                continue;
            }
            /* unknown top-level line */
            snprintf(err, err_len,
                     "line %d: unexpected line %s (expected "
                     "\"background = ...\", \"font = ...\", "
                     "\"fps = ...\", \"clip = ...\", or "
                     "\"[widgets]\")",
                     lineno, line);
            LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
        }

        /* widgets section */
        if (th->n_widgets >= MAX_WIDGETS) {
            snprintf(err, err_len,
                     "line %d: too many widgets (max %d)",
                     lineno, MAX_WIDGETS);
            LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
        }
        struct trvm_widget *w = &th->widgets[th->n_widgets];
        int rc = parse_widget(line, w);
        if (rc != 0) {
            const char *what =
                (rc == TRVM_ERR_FIELD_UNKNOWN) ? "unknown field" :
                (rc == TRVM_ERR_COLOR_BAD) ? "bad color" :
                (rc == TRVM_ERR_THEME_STRUCTURE) ? "malformed" :
                "bad property";
            snprintf(err, err_len,
                     "line %d: widget %s: %s",
                     lineno, w->name[0] ? w->name : "?", what);
            LOAD_ERR(rc);
        }
        for (int i = 0; i < th->n_widgets; i++) {
            if (strcmp(th->widgets[i].name, w->name) == 0) {
                snprintf(err, err_len,
                         "line %d: duplicate widget name %s",
                         lineno, w->name);
                LOAD_ERR(TRVM_ERR_THEME_STRUCTURE);
            }
        }
        /* Diagnostic only: truncate long lines rather than fail the load. */
        size_t copy_len = strlen(line);
        if (copy_len >= sizeof w->line)
            copy_len = sizeof w->line - 1;
        memcpy(w->line, line, copy_len);
        w->line[copy_len] = '\0';
        th->n_widgets++;
    }
    fclose(f);

    /* default background when no line gave one */
    if (!have_bg) {
        th->bg.kind = TRVM_BG_COLOR;
        th->bg.c1 = kBgDefault;
    }

    /* A relative video path is relative to the theme directory, so a theme
     * (theme.txt + its clip) can be copied and edited as a unit. */
    if (th->bg.kind == TRVM_BG_VIDEO && th->bg.path[0] != '/') {
        char joined[sizeof th->bg.path];
        int n = snprintf(joined, sizeof joined, "%s/%s", dir, th->bg.path);
        if (n < 0 || (size_t)n >= sizeof joined) {
            snprintf(err, err_len, "video path too long");
            free(th->widgets);
            th->widgets = NULL;
            return TRVM_ERR_THEME_STRUCTURE;
        }
        memcpy(th->bg.path, joined, (size_t)n + 1);
    }

    /* `clip =` lines only make sense for a video background. (f is
     * already closed here, so no LOAD_ERR.) */
    if (th->bg.n_segs > 0 && th->bg.kind != TRVM_BG_VIDEO) {
        snprintf(err, err_len, "clip lines need a video background");
        free(th->widgets);
        th->widgets = NULL;
        return TRVM_ERR_THEME_STRUCTURE;
    }
    if (th->bg.fps > 0.0 && th->bg.kind != TRVM_BG_VIDEO) {
        snprintf(err, err_len, "fps line needs a video background");
        free(th->widgets);
        th->widgets = NULL;
        return TRVM_ERR_THEME_STRUCTURE;
    }

    return 0;
}

int trvm_theme_load(const char *dir, struct trvm_theme **out, char *err,
                    size_t err_len)
{
    *out = NULL;
    struct trvm_theme *th = malloc(sizeof *th);
    if (!th) {
        snprintf(err, err_len, "out of memory while loading theme %s", dir);
        return TRVM_ERR_NO_MEM;
    }
    int rc = theme_load_into(dir, th, err, err_len);
    if (rc != 0) {
        free(th);              /* theme_load_into released the widgets */
        return rc;
    }
    *out = th;
    return 0;
}

void trvm_theme_free(struct trvm_theme *th)
{
    if (!th)
        return;
    free(th->widgets);
    free(th);
}

struct trvm_widget *trvm_theme_find(const struct trvm_theme *th,
                                   const char *name)
{
    for (int i = 0; i < th->n_widgets; i++)
        if (strcmp(th->widgets[i].name, name) == 0)
            return (struct trvm_widget *)&th->widgets[i];
    return NULL;
}
