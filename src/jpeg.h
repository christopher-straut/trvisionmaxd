/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* jpeg.h: every libjpeg call in trvisionmaxd lives behind this header.
 *
 * The panel speaks 854x480 (landscape) JPEGs; the daemon composes upright
 * 480x854 portraits. The wire encoder/decoder fold the 90deg rotation into
 * the scanline loop, so no landscape intermediate buffer is ever built:
 *     wire pixel (row y, col x) == portrait pixel (row 853 - x, col y).
 *
 * All functions report libjpeg fatal errors by return code (the library's
 * default handler would call exit()). */
#ifndef TRVISIONMAXD_JPEG_H
#define TRVISIONMAXD_JPEG_H

#include <stddef.h>
#include <stdint.h>

#include "frame.h" /* TRVM_WIRE_W/H */

#define TRVM_JPEG_QUALITY     70     /* starting quality, 1..100            */
#define TRVM_JPEG_MIN_QUALITY 10     /* floor when stepping down for size   */
#define TRVM_JPEG_QUALITY_STEP 5     /* step-down increment                 */
#define TRVM_JPEG_PAYLOAD_CAP 450000 /* largest payload sent to the panel   */

/*
 * Encode an upright 480x854 RGB portrait into an 854x480 wire JPEG,
 * starting at TRVM_JPEG_QUALITY and stepping down by
 * TRVM_JPEG_QUALITY_STEP until the payload fits TRVM_JPEG_PAYLOAD_CAP.
 * Returns 0 with *out / *out_len set (caller frees), or -1 if no quality
 * down to TRVM_JPEG_MIN_QUALITY both encodes and fits (*out is NULL).
 */
int trvm_jpeg_encode_portrait_capped(const uint8_t *portrait,
                                     uint8_t **out, size_t *out_len);

/*
 * Encode a video frame for the frame cache: as
 * trvm_jpeg_encode_portrait_capped, plus a restart marker every
 * TRVM_JPEG_RESTART_MCUS MCUs (9 MCUs, so each 54-MCU row splits into six
 * runs). The markers let trvm_jpeg_splice rewrite only the runs under
 * widgets.
 */
#define TRVM_JPEG_RESTART_MCUS 9
int trvm_jpeg_encode_video_frame(const uint8_t *portrait,
                                 uint8_t **out, size_t *out_len);

/*
 * Encode an 854x480 wire-layout RGB image (row-major, TRVM_WIRE_W*TRVM_WIRE_H*3
 * bytes) with the same quality step-down as above. No rotation: this is the
 * widgeted-video path, which composes directly in wire layout.
 */
int trvm_jpeg_encode_wire_capped(const uint8_t *wire,
                                 uint8_t **out, size_t *out_len);

/*
 * Decode an in-memory 854x480 wire JPEG into a caller-provided wire-layout
 * RGB buffer (TRVM_WIRE_W*TRVM_WIRE_H*3 bytes), no rotation. Returns 0, or
 * -1 on a decode error / size mismatch.
 */
int trvm_jpeg_decode_wire(const uint8_t *jpeg, size_t jpeg_len, uint8_t *wire);

/* The 8x8 luma-block and 16x16 MCU grids of a 4:2:0 wire frame. */
#define TRVM_WIRE_BLK_COLS ((TRVM_WIRE_W + 7) / 8)    /* 107 */
#define TRVM_WIRE_BLK_ROWS ((TRVM_WIRE_H + 7) / 8)    /* 60  */
#define TRVM_WIRE_MCU_COLS ((TRVM_WIRE_W + 15) / 16)  /* 54  */
#define TRVM_WIRE_MCU_ROWS ((TRVM_WIRE_H + 15) / 16)  /* 30  */

/*
 * Coefficient-level overlay splice for widgets over video.
 *
 * The overlay (built by render.c) is two wire-layout RGB images, `base` and
 * `keep`: over a background pixel each channel becomes base + keep * bg / 255.
 * trvm_splice_plan_build digests the overlay once per overlay change into a
 * per-MCU plan (blend parameters in YCbCr, and the finished transform of every
 * block a widget covers opaquely). The function replaces the plan in *io
 * (allocating the plan on first use). Returns 0, -1 on OOM.
 *
 * trvm_splice_plan_update does the same for an overlay that changed only
 * in places. `changed` has one byte per MCU in raster order
 * (TRVM_WIRE_MCU_ROWS x TRVM_WIRE_MCU_COLS): 1 where any overlay pixel of
 * that MCU differs from the overlay the plan in *io was last built or
 * updated from. Only those MCUs are digested again, so the result is the
 * plan trvm_splice_plan_build would give, for less work. A NULL *io
 * counts as the plan of an empty overlay (base 0 and keep 255 everywhere).
 * A NULL `changed` rebuilds everything. On -1 the plan in *io no longer
 * matches the overlay and must be rebuilt in full.
 *
 * trvm_jpeg_splice applies a plan to a 4:2:0 wire JPEG without
 * re-encoding the frame: the DCT coefficients are read losslessly, only
 * the blocks under widgets are rewritten (requantized with the frame's own
 * tables), and every other block is copied bit-exactly. Returns 0 with
 * *out (malloc'd; caller frees) / *out_len, or -1 if the JPEG isn't the
 * 854x480 3-component 2x2/1x1/1x1 baseline layout this daemon encodes or
 * libjpeg fails (*out is NULL; use the pixel path instead).
 */
