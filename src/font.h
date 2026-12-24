/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * font.h: fonts for trvisionmaxd, finding them (by fontconfig name or
 * by file, trvm_font_find) and rendering text with FreeType.
 * Renders anti-aliased text by alpha-blending 8-bit glyph bitmaps onto
 * the portrait RGB buffer. render.c picks the pixel size (a widget's
 * size=, or the largest that fits its box) and asks this module for
 * widths and blits at that size. All text is UTF-8.
 * ------------------------------------------------------------------ */
#ifndef TRVM_FONT_H
#define TRVM_FONT_H

#include <stddef.h>
#include <stdint.h>

struct trvm_font;

/* Open the font at `path` (NULL -> the built-in default). `index` picks
 * the face inside the file, as trvm_font_find returns the index: 0 for
 * an ordinary font file, another number for one face of a collection
 * (.ttc) or one named style of a variable font.
 * Returns 0, or TRVM_ERR_FONT_MISSING if the file can't be loaded as
 * a font (FreeType accepts both TTF and CFF/OTF). */
int  trvm_font_open(struct trvm_font **out, const char *path, int index);
void trvm_font_close(struct trvm_font *f);

/* The default font file (DejaVu Sans Mono; NULL-safe). */
const char *trvm_font_default_path(void);

/* Find the font file a theme means by `spec`:
 *   - a file: anything with a '/' or a font extension (.ttf, .otf, .ttc).
 *     Relative to theme_dir unless absolute. If an absolute path doesn't
 *     exist (a theme written on another distribution), an installed font
 *     with the same file name is used.
 *   - otherwise a fontconfig name: "DejaVu Sans", "DejaVu Sans:bold",
 *     "monospace". If that family isn't installed, fontconfig's closest
 *     match is used and a note says so on stderr.
 * Returns 0 with the path in out, or TRVM_ERR_FONT_MISSING. One file can
 * hold several faces: a collection holds a few fonts, and a variable
 * font holds its named styles ("Bold", "Light"). *index (if not NULL)
 * gets the face fontconfig matched, for trvm_font_open. A file named
 * directly gets 0. */
int trvm_font_find(const char *spec, const char *theme_dir,
                   char *out, size_t n, int *index);

/* Pixel height of a line at `px` (the em-box, ~px). */
int  trvm_font_text_height(const struct trvm_font *f, int px);

/* Ascender in pixels at `px` (baseline to top of the em-box). Used to
 * vertically center a line inside a widget box: baseline = top + ascent. */
int  trvm_font_ascent_px(const struct trvm_font *f, int px);

/* Pixel width of `utf8` at `px` (sum of advances, rounded). */
int  trvm_font_text_width(const struct trvm_font *f, const char *utf8, int px);

/* Blit `utf8` with its baseline at y, starting at x, in color (r,g,b)
 * against an RGB buffer of buf_w x buf_h (row-major), clipping to the
 * buffer. The caller positions the box; this only draws. */
void trvm_font_draw(struct trvm_font *f,
                    uint8_t *rgb, int buf_w, int buf_h,
                    int x, int y, int px,
                    uint8_t r, uint8_t g, uint8_t b,
                    const char *utf8);

/* Same as trvm_font_draw, but additionally clips the text to the buffer
 * column range [clip_x0, clip_x1) (inclusive x0, exclusive x1). Used for
 * overlays that must use a different color where they cross a boundary
 * (e.g. a bar's fill/track seam); clip values are in buffer pixels. */
void trvm_font_draw_xclipped(struct trvm_font *f,
                    uint8_t *rgb, int buf_w, int buf_h,
                    int x, int y, int px,
                    uint8_t r, uint8_t g, uint8_t b,
                    const char *utf8,
                    int clip_x0, int clip_x1);

#endif /* TRVM_FONT_H */
