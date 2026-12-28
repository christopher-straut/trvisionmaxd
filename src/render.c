/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* render.c: frame composition for trvisionmaxd (see render.h).
 *
 * Composes one UPRIGHT 480x854 (TRVM_PORTRAIT_W x TRVM_PORTRAIT_H) RGB frame
 * from a loaded theme and a data snapshot: the background first (solid
 * color, two-stop gradient, or a cover-scaled background.jpg decoded once at
 * open), then the widgets in theme line order, so a later widget paints over
 * an earlier one.
 *
 * The theme layer has already validated everything geometric (docs/
 * theme-format.md); this module trusts the struct and does only the per-
 * sample work: looking field values up, honoring each widget's `fallback`
 * when a field is absent, fitting font scale to the box, and clamping bar
 * values to [min, max].
 *
 * Text widgets are cached: each widget's glyphs are rasterized into a
 * small strip when its text or size changes, and later frames only blit
 * the strip (a coverage blend for plain text, a copy for boxed text).
 */
#include "render.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "errors.h"     /* TRVM_ERR_* codes                               */
#include "frame.h"      /* TRVM_PORTRAIT_W/H geometry                     */
#include "jpeg.h"       /* background.jpg decode                          */

/* ------------------------------------------------------------------ */
/* Background                                                          */
/* ------------------------------------------------------------------ */

/* The color a share t (0..1) of the way from a to b. */
static struct trvm_color mix_color(struct trvm_color a, struct trvm_color b,
                                   double t)
{
    const struct trvm_color c = {
        (uint8_t)(a.r + (b.r - a.r) * t),
        (uint8_t)(a.g + (b.g - a.g) * t),
        (uint8_t)(a.b + (b.b - a.b) * t),
    };
    return c;
}

static void fill_rect(uint8_t *buf, int x, int y, int bw, int bh,
                      const struct trvm_color c);

/*
 * Draw the background inside the rectangle [x0, x1) x [y0, y1): the
 * picture if there is one, else the gradient, else one color. (A video
 * background is composited by the daemon via the overlay path. If the
 * video failed, its theme gets the default color here.)
 *
 * A vertical gradient (the default) runs from c1 at the top to c2 at the
 * bottom, a horizontal one from c1 at the left to c2 at the right. The
 * color depends on one coordinate only, so the blend is worked out once
 * per row or once per column.
 */
static void draw_background(const struct trvm_bg *bg, const uint8_t *img,
                            uint8_t *buf, int x0, int y0, int x1, int y1)
{
    const size_t stride = (size_t)TRVM_PORTRAIT_W * 3;
    const size_t at = (size_t)x0 * 3, n = (size_t)(x1 - x0) * 3;
    if (x1 <= x0 || y1 <= y0)
        return;
    if (bg->kind == TRVM_BG_IMAGE && img) {
        /* Cover-scaled to exactly the portrait size: copied 1:1. */
        for (int y = y0; y < y1; y++)
            memcpy(buf + (size_t)y * stride + at,
                   img + (size_t)y * stride + at, n);
        return;
    }
    if (bg->kind == TRVM_BG_GRADIENT && !bg->horizontal) {
        for (int y = y0; y < y1; y++)
            fill_rect(buf, x0, y, x1 - x0, 1,
                      mix_color(bg->c1, bg->c2,
                                (double)y / (TRVM_PORTRAIT_H - 1)));
        return;
    }
    /* Every row is the same: draw the first and copy it down. */
    for (int x = x0; x < x1; x++)
        fill_rect(buf, x, y0, 1, 1,
                  bg->kind == TRVM_BG_GRADIENT
                      ? mix_color(bg->c1, bg->c2,
                                  (double)x / (TRVM_PORTRAIT_W - 1))
                      : bg->c1);
    const uint8_t *first = buf + (size_t)y0 * stride + at;
    for (int y = y0 + 1; y < y1; y++)
        memcpy(buf + (size_t)y * stride + at, first, n);
}

/*
 * Decode a JPEG file and scale the picture to COVER exactly w x h: one uniform
 * factor s = max(w/sw, h/sh) so both axes are filled, then a centered
 * crop of the overflow. Each destination pixel center maps back to
 * source coordinates ((x + 0.5) + crop_x) / s - 0.5 and is bilinearly
 * sampled. Returns 0 with *out (malloc'd w*h*3 RGB) or -1 on failure.
 */