struct trvm_splice_plan;
int  trvm_splice_plan_update(const uint8_t *base, const uint8_t *keep,
                             const uint8_t *changed,
                             struct trvm_splice_plan **io);
int  trvm_splice_plan_build(const uint8_t *base, const uint8_t *keep,
                            struct trvm_splice_plan **io);
void trvm_splice_plan_free(struct trvm_splice_plan *plan);
int  trvm_jpeg_splice(const uint8_t *jpeg, size_t jpeg_len,
                      const struct trvm_splice_plan *plan,
                      uint8_t **out, size_t *out_len);

/*
 * trvm_jpeg_splice for a clip that loops. The splicer keeps the frames it
 * has spliced, in up to `max_bytes` of memory, and when a frame comes
 * around again makes only the parts whose widgets changed since. Frames
 * that don't fit in the memory are spliced in full every time.
 *
 * trvm_splicer_frame splices `plan` into frame `index` (below n_frames)
 * of the clip. The bytes at `jpeg` must stay as they are for as long as
 * the splicer is open. The result has the same pixels as the result of
 * trvm_jpeg_splice. Returns 0 with *out / *out_len, valid until the next
 * call or trvm_splicer_close, or -1 if the frame doesn't have the layout
 * and restart markers of trvm_jpeg_encode_video_frame (use
 * trvm_jpeg_splice instead).
 */
struct trvm_splicer;
int  trvm_splicer_open(struct trvm_splicer **out, size_t n_frames,
                       size_t max_bytes);
void trvm_splicer_close(struct trvm_splicer *s);
int  trvm_splicer_frame(struct trvm_splicer *s, size_t index,
                        const uint8_t *jpeg, size_t jpeg_len,
                        const struct trvm_splice_plan *plan,
                        const uint8_t **out, size_t *out_len);
/* The memory the kept frames take now. For the tests. */
size_t trvm_splicer_kept_bytes(const struct trvm_splicer *s);

/*
 * Encoder for a still theme's pictures, which change a little at a time.
 * It keeps the last JPEG and re-encodes only the parts of the picture
 * that differ from the picture before (jpeg.c explains how). A picture
 * with no change costs one pass over its pixels and no encoding.
 *
 * `dirty` narrows that pass: one byte per MCU, as trvm_render_update_frame
 * gives them, 0 where the caller knows that no pixel changed since the
 * call before. NULL means that any pixel may have changed.
 *
 * trvm_still_encode takes an upright 480x854 RGB portrait, like
 * trvm_jpeg_encode_portrait_capped, and returns 0 with *jpeg / *jpeg_len
 * pointing at the encoder's own JPEG of that picture. The bytes stay
 * valid until the next call or trvm_still_close. Returns -1 if the
 * picture can't be encoded. The JPEG has the layout of a cached video
 * frame (restart markers every TRVM_JPEG_RESTART_MCUS MCUs).
 */
struct trvm_still;
int  trvm_still_open(struct trvm_still **out);
void trvm_still_close(struct trvm_still *s);
int  trvm_still_encode(struct trvm_still *s, const uint8_t *portrait,
                       const uint8_t *dirty,
                       const uint8_t **jpeg, size_t *jpeg_len);

/*
 * Write an RGB image (w x h, row-major) to `path` as a JPEG at `quality`.
 * Returns 0, or -1 on an I/O or encoder error.
 */
int trvm_jpeg_write_file(const char *path, const uint8_t *rgb, int w, int h,
                         int quality);

/*
 * Decode a JPEG file of any size into a tightly packed RGB888 buffer.
 * A photo that carries an EXIF orientation tag (a phone held upright
 * stores a sideways picture plus the tag) comes back upright, so *w and
 * *h are the upright picture's size.
 * Returns 0 with *out (malloc'd; caller frees), *w and *h set, or -1 if
 * the file is missing or undecodable.
 */
int trvm_jpeg_decode_file(const char *path, uint8_t **out, int *w, int *h);

#endif /* TRVISIONMAXD_JPEG_H */
