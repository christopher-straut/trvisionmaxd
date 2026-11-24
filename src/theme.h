/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * theme.h: theme.txt parsing and validation (see docs/theme-format.md).
 *
 * A theme is a directory: theme.txt (required) + background.jpg (optional,
 * fixed name). This module turns the directory into a flat, validated
 * struct the renderer can walk. All theme validation happens here; the
 * renderer trusts the result and never re-validates.
 *
 * Errors are the TRVM_ERR_THEME_* / _WIDGET_PROP / _FONT_MISSING codes
 * from errors.h; on failure *msg carries a widget name + line number
 * where the format calls for one.
 * ------------------------------------------------------------------ */
#ifndef TRVM_THEME_H
#define TRVM_THEME_H

#include <limits.h>  /* PATH_MAX */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Max `clip =` segments per video background (stitch list, in order). */
#define TRVM_MAX_CLIPS 8

/* ── Background ───────────────────────────────────────────────────── */
enum trvm_bg_kind { TRVM_BG_COLOR, TRVM_BG_GRADIENT, TRVM_BG_IMAGE,
                    TRVM_BG_VIDEO };
struct trvm_color { uint8_t r, g, b; };

struct trvm_bg {
    enum trvm_bg_kind kind;
    struct trvm_color c1, c2;   /* color: c1; gradient: c1->c2 */
    int horizontal;             /* gradient axis (default false=vertical) */
    char image[128];            /* TRVM_BG_IMAGE: fixed "background.jpg" */
    char path[PATH_MAX];        /* TRVM_BG_VIDEO: video file path        */
    /* Video-only: the segments to play, in theme order, stitched
     * head-to-tail into one looping play. `n_segs == 0` means "the
     * whole clip" (the default when no `clip =` line is given).
     * Values are seconds, as doubles. */
    double seg_start[TRVM_MAX_CLIPS];
    double seg_end[TRVM_MAX_CLIPS];
    int n_segs;
    /* TRVM_BG_VIDEO only: target playback rate (fps). 0 means "play at
     * the source rate" (the default); a positive value makes the engine
     * skip frames so only every source frame that lands on the target
     * grid is presented. Values above the source rate are treated as
     * "play at the source rate" (the engine never presents faster than
     * the source, so there is nothing to gain). Validated: must be >= 1
     * when present. */
    double fps;
};

/* ── Widgets ──────────────────────────────────────────────────────── */
enum trvm_widget_type { TRVM_W_TEXT, TRVM_W_BAR, TRVM_W_RECT, TRVM_W_GRAPH };
enum trvm_align { TRVM_ALIGN_LEFT, TRVM_ALIGN_CENTER, TRVM_ALIGN_RIGHT };
enum trvm_fallback { TRVM_FB_HIDE, TRVM_FB_NA };   /* default: hide */

struct trvm_widget {
    char name[24];
    enum trvm_widget_type wtype;
    double bx, by, bw, bh;   /* percent box, 0..100, decimals kept */

    /* text */
    char field[64];      /* empty for literal / non-text */
    char text[64];       /* literal, when field is empty */
    char format[48];     /* printf for numbers, strftime for time */
    int format_set;
    struct trvm_color fg; int fg_set;
    struct trvm_color bg; int bg_set;   /* text background (optional) */
    int scale;           /* 0 = auto (largest that fits), else 1..4 */
    int size;            /* explicit font size in px (0 = use scale)     */
    char font[128];      /* per-widget font file ("" = the theme font)   */
    struct trvm_color shadow; int shadow_set;  /* text drop shadow       */
    enum trvm_align align;
    /* ampm=small: a time widget draws its AM/PM (%p) smaller, on the
     * same baseline, and aligns the time and the AM/PM as one line. */
    int ampm_small;
    /* unit: display unit for a numeric rate field (e.g. net.rx_bps).
     * "" = raw value, else one of auto/kb/mb/gb/mbit/gbit/kib/mib/gib.
     * format= still controls the decimals; a suffix is always shown. */
    char unit[8];
    int unit_set;

    /* bar */
    double min, max;
    int min_set, max_set;   /* 0 -> the renderer uses 0 / 100 */
    struct trvm_color fill; int fill_set;     /* bar fill; rect color;
                                                 graph area under the line */
    int opacity;         /* rect / graph area: 0..100 (default 100 rect,
                            35 graph area)                              */
    int opacity_set;
    struct trvm_color track; int track_set;
    int overlay;         /* draw value text */
    struct trvm_color fg_bar; int fg_bar_set;          /* over the fill */
    struct trvm_color fg_bar_track; int fg_bar_track_set; /* over the track
                                                           (default = track) */


    /* graph (sparkline) */
    int window;          /* seconds of history shown (default 60)        */
    int line_px;         /* line thickness in px (default 2)             */

    /* thresholds (text fg, bar fill, graph line/area). warn > crit means
     * "low is bad" (e.g. free memory); otherwise high is bad. */
    double warn, crit;
    int warn_set, crit_set;
    struct trvm_color warn_color, crit_color;

    /* common */
    enum trvm_fallback fallback;
    int fallback_set;    /* 0 -> hide (the default) */
    char line[64];       /* raw source line, for error messages */
};

struct trvm_theme {
    char dir[PATH_MAX];
    struct trvm_bg bg;
    char font[128];      /* optional: a font file in the theme dir (TTF/OTF) */
    int  font_set;       /* 0 -> use the system default (DejaVu Sans Mono)   */
    struct trvm_widget *widgets;
    int n_widgets;
};

/* Load the theme directory into a newly allocated theme. On success
 * returns 0 and sets *out (release with trvm_theme_free). On failure
 * returns a TRVM_ERR_* code, *out is NULL, and *err gets a human string
 * (widget name + line). */
int  trvm_theme_load(const char *dir, struct trvm_theme **out, char *err,
                     size_t err_len);
/* Release a theme from trvm_theme_load (the widgets and the struct).
 * NULL-safe. */
void trvm_theme_free(struct trvm_theme *th);

/* Name -> widget (for error reporting and tests); NULL if absent. */
struct trvm_widget *trvm_theme_find(const struct trvm_theme *th,
                                   const char *name);

#endif /* TRVM_THEME_H */