static int decode_jpeg_cover(const char *path, int w, int h, uint8_t **out)
{
    uint8_t *src;
    int sw, sh;
    if (trvm_jpeg_decode_file(path, &src, &sw, &sh) != 0)
        return -1;
    if (sw <= 0 || sh <= 0) {
        free(src);
        return -1;
    }

    uint8_t *dst = (uint8_t *)malloc((size_t)w * h * 3);
    if (!dst) {
        free(src);
        return -1;
    }

    const double sx = (double)w / sw;
    const double sy = (double)h / sh;
    const double s  = (sx > sy) ? sx : sy;
    /* Crop origin, in scaled-image pixels. */
    const double cx = (sw * s - w) / 2.0;
    const double cy = (sh * s - h) / 2.0;

    for (int y = 0; y < h; y++) {
        double fy = (y + 0.5 + cy) / s - 0.5;
        if (fy < 0) fy = 0;
        if (fy > sh - 1) fy = sh - 1;
        const int y0 = (int)fy;
        const int y1 = (y0 + 1 < sh) ? y0 + 1 : y0;
        const double ty = fy - y0;
        const uint8_t *r0 = src + (size_t)y0 * sw * 3;
        const uint8_t *r1 = src + (size_t)y1 * sw * 3;
        for (int x = 0; x < w; x++) {
            double fx = (x + 0.5 + cx) / s - 0.5;
            if (fx < 0) fx = 0;
            if (fx > sw - 1) fx = sw - 1;
            const int x0 = (int)fx;
            const int x1 = (x0 + 1 < sw) ? x0 + 1 : x0;
            const double tx = fx - x0;
            uint8_t *d = dst + ((size_t)y * w + x) * 3;
            for (int c = 0; c < 3; c++) {
                const double top = r0[x0 * 3 + c] * (1 - tx) +
                                   r0[x1 * 3 + c] * tx;
                const double bot = r1[x0 * 3 + c] * (1 - tx) +
                                   r1[x1 * 3 + c] * tx;
                d[c] = (uint8_t)(top * (1 - ty) + bot * ty + 0.5);
            }
        }
    }
    free(src);
    *out = dst;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/*
 * Per-text-widget strip cache: the widget's glyphs rasterized once into a
 * box-sized strip. The strip is either opaque RGB (bg_set) or a coverage
 * map (no box: white glyphs over black reduce to the glyph coverage, so a
 * per-frame blit re-applies the widget's real fg color over the moving
 * background, identical to a fresh rasterize, without the FT work).
 */
struct text_cache {
    uint8_t *strip;    /* malloc'd box-sized RGB/coverage strip (NULL=empty) */
    int     w, h;      /* strip pixel size (== the widget box)              */
    int     px;        /* font pixel size this strip was rasterized at      */
    int     bg;        /* 1 opaque (bg_set), 0 coverage                   */
    int     sd;        /* drop-shadow offset in px (0: no shadow)          */
    struct trvm_color kfg, kshadow; /* colors baked into an opaque strip  */
    char    key[96];   /* the text this strip currently holds             */
};

/* A graph widget's history: one value per sampler poll (NaN = absent),
 * a ring of `cap` points covering the widget's window. */
struct graph_hist {
    float        *v;
    int           cap, n, head;  /* head: next slot to write */
    unsigned long seq;           /* snapshot seq of the newest point */
};

/*
 * How a widget looks for one snapshot: everything its painter takes from
 * the data. Two snapshots that give a widget the same look give it the
 * same pixels, so comparing looks tells which widgets to paint again.
 * The struct is zeroed before it is filled in, and compared with memcmp.
 */
struct look {
    enum { LOOK_HIDDEN = 0,    /* no value: nothing is drawn          */
           LOOK_SHOWN,
           LOOK_NO_VALUE       /* a bar without a value: only a track */
    }       state;
    struct trvm_color color;   /* text, or a bar's fill               */
    int     fill_w;            /* a bar's filled width in px          */
    size_t  main_len;          /* text: see struct line_split         */
    size_t  small_at;          /* text: where a small AM/PM starts, or
                                * 0 for none                          */
    unsigned long seq;         /* a graph's newest sample             */
    char    text[96];          /* text, or the value on a bar         */
};

/* A widget's reach: the pixels [x0, x1) x [y0, y1) it can draw on. */
struct reach { int x0, y0, x1, y1; };

struct trvm_render {
    const struct trvm_theme *theme; /* caller keeps valid until close()  */
    struct trvm_font        *font;
    uint8_t                 *bg_img; /* decoded cover-scaled background  */
    struct reach            *reach;  /* per widget                       */
    /* 1 for each widget that never changes and can be painted into what
     * lies under the others, once (see find_bakeable). */
    uint8_t                 *bakeable;
    int                      bg_baked; /* bg_img holds those widgets     */
    /* What the kept drawing (frame, or the ov_* overlay) shows now: the
     * look of each widget, and which of the two it is. */
    struct look             *looks;
    uint8_t                 *picked; /* scratch: the widgets to repaint  */
    enum { DRAWN_NOTHING = 0, DRAWN_FRAME, DRAWN_OVERLAY } drawn;
    uint8_t                 *frame;  /* trvm_render_update_frame's picture */
    uint8_t dirty[TRVM_WIRE_MCU_ROWS * TRVM_WIRE_MCU_COLS];
    struct text_cache      *text_caches; /* one per widget, [n_widgets]   */
    struct trvm_font      **wfonts;  /* per widget: its font (shared)      */
    uint8_t                *wfont_owned; /* 1 where wfonts[i] is closed here */
    struct graph_hist      *hist;    /* per widget (graph widgets only)    */

    /* Widget overlay for video backgrounds (see trvm_render_update_overlay).
     * All NULL until first use. */
    uint8_t *ov_black;      /* portrait: the widgets painted over black  */
    uint8_t *ov_white;      /* portrait: the widgets painted over white  */
    uint8_t *ov_black0;     /* ov_black and ov_white with only the       */
    uint8_t *ov_white0;     /* bakeable widgets on them                  */
    uint8_t *ov_base;       /* wire layout: widget color premultiplied by
                             * coverage (== the over-black render)        */
    uint8_t *ov_keep;       /* wire layout: per-channel background weight
                             * 0..255 (== white render - black render)    */
    /* The overlay digested for the coefficient splice (jpeg.h). The plan
     * matches ov_base / ov_keep while ov_plan_ok is 1 (a NULL plan then
     * means an overlay without widget pixels). */
    struct trvm_splice_plan *ov_plan;
    int      ov_plan_ok;
    int      ov_valid;      /* ov_* describe ov_snap                      */
    struct trvm_snap ov_snap; /* the snapshot the overlay was built from */
};

/* Free a widget's text-cache strips (no-op for NULL / non-text widgets). */
static void free_text_caches(struct trvm_render *r)
{
    if (!r->text_caches)
        return;
    for (size_t i = 0; i < (size_t)r->theme->n_widgets; i++)
        free(r->text_caches[i].strip);
    free(r->text_caches);
    r->text_caches = NULL;
}

/* A file named in a theme (background.jpg): an absolute path as is,
 * anything else relative to the theme directory. Returns 0, or -1 if too
 * long. Fonts go through trvm_font_find instead. */
static int theme_file_path(const struct trvm_theme *th, const char *file,
                           char *out, size_t n)
{
    int len = (file[0] == '/') ? snprintf(out, n, "%s", file)
                               : snprintf(out, n, "%s/%s", th->dir, file);
    return (len >= 0 && (size_t)len < n) ? 0 : -1;
}

static void find_bakeable(struct trvm_render *r);

static void free_overlay(struct trvm_render *r)
{
    free(r->ov_black);
    free(r->ov_white);
    free(r->ov_black0);
    free(r->ov_white0);
    free(r->ov_base);
    free(r->ov_keep);
    r->ov_black = r->ov_white = r->ov_black0 = r->ov_white0 = NULL;
    r->ov_base = r->ov_keep = NULL;
}

int trvm_render_open(struct trvm_render **out, const struct trvm_theme *theme)
{
    if (!theme)
        return TRVM_ERR_THEME_MISSING;

    struct trvm_render *r = (struct trvm_render *)calloc(1, sizeof *r);
    if (!r)
        return TRVM_ERR_NO_MEM;
    r->theme = theme;
    int rc = 0;

    /* Font: the theme's font if the theme named one, else the built-in
     * system default. */
    char path[PATH_MAX];
    const char *font_file = NULL;  /* NULL -> system default */
    int font_index = 0;            /* the face inside font_file */
    if (theme->font_set && theme->font[0]) {
        if (trvm_font_find(theme->font, theme->dir, path, sizeof path,
                           &font_index) != 0) {
            rc = TRVM_ERR_FONT_MISSING;
            goto fail;
        }
        font_file = path;
    }
    if (trvm_font_open(&r->font, font_file, font_index) != 0) {
        rc = TRVM_ERR_FONT_MISSING;
        goto fail;
    }

    /* Per-widget state: text caches, fonts, graph histories (all zeroed;
     * widgets that don't need theirs never touch them). */
    const int n = theme->n_widgets;
    if (n > 0) {
        r->text_caches = calloc((size_t)n, sizeof *r->text_caches);
        r->wfonts = calloc((size_t)n, sizeof *r->wfonts);
        r->wfont_owned = calloc((size_t)n, 1);
        r->hist = calloc((size_t)n, sizeof *r->hist);
        r->reach = calloc((size_t)n, sizeof *r->reach);
        r->bakeable = calloc((size_t)n, 1);
        r->looks = calloc((size_t)n, sizeof *r->looks);
        r->picked = calloc((size_t)n, 1);
        if (!r->text_caches || !r->wfonts || !r->wfont_owned || !r->hist ||
            !r->reach || !r->bakeable || !r->looks || !r->picked) {
            rc = TRVM_ERR_NO_MEM;
            goto fail;
        }
    }
    for (int i = 0; i < n; i++) {
        const struct trvm_widget *w = &theme->widgets[i];
        r->wfonts[i] = r->font;
        if (w->font[0]) {
            /* Share one face between widgets naming the same file. */
            for (int j = 0; j < i; j++)
                if (strcmp(theme->widgets[j].font, w->font) == 0) {
                    r->wfonts[i] = r->wfonts[j];
                    break;
                }
            if (r->wfonts[i] == r->font) {
                if (trvm_font_find(w->font, theme->dir, path, sizeof path,
                                   &font_index) != 0 ||
                    trvm_font_open(&r->wfonts[i], path, font_index) != 0) {
                    r->wfonts[i] = r->font;
                    rc = TRVM_ERR_FONT_MISSING;
                    goto fail;
                }
                r->wfont_owned[i] = 1;
            }
        }
        if (w->wtype == TRVM_W_GRAPH) {
            /* One point per sampler poll across the window. */
            struct graph_hist *h = &r->hist[i];
            h->cap = (int)(w->window / TRVM_SAMPLE_PERIOD_S + 0.5) + 1;
            h->v = malloc((size_t)h->cap * sizeof *h->v);
            if (!h->v) {
                rc = TRVM_ERR_NO_MEM;
                goto fail;
            }
            h->seq = (unsigned long)-1;  /* the first render appends */
        }
    }

    find_bakeable(r);

    /* Background image, if the theme wants one, is decoded and cover-scaled
     * once here (not per frame). */
    if (theme->bg.kind == TRVM_BG_IMAGE) {
        if (theme_file_path(theme, theme->bg.image, path, sizeof path) != 0 ||
            decode_jpeg_cover(path, TRVM_PORTRAIT_W, TRVM_PORTRAIT_H,
                              &r->bg_img) != 0) {
            rc = TRVM_ERR_BG_IMAGE;
            goto fail;
        }
    }

    *out = r;
    return 0;

fail:
    trvm_render_close(r);
    return rc;
}

void trvm_render_close(struct trvm_render *r)
{
    if (!r)
        return;
    for (int i = 0; r->theme && i < r->theme->n_widgets; i++) {
        if (r->wfont_owned && r->wfont_owned[i])
            trvm_font_close(r->wfonts[i]);
        if (r->hist)
            free(r->hist[i].v);
    }
    free(r->wfonts);
    free(r->wfont_owned);
    free(r->hist);
    if (r->font)
        trvm_font_close(r->font);
    free(r->bg_img);
    free(r->reach);
    free(r->bakeable);
    free(r->looks);
    free(r->picked);
    free(r->frame);
    free_text_caches(r);
    free_overlay(r);
    trvm_splice_plan_free(r->ov_plan);
    free(r);
}

/* Percent of the screen -> nearest pixel line. */
static int pct_px(double pct, int dim)
{
    return (int)(pct / 100.0 * dim + 0.5);
}

/* Percentage box -> integer pixel box on the 480x854 portrait. w/h > 0 and
 * x+w, y+h <= 100 are guaranteed by theme validation. Both edges are
 * rounded from their own positions (the right edge from x+w), so boxes
 * placed edge to edge in percent also meet exactly in pixels. A box
 * thinner than a pixel still gets one (a hairline divider). */
static void box_px(const struct trvm_widget *w, int *x, int *y, int *bw,
                   int *bh)
{
    *x  = pct_px(w->bx, TRVM_PORTRAIT_W);
    *y  = pct_px(w->by, TRVM_PORTRAIT_H);
    *bw = pct_px(w->bx + w->bw, TRVM_PORTRAIT_W) - *x;
    *bh = pct_px(w->by + w->bh, TRVM_PORTRAIT_H) - *y;
    if (*bw < 1) *bw = 1;
    if (*bh < 1) *bh = 1;
    if (*x > TRVM_PORTRAIT_W - 1) *x = TRVM_PORTRAIT_W - 1;
    if (*y > TRVM_PORTRAIT_H - 1) *y = TRVM_PORTRAIT_H - 1;
    if (*x + *bw > TRVM_PORTRAIT_W) *bw = TRVM_PORTRAIT_W - *x;
    if (*y + *bh > TRVM_PORTRAIT_H) *bh = TRVM_PORTRAIT_H - *y;
}

/* Paint a solid rectangle at (x,y) of size (bw,bh), clipping to the buffer.
 * The first 16 pixels are written one by one and then copied along the
 * row, and the finished row is copied down. */
static void fill_rect(uint8_t *buf, int x, int y, int bw, int bh,
                      const struct trvm_color c)
{
    const int x1 = x + bw < TRVM_PORTRAIT_W ? x + bw : TRVM_PORTRAIT_W;
    const int y1 = y + bh < TRVM_PORTRAIT_H ? y + bh : TRVM_PORTRAIT_H;
    if (x1 <= x || y1 <= y)
        return;
    const size_t stride = (size_t)TRVM_PORTRAIT_W * 3;
    const size_t n = (size_t)(x1 - x) * 3;
    uint8_t *first = buf + (size_t)y * stride + (size_t)x * 3;
    for (size_t i = 0; i < n && i < 48; i += 3) {
        first[i + 0] = c.r;
        first[i + 1] = c.g;
        first[i + 2] = c.b;
    }
    for (size_t i = 48; i < n; i += 48)
        memcpy(first + i, first, n - i < 48 ? n - i : 48);
    for (int py = y + 1; py < y1; py++)
        memcpy(first + (size_t)(py - y) * stride, first, n);
}

/* Produce the display string for a widget's field at `scale`. `fmt` is the
 * widget's format (or its default, per kind); returns 1 and fills `buf` on
 * success, 0 if the field has no current value. */
static int widget_text(const struct trvm_snap *snap, const char *field,
                       const char *fmt, const char *unit,
                       char *buf, size_t n)
{
    if (!field[0])
        return 0;
    struct trvm_field_ref ref = trvm_field_lookup(snap, field);
    if (!ref.present)
        return 0;
    if (ref.kind == TRVM_FIELD_STR) {
        snprintf(buf, n, "%s", ref.str);
        return 1;
    }
    /* TRVM_FIELD_NUM: printf-style, optionally with a display unit.
     * trvm_format_rate applies `fmt` (the user's format or the default
     * %.0f) to the value and appends a unit suffix when `unit` is set
     * (unit= auto/kb/mb/gb/mbit/gbit/kib/mib/gib). snprintf truncates to
     * the buffer; a %s/%d in the user's format on a numeric field would be
     * an authoring mistake, so we always format exactly one double. */
    return trvm_format_rate(ref.num, fmt, unit, buf, n);
}

/* The time field is special: its format is strftime, not printf. */
static int widget_time_text(const struct trvm_snap *snap, const char *fmt,
                            char *buf, size_t n)
{
    if (!snap->have_time)
        return 0;
    const char *f = (fmt && fmt[0]) ? fmt : "%H:%M:%S";
    size_t len = strftime(buf, n, f, &snap->time_tm);
    return len > 0;
}

/*
 * A small AM/PM (ampm=small): the line splits into a full-size part and a
 * smaller AM/PM part that shares the baseline. `main_len` is the byte length
 * of the full-size part (any spaces before the AM/PM dropped), and `small`
 * points at the AM/PM part. A line without a split has small == NULL.
 */
struct line_split {
    size_t      main_len;
    const char *small;
};

#define AMPM_SIZE_PCT 38   /* the AM/PM's size, as a percent of the time's */
#define AMPM_GAP_PCT   8   /* the gap before the AM/PM, as a percent of px */

static int ampm_px(int px)
{
    int s = (px * AMPM_SIZE_PCT + 50) / 100;
    return s > 0 ? s : 1;
}

/* Find the AM/PM in a formatted time line: the last place the line holds
 * what %p gives for the current time ("AM" or "PM"). */
static struct line_split ampm_split(const struct trvm_widget *w,
                                    const struct trvm_snap *snap,
                                    const char *text)
{
    struct line_split sp = { strlen(text), NULL };
    if (!w->ampm_small || !snap->have_time)
        return sp;
    char ap[16];
    if (strftime(ap, sizeof ap, "%p", &snap->time_tm) == 0 || !ap[0])
        return sp;
    const char *hit = NULL;
    for (const char *p = strstr(text, ap); p; p = strstr(p + 1, ap))
        hit = p;
    if (!hit || hit == text)
        return sp;   /* no AM/PM, or nothing before it to make it smaller than */
    size_t n = (size_t)(hit - text);
    while (n > 0 && text[n - 1] == ' ')
        n--;
    sp.main_len = n;
    sp.small = hit;
    return sp;
}

/* Width of a line at `px`, counting a small AM/PM at its own size. */
static int line_width(const struct trvm_font *font, const char *text,
                      struct line_split sp, int px)
{
    if (!sp.small)
        return trvm_font_text_width(font, text, px);
    char main[96];
    snprintf(main, sizeof main, "%.*s", (int)sp.main_len, text);
    return trvm_font_text_width(font, main, px) +
           (px * AMPM_GAP_PCT + 50) / 100 +
           trvm_font_text_width(font, sp.small, ampm_px(px));
}

/* Largest font scale (1..4) whose em-box height AND text width both fit the
 * box; falls back to 1 (which the caller clips). */
static int fit_scale(const struct trvm_font *font, const char *text,
                     struct line_split sp, int bw, int bh, int theme_scale)
{
    if (theme_scale >= 1 && theme_scale <= 4)
        return theme_scale;
    int best = 0;
    for (int s = 4; s >= 1; s--) {
        int px = s * 16;
        if (trvm_font_text_height(font, px) <= bh &&
            line_width(font, text, sp, px) <= bw) {
            best = s;
            break;
        }
    }
    return best ? best : 1;
}

/* ------------------------------------------------------------------ */
/* Widget painters                                                     */
/* ------------------------------------------------------------------ */

/*
 * Rasterize a text widget's glyphs once into a box-sized strip (cached on
 * the widget). The strip's pixel size is the widget box (w x h). Two forms:
 *  - bg_set:  opaque RGB: the box filled with the widget bg, fg glyphs on
 *             top. Blitted as a straight copy.
 *  - no box:  coverage: fg drawn as white over black. The alpha blend
 *             (255-a)*0 + a*255 / 255 == a, so every channel holds the
 *             glyph coverage; blit re-applies the widget's real fg over the
 *             background per frame (identical to a fresh rasterize, without
 *             the FreeType work).
 * Text is em-box centered vertically in the box and aligned horizontally
 * (left/center/right); fit_scale already keeps the text within the box.
 */
static void text_cache_ensure(struct text_cache *tc,
                              struct trvm_font *font, const char *text,
                              struct line_split sp,
                              int px, int w, int h,
                              enum trvm_align align, int bg_set,
                              const struct trvm_color bg,
                              const struct trvm_color fg,
                              int shadow_set, const struct trvm_color shadow)
{
    const int sd = shadow_set ? (px / 16 > 1 ? px / 16 : 1) : 0;
    if (tc->strip && tc->px == px && strcmp(tc->key, text) == 0 &&
        tc->sd == sd &&
        (!tc->bg || (memcmp(&tc->kfg, &fg, sizeof fg) == 0 &&
                     memcmp(&tc->kshadow, &shadow, sizeof shadow) == 0)))
        return; /* unchanged: reuse the strip */
    free(tc->strip);
    tc->strip = NULL;
    tc->px = 0;
    tc->key[0] = 0;

    uint8_t *strip = (uint8_t *)calloc((size_t)w * (size_t)h * 3, 1);
    if (!strip)
        return; /* OOM: leave the cache empty; blit is a no-op */

    if (bg_set) {
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
            strip[i * 3 + 0] = bg.r;
            strip[i * 3 + 1] = bg.g;
            strip[i * 3 + 2] = bg.b;
        }
    }

    int ascent = trvm_font_ascent_px(font, px);
    int baseline = (h - px) / 2 + ascent; /* em-box centered in the box */
    int tw = line_width(font, text, sp, px);
    int tx = 0;
    if (align == TRVM_ALIGN_CENTER)
        tx = (w - tw) / 2;
    else if (align == TRVM_ALIGN_RIGHT)
        tx = w - tw;

    /* The line as up to two runs: the full-size text, then (with a small
     * AM/PM) the AM/PM at its own size and x, on the same baseline. */
    char main[96];
    snprintf(main, sizeof main, "%.*s", (int)sp.main_len, text);
    const char *runs[2] = { main, sp.small };
    int run_px[2] = { px, ampm_px(px) };
    int run_x[2] = { tx, 0 };
    if (sp.small)
        run_x[1] = tx + trvm_font_text_width(font, main, px) +
                   (px * AMPM_GAP_PCT + 50) / 100;
    const int n_runs = sp.small ? 2 : 1;

    for (int i = 0; i < n_runs; i++) {
        if (bg_set) {
            /* Opaque strip: bake shadow then text in their real colors. */
            if (sd)
                trvm_font_draw(font, strip, w, h, run_x[i] + sd,
                               baseline + sd, run_px[i],
                               shadow.r, shadow.g, shadow.b, runs[i]);
            trvm_font_draw(font, strip, w, h, run_x[i], baseline, run_px[i],
                           fg.r, fg.g, fg.b, runs[i]);
        } else {
            /* Coverage strip; the shadow is the same coverage, offset,
             * applied at blit time. */
            trvm_font_draw(font, strip, w, h, run_x[i], baseline, run_px[i],
                           255, 255, 255, runs[i]);
        }
    }

    tc->strip = strip;
    tc->w = w;
    tc->h = h;
    tc->px = px;
    tc->bg = bg_set ? 1 : 0;
    tc->sd = sd;
    tc->kfg = fg;
    tc->kshadow = shadow;
    snprintf(tc->key, sizeof tc->key, "%s", text);
}

