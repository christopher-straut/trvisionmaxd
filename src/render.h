/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * render.h: frame composition for trvisionmaxd (see docs/theme-format.md).
 *
 * Takes a loaded theme + a data snapshot and paints one upright 480x854
 * (TRVM_PORTRAIT_W x TRVM_PORTRAIT_H) RGB frame: background first, then the
 * widgets in line order (later widgets paint over earlier ones). frame.c and
 * usb_lcd.c do the 90deg rotation into the 854x480 wire buffer and the
 * JPEG/USB push.
 * ------------------------------------------------------------------ */
#ifndef TRVM_RENDER_H
#define TRVM_RENDER_H

#include "theme.h"
#include "fields.h"
#include "font.h"
#include "jpeg.h"     /* struct trvm_splice_plan */
#include <stdint.h>

struct trvm_render;

/* Open a renderer for a loaded theme. Loads the font (the theme's `font=`
 * file if set, else the system default) and, for an image background,
 * decodes and cover-scales background.jpg once.
 *
 * Returns 0, or a TRVM_ERR_* code (TRVM_ERR_FONT_MISSING if no usable font,
 * TRVM_ERR_BG_IMAGE if background.jpg is missing/undecodable). The caller
 * must keep `theme` valid until trvm_render_close(). */
int  trvm_render_open(struct trvm_render **out, const struct trvm_theme *theme);

/* Release the font, the decoded background image, and the widget overlay.
 * (if set) is owned by the caller and is NOT freed. */
void trvm_render_close(struct trvm_render *r);

/* Compose one frame from `snap`. `portrait` must be
 * TRVM_PORTRAIT_W * TRVM_PORTRAIT_H * 3 bytes (row-major RGB). Returns 0,
 * or a TRVM_ERR_* code if a widget could not be rendered (rare; the common
 * "field absent" path is handled by `fallback`). */
int  trvm_render_frame(struct trvm_render *r, struct trvm_snap *snap,
                       uint8_t *portrait);

/*
 * The same picture as trvm_render_frame, for a caller that shows one
 * after another. The renderer keeps the picture and paints only the
 * widgets that look different from the call before.
 *
 * On return *portrait is the renderer's own picture (upright RGB), and
 * *dirty has one byte per MCU in raster order of the wire picture
 * (TRVM_WIRE_MCU_ROWS x TRVM_WIRE_MCU_COLS): 0 where no pixel changed
 * since the call before, for trvm_still_encode. Both stay valid until the
 * next call that takes `r`. Returns 0 or TRVM_ERR_NO_MEM.
 */
int  trvm_render_update_frame(struct trvm_render *r,
                              const struct trvm_snap *snap,
                              const uint8_t **portrait,
                              const uint8_t **dirty);

/* Paint only the widgets (theme line order) over whatever `portrait`
 * already holds. trvm_render_frame is background + this. */
void trvm_render_widgets(struct trvm_render *r, struct trvm_snap *snap,
                         uint8_t *portrait);

/*
 * Video-background fast path. The widgets are rendered into an overlay in
 * the 854x480 wire layout. Each video frame is then either spliced at the
 * DCT-coefficient level (trvm_render_splice_plan + trvm_jpeg_splice, the
 * normal path) or, as a fallback, decoded, blended with
 * trvm_render_apply_overlay, and re-encoded (no rotation either way).
 *
 * trvm_render_update_overlay rebuilds the overlay from `snap` only when `snap`
 * differs from the snapshot the overlay was last built from (in practice with
 * each 0.5 s sample, and when the clock fields change). Returns 0 or
 * TRVM_ERR_NO_MEM.
 *
 * trvm_render_apply_overlay composites the overlay onto `wire`
 * (TRVM_WIRE_W x TRVM_WIRE_H RGB, row-major) in place, touching only the
 * pixels the widgets cover. A no-op before the first update.
 */
int  trvm_render_update_overlay(struct trvm_render *r,
                                const struct trvm_snap *snap);
void trvm_render_apply_overlay(const struct trvm_render *r, uint8_t *wire);

/* The current overlay's splice plan for trvm_jpeg_splice (valid until the
 * next update / close), or NULL before the first update or if the plan
 * couldn't be built. Then use the pixel path. */
const struct trvm_splice_plan *trvm_render_splice_plan(
    const struct trvm_render *r);

/* A "Loading video" screen with a progress bar, shown while a video
 * background builds its frame cache. `fraction` is 0..1, or < 0 when the
 * progress is unknown (no bar fill, "please wait"). */
void trvm_render_loading(struct trvm_render *r, double fraction,
                         uint8_t *portrait);

#endif /* TRVM_RENDER_H */