static inline void blend_px(uint8_t *p, uint8_t a, struct trvm_color c)
{
    p[0] = (uint8_t)(((255 - a) * p[0] + a * c.r) / 255);
    p[1] = (uint8_t)(((255 - a) * p[1] + a * c.g) / 255);
    p[2] = (uint8_t)(((255 - a) * p[2] + a * c.b) / 255);
}

/* Are the 16 pixels at p all zero? */
static int blank16(const uint8_t *p)
{
    uint64_t w[6];
    memcpy(w, p, sizeof w);
    return (w[0] | w[1] | w[2] | w[3] | w[4] | w[5]) == 0;
}

/* Blit a widget's cached strip onto the portrait at its box (x, y). An opaque
 * strip holds the final color per pixel (bg + glyph), so the strip copies over
 * the box row by row. A coverage strip holds the glyph coverage (white-on-black
 * => the R channel is the coverage): the shadow color is blended through the
 * coverage offset by tc->sd, then the fg through the coverage itself. */
static void text_cache_blit(uint8_t *dst, int x, int y,
                            const struct text_cache *tc,
                            const struct trvm_color fg,
                            const struct trvm_color shadow)
{
    if (!tc->strip)
        return;
    const size_t stride = (size_t)TRVM_PORTRAIT_W * 3;
    const size_t sstride = (size_t)tc->w * 3;
    for (int py = 0; py < tc->h; py++) {
        const uint8_t *srow = tc->strip + (size_t)py * sstride;
        uint8_t *drow = dst + (size_t)(y + py) * stride + (size_t)x * 3;
        if (tc->bg) {
            memcpy(drow, srow, sstride);
            continue;
        }
        const uint8_t *shrow = (tc->sd && py >= tc->sd)
                                   ? srow - (size_t)tc->sd * sstride : NULL;
        for (int px_ = 0; px_ < tc->w; px_++) {
            /* Most of a strip is blank: step over 16 pixels at a time. */
            while (px_ + 16 <= tc->w && blank16(srow + (size_t)px_ * 3) &&
                   (!shrow || (px_ >= tc->sd &&
                               blank16(shrow + (size_t)(px_ - tc->sd) * 3))))
                px_ += 16;
            if (px_ == tc->w)
                break;
            uint8_t *p = drow + (size_t)px_ * 3;
            if (shrow && px_ >= tc->sd) {
                const uint8_t sa = shrow[(size_t)(px_ - tc->sd) * 3];
                if (sa)
                    blend_px(p, sa, shadow);
            }
            const uint8_t a = srow[(size_t)px_ * 3];
            if (a)
                blend_px(p, a, fg);
        }
    }
}

/* The color for a numeric value under the widget's thresholds. With both
 * set and warn > crit, low values are the bad ones (e.g. free memory);
 * otherwise high values are. */
enum { LEVEL_OK, LEVEL_WARN, LEVEL_CRIT };

static int value_level(const struct trvm_widget *w, double v)
{
    if (w->warn_set && w->crit_set && w->warn > w->crit) {
        if (v <= w->crit) return LEVEL_CRIT;
        if (v <= w->warn) return LEVEL_WARN;
        return LEVEL_OK;
    }
    if (w->crit_set && v >= w->crit) return LEVEL_CRIT;
    if (w->warn_set && v >= w->warn) return LEVEL_WARN;
    return LEVEL_OK;
}

static struct trvm_color level_color(const struct trvm_widget *w, double v,
                                     struct trvm_color normal)
{
    switch (value_level(w, v)) {
    case LEVEL_CRIT: return w->crit_color;
    case LEVEL_WARN: return w->warn_color;
    default:         return normal;
    }
}

/* Font size for a text line: explicit size=, else scale= / auto-fit. */
static int widget_px(const struct trvm_font *font, const struct trvm_widget *w,
                     const char *text, struct line_split sp, int bw, int bh)
{
    if (w->size > 0)
        return w->size;
    return fit_scale(font, text, sp, bw, bh, w->scale) * 16;
}

static void look_text(const struct trvm_widget *w,
                      const struct trvm_snap *snap, struct look *lk)
{
    char *text = lk->text;
    const size_t n = sizeof lk->text;
    lk->color = w->fg;
    /* A literal `text="..."` widget has an empty `field`; its content is
     * static and always present (the fallback rule is for absent fields). */
    if (!w->field[0]) {
        snprintf(text, n, "%s", w->text);
    } else if (strcmp(w->field, "time") == 0) {
        if (!widget_time_text(snap, w->format_set ? w->format : NULL,
                              text, n)) {
            if (w->fallback == TRVM_FB_HIDE) return; /* absent -> skip */
            snprintf(text, n, "n/a");
        }
    } else {
        if (!widget_text(snap, w->field, w->format_set ? w->format : NULL,
                         w->unit_set ? w->unit : "", text, n)) {
            if (w->fallback == TRVM_FB_HIDE) return; /* absent -> skip */
            snprintf(text, n, "n/a");
        } else if (w->warn_set || w->crit_set) {
            struct trvm_field_ref ref = trvm_field_lookup(snap, w->field);
            if (ref.present && ref.kind == TRVM_FIELD_NUM)
                lk->color = level_color(w, ref.num, w->fg);
        }
    }
    const struct line_split sp = ampm_split(w, snap, text);
    lk->main_len = sp.main_len;
    lk->small_at = sp.small ? (size_t)(sp.small - text) : 0;
    lk->state = LOOK_SHOWN;
}

static void paint_text(struct trvm_render *r, const struct trvm_widget *w,
                       int idx, const struct look *lk, uint8_t *buf)
{
    int x, y, bw, bh;
    box_px(w, &x, &y, &bw, &bh);
    struct trvm_font *font = r->wfonts[idx];
    const struct line_split sp = {
        lk->main_len, lk->small_at ? lk->text + lk->small_at : NULL
    };
    const int px = widget_px(font, w, lk->text, sp, bw, bh);
    struct text_cache *tc = &r->text_caches[idx];
    text_cache_ensure(tc, font, lk->text, sp, px, bw, bh, w->align,
                      w->bg_set, w->bg, lk->color, w->shadow_set, w->shadow);
    text_cache_blit(buf, x, y, tc, lk->color, w->shadow);
}

static void look_bar(const struct trvm_widget *w,
                     const struct trvm_snap *snap, struct look *lk)
{
    int x, y, bw, bh;
    box_px(w, &x, &y, &bw, &bh);

    struct trvm_field_ref ref = trvm_field_lookup(snap, w->field);
    if (!ref.present) {
        /* absent: skip the widget, or draw the empty track only */
        lk->state = w->fallback == TRVM_FB_HIDE ? LOOK_HIDDEN : LOOK_NO_VALUE;
        return;
    }

    /* Default range 0..100 when the theme left min / max unset. */
    double lo = w->min_set ? w->min : 0.0;
    double hi = w->max_set ? w->max : 100.0;
    if (hi <= lo) hi = lo + 1.0; /* avoid a zero/negative span */

    double v = ref.num;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    double frac = (v - lo) / (hi - lo);
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;

    lk->state = LOOK_SHOWN;
    lk->fill_w = (int)(frac * (double)bw + 0.5);
    /* The fill has the threshold color for the (unclamped) value. */
    lk->color = level_color(w, ref.num, w->fill);

    /* The overlay text is the (already clamped) value in the widget's
     * format, with an optional unit= suffix: "53" for the default,
     * "42.7" for %.1f, "12 MB/s" for unit=mb. trvm_format_rate applies
     * the format, then appends the unit. A text that doesn't fit is left
     * out. */
    char text[64];
    if (w->overlay &&
        trvm_format_rate(v, w->format_set ? w->format : NULL,
                         w->unit_set ? w->unit : "", text, sizeof text))
        snprintf(lk->text, sizeof lk->text, "%s", text);
}

static void paint_bar(struct trvm_render *r, const struct trvm_widget *w,
                      int idx, const struct look *lk, uint8_t *buf)
{
    int x, y, bw, bh;
    box_px(w, &x, &y, &bw, &bh);

    /* Track first (full box), then the fill on top from the left. */
    fill_rect(buf, x, y, bw, bh, w->track);
    if (lk->state == LOOK_NO_VALUE)
        return;
    const int fw = lk->fill_w;
    fill_rect(buf, x, y, fw, bh, lk->color);

    const char *text = lk->text;
    if (text[0]) {
        /* Fit the overlay to the bar's height (and width): the em-box must
         * fit the thin bar, otherwise the number balloons to the full box
         * height. A `size` / `scale` set in the theme still wins. */
        struct trvm_font *font = r->wfonts[idx];
        const struct line_split no_split = { strlen(text), NULL };
        int px = widget_px(font, w, text, no_split, bw, bh);

        /* Position the overlay exactly like any text line (em-box centered
         * vertically, aligned horizontally), then draw the text twice at the
         * same origin: once clipped to the fill side [x, x+fw) in fg_bar, once
         * to the track side [x+fw, x+bw) in fg_bar_track. A single color can't
         * read on a bright fill AND a dark track, so the seam at column x+fw
         * splits the two sides. An absent side makes that pass a no-op. */
        int ascent = trvm_font_ascent_px(font, px);
        int baseline = y + (bh - px) / 2 + ascent;
        int tw = trvm_font_text_width(font, text, px);
        int tx = x;
        if (w->align == TRVM_ALIGN_CENTER)
            tx = x + (bw - tw) / 2;
        else if (w->align == TRVM_ALIGN_RIGHT)
            tx = x + bw - tw;
        trvm_font_draw_xclipped(font, buf, TRVM_PORTRAIT_W, TRVM_PORTRAIT_H,
                                tx, baseline, px,
                                w->fg_bar.r, w->fg_bar.g, w->fg_bar.b,
                                text, x, x + fw);
        trvm_font_draw_xclipped(font, buf, TRVM_PORTRAIT_W, TRVM_PORTRAIT_H,
                                tx, baseline, px,
                                w->fg_bar_track.r, w->fg_bar_track.g,
                                w->fg_bar_track.b,
                                text, x + fw, x + bw);
    }
}

/* Blend a color over a rectangle at `alpha` (0..255), clipping to the
 * buffer. alpha 255 is a plain fill. */
static void blend_rect(uint8_t *buf, int x, int y, int bw, int bh,
                       struct trvm_color c, int alpha)
{
    if (alpha >= 255) {
        fill_rect(buf, x, y, bw, bh, c);
        return;
    }
    if (alpha <= 0)
        return;
    /* A big rectangle: the blend of a channel depends only on the value
     * under it, so work the blend out once for each of the 256 values and
     * look the pixels up. (A small one, like a column of a graph's fill,
     * is quicker blended directly.) */
    if ((long)bw * bh >= 2048) {
        uint8_t lut[3][256];
        for (int v = 0; v < 256; v++) {
            uint8_t px3[3] = { (uint8_t)v, (uint8_t)v, (uint8_t)v };
            blend_px(px3, (uint8_t)alpha, c);
            lut[0][v] = px3[0];
            lut[1][v] = px3[1];
            lut[2][v] = px3[2];
        }
        for (int py = y < 0 ? 0 : y; py < y + bh && py < TRVM_PORTRAIT_H; py++)
            for (int px = x < 0 ? 0 : x;
                 px < x + bw && px < TRVM_PORTRAIT_W; px++) {
                uint8_t *p = buf + ((size_t)py * TRVM_PORTRAIT_W + px) * 3;
                p[0] = lut[0][p[0]];
                p[1] = lut[1][p[1]];
                p[2] = lut[2][p[2]];
            }
        return;
    }
    for (int py = y < 0 ? 0 : y; py < y + bh && py < TRVM_PORTRAIT_H; py++)
        for (int px = x < 0 ? 0 : x; px < x + bw && px < TRVM_PORTRAIT_W; px++)
            blend_px(buf + ((size_t)py * TRVM_PORTRAIT_W + px) * 3,
                     (uint8_t)alpha, c);
}

static int opacity_alpha(const struct trvm_widget *w, int dflt_percent)
{
    const int pct = w->opacity_set ? w->opacity : dflt_percent;
    return (pct * 255 + 50) / 100;
}

static void paint_rect(const struct trvm_widget *w, uint8_t *buf)
{
    int x, y, bw, bh;
    box_px(w, &x, &y, &bw, &bh);
    blend_rect(buf, x, y, bw, bh, w->fill, opacity_alpha(w, 100));
}

/*
 * Graph (sparkline): the field's history over the last `window` seconds,
 * newest at the right edge. One point is appended per sampler poll (the
 * snapshot's seq changes), however often the frame is redrawn. Scale is
 * [min, max] when set, else [min or 0, 1.1 x the largest value shown],
 * so rate fields autoscale. An optional `track` fills the box first, an
 * optional `fill` shades the area under the line (at `opacity`, default
 * 35), and the line is `line` px thick in `fg` (or the threshold color
 * of the latest value). Absent samples leave gaps.
 */
static void look_graph(struct trvm_render *r, const struct trvm_widget *w,
                       int idx, const struct trvm_snap *snap, struct look *lk)
{
    struct graph_hist *h = &r->hist[idx];
    if (snap->seq != h->seq) {
        struct trvm_field_ref ref = trvm_field_lookup(snap, w->field);
        h->seq = snap->seq;
        h->v[h->head] = ref.present ? (float)ref.num : NAN;
        h->head = (h->head + 1) % h->cap;
        if (h->n < h->cap)
            h->n++;
    }
    lk->state = LOOK_SHOWN;
    lk->seq = h->seq;
}

static void paint_graph(struct trvm_render *r, const struct trvm_widget *w,
                        int idx, uint8_t *buf)
{
    const struct graph_hist *h = &r->hist[idx];
    int x, y, bw, bh;
    box_px(w, &x, &y, &bw, &bh);
    if (h->n == 0)
        return;
    if (w->track_set)
        fill_rect(buf, x, y, bw, bh, w->track);
    if (bw < 2 || bh < 2)
        return;

    /* Points oldest..newest: k = 0 .. n-1. */
    float pts[1300];
    const int n = h->n < (int)(sizeof pts / sizeof pts[0])
                      ? h->n : (int)(sizeof pts / sizeof pts[0]);
    float vmax = -INFINITY;
    for (int k = 0; k < n; k++) {
        pts[k] = h->v[(h->head - n + k + h->cap) % h->cap];
        if (!isnan(pts[k]) && pts[k] > vmax)
            vmax = pts[k];
    }
    double lo = w->min_set ? w->min : 0.0;
    double hi = w->max_set ? w->max
                           : (isfinite(vmax) ? lo + (vmax - lo) * 1.1 : lo + 1);
    if (!(hi > lo))
        hi = lo + 1.0;

    /* Line in `fg` (default green), area in `fill` (none by default).
     * Thresholds color the line column by column by its own value, so the
     * history shows where the value ran hot. */
    static const struct trvm_color kLine = { 0x4C, 0xD7, 0x87 };
    const struct trvm_color line_ok = w->fg_set ? w->fg : kLine;
    const int area_alpha = w->fill_set ? opacity_alpha(w, 35) : 0;

    /* The window spans cap-1 sample intervals across the box width; with
     * less history the line starts part way across. */
    const int span = h->cap - 1;
    const int half = w->line_px / 2;
    int prev_y = -1;
    for (int cx = 0; cx < bw; cx++) {
        const double slot = (double)cx * span / (double)(bw - 1);
        const double kf = slot - (double)(span - (n - 1));
        if (kf < 0.0) {
            prev_y = -1;
            continue;
        }
        int k0 = (int)kf;
        int k1 = k0 + 1 < n ? k0 + 1 : k0;
        if (isnan(pts[k0]) || isnan(pts[k1])) {
            prev_y = -1;
            continue;
        }
        const double t = kf - k0;
        double v = pts[k0] * (1.0 - t) + pts[k1] * t;
        double f = (v - lo) / (hi - lo);
        if (f < 0) f = 0;
        if (f > 1) f = 1;
        const int py = y + (int)((1.0 - f) * (bh - 1) + 0.5);

        const int lvl = value_level(w, v);
        const struct trvm_color line = lvl == LEVEL_OK ? line_ok
                                     : lvl == LEVEL_WARN ? w->warn_color
                                                         : w->crit_color;
        if (area_alpha)
            blend_rect(buf, x + cx, py, 1, y + bh - py, w->fill, area_alpha);

        /* Connect to the previous column so steep changes stay solid. */
        int y0 = prev_y < 0 ? py : (prev_y < py ? prev_y : py);
        int y1 = prev_y < 0 ? py : (prev_y > py ? prev_y : py);
        y0 -= half;
        y1 += w->line_px - 1 - half;
        if (y0 < y) y0 = y;
        if (y1 > y + bh - 1) y1 = y + bh - 1;
        fill_rect(buf, x + cx, y0, 1, y1 - y0 + 1, line);
        prev_y = py;
    }
}

/* Work out how widget `i` looks for `snap`. (Adds the snapshot's sample
 * to the history of a graph, once.) */
static void widget_look(struct trvm_render *r, int i,
                        const struct trvm_snap *snap, struct look *lk)
{
    const struct trvm_widget *w = &r->theme->widgets[i];
    memset(lk, 0, sizeof *lk);
    switch (w->wtype) {
    case TRVM_W_TEXT:  look_text(w, snap, lk);        break;
    case TRVM_W_BAR:   look_bar(w, snap, lk);         break;
    case TRVM_W_RECT:  lk->state = LOOK_SHOWN;        break;
    case TRVM_W_GRAPH: look_graph(r, w, i, snap, lk); break;
    }
}

/* Paint widget `i` with that look. The pixels depend on the theme and the
 * look (and a graph's history, which the look's seq stands for). */
static void paint_widget(struct trvm_render *r, int i, const struct look *lk,
                         uint8_t *portrait)
{
    const struct trvm_widget *w = &r->theme->widgets[i];
    if (lk->state == LOOK_HIDDEN)
        return;
    switch (w->wtype) {
    case TRVM_W_TEXT:  paint_text(r, w, i, lk, portrait); break;
    case TRVM_W_BAR:   paint_bar(r, w, i, lk, portrait);  break;
    case TRVM_W_RECT:  paint_rect(w, portrait);           break;
    case TRVM_W_GRAPH: paint_graph(r, w, i, portrait);    break;
    }
}

void trvm_render_widgets(struct trvm_render *r, struct trvm_snap *snap,
                         uint8_t *portrait)
{
    for (int i = 0; i < r->theme->n_widgets; i++) {
        struct look lk;
        widget_look(r, i, snap, &lk);
        paint_widget(r, i, &lk, portrait);
    }
}

/* Does the widget draw the same pixels in every frame? A rectangle does,
 * and so does text that is written in the theme (a text that makes its
 * AM/PM smaller looks at the time for that, so that one is left out). */
static int widget_is_static(const struct trvm_widget *w)
{
    return w->wtype == TRVM_W_RECT ||
           (w->wtype == TRVM_W_TEXT && !w->field[0] && !w->ampm_small);
}

/* The pixels a widget can draw on: its box, plus for a bar with overlay
 * text some rows above and below, because the text of a thin bar can
 * reach past the bar. (The text is `size` px tall, or 16 px for each step
 * of `scale`, and is centered on the bar.) */
static struct reach widget_reach(const struct trvm_widget *w)
{
    int x, y, bw, bh, over = 0;
    box_px(w, &x, &y, &bw, &bh);
    if (w->wtype == TRVM_W_BAR && w->overlay) {
        over = bh > 16 ? bh : 16;
        if (w->size > over)
            over = w->size;
        if (w->scale * 16 > over)
            over = w->scale * 16;
    }
    struct reach a = { x, y - over, x + bw, y + bh + over };
    if (a.y0 < 0)
        a.y0 = 0;
    if (a.y1 > TRVM_PORTRAIT_H)
        a.y1 = TRVM_PORTRAIT_H;
    return a;
}

static int reach_meet(const struct reach *a, const struct reach *b)
{
    return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

/*
 * Find the widgets that never change and can be painted once, into what
 * lies under the others (the background picture, or the overlay's empty
 * portraits). A frame is then that plus only the widgets that do change.
 * A translucent panel is the costly case: blending the panel over the
 * picture was about half of the drawing time of a theme that has one.
 *
 * The frame must come out the same as painting every widget in theme
 * order, so a static widget qualifies only if no widget before it that
 * doesn't qualify can draw on the same pixels. Such a widget would have
 * been painted under the static one, and would now land on top.
 */
static void find_bakeable(struct trvm_render *r)
{
    const struct trvm_widget *ws = r->theme->widgets;
    for (int i = 0; i < r->theme->n_widgets; i++) {
        r->reach[i] = widget_reach(&ws[i]);
        int clear = widget_is_static(&ws[i]);
        for (int j = 0; j < i && clear; j++)
            clear = r->bakeable[j] || !reach_meet(&r->reach[i], &r->reach[j]);
        r->bakeable[i] = (uint8_t)clear;
    }
}

/* Paint the bakeable widgets, in theme order, into one portrait or two. */
static void bake_widgets(struct trvm_render *r, uint8_t *a, uint8_t *b)
{
    struct trvm_snap none;
    memset(&none, 0, sizeof none);
    for (int i = 0; i < r->theme->n_widgets; i++) {
        if (!r->bakeable[i])
            continue;
        struct look lk;
        widget_look(r, i, &none, &lk);
        paint_widget(r, i, &lk, a);
        if (b)
            paint_widget(r, i, &lk, b);
        /* A baked text's strip has done its work. */
        struct text_cache *tc = &r->text_caches[i];
        free(tc->strip);
        memset(tc, 0, sizeof *tc);
    }
}

/* Only a theme with a background picture bakes its widgets into a still
 * frame's background. The picture is held in memory anyway. A color or
 * gradient theme would need a picture-sized buffer of its own. */
static int frame_is_baked(struct trvm_render *r)
{
    if (r->theme->bg.kind != TRVM_BG_IMAGE || !r->bg_img)
        return 0;
    if (!r->bg_baked)
        bake_widgets(r, r->bg_img, NULL);
    r->bg_baked = 1;
    return 1;
}

int trvm_render_frame(struct trvm_render *r, struct trvm_snap *snap,
                      uint8_t *portrait)
{
    if (!r || !snap || !portrait)
        return -1;

    /* The background, then the widgets in theme line order (later paints
     * over earlier). */
    const int baked = frame_is_baked(r);
    draw_background(&r->theme->bg, r->bg_img, portrait, 0, 0,
                    TRVM_PORTRAIT_W, TRVM_PORTRAIT_H);
    for (int i = 0; i < r->theme->n_widgets; i++) {
        if (baked && r->bakeable[i])
            continue;
        struct look lk;
        widget_look(r, i, snap, &lk);
        paint_widget(r, i, &lk, portrait);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Drawing only what changed                                           */
/* ------------------------------------------------------------------ */

/*
 * From one sample to the next most widgets look the same: a label, a
 * panel, a number that held still. So the renderer keeps its last drawing
 * and, for a new snapshot, compares the look of every widget with the
 * look it was drawn with.
 *
 * pick_changed marks in r->picked the widgets whose look changed, and
 * every widget that shares pixels with a marked one, and so on. The
 * caller clears the reach of each marked widget back to what lies under
 * the widgets and paints the marked ones again in theme order. No other
 * widget draws on those pixels, so the result is the same as a drawing
 * made from nothing.
 *
 * r->dirty marks the MCUs (the 16x16 pixel squares a JPEG is made of, in
 * raster order of the wire picture) that hold cleared pixels.
 *
 * `skip_baked` leaves out the widgets that are part of what lies under
 * the others. `all` marks everything. Returns whether anything is marked.
 */
static int pick_changed(struct trvm_render *r, const struct trvm_snap *snap,
                        int skip_baked, int all)
{
    const int n = r->theme->n_widgets;
    int any = all;
    for (int i = 0; i < n; i++) {
        r->picked[i] = 0;
        if (skip_baked && r->bakeable[i])
            continue;
        struct look lk;
        widget_look(r, i, snap, &lk);
        if (all || memcmp(&lk, &r->looks[i], sizeof lk) != 0) {
            r->looks[i] = lk;
            r->picked[i] = 1;
            any = 1;
        }
    }
    for (int again = any; again; ) {
        again = 0;
        for (int i = 0; i < n; i++) {
            if (r->picked[i] || (skip_baked && r->bakeable[i]))
                continue;
            for (int j = 0; j < n && !r->picked[i]; j++)
                if (r->picked[j] && reach_meet(&r->reach[i], &r->reach[j]))
                    r->picked[i] = 1;
            again |= r->picked[i];
        }
    }

    memset(r->dirty, all ? 1 : 0, sizeof r->dirty);
    for (int i = 0; i < n && !all; i++) {
        if (!r->picked[i])
            continue;
        /* Wire (row y, col x) is portrait (row 853 - x, col y). */
        const struct reach *a = &r->reach[i];
        for (int mr = a->x0 / 16; mr <= (a->x1 - 1) / 16; mr++)
            for (int mc = (TRVM_PORTRAIT_H - a->y1) / 16;
                 mc <= (TRVM_PORTRAIT_H - 1 - a->y0) / 16; mc++)
                r->dirty[mr * TRVM_WIRE_MCU_COLS + mc] = 1;
    }
    return any;
}

int trvm_render_update_frame(struct trvm_render *r,
                             const struct trvm_snap *snap,
                             const uint8_t **portrait, const uint8_t **dirty)
{
    if (!r->frame) {
        r->frame = malloc((size_t)TRVM_PORTRAIT_W * TRVM_PORTRAIT_H * 3);
        if (!r->frame)
            return TRVM_ERR_NO_MEM;
        r->drawn = DRAWN_NOTHING;
    }
    const struct trvm_bg *bg = &r->theme->bg;
    const int baked = frame_is_baked(r);
    const int all = r->drawn != DRAWN_FRAME;
    pick_changed(r, snap, baked, all);
    if (all)
        draw_background(bg, r->bg_img, r->frame, 0, 0,
                        TRVM_PORTRAIT_W, TRVM_PORTRAIT_H);
    for (int i = 0; i < r->theme->n_widgets && !all; i++)
        if (r->picked[i])
            draw_background(bg, r->bg_img, r->frame, r->reach[i].x0,
                            r->reach[i].y0, r->reach[i].x1, r->reach[i].y1);
    for (int i = 0; i < r->theme->n_widgets; i++)
        if (r->picked[i])
            paint_widget(r, i, &r->looks[i], r->frame);
    r->drawn = DRAWN_FRAME;
    *portrait = r->frame;
    *dirty = r->dirty;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Widget overlay for video backgrounds                                */
/* ------------------------------------------------------------------ */

/*
 * Every widget paint is a linear blend of a fixed color over whatever is
 * underneath:  out = a*color + (255 - a)*under / 255  (a = 255 for rects,
 * bars, and boxed text; glyph coverage for plain text). Painting the
 * widgets once over black (under = 0) and once over white (under = 255)
 * therefore yields, per pixel and channel,
 *     base = black render            = a*color/255   (premultiplied color)
 *     keep = white render - base     = 255 - a       (background weight)
 * and the widgets over ANY background are  base + keep*bg/255, exact up
 * to the integer rounding the paint code already does (±1). Stacked
 * widgets compose the same way, since a blend of blends is still linear
 * in `under`.
 *
 * So the overlay is rebuilt only when the data changes (at most twice a second,
 * with each sample). jpeg.c turns the overlay into a splice plan for the
 * compressed frames; the per-pixel blend below is the fallback.
 *
 * A rebuild paints only the widgets that changed (see pick_changed) and
 * rotates only the MCUs they can draw on into the wire layout. Of those,
 * only the MCUs that got a different pixel are digested again for the
 * splice plan.
 */

static int alloc_overlay(struct trvm_render *r)
{
    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    r->ov_black  = malloc(n);
    r->ov_white  = malloc(n);
    r->ov_black0 = malloc(n);
    r->ov_white0 = malloc(n);
    r->ov_base   = malloc(n);
    r->ov_keep   = malloc(n);
    if (!r->ov_black || !r->ov_white || !r->ov_black0 || !r->ov_white0 ||
        !r->ov_base || !r->ov_keep) {
        free_overlay(r);
        return TRVM_ERR_NO_MEM;
    }
    memset(r->ov_black0, 0x00, n);
    memset(r->ov_white0, 0xFF, n);
    bake_widgets(r, r->ov_black0, r->ov_white0);
    /* Start from the overlay of a theme without widgets, which the first
     * rebuild then changes like any later one. */
    memset(r->ov_base, 0x00, n);
    memset(r->ov_keep, 0xFF, n);
    r->ov_plan_ok = 1;   /* no plan yet, and nothing to plan */
    r->drawn = DRAWN_NOTHING;
    return 0;
}

/* Rotate one MCU of the two portraits into ov_base / ov_keep. Returns 1
 * if any pixel came out different. Wire (row y, col x) is portrait
 * (row 853 - x, col y), so a portrait row of the MCU is a wire column. */
static int overlay_mcu(struct trvm_render *r, int mr, int mc)
{
    const size_t pstride = (size_t)TRVM_PORTRAIT_W * 3;
    const size_t wstride = (size_t)TRVM_WIRE_W * 3;
    const int x0 = mc * 16;
    const int cols = TRVM_WIRE_W - x0 < 16 ? TRVM_WIRE_W - x0 : 16;
    uint8_t nb[16][48], nk[16][48];
    for (int x = 0; x < cols; x++) {
        const size_t o = (size_t)(TRVM_PORTRAIT_H - 1 - (x0 + x)) * pstride +
                         (size_t)mr * 48;
        const uint8_t *b = r->ov_black + o, *w = r->ov_white + o;
        for (int y = 0; y < 16; y++)
            for (int c = 0; c < 3; c++) {
                const uint8_t vb = b[y * 3 + c], vw = w[y * 3 + c];
                nb[y][x * 3 + c] = vb;
                nk[y][x * 3 + c] = (uint8_t)(vw > vb ? vw - vb : 0);
            }
    }
    int differs = 0;
    const size_t n = (size_t)cols * 3;
    for (int y = 0; y < 16; y++) {
        const size_t o = (size_t)(mr * 16 + y) * wstride + (size_t)x0 * 3;
        if (memcmp(r->ov_base + o, nb[y], n) == 0 &&
            memcmp(r->ov_keep + o, nk[y], n) == 0)
            continue;
        memcpy(r->ov_base + o, nb[y], n);
        memcpy(r->ov_keep + o, nk[y], n);
        differs = 1;
    }
    return differs;
}

int trvm_render_update_overlay(struct trvm_render *r,
                               const struct trvm_snap *snap)
{
    if (r->ov_valid && r->drawn == DRAWN_OVERLAY &&
        memcmp(&r->ov_snap, snap, sizeof *snap) == 0)
        return 0;                      /* nothing changed */
    if (!r->ov_black && alloc_overlay(r) != 0)
        return TRVM_ERR_NO_MEM;

    r->ov_valid = 0;
    const int all = r->drawn != DRAWN_OVERLAY;
    int any_changed = 0;
    if (pick_changed(r, snap, 1, all)) {
        const size_t stride = (size_t)TRVM_PORTRAIT_W * 3;
        if (all) {
            memcpy(r->ov_black, r->ov_black0, stride * TRVM_PORTRAIT_H);
            memcpy(r->ov_white, r->ov_white0, stride * TRVM_PORTRAIT_H);
        }
        for (int i = 0; i < r->theme->n_widgets && !all; i++) {
            if (!r->picked[i])
                continue;
            const struct reach *a = &r->reach[i];
            const size_t n = (size_t)(a->x1 - a->x0) * 3;
            for (int y = a->y0; y < a->y1; y++) {
                const size_t o = (size_t)y * stride + (size_t)a->x0 * 3;
                memcpy(r->ov_black + o, r->ov_black0 + o, n);
                memcpy(r->ov_white + o, r->ov_white0 + o, n);
            }
        }
        for (int i = 0; i < r->theme->n_widgets; i++)
            if (r->picked[i]) {
                paint_widget(r, i, &r->looks[i], r->ov_black);
                paint_widget(r, i, &r->looks[i], r->ov_white);
            }
        /* From here r->dirty says which MCUs really changed. */
        for (int mr = 0; mr < TRVM_WIRE_MCU_ROWS; mr++)
            for (int mc = 0; mc < TRVM_WIRE_MCU_COLS; mc++) {
                uint8_t *d = &r->dirty[mr * TRVM_WIRE_MCU_COLS + mc];
                *d = (uint8_t)(*d && overlay_mcu(r, mr, mc));
                any_changed |= *d;
            }
        r->drawn = DRAWN_OVERLAY;
    }

    /* Digest the changed MCUs for the coefficient splice (all of them if
     * the plan was lost to an earlier failure). If that fails (OOM) the
     * daemon just uses the pixel path (apply_overlay) for these frames. */
    if (any_changed || !r->ov_plan_ok || !r->ov_plan)
        r->ov_plan_ok = trvm_splice_plan_update(
                            r->ov_base, r->ov_keep,
                            r->ov_plan_ok ? r->dirty : NULL,
                            &r->ov_plan) == 0;

    r->ov_snap = *snap;
    r->ov_valid = 1;
    return 0;
}

/* Can a widget draw on portrait row y? */
static int row_in_reach(const struct trvm_render *r, int y)
{
    for (int i = 0; i < r->theme->n_widgets; i++)
        if (y >= r->reach[i].y0 && y < r->reach[i].y1)
            return 1;
    return 0;
}

void trvm_render_apply_overlay(const struct trvm_render *r, uint8_t *wire)
{
    if (!r->ov_valid)
        return;
    /* Blend each band of wire columns that can hold widget pixels, on every
     * row. A pixel inside a band that no widget covers has base 0 and
     * keep 255, and the blend leaves that pixel as the pixel was. */
    for (int x0 = 0; x0 < TRVM_WIRE_W; x0++) {
        if (!row_in_reach(r, TRVM_PORTRAIT_H - 1 - x0))
            continue;
        int x1 = x0 + 1;
        while (x1 < TRVM_WIRE_W && row_in_reach(r, TRVM_PORTRAIT_H - 1 - x1))
            x1++;
        for (int y = 0; y < TRVM_WIRE_H; y++) {
            const size_t o = ((size_t)y * TRVM_WIRE_W + x0) * 3;
            const size_t n = (size_t)(x1 - x0) * 3;
            uint8_t *p = wire + o;
            const uint8_t *base = r->ov_base + o;
            const uint8_t *keep = r->ov_keep + o;
            for (size_t i = 0; i < n; i++)
                p[i] = (uint8_t)(base[i] + (keep[i] * p[i] + 127) / 255);
        }
        x0 = x1;
    }
}

const struct trvm_splice_plan *trvm_render_splice_plan(
    const struct trvm_render *r)
{
    return (r->ov_valid && r->ov_plan_ok) ? r->ov_plan : NULL;
}

/* ------------------------------------------------------------------ */
/* Loading screen (shown while a video background builds its cache)    */
/* ------------------------------------------------------------------ */

/* Draw `text` horizontally centered with its em-box top at `top`. */
static void draw_centered(struct trvm_font *font, uint8_t *buf, int top,
                          int px, struct trvm_color c, const char *text)
{
    const int tw = trvm_font_text_width(font, text, px);
    trvm_font_draw(font, buf, TRVM_PORTRAIT_W, TRVM_PORTRAIT_H,
                   (TRVM_PORTRAIT_W - tw) / 2,
                   top + trvm_font_ascent_px(font, px), px, c.r, c.g, c.b,
                   text);
}

void trvm_render_loading(struct trvm_render *r, double fraction,
                         uint8_t *portrait)
{
    static const struct trvm_color kText  = { 0xE6, 0xE9, 0xF2 };
    static const struct trvm_color kDim   = { 0x8B, 0x93, 0xA1 };
    static const struct trvm_color kTrack = { 0x1B, 0x22, 0x33 };
    static const struct trvm_color kFill  = { 0x4C, 0xD7, 0x87 };

    /* The theme's own background color (a video theme's fallback color). */
    fill_rect(portrait, 0, 0, TRVM_PORTRAIT_W, TRVM_PORTRAIT_H,
              r->theme->bg.c1);

    const int mid = TRVM_PORTRAIT_H / 2;
    draw_centered(r->font, portrait, mid - 70, 32, kText, "Loading video");

    /* Progress bar, 75 % of the width. */
    const int bw = TRVM_PORTRAIT_W * 3 / 4, bh = 14;
    const int bx = (TRVM_PORTRAIT_W - bw) / 2, by = mid - 7;
    fill_rect(portrait, bx, by, bw, bh, kTrack);

    char pct[32];
    if (fraction >= 0.0) {
        if (fraction > 1.0)
            fraction = 1.0;
        fill_rect(portrait, bx, by, (int)(bw * fraction + 0.5), bh, kFill);
        snprintf(pct, sizeof pct, "%d%%", (int)(fraction * 100.0));
    } else {
        snprintf(pct, sizeof pct, "please wait");   /* length unknown */
    }
    draw_centered(r->font, portrait, mid + 30, 24, kDim, pct);
}

