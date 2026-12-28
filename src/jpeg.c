/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* jpeg.c: libjpeg wrappers (see jpeg.h). */
#include "jpeg.h"
#include "frame.h" /* TRVM_WIRE_W/H, TRVM_PORTRAIT_W/H */

#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>

/* libjpeg's fatal-error path: print the reason, then longjmp back to the
 * setjmp in the calling function (the jmp_buf rides in client_data).
 * Every caller allocates its scratch buffers BEFORE setjmp so the error
 * path can free them without volatile gymnastics. */
static void error_exit_longjmp(j_common_ptr cinfo)
{
    char msg[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, msg);
    fprintf(stderr, "trvisionmaxd: JPEG error: %s\n", msg);
    longjmp(*(jmp_buf *)cinfo->client_data, 1);
}

/* jpeg_std_error() resets every field, so the override comes after the call. */
static void init_error_mgr(struct jpeg_error_mgr *jerr)
{
    jpeg_std_error(jerr);
    jerr->error_exit = error_exit_longjmp;
}

/* Rows handed to libjpeg per call (one MCU row at 4:2:0). */
#define ROWS_PER_CALL 16

/* Encode one 854x480 wire image at `quality`. The pixels come either from
 * a wire-layout buffer (`transpose` 0: rows are passed straight through)
 * or from an upright portrait (`transpose` 1: each wire row is gathered
 * from a portrait column). */
/* Where jpeg_mem_dest writes the output buffer and its length. libjpeg
 * updates both after setjmp, while libjpeg encodes. The C standard leaves a
 * local variable changed after setjmp indeterminate after longjmp, so the
 * pair lives on the heap instead: only the pointer to the pair is a local, and
 * that pointer never changes after setjmp. */
struct mem_out {
    unsigned char *buf;   /* must start NULL: libjpeg then allocates it */
    unsigned long  len;
};

static int encode_impl(const uint8_t *img, int transpose, int quality,
                       int restart_mcus, uint8_t **out, size_t *out_len)
{
    struct jpeg_error_mgr jerr;
    struct jpeg_compress_struct cinfo;
    jmp_buf err_jmp;

    *out = NULL;
    *out_len = 0;

    /* volatile: read on the longjmp error path (GCC can't prove `rows` is
     * unchanged since setjmp otherwise). */
    uint8_t *volatile rows = NULL;
    if (transpose) {
        rows = malloc((size_t)TRVM_WIRE_W * 3 * ROWS_PER_CALL);
        if (rows == NULL)
            return -1;
    }
    struct mem_out *mo = calloc(1, sizeof *mo);
    if (mo == NULL) {
        free(rows);
        return -1;
    }

    init_error_mgr(&jerr);
    cinfo.err = &jerr;
    cinfo.client_data = &err_jmp;
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &mo->buf, &mo->len);

    if (setjmp(err_jmp) != 0) {
        jpeg_destroy_compress(&cinfo);
        free(mo->buf);
        free(mo);
        free(rows);
        return -1;
    }

    cinfo.image_width      = TRVM_WIRE_W;
    cinfo.image_height     = TRVM_WIRE_H;
    cinfo.input_components = 3;
    cinfo.in_color_space   = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    /* Fastest DCT: the quality difference is invisible on this panel. */
    cinfo.dct_method = JDCT_IFAST;
    /* Restart markers make each run of restart_mcus MCUs decodable on
     * its own, which lets the bitstream splice rewrite only the runs
     * under widgets (see trvm_jpeg_splice). */
    cinfo.restart_interval = (unsigned int)restart_mcus;

    jpeg_start_compress(&cinfo, TRUE);
    uint8_t *const rowbuf = rows;
    const size_t wstride = (size_t)TRVM_WIRE_W * 3;
    const size_t pstride = (size_t)TRVM_PORTRAIT_W * 3;
    while (cinfo.next_scanline < (JDIMENSION)TRVM_WIRE_H) {
        JSAMPROW ptrs[ROWS_PER_CALL];
        int n = 0;
        for (; n < ROWS_PER_CALL &&
               cinfo.next_scanline + n < (JDIMENSION)TRVM_WIRE_H; n++) {
            const int y = (int)cinfo.next_scanline + n;
            if (!transpose) {
                ptrs[n] = (JSAMPROW)(img + (size_t)y * wstride);
                continue;
            }
            /* wire (row y, col x) == portrait (row 853 - x, col y) */
            uint8_t *row = rowbuf + (size_t)n * wstride;
            for (int x = 0; x < TRVM_WIRE_W; x++) {
                const uint8_t *src = img +
                                     (size_t)(TRVM_PORTRAIT_H - 1 - x) * pstride +
                                     (size_t)y * 3;
                row[x * 3 + 0] = src[0];
                row[x * 3 + 1] = src[1];
                row[x * 3 + 2] = src[2];
            }
            ptrs[n] = row;
        }
        jpeg_write_scanlines(&cinfo, ptrs, (JDIMENSION)n);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    free(rows);

    *out = mo->buf;
    *out_len = (size_t)mo->len;
    free(mo);
    return 0;
}

/* Step quality down from TRVM_JPEG_QUALITY until the payload fits. */
static int encode_capped(const uint8_t *img, int transpose, int restart_mcus,
                         uint8_t **out, size_t *out_len)
{
    *out = NULL;
    *out_len = 0;
    for (int q = TRVM_JPEG_QUALITY; q >= TRVM_JPEG_MIN_QUALITY;
         q -= TRVM_JPEG_QUALITY_STEP) {
        uint8_t *buf;
        size_t len;
        if (encode_impl(img, transpose, q, restart_mcus, &buf, &len) != 0)
            return -1;           /* an encoder error won't fix itself */
        if (len <= (size_t)TRVM_JPEG_PAYLOAD_CAP) {
            *out = buf;
            *out_len = len;
            return 0;
        }
        free(buf);               /* too big: retry at lower quality */
    }
    return -1;
}

int trvm_jpeg_encode_portrait_capped(const uint8_t *portrait,
                                     uint8_t **out, size_t *out_len)
{
    return encode_capped(portrait, 1, 0, out, out_len);
}

int trvm_jpeg_encode_video_frame(const uint8_t *portrait,
                                 uint8_t **out, size_t *out_len)
{
    return encode_capped(portrait, 1, TRVM_JPEG_RESTART_MCUS, out, out_len);
}

int trvm_jpeg_encode_wire_capped(const uint8_t *wire,
                                 uint8_t **out, size_t *out_len)
{
    return encode_capped(wire, 0, 0, out, out_len);
}

int trvm_jpeg_decode_wire(const uint8_t *jpeg, size_t jpeg_len, uint8_t *wire)
{
    struct jpeg_error_mgr jerr;
    struct jpeg_decompress_struct cinfo;
    jmp_buf err_jmp;

    init_error_mgr(&jerr);
    cinfo.err = &jerr;
    cinfo.client_data = &err_jmp;
    jpeg_create_decompress(&cinfo);

    if (setjmp(err_jmp) != 0) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    jpeg_mem_src(&cinfo, jpeg, (unsigned long)jpeg_len);
    jpeg_read_header(&cinfo, TRUE);
    if ((int)cinfo.image_width != TRVM_WIRE_W ||
        (int)cinfo.image_height != TRVM_WIRE_H) {
        fprintf(stderr, "trvisionmaxd: jpeg %ux%u does not match the "
                "%dx%d wire size\n", cinfo.image_width, cinfo.image_height,
                TRVM_WIRE_W, TRVM_WIRE_H);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    /* Replicate chroma instead of interpolating chroma: faster, and since the
     * frame is re-encoded at the same 4:2:0 subsampling (which averages
     * each 2x2 chroma block), replicated chroma round-trips to the
     * original values where interpolation would blur them. */
    cinfo.do_fancy_upsampling = FALSE;
    jpeg_start_decompress(&cinfo);

    const size_t wstride = (size_t)TRVM_WIRE_W * 3;
    while (cinfo.output_scanline < (JDIMENSION)TRVM_WIRE_H) {
        JSAMPROW ptrs[ROWS_PER_CALL];
        int n = 0;
        for (; n < ROWS_PER_CALL &&
               cinfo.output_scanline + n < (JDIMENSION)TRVM_WIRE_H; n++)
            ptrs[n] = wire + (size_t)(cinfo.output_scanline + n) * wstride;
        if (jpeg_read_scanlines(&cinfo, ptrs, (JDIMENSION)n) == 0) {
            jpeg_destroy_decompress(&cinfo);
            return -1;
        }
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return 0;
}

int trvm_jpeg_write_file(const char *path, const uint8_t *rgb, int w, int h,
                         int quality)
{
    struct jpeg_error_mgr jerr;
    struct jpeg_compress_struct cinfo;
    jmp_buf err_jmp;

    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    init_error_mgr(&jerr);
    cinfo.err = &jerr;
    cinfo.client_data = &err_jmp;
    jpeg_create_compress(&cinfo);
    if (setjmp(err_jmp) != 0) {
        jpeg_destroy_compress(&cinfo);
        fclose(f);
        return -1;
    }
    jpeg_stdio_dest(&cinfo, f);
    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < (JDIMENSION)h) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)cinfo.next_scanline * w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    return fclose(f) == 0 ? 0 : -1;
}

/* The EXIF orientation tag (1..8) from the APP1 markers saved while the
 * header was read. 1 means the picture is stored upright, and is also the
 * answer when the file has no tag or the EXIF block is malformed.
 *
 * An EXIF block is "Exif\0\0" followed by a TIFF file: a byte-order mark
 * ("II" little-endian, "MM" big-endian), the number 42, and the offset of
 * the first directory, whose 12-byte entries are tag, type, count, value.
 * Orientation is tag 0x0112, one SHORT (type 3). */
static int exif_orientation(const struct jpeg_decompress_struct *cinfo)
{
    for (jpeg_saved_marker_ptr m = cinfo->marker_list; m; m = m->next) {
        if (m->marker != JPEG_APP0 + 1 || m->data_length < 6 + 8 ||
            memcmp(m->data, "Exif\0\0", 6) != 0)
            continue;
        const uint8_t *t = m->data + 6;
        const size_t n = m->data_length - 6;
        const int le = (t[0] == 'I' && t[1] == 'I');
        if (!le && !(t[0] == 'M' && t[1] == 'M'))
            return 1;
#define EXIF16(p) (le ? (unsigned)((p)[0] | (p)[1] << 8) \
                      : (unsigned)((p)[0] << 8 | (p)[1]))
#define EXIF32(p) (le ? ((size_t)EXIF16(p) | (size_t)EXIF16((p) + 2) << 16) \
                      : ((size_t)EXIF16(p) << 16 | (size_t)EXIF16((p) + 2)))
        if (EXIF16(t + 2) != 42)
            return 1;
        const size_t ifd = EXIF32(t + 4);
        if (ifd > n - 2)
            return 1;
        const unsigned count = EXIF16(t + ifd);
        for (unsigned i = 0; i < count; i++) {
            const size_t e = ifd + 2 + (size_t)i * 12;
            if (e + 12 > n)
                return 1;
            if (EXIF16(t + e) != 0x0112)
                continue;
            if (EXIF16(t + e + 2) != 3 || EXIF32(t + e + 4) != 1)
                return 1;
            const unsigned v = EXIF16(t + e + 8);
            return (v >= 1 && v <= 8) ? (int)v : 1;
        }
#undef EXIF16
#undef EXIF32
        return 1;
    }
    return 1;
}

/* Turn stored pixels (sw x sh) upright for EXIF orientation 2..8. Returns
 * a new malloc'd buffer with its size in *dw / *dh (5..8 swap width and
 * height), or NULL when out of memory. For each orientation the EXIF
 * standard says which side of the upright picture the stored row 0 and
 * column 0 are. The source pixel (sx, sy) for upright pixel (x, y) follows
 * from that:
 *   2  row 0 top,    col 0 right   mirrored left to right
 *   3  row 0 bottom, col 0 right   half turn
 *   4  row 0 bottom, col 0 left    mirrored top to bottom
 *   5  row 0 left,   col 0 top     flipped over the diagonal
 *   6  row 0 right,  col 0 top     camera turned a quarter turn (most
 *                                  upright phone photos)
 *   7  row 0 right,  col 0 bottom  flipped over the other diagonal
 *   8  row 0 left,   col 0 bottom  camera turned the other way */
static uint8_t *exif_upright(const uint8_t *src, int sw, int sh, int orient,
                             int *dw, int *dh)
{
    const int swap = orient >= 5;
    const int w = swap ? sh : sw, h = swap ? sw : sh;
    uint8_t *dst = malloc((size_t)w * (size_t)h * 3);
    if (!dst)
        return NULL;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sx, sy;
            switch (orient) {
            case 2:  sx = sw - 1 - x; sy = y;          break;
            case 3:  sx = sw - 1 - x; sy = sh - 1 - y; break;
            case 4:  sx = x;          sy = sh - 1 - y; break;
            case 5:  sx = y;          sy = x;          break;
            case 6:  sx = y;          sy = sh - 1 - x; break;
            case 7:  sx = sw - 1 - y; sy = sh - 1 - x; break;
            default: sx = sw - 1 - y; sy = x;          break;   /* 8 */
            }
            memcpy(dst + ((size_t)y * w + x) * 3,
                   src + ((size_t)sy * sw + sx) * 3, 3);
        }
    }
    *dw = w;
    *dh = h;
    return dst;
}

int trvm_jpeg_decode_file(const char *path, uint8_t **out, int *w, int *h)
{
    struct jpeg_error_mgr jerr;
    struct jpeg_decompress_struct cinfo;
    jmp_buf err_jmp;
    /* Assigned after setjmp, so volatile keeps its value across longjmp. */
    uint8_t *volatile pixels = NULL;

    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;

    init_error_mgr(&jerr);
    cinfo.err = &jerr;
    cinfo.client_data = &err_jmp;
    jpeg_create_decompress(&cinfo);

    if (setjmp(err_jmp) != 0) {
        jpeg_destroy_decompress(&cinfo);
        fclose(f);
        free(pixels);
        return -1;
    }

    jpeg_stdio_src(&cinfo, f);
    /* Keep the APP1 markers: the EXIF block, with the orientation tag,
     * is one of them. */
    jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xFFFF);
    jpeg_read_header(&cinfo, TRUE);
    const int orient = exif_orientation(&cinfo);
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    const int sw = (int)cinfo.output_width;
    const int sh = (int)cinfo.output_height;
    pixels = malloc((size_t)sw * (size_t)sh * 3);
    if (!pixels) {
        jpeg_destroy_decompress(&cinfo);
        fclose(f);
        return -1;
    }
    while (cinfo.output_scanline < (JDIMENSION)sh) {
        JSAMPROW row = pixels + (size_t)cinfo.output_scanline * sw * 3;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(f);

    /* A camera stores the pixels the way its sensor sits and notes in the
     * orientation tag how the camera was held. Turn the picture upright,
     * as every photo viewer does. */
    if (orient > 1) {
        int uw, uh;
        uint8_t *up = exif_upright(pixels, sw, sh, orient, &uw, &uh);
        free(pixels);
        if (!up)
            return -1;
        *out = up;
        *w = uw;
        *h = uh;
        return 0;
    }

    *out = pixels;
    *w = sw;
    *h = sh;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Coefficient-level overlay splice                                    */
/* ------------------------------------------------------------------ */

/*
 * The JPEG DCT pair (ITU T.81 A.3.3) via the AAN (Arai-Agui-Nakajima)
 * factorization, the same flow graphs as libjpeg's jfdctflt.c /
 * jidctflt.c. AAN leaves each output coefficient (v, u) scaled by
 * 8 * s[v] * s[u] with s[0] = 1, s[k] = sqrt(2) cos(k pi / 16); those
 * factors are folded into the per-frame quantization tables below, so the
 * transforms themselves are just adds and five multiplies per 1-D pass.
 *
 * Each 1-D pass runs on four columns at a time: lane c of every v4f row
 * belongs to one column. Pass, transpose, pass, transpose. Float
 * throughout: a block that goes through the inverse and forward
 * transforms unchanged requantizes to exactly its original coefficients.
 */
/* Four lanes: SSE on x86-64 and NEON on arm64 without extra flags. */
typedef float v4f __attribute__((vector_size(16)));

static const double kAanScale[8] = {
    1.0, 1.387039845, 1.306562965, 1.175875602,
    1.0, 0.785694958, 0.541196100, 0.275899379
};

/* A block as 64 floats, aligned so half-rows load as v4f. */
typedef struct { float f[64] __attribute__((aligned(16))); } blk64;

/* Four 32-bit integer lanes: what a v4f comparison yields (-1 where true,
 * 0 where false), and the target of a float -> int conversion. */
typedef int32_t v4si __attribute__((vector_size(16)));

/* Per lane: a where the mask lane is -1, b where the mask lane is 0. */
static inline v4f v4f_select(v4si mask, v4f a, v4f b)
{
    return (v4f)(((v4si)a & mask) | ((v4si)b & ~mask));
}

/* Round each lane half away from zero and clamp to +-1023, then cut the
 * fraction off, as a quantized coefficient needs. 8-bit baseline
 * magnitudes never get near +-1023; the clamp keeps a pathological block
 * encodable. */
static inline v4si v4f_round_coef(v4f v)
{
    const v4f zero = { 0.0f, 0.0f, 0.0f, 0.0f };
    const v4f half = { 0.5f, 0.5f, 0.5f, 0.5f };
    const v4f top  = { 1023.0f, 1023.0f, 1023.0f, 1023.0f };
    v += v4f_select(v >= zero, half, -half);
    v = v4f_select(v > top, top, v4f_select(v < -top, -top, v));
    return __builtin_convertvector(v, v4si);
}

/* Store four coefficient lanes as JCOEFs (16-bit). */
static inline void v4si_store_coef(JCOEF *coef, v4si v)
{
    typedef JCOEF v4coef __attribute__((vector_size(4 * sizeof(JCOEF))));
    const v4coef c = __builtin_convertvector(v, v4coef);
    memcpy(coef, &c, sizeof c);
}

/* Transpose the 4x4 block whose rows start at a, a + 8, a + 16, a + 24
 * into the rows at b, b + 8, ... (a and b may be the same block). */
static inline void transpose4(float *a, float *b)
{
    v4f r0, r1, r2, r3;
    memcpy(&r0, a, sizeof r0);
    memcpy(&r1, a + 8, sizeof r1);
    memcpy(&r2, a + 16, sizeof r2);
    memcpy(&r3, a + 24, sizeof r3);
    const v4f t0 = __builtin_shufflevector(r0, r1, 0, 4, 1, 5);
    const v4f t1 = __builtin_shufflevector(r0, r1, 2, 6, 3, 7);
    const v4f t2 = __builtin_shufflevector(r2, r3, 0, 4, 1, 5);
    const v4f t3 = __builtin_shufflevector(r2, r3, 2, 6, 3, 7);
    r0 = __builtin_shufflevector(t0, t2, 0, 1, 4, 5);
    r1 = __builtin_shufflevector(t0, t2, 2, 3, 6, 7);
    r2 = __builtin_shufflevector(t1, t3, 0, 1, 4, 5);
    r3 = __builtin_shufflevector(t1, t3, 2, 3, 6, 7);
    memcpy(b, &r0, sizeof r0);
    memcpy(b + 8, &r1, sizeof r1);
    memcpy(b + 16, &r2, sizeof r2);
    memcpy(b + 24, &r3, sizeof r3);
}

/* Transpose an 8x8 block in place, as four 4x4 transposes: the two
 * quarters on the diagonal turn in place, and the other two turn and
 * swap. */
static void transpose8(blk64 *b)
{
    blk64 t;
    transpose4(b->f, b->f);                    /* top left     */
    transpose4(b->f + 36, b->f + 36);          /* bottom right */
    transpose4(b->f + 4, t.f);                 /* top right    */
    transpose4(b->f + 32, b->f + 4);           /* bottom left -> top right */
    for (int r = 0; r < 4; r++)
        memcpy(b->f + 32 + r * 8, t.f + r * 8, 4 * sizeof(float));
}

/* 1-D forward AAN over the 8 rows (jfdctflt.c). */
static inline __attribute__((always_inline)) void fdct_pass(v4f d[8])
{
    const v4f t0 = d[0] + d[7], t7 = d[0] - d[7];
    const v4f t1 = d[1] + d[6], t6 = d[1] - d[6];
    const v4f t2 = d[2] + d[5], t5 = d[2] - d[5];
    const v4f t3 = d[3] + d[4], t4 = d[3] - d[4];

    /* even part */
    const v4f t10 = t0 + t3, t13 = t0 - t3;
    const v4f t11 = t1 + t2, t12 = t1 - t2;
    d[0] = t10 + t11;
    d[4] = t10 - t11;
    const v4f z1 = (t12 + t13) * 0.707106781f;
    d[2] = t13 + z1;
    d[6] = t13 - z1;

    /* odd part */
    const v4f o10 = t4 + t5, o11 = t5 + t6, o12 = t6 + t7;
    const v4f z5 = (o10 - o12) * 0.382683433f;
    const v4f z2 = o10 * 0.541196100f + z5;
    const v4f z4 = o12 * 1.306562965f + z5;
    const v4f z3 = o11 * 0.707106781f;
    const v4f z11 = t7 + z3, z13 = t7 - z3;
    d[5] = z13 + z2;
    d[3] = z13 - z2;
    d[1] = z11 + z4;
    d[7] = z11 - z4;
}

/* 1-D inverse AAN over the 8 rows (jidctflt.c). */
static inline __attribute__((always_inline)) void idct_pass(v4f d[8])
{
    /* even part */
    const v4f e10 = d[0] + d[4], e11 = d[0] - d[4];
    const v4f e13 = d[2] + d[6];
    const v4f e12 = (d[2] - d[6]) * 1.414213562f - e13;
    const v4f t0 = e10 + e13, t3 = e10 - e13;
    const v4f t1 = e11 + e12, t2 = e11 - e12;

    /* odd part */
    const v4f z13 = d[5] + d[3], z10 = d[5] - d[3];
    const v4f z11 = d[1] + d[7], z12 = d[1] - d[7];
    const v4f t7 = z11 + z13;
    const v4f o11 = (z11 - z13) * 1.414213562f;
    const v4f z5 = (z10 + z12) * 1.847759065f;
    const v4f o10 = z12 * 1.082392200f - z5;
    const v4f o12 = z10 * -2.613125930f + z5;
    const v4f t6 = o12 - t7;
    const v4f t5 = o11 - t6;
    const v4f t4 = o10 + t5;

    d[0] = t0 + t7;
    d[7] = t0 - t7;
    d[1] = t1 + t6;
    d[6] = t1 - t6;
    d[2] = t2 + t5;
    d[5] = t2 - t5;
    d[4] = t3 + t4;
    d[3] = t3 - t4;
}

/* Run a 1-D pass down all eight columns: two halves of four lanes. */
#define COLUMN_PASS(b, pass)                                        \
    do {                                                            \
        for (int h = 0; h < 8; h += 4) {                            \
            v4f d_[8];                                              \
            for (int r_ = 0; r_ < 8; r_++)                          \
                memcpy(&d_[r_], (b)->f + r_ * 8 + h, sizeof d_[0]); \
            pass(d_);                                               \
            for (int r_ = 0; r_ < 8; r_++)                          \
                memcpy((b)->f + r_ * 8 + h, &d_[r_], sizeof d_[0]); \
        }                                                           \
    } while (0)

/* Per-component tables with the AAN scale folded in. */
struct aan_tables {
    float deq[64];   /* coef -> AAN input:  q * s[v] * s[u]           */
    float quant[64]; /* AAN output -> coef: 1 / (q * s[v] * s[u] * 8)  */
};

static void aan_tables_init(struct aan_tables *t, const UINT16 *q)
{
    for (int v = 0; v < 8; v++)
        for (int u = 0; u < 8; u++) {
            const double sc = kAanScale[v] * kAanScale[u];
            t->deq[v * 8 + u] = (float)(q[v * 8 + u] * sc);
            t->quant[v * 8 + u] = (float)(1.0 / (q[v * 8 + u] * sc * 8.0));
        }
}

/* Quantized coefficients -> level-shifted samples (sample - 128). */
static void block_idct(const JCOEF *coef, const struct aan_tables *t,
                       blk64 *out)
{
    for (int i = 0; i < 64; i++)
        out->f[i] = (float)coef[i] * t->deq[i];
    COLUMN_PASS(out, idct_pass);   /* along v: rows become sample rows y */
    transpose8(out);
    COLUMN_PASS(out, idct_pass);   /* along u */
    transpose8(out);
    for (int i = 0; i < 64; i++)
        out->f[i] *= 0.125f;
}

/* Level-shifted samples -> AAN-domain coefficients (unquantized; the AAN
 * scale is folded into aan_tables.quant). `b` is transformed in place. */
static void block_fdct_raw(blk64 *b)
{
    COLUMN_PASS(b, fdct_pass);     /* along y */
    transpose8(b);
    COLUMN_PASS(b, fdct_pass);     /* along x */
    transpose8(b);
}

/* AAN-domain coefficients -> quantized coefficients, four at a time. */
static void block_quantize(const blk64 *raw, const struct aan_tables *t,
                           JCOEF *coef)
{
    for (int i = 0; i < 64; i += 4) {
        v4f v, q;
        memcpy(&v, raw->f + i, sizeof v);
        memcpy(&q, t->quant + i, sizeof q);
        v4si_store_coef(coef + i, v4f_round_coef(v * q));
    }
}

/* ------------------------------------------------------------------ */
/* Splice plan: the overlay, pre-digested per MCU                      */
/* ------------------------------------------------------------------ */

/*
 * Over a background pixel the overlay is, per RGB channel,
 *     out = base + a * bg            (a = keep / 255, the same for all
 *                                     three channels up to rounding)
 * and RGB -> YCbCr is linear, so in the JPEG's own color space
 *     Y'  = Y(base)  + a * Y          Cb' = Cb(base) + a * Cb   (Cb, Cr
 *     Cr' = Cr(base) + a * Cr                                    centered)
 * For level-shifted luma samples y = Y - 128 that is  y' = bias + a * y
 * with bias = Y(base) + 128 a - 128. A pixel no widget covers has
 * bias 0, a 1. Each 4:2:0 chroma sample is the mean of its 2x2 pixels,
 * and the mean of affine maps of the same input is affine:
 *     cb' = mean(Cb(base)) + mean(a) * cb.
 *
 * So a block is either
 *   - untouched  (luma only): coefficients copied as they are;
 *   - opaque     (a == 0 everywhere): the result doesn't depend on the
 *                 background at all, so its forward transform is done
 *                 once, here, and each frame only quantizes the result;
 *   - uniform:   the same bias and a for every pixel (inside a
 *                 translucent panel): the DCT is linear, so this is done on
 *                 the coefficients directly (every coefficient scaled by
 *                 a, plus the bias in the DC term) with no transforms;
 *   - blended:   per frame, inverse transform, y' = bias + a*y, forward
 *                 transform, quantize.
 */
enum { SP_UNTOUCHED = 0, SP_OPAQUE, SP_BLEND, SP_UNIFORM };

struct sp_block {
    int   kind;
    blk64 p;     /* opaque: AAN-domain coefficients; blend: bias;
                    uniform: p.f[0] = the bias                    */
    blk64 a;     /* blend: background weight; uniform: a.f[0]    */
};

/* Classify a block from its per-pixel (bias, a): opaque if a == 0
 * everywhere, uniform if both are constant, else a general blend. */
static int classify_block(const blk64 *bias, const blk64 *a)
{
    int opaque = 1, uniform = 1;
    for (int i = 0; i < 64; i++) {
        opaque &= a->f[i] == 0.0f;
        uniform &= a->f[i] == a->f[0] && bias->f[i] == bias->f[0];
    }
    return opaque ? SP_OPAQUE : uniform ? SP_UNIFORM : SP_BLEND;
}

struct sp_mcu {
    int mr, mc;
    struct sp_block y[2][2];   /* luma blocks (past the image edge: untouched) */
    int   ckind;               /* SP_OPAQUE, SP_UNIFORM, or SP_BLEND          */
    blk64 cb, cr;              /* opaque: AAN coefficients; blend: bias       */
    blk64 ca;                  /* blend: weight                               */
};

struct trvm_splice_plan {
    struct sp_mcu *mcus;       /* the MCUs under widgets, in raster order */
    size_t n;
    /* 1 for each MCU the plan holds, in raster order. */
    uint8_t touched[TRVM_WIRE_MCU_ROWS * TRVM_WIRE_MCU_COLS];
    /* When each MCU of the overlay last changed, and the newest of those,
     * as numbers from next_stamp. The splicer compares them with the
     * stamp of a frame it has kept. */
    uint64_t changed_at[TRVM_WIRE_MCU_ROWS * TRVM_WIRE_MCU_COLS];
    uint64_t newest;
};

/* Counts up for every change to any plan, so a frame spliced with one
 * plan is never taken for up to date with another. */
static uint64_t next_stamp(void)
{
    static uint64_t last;
    return ++last;
}

/* Stamp the MCUs marked in `changed` (NULL: all of them). */
static void plan_stamp(struct trvm_splice_plan *p, const uint8_t *changed)
{
    const uint64_t now = next_stamp();
    for (int i = 0; i < TRVM_WIRE_MCU_ROWS * TRVM_WIRE_MCU_COLS; i++)
        if (!changed || changed[i]) {
            p->changed_at[i] = now;
            p->newest = now;
        }
}

void trvm_splice_plan_free(struct trvm_splice_plan *p)
{
    if (!p)
        return;
    free(p->mcus);
    free(p);
}

/* Does any real pixel of MCU (mr, mc) carry widget pixels? */
static int mcu_touched(const uint8_t *base, const uint8_t *keep, int mr, int mc)
{
    for (int y = 16 * mr; y < 16 * mr + 16 && y < TRVM_WIRE_H; y++)
        for (int x = 16 * mc; x < 16 * mc + 16 && x < TRVM_WIRE_W; x++) {
            const size_t o = ((size_t)y * TRVM_WIRE_W + x) * 3;
            if (base[o] | base[o + 1] | base[o + 2] |
                (uint8_t)~(keep[o] & keep[o + 1] & keep[o + 2]))
                return 1;
        }
    return 0;
}

static void plan_mcu(struct sp_mcu *m, const uint8_t *base,
                     const uint8_t *keep)
{
    /* Per-pixel parameters over the 16x16 MCU (identity off-image). */
    float yb[16][16], ya[16][16], cbb[16][16], crb[16][16];
    int touched[2][2] = { { 0 } };
    for (int ly = 0; ly < 16; ly++)
        for (int lx = 0; lx < 16; lx++) {
            const int py = 16 * m->mr + ly, px = 16 * m->mc + lx;
            yb[ly][lx] = 0.0f;
            ya[ly][lx] = 1.0f;
            cbb[ly][lx] = crb[ly][lx] = 0.0f;
            if (px >= TRVM_WIRE_W || py >= TRVM_WIRE_H)
                continue;
            const size_t o = ((size_t)py * TRVM_WIRE_W + px) * 3;
            const uint8_t *b = base + o, *k = keep + o;
            if (!(b[0] | b[1] | b[2] | (uint8_t)~(k[0] & k[1] & k[2])))
                continue;
            const float a = (float)(k[0] + k[1] + k[2]) * (1.0f / 765.0f);
            const float R = b[0], G = b[1], B = b[2];
            const float Yb = 0.299f * R + 0.587f * G + 0.114f * B;
            yb[ly][lx] = Yb + 128.0f * a - 128.0f;
            ya[ly][lx] = a;
            cbb[ly][lx] = -0.168736f * R - 0.331264f * G + 0.5f * B;
            crb[ly][lx] = 0.5f * R - 0.418688f * G - 0.081312f * B;
            touched[ly >> 3][lx >> 3] = 1;
        }

    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            struct sp_block *blk = &m->y[i][j];
            const int bx = 2 * m->mc + j, by = 2 * m->mr + i;
            if (!touched[i][j] || bx >= TRVM_WIRE_BLK_COLS ||
                by >= TRVM_WIRE_BLK_ROWS) {
                blk->kind = SP_UNTOUCHED;
                continue;
            }
            for (int r = 0; r < 8; r++)
                for (int c = 0; c < 8; c++) {
                    blk->p.f[r * 8 + c] = yb[8 * i + r][8 * j + c];
                    blk->a.f[r * 8 + c] = ya[8 * i + r][8 * j + c];
                }
            blk->kind = classify_block(&blk->p, &blk->a);
            if (blk->kind == SP_OPAQUE)
                block_fdct_raw(&blk->p);
        }

    for (int cy = 0; cy < 8; cy++)
        for (int cx = 0; cx < 8; cx++) {
            float sb = 0, sr = 0, sa = 0;
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    sb += cbb[2 * cy + dy][2 * cx + dx];
                    sr += crb[2 * cy + dy][2 * cx + dx];
                    sa += ya[2 * cy + dy][2 * cx + dx];
                }
            m->cb.f[cy * 8 + cx] = sb * 0.25f;
            m->cr.f[cy * 8 + cx] = sr * 0.25f;
            m->ca.f[cy * 8 + cx] = sa * 0.25f;
        }
    const int kb = classify_block(&m->cb, &m->ca);
    const int kr = classify_block(&m->cr, &m->ca);
    m->ckind = (kb == kr) ? kb : SP_BLEND;
    if (m->ckind == SP_OPAQUE) {
        block_fdct_raw(&m->cb);
        block_fdct_raw(&m->cr);
    }
}

int trvm_splice_plan_update(const uint8_t *base, const uint8_t *keep,
                            const uint8_t *changed,
                            struct trvm_splice_plan **io)
{
    enum { N = TRVM_WIRE_MCU_ROWS * TRVM_WIRE_MCU_COLS };
    struct trvm_splice_plan *p = *io;
    if (!p) {
        p = calloc(1, sizeof *p);     /* an empty plan: no MCU touched */
        if (!p)
            return -1;
        plan_stamp(p, NULL);
        *io = p;
    }
    /* Which MCUs hold widget pixels now. An MCU whose overlay pixels did
     * not change is touched exactly if the plan already holds that MCU. */
    uint8_t now[N];
    size_t n = 0;
    int same_set = 1;
    for (int i = 0; i < N; i++) {
        const int d = (changed && !changed[i])
            ? p->touched[i]
            : mcu_touched(base, keep, i / TRVM_WIRE_MCU_COLS,
                          i % TRVM_WIRE_MCU_COLS);
        now[i] = (uint8_t)d;
        n += (size_t)d;
        same_set &= (d == p->touched[i]);
    }

    /* The usual update: the same MCUs as before (a digit changed, a bar
     * moved). Digest the changed ones again where they are. */
    if (changed && same_set) {
        size_t k = 0;
        for (int i = 0; i < N; i++) {
            if (!now[i])
                continue;
            if (changed[i])
                plan_mcu(&p->mcus[k], base, keep);
            k++;
        }
        plan_stamp(p, changed);
        return 0;
    }

    /* The set of MCUs changed (or the whole plan is asked for): build a
     * new array of the exact size (the array can be a few MB when widgets
     * cover most of the screen), taking over the digest of every MCU that
     * did not change. `old` walks the old array, which is in the same
     * raster order. */
    struct sp_mcu *mcus = n ? malloc(n * sizeof *mcus) : NULL;
    if (n && !mcus)
        return -1;
    size_t k = 0, old = 0;
    for (int i = 0; i < N; i++) {
        if (now[i]) {
            if (changed && !changed[i]) {
                mcus[k] = p->mcus[old];
            } else {
                mcus[k].mr = i / TRVM_WIRE_MCU_COLS;
                mcus[k].mc = i % TRVM_WIRE_MCU_COLS;
                plan_mcu(&mcus[k], base, keep);
            }
            k++;
        }
        old += p->touched[i];
    }
    free(p->mcus);
    p->mcus = mcus;
    p->n = n;
    memcpy(p->touched, now, sizeof now);
    plan_stamp(p, changed);
    return 0;
}

int trvm_splice_plan_build(const uint8_t *base, const uint8_t *keep,
                           struct trvm_splice_plan **io)
{
    return trvm_splice_plan_update(base, keep, NULL, io);
}

/* ------------------------------------------------------------------ */
/* Per-frame splice                                                    */
/* ------------------------------------------------------------------ */

/* Blended block: inverse transform, y' = bias + a*y, forward, quantize. */
static void splice_blend(JCOEF *coef, const struct aan_tables *t,
                         const blk64 *bias, const blk64 *a)
{
    blk64 s;
    block_idct(coef, t, &s);
    for (int i = 0; i < 64; i++)
        s.f[i] = bias->f[i] + a->f[i] * s.f[i];
    block_fdct_raw(&s);
    block_quantize(&s, t, coef);
}

/* Uniform block: y' = bias + a*y with constant bias and a. By linearity of
 * the DCT every coefficient scales by a, and the constant bias adds 8*bias
 * to the DC term (a flat 8x8 block of value b has F(0,0) = 8b). With the
 * AAN tables, 8*bias/q0 = 64 * bias * quant[0]. */
static void splice_uniform(JCOEF *coef, const struct aan_tables *t,
                           float bias, float a)
{
    typedef JCOEF v4coef __attribute__((vector_size(4 * sizeof(JCOEF))));
    const v4f va = { a, a, a, a };
    /* Only the DC term (lane 0 of the first four) takes the bias. A zero
     * AC coefficient stays zero: 0 * a rounds back to 0. */
    v4f dc = { 64.0f * bias * t->quant[0], 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < 64; i += 4) {
        v4coef c;
        memcpy(&c, coef + i, sizeof c);
        const v4f v = va * __builtin_convertvector(
                               __builtin_convertvector(c, v4si), v4f) + dc;
        v4si_store_coef(coef + i, v4f_round_coef(v));
        dc = (v4f){ 0.0f, 0.0f, 0.0f, 0.0f };
    }
}

/* Apply one MCU's plan to its six blocks (Y00, Y01, Y10, Y11, Cb, Cr). */
static void splice_mcu_blocks(const struct sp_mcu *m, JCOEF *y[2][2],
                              JCOEF *cb, JCOEF *cr,
                              const struct aan_tables *ty,
                              const struct aan_tables *tcb,
                              const struct aan_tables *tcr)
{
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            const struct sp_block *b = &m->y[i][j];
            JCOEF *coef = y[i][j];
            if (b->kind == SP_OPAQUE)
                block_quantize(&b->p, ty, coef);
            else if (b->kind == SP_UNIFORM)
                splice_uniform(coef, ty, b->p.f[0], b->a.f[0]);
            else if (b->kind == SP_BLEND)
                splice_blend(coef, ty, &b->p, &b->a);
        }
    if (m->ckind == SP_OPAQUE) {
        block_quantize(&m->cb, tcb, cb);
        block_quantize(&m->cr, tcr, cr);
    } else if (m->ckind == SP_UNIFORM) {
        splice_uniform(cb, tcb, m->cb.f[0], m->ca.f[0]);
        splice_uniform(cr, tcr, m->cr.f[0], m->ca.f[0]);
    } else {
        splice_blend(cb, tcb, &m->cb, &m->ca);
        splice_blend(cr, tcr, &m->cr, &m->ca);
    }
}

static void splice_mcu(const struct sp_mcu *m, JBLOCKARRAY yrows,
                       JBLOCK *cbb, JBLOCK *crb, const struct aan_tables *ty,
                       const struct aan_tables *tcb,
                       const struct aan_tables *tcr)
{
    JCOEF *y[2][2] = {
        { yrows[0][2 * m->mc], yrows[0][2 * m->mc + 1] },
        { yrows[1][2 * m->mc], yrows[1][2 * m->mc + 1] },
    };
    splice_mcu_blocks(m, y, *cbb, *crb, ty, tcb, tcr);
}

/* Is this the layout trvm_jpeg_encode_* produces (and the plan assumes)?
 * 854x480, 8-bit, YCbCr, Y 2x2 + Cb 1x1 + Cr 1x1, sequential. */
static int splice_layout_ok(const struct jpeg_decompress_struct *d)
{
    return d->image_width == TRVM_WIRE_W && d->image_height == TRVM_WIRE_H &&
           d->num_components == 3 && d->jpeg_color_space == JCS_YCbCr &&
           d->data_precision == 8 && !d->progressive_mode &&
           d->comp_info[0].h_samp_factor == 2 &&
           d->comp_info[0].v_samp_factor == 2 &&
           d->comp_info[1].h_samp_factor == 1 &&
           d->comp_info[1].v_samp_factor == 1 &&
           d->comp_info[2].h_samp_factor == 1 &&
           d->comp_info[2].v_samp_factor == 1 &&
           (int)d->comp_info[0].width_in_blocks == TRVM_WIRE_BLK_COLS &&
           (int)d->comp_info[0].height_in_blocks == TRVM_WIRE_BLK_ROWS;
}

/* ------------------------------------------------------------------ */
/* Bitstream splice: rewrite only the restart intervals under widgets   */
/* ------------------------------------------------------------------ */

/*
 * Cached video frames carry a restart marker every TRVM_JPEG_RESTART_MCUS
 * MCUs. A restart marker resets the DC predictors, so each interval
 * between markers decodes on its own. The bitstream splice copies every
 * interval without a widget byte for byte, and Huffman-decodes, splices
 * (with splice_mcu_blocks, the same math as the coefficient path) and
 * re-encodes only the intervals that hold a widget. That skips libjpeg's
 * decode and encode of the whole frame.
 *
 * Only the layout this program encodes is handled: baseline, 8-bit,
 * 854x480, YCbCr with Y 2x2 / Cb 1x1 / Cr 1x1, one interleaved scan, and
 * a restart interval. Anything else returns -1 and the caller uses the
 * coefficient path.
 */

#define BS_MCU_COLS  TRVM_WIRE_MCU_COLS          /* 54 */
#define BS_MCU_ROWS  TRVM_WIRE_MCU_ROWS          /* 30 */
#define BS_MCUS      (BS_MCU_COLS * BS_MCU_ROWS)

/* Zigzag position -> natural (row-major) position. */
static const uint8_t kZigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* One Huffman table, ready to decode and to encode. */
struct bs_huff {
    int      present;
    int32_t  maxcode[18];   /* largest code of each length, -1 if none */
    int32_t  valoff[17];    /* index of a length's first code in vals  */
    uint8_t  vals[256];
    uint16_t look[256];     /* 8-bit lookahead: (length << 8) | symbol,
                               0 when the code is longer than 8 bits   */
    uint16_t code[256];     /* encoding: the code for each symbol      */
    uint8_t  size[256];     /*           and its length (0 = unused)    */
};

struct bs_frame {
    size_t   scan_start;    /* first byte of entropy-coded data         */
    unsigned restart;       /* MCUs per restart interval                */
    UINT16   q[4][64];      /* quantization tables, natural order       */
    int      qtab[3];       /* each component's table number            */
    int      dc[3], ac[3];  /* each component's Huffman table numbers   */
    struct bs_huff hdc[4], hac[4];
};

/* Build a table from a DHT segment's code counts and symbols. Returns 0,
 * or -1 if the counts are inconsistent. */
static int bs_huff_build(struct bs_huff *h, const uint8_t bits[17],
                         const uint8_t *vals, int nvals)
{
    memset(h, 0, sizeof *h);
    memcpy(h->vals, vals, (size_t)nvals);
    int32_t code = 0;
    int k = 0;
    for (int len = 1; len <= 16; len++) {
        h->valoff[len] = k - code;
        for (int i = 0; i < bits[len]; i++, k++, code++) {
            if (k >= nvals)
                return -1;
            const uint8_t sym = vals[k];
            h->code[sym] = (uint16_t)code;
            h->size[sym] = (uint8_t)len;
            if (len <= 8) {
                const int span = 1 << (8 - len);
                for (int j = 0; j < span; j++)
                    h->look[(code << (8 - len)) | j] =
                        (uint16_t)((len << 8) | sym);
            }
        }
        h->maxcode[len] = bits[len] ? code - 1 : -1;
        if (code > (1 << len))
            return -1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7fffffff;
    h->present = 1;
    return 0;
}

static unsigned bs_u16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

/* Read the headers up to the start of the scan. Returns 0, or -1 if the
 * frame isn't the layout the bitstream splice handles. */
static int bs_parse(const uint8_t *j, size_t n, struct bs_frame *f)
{
    memset(f, 0, sizeof *f);
    if (n < 4 || j[0] != 0xFF || j[1] != 0xD8)
        return -1;
    size_t i = 2;
    int have_sof = 0;
    int ids[3] = { -1, -1, -1 };
    while (i + 4 <= n) {
        if (j[i] != 0xFF)
            return -1;
        const uint8_t m = j[i + 1];
        const size_t seglen = bs_u16(j + i + 2);
        const uint8_t *seg = j + i + 4;
        if (seglen < 2 || i + 2 + seglen > n)
            return -1;
        const size_t body = seglen - 2;
        if (m == 0xDB) {                                 /* DQT */
            for (size_t o = 0; o < body; o += 65) {
                if (o + 65 > body || (seg[o] >> 4) != 0 || (seg[o] & 15) > 3)
                    return -1;                           /* 8-bit tables only */
                for (int z = 0; z < 64; z++)
                    f->q[seg[o] & 15][kZigzag[z]] = seg[o + 1 + z];
            }
        } else if (m == 0xC4) {                          /* DHT */
            size_t o = 0;
            while (o < body) {
                if (o + 17 > body)
                    return -1;
                const int tc = seg[o] >> 4, th = seg[o] & 15;
                uint8_t bits[17] = { 0 };
                int total = 0;
                for (int b = 1; b <= 16; b++) {
                    bits[b] = seg[o + b];
                    total += bits[b];
                }
                if (tc > 1 || th > 3 || total > 256 || o + 17 + total > body)
                    return -1;
                struct bs_huff *h = tc ? &f->hac[th] : &f->hdc[th];
                if (bs_huff_build(h, bits, seg + o + 17, total) != 0)
                    return -1;
                o += 17 + (size_t)total;
            }
        } else if (m == 0xC0) {                          /* SOF0, baseline */
            if (body != 15 || seg[0] != 8 || bs_u16(seg + 1) != TRVM_WIRE_H ||
                bs_u16(seg + 3) != TRVM_WIRE_W || seg[5] != 3)
                return -1;
            static const uint8_t samp[3] = { 0x22, 0x11, 0x11 };
            for (int c = 0; c < 3; c++) {
                ids[c] = seg[6 + 3 * c];
                if (seg[7 + 3 * c] != samp[c] || seg[8 + 3 * c] > 3)
                    return -1;
                f->qtab[c] = seg[8 + 3 * c];
            }
            have_sof = 1;
        } else if (m == 0xDD) {                          /* DRI */
            if (body != 2)
                return -1;
            f->restart = bs_u16(seg);
        } else if (m == 0xDA) {                          /* SOS */
            if (!have_sof || f->restart == 0 || body != 10 || seg[0] != 3 ||
                seg[7] != 0 || seg[8] != 63 || seg[9] != 0)
                return -1;
            for (int c = 0; c < 3; c++) {
                if (seg[1 + 2 * c] != ids[c])
                    return -1;
                f->dc[c] = seg[2 + 2 * c] >> 4;
                f->ac[c] = seg[2 + 2 * c] & 15;
                if (f->dc[c] > 3 || f->ac[c] > 3 ||
                    !f->hdc[f->dc[c]].present || !f->hac[f->ac[c]].present)
                    return -1;
            }
            f->scan_start = i + 2 + seglen;
            return 0;
        } else if ((m >= 0xC1 && m <= 0xCF) || m == 0xD8 || m == 0xD9) {
            return -1;              /* not baseline, or a stray SOI / EOI */
        }
        i += 2 + seglen;            /* APPn, COM and the like: skip */
    }
    return -1;
}

/* Bit reader over one restart interval with the byte stuffing removed
 * (bs_unstuff), so a bit position maps straight to a byte. Corrupt data
 * can push one block's decode up to about 250 bytes past the end, so the
 * buffer carries BS_PAD zero bytes and the caller checks the position
 * after every block. */
#define BS_PAD 512
struct bs_rd {
    const uint8_t *b;
    size_t pos;                  /* in bits */
};

static inline uint64_t bs_peek(const struct bs_rd *r)
{
    uint64_t v;
    memcpy(&v, r->b + (r->pos >> 3), sizeof v);
    return __builtin_bswap64(v) << (r->pos & 7);    /* >= 57 valid bits */
}

static inline int bs_getbits(struct bs_rd *r, int n)
{
    if (n == 0)
        return 0;
    const int v = (int)(bs_peek(r) >> (64 - n));
    r->pos += (size_t)n;
    return v;
}

static inline int bs_decode(struct bs_rd *r, const struct bs_huff *h)
{
    const uint64_t x = bs_peek(r);
    const unsigned look = h->look[x >> 56];
    if (look) {
        r->pos += look >> 8;
        return look & 0xFF;
    }
    for (int len = 9; len <= 16; len++) {
        const int32_t code = (int32_t)(x >> (64 - len));
        if (code <= h->maxcode[len]) {
            r->pos += (size_t)len;
            return h->vals[h->valoff[len] + code];
        }
    }
    return -1;
}

/* An n-bit magnitude field -> its signed value (JPEG's EXTEND). */
static inline int bs_extend(int v, int n)
{
    return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v;
}

/* Decode a block's DC coefficient. Returns 0, or -1 on bad data. */
static inline int bs_decode_dc(struct bs_rd *r, const struct bs_huff *dc,
                               int *pred)
{
    const int s = bs_decode(r, dc);
    if (s < 0 || s > 11)
        return -1;
    *pred += s ? bs_extend(bs_getbits(r, s), s) : 0;
    return 0;
}

/* Skip a block's AC coefficients without storing them. */
static inline int bs_skip_ac(struct bs_rd *r, const struct bs_huff *ac)
{
    for (int k = 1; k < 64; ) {
        const int rs = bs_decode(r, ac);
        if (rs < 0)
            return -1;
        const int run = rs >> 4, sz = rs & 15;
        if (sz == 0) {
            if (run != 15)
                return 0;                                /* EOB */
            k += 16;                                     /* ZRL */
            continue;
        }
        k += run + 1;
        r->pos += (size_t)sz;
    }
    return 0;
}

/* Decode one block into natural order. Returns 0, or -1 on bad data. */
static int bs_decode_block(struct bs_rd *r, const struct bs_huff *dc,
                           const struct bs_huff *ac, int *pred, JCOEF *blk)
{
    memset(blk, 0, 64 * sizeof *blk);
    if (bs_decode_dc(r, dc, pred) != 0)
        return -1;
    blk[0] = (JCOEF)*pred;
    for (int k = 1; k < 64; ) {
        const int rs = bs_decode(r, ac);
        if (rs < 0)
            return -1;
        const int run = rs >> 4, sz = rs & 15;
        if (sz == 0) {
            if (run != 15)
                break;                                   /* EOB */
            k += 16;                                     /* ZRL */
            continue;
        }
        k += run;
        if (k > 63)
            return -1;
        blk[kZigzag[k]] = (JCOEF)bs_extend(bs_getbits(r, sz), sz);
        k++;
    }
    return 0;
}

/* Copy [p, end) without the stuffed zero byte after each 0xFF into `out`,
 * followed by BS_PAD zero bytes. Returns the number of data bytes. */
static size_t bs_unstuff(const uint8_t *p, const uint8_t *end, uint8_t *out)
{
    size_t n = 0;
    while (p < end) {
        const uint8_t *ff = memchr(p, 0xFF, (size_t)(end - p));
        const size_t run = (size_t)((ff ? ff : end) - p);
        memcpy(out + n, p, run);
        n += run;
        p += run;
        if (ff) {
            out[n++] = 0xFF;
            p += (p + 1 < end && p[1] == 0x00) ? 2 : 1;
        }
    }
    memset(out + n, 0, BS_PAD);
    return n;
}

/* Growable output with JPEG byte stuffing. */
struct bs_writer {
    uint8_t *buf;
    size_t   len, cap;
    uint64_t acc;
    int      bits;
    int      oom;
};

static void bs_reserve(struct bs_writer *w, size_t more)
{
    if (w->oom || w->len + more <= w->cap)
        return;
    size_t ncap = w->cap ? w->cap : 65536;
    while (ncap < w->len + more)
        ncap *= 2;
    uint8_t *nb = realloc(w->buf, ncap);
    if (!nb) {
        w->oom = 1;
        return;
    }
    w->buf = nb;
    w->cap = ncap;
}

static void bs_put_bytes(struct bs_writer *w, const uint8_t *p, size_t n)
{
    bs_reserve(w, n);
    if (w->oom)
        return;
    memcpy(w->buf + w->len, p, n);
    w->len += n;
}

/* The caller reserves room first (bs_redo_interval reserves enough for a
 * whole interval), so this never checks the buffer size. */
static inline void bs_putbits(struct bs_writer *w, uint32_t v, int n)
{
    w->acc = (w->acc << n) | ((uint64_t)v & ((1ull << n) - 1));
    w->bits += n;
    while (w->bits >= 8) {
        const uint8_t b = (uint8_t)(w->acc >> (w->bits - 8));
        w->bits -= 8;
        w->buf[w->len++] = b;
        if (b == 0xFF)
            w->buf[w->len++] = 0x00;
    }
}

/* End an interval: pad the last byte with 1 bits, as JPEG requires. */
static void bs_flush(struct bs_writer *w)
{
    if (w->bits > 0)
        bs_putbits(w, 0x7F, 8 - w->bits);
    w->acc = 0;
    w->bits = 0;
}

static inline int bs_nbits(int v)
{
    const unsigned a = (unsigned)(v < 0 ? -v : v);
    return a ? 32 - __builtin_clz(a) : 0;
}

/* Encode a DC value as a difference from the predictor. */
static inline int bs_encode_dc(struct bs_writer *w, const struct bs_huff *dc,
                               int *pred, int value)
{
    const int diff = value - *pred;
    *pred = value;
    const int n = bs_nbits(diff);
    if (n > 11 || !dc->size[n])
        return -1;
    bs_putbits(w, dc->code[n], dc->size[n]);
    if (n)
        bs_putbits(w, (uint32_t)(diff < 0 ? diff - 1 : diff), n);
    return 0;
}

/* Bit k of the result is set where zz[k] is not zero. */
static inline uint64_t bs_nonzero_mask(const int16_t zz[64])
{
    uint64_t nz = 0;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    /* Eight coefficients at a time: compare them all to zero, narrow each
     * answer to one byte (0xFF or 0), and read the eight bytes as one
     * number whose lowest byte is the first coefficient. Keeping bit i of
     * byte i and multiplying by 0x0101010101010101 adds the eight bytes
     * up in the top byte, which then has bit i set for coefficient i. */
    typedef int16_t v8hi __attribute__((vector_size(16)));
    typedef int8_t  v8qi __attribute__((vector_size(8)));
    const v8hi zero = { 0, 0, 0, 0, 0, 0, 0, 0 };
    for (int g = 0; g < 8; g++) {
        v8hi v;
        memcpy(&v, zz + g * 8, sizeof v);
        const v8qi ne = __builtin_convertvector(v != zero, v8qi);
        uint64_t x;
        memcpy(&x, &ne, sizeof x);
        nz |= (((x & 0x8040201008040201ull) * 0x0101010101010101ull) >> 56)
              << (g * 8);
    }
#else
    for (int k = 0; k < 64; k++)
        nz |= (uint64_t)(zz[k] != 0) << k;
#endif
    return nz;
}

/* Encode one natural-order block. Returns 0, or -1 if a symbol has no
 * code in the frame's tables. A bitmask of the nonzero coefficients lets
 * the loop jump from one nonzero coefficient to the next. */
static int bs_encode_block(struct bs_writer *w, const struct bs_huff *dc,
                           const struct bs_huff *ac, int *pred,
                           const JCOEF *blk)
{
    if (bs_encode_dc(w, dc, pred, blk[0]) != 0)
        return -1;
    int16_t zz[64];
    for (int k = 0; k < 64; k++)
        zz[k] = blk[kZigzag[k]];
    uint64_t nz = bs_nonzero_mask(zz) & ~(uint64_t)1;   /* the AC terms */
    int last = 0;
    while (nz) {
        const int k = __builtin_ctzll(nz);
        nz &= nz - 1;
        int run = k - last - 1;
        while (run > 15) {
            if (!ac->size[0xF0])
                return -1;
            bs_putbits(w, ac->code[0xF0], ac->size[0xF0]);       /* ZRL */
            run -= 16;
        }
        const int v = zz[k], n = bs_nbits(v);
        const int sym = (run << 4) | n;
        if (n > 10 || !ac->size[sym])
            return -1;
        bs_putbits(w, ac->code[sym], ac->size[sym]);
        bs_putbits(w, (uint32_t)(v < 0 ? v - 1 : v), n);
        last = k;
    }
    if (last != 63) {
        if (!ac->size[0x00])
            return -1;
        bs_putbits(w, ac->code[0x00], ac->size[0x00]);           /* EOB */
    }
    return 0;
}

/* Copy bits [from, to) of the reader's buffer to the writer. */
static void bs_copy_bits(struct bs_writer *w, const struct bs_rd *src,
                         size_t from, size_t to)
{
    struct bs_rd r = { src->b, from };
    while (r.pos < to) {
        const int n = to - r.pos > 32 ? 32 : (int)(to - r.pos);
        bs_putbits(w, (uint32_t)(bs_peek(&r) >> (64 - n)), n);
        r.pos += (size_t)n;
    }
}

/*
 * Rewrite one restart interval [mcu0, mcu1) that holds widgets. Blocks a
 * widget changes are decoded in full, spliced and re-encoded. Every other
 * block keeps its AC bits as they are: only its DC value is re-encoded
 * (the DC predictor may have changed with an earlier block) and the AC
 * bits are copied across. `unstuffed` holds the interval's data from
 * bs_unstuff.
 */
static int bs_redo_interval(const struct bs_frame *f, const uint8_t *unstuffed,
                            size_t nbytes, int mcu0, int mcu1,
                            const struct sp_mcu **next,
                            const struct sp_mcu *plan_end,
                            const struct aan_tables *t[3],
                            struct bs_writer *w)
{
    struct bs_rd r = { unstuffed, 0 };
    int dpred[3] = { 0, 0, 0 }, epred[3] = { 0, 0, 0 };
    /* Worst case per block: 16 + 11 bits of DC and 63 * (16 + 10) bits of
     * AC, doubled for byte stuffing; reserve all of that up front. */
    bs_reserve(w, (size_t)(mcu1 - mcu0) * 6 * 420 + 16);
    if (w->oom)
        return -1;
    for (int mcu = mcu0; mcu < mcu1; mcu++) {
        const struct sp_mcu *m = *next;
        if (m >= plan_end || m->mr * BS_MCU_COLS + m->mc != mcu)
            m = NULL;
        else
            *next = m + 1;

        JCOEF b[6][64];
        int dcval[6];
        size_t ac_from[6], ac_to[6];
        int changed[6];
        for (int k = 0; k < 6; k++) {
            const int c = k < 4 ? 0 : k - 3;
            const struct bs_huff *hdc = &f->hdc[f->dc[c]];
            const struct bs_huff *hac = &f->hac[f->ac[c]];
            changed[k] = m && (k >= 4 || m->y[k >> 1][k & 1].kind != SP_UNTOUCHED);
            if (changed[k]) {
                if (bs_decode_block(&r, hdc, hac, &dpred[c], b[k]) != 0)
                    return -1;
            } else {
                if (bs_decode_dc(&r, hdc, &dpred[c]) != 0)
                    return -1;
                dcval[k] = dpred[c];
                ac_from[k] = r.pos;
                if (bs_skip_ac(&r, hac) != 0)
                    return -1;
                ac_to[k] = r.pos;
            }
            if (r.pos > nbytes * 8)
                return -1;                  /* ran past the data: corrupt */
        }
        if (m) {
            JCOEF *y[2][2] = { { b[0], b[1] }, { b[2], b[3] } };
            splice_mcu_blocks(m, y, b[4], b[5], t[0], t[1], t[2]);
        }
        for (int k = 0; k < 6; k++) {
            const int c = k < 4 ? 0 : k - 3;
            const struct bs_huff *hdc = &f->hdc[f->dc[c]];
            if (changed[k]) {
                if (bs_encode_block(w, hdc, &f->hac[f->ac[c]], &epred[c],
                                    b[k]) != 0)
                    return -1;
            } else {
                if (bs_encode_dc(w, hdc, &epred[c], dcval[k]) != 0)
                    return -1;
                bs_copy_bits(w, &r, ac_from[k], ac_to[k]);
            }
        }
    }
    bs_flush(w);
    return w->oom ? -1 : 0;
}

/* The restart interval from the frame's DRI marker, or 0 if there is
 * none. Only walks the marker headers, so the lookup is cheap. */
static unsigned bs_restart_interval(const uint8_t *j, size_t n)
{
    size_t i = 2;
    while (i + 4 <= n && j[i] == 0xFF) {
        const uint8_t m = j[i + 1];
        if (m == 0xDA)
            return 0;                         /* scan starts: no DRI */
        if (m == 0xDD && i + 6 <= n)
            return bs_u16(j + i + 4);
        i += 2 + bs_u16(j + i + 2);
    }
    return 0;
}

/* What the bitstream splice works out from a frame's headers, and its
 * scratch memory. The frames of a clip nearly always have the same
 * headers byte for byte, so the tables are kept from frame to frame. */
struct bs_tables {
    struct bs_frame   f;
    struct aan_tables t[3];      /* Y, Cb, Cr                            */
    uint8_t  headers[2048];      /* the headers f and t were made from   */
    size_t   headers_len;        /* 0: none                              */
    uint8_t *unstuffed;          /* one interval at a time               */
    size_t   unstuffed_cap;
};

static void bs_tables_free(struct bs_tables *bt)
{
    free(bt->unstuffed);
    bt->unstuffed = NULL;
}

/* Get the tables ready for a frame. Returns 0, or -1 if the frame isn't
 * the layout the bitstream splice handles (or on OOM). */
static int bs_tables_load(struct bs_tables *bt, const uint8_t *jpeg,
                          size_t len)
{
    if (bt->unstuffed_cap < len + BS_PAD) {
        free(bt->unstuffed);
        bt->unstuffed_cap = 0;
        bt->unstuffed = malloc(len + BS_PAD);
        if (!bt->unstuffed)
            return -1;
        bt->unstuffed_cap = len + BS_PAD;
    }
    if (bt->headers_len && bt->headers_len < len &&
        memcmp(bt->headers, jpeg, bt->headers_len) == 0)
        return 0;
    bt->headers_len = 0;
    if (bs_parse(jpeg, len, &bt->f) != 0)
        return -1;
    for (int c = 0; c < 3; c++)
        aan_tables_init(&bt->t[c], bt->f.q[bt->f.qtab[c]]);
    if (bt->f.scan_start <= sizeof bt->headers) {
        memcpy(bt->headers, jpeg, bt->f.scan_start);
        bt->headers_len = bt->f.scan_start;
    }
    return 0;
}

/* Find where each restart interval of a frame starts. at[k] is the first
 * byte of interval k, and at[nint] is the end of the EOI marker, so
 * interval k with the marker after it is [at[k], at[k + 1]). Returns 0,
 * or -1 if the markers aren't the expected ones. */
static int bs_find_intervals(const struct bs_frame *f, const uint8_t *jpeg,
                             size_t len, int nint, uint32_t *at)
{
    size_t e = f->scan_start;
    for (int k = 0; k < nint; k++) {
        at[k] = (uint32_t)e;
        /* This interval's data runs to the next marker (RSTn, or EOI). */
        for (;;) {
            const uint8_t *ff = memchr(jpeg + e, 0xFF, len - e);
            if (!ff || (size_t)(ff - jpeg) + 1 >= len)
                return -1;
            e = (size_t)(ff - jpeg);
            if (jpeg[e + 1] != 0x00)
                break;                                   /* a marker */
            e += 2;
        }
        if (jpeg[e + 1] != (k == nint - 1 ? 0xD9 : 0xD0 + (k & 7)))
            return -1;
        e += 2;
    }
    at[nint] = (uint32_t)e;
    return 0;
}

/* The restart intervals of a frame with a marker every
 * TRVM_JPEG_RESTART_MCUS MCUs. Only such a frame is kept. */
#define KEPT_INTS ((BS_MCUS + TRVM_JPEG_RESTART_MCUS - 1) / \
                   TRVM_JPEG_RESTART_MCUS)

/* A spliced frame that is kept until the clip shows it again. */
struct kept_frame {
    const uint8_t *src;          /* the frame without widgets            */
    size_t   src_len;
    uint64_t stamp;              /* the plan's newest stamp back then    */
    uint8_t *jpeg;               /* the frame with widgets               */
    size_t   len, cap;
    uint32_t src_at[KEPT_INTS + 1];   /* see bs_find_intervals           */
    uint32_t jpeg_at[KEPT_INTS + 1];
};

/*
 * The bitstream splice, into `w` (whose old contents are dropped and
 * whose memory is reused). With `kept`, an earlier splice of the same
 * frame, every interval whose overlay hasn't changed since is copied from
 * there. With `src_at` and `out_at` (room for BS_MCUS + 1 each), the
 * intervals' places in the frame and in the result are written there.
 *
 * Returns the number of intervals, or -1 if the frame doesn't have the
 * expected layout and restart markers.
 */
static int bs_splice(struct bs_tables *bt, const uint8_t *jpeg,
                     size_t jpeg_len, const struct trvm_splice_plan *plan,
                     const struct kept_frame *kept, uint32_t *src_at,
                     uint32_t *out_at, struct bs_writer *w)
{
    w->len = 0;
    w->acc = 0;
    w->bits = 0;
    w->oom = 0;
    if (bs_tables_load(bt, jpeg, jpeg_len) != 0)
        return -1;
    const struct bs_frame *f = &bt->f;
    const int restart = (int)f->restart;
    const int nint = (BS_MCUS + restart - 1) / restart;
    if (kept)
        memcpy(src_at, kept->src_at, sizeof kept->src_at);
    else if (bs_find_intervals(f, jpeg, jpeg_len, nint, src_at) != 0)
        return -1;
    const struct aan_tables *t[3] = { &bt->t[0], &bt->t[1], &bt->t[2] };

    bs_reserve(w, jpeg_len + jpeg_len / 4);
    bs_put_bytes(w, jpeg, f->scan_start);

    const struct sp_mcu *next = plan ? plan->mcus : NULL;
    const struct sp_mcu *plan_end = plan ? plan->mcus + plan->n : NULL;
    for (int k = 0; k < nint; k++) {
        const int mcu0 = k * restart;
        const int mcu1 = mcu0 + restart < BS_MCUS ? mcu0 + restart : BS_MCUS;
        out_at[k] = (uint32_t)w->len;

        int current = kept != NULL;
        for (int i = mcu0; i < mcu1 && current; i++)
            current = plan->changed_at[i] <= kept->stamp;
        if (current) {
            bs_put_bytes(w, kept->jpeg + kept->jpeg_at[k],
                         kept->jpeg_at[k + 1] - kept->jpeg_at[k]);
            while (next < plan_end &&
                   next->mr * BS_MCU_COLS + next->mc < mcu1)
                next++;
            continue;
        }

        const uint8_t *from = jpeg + src_at[k], *end = jpeg + src_at[k + 1];
        if (next < plan_end && next->mr * BS_MCU_COLS + next->mc < mcu1) {
            const size_t nb = bs_unstuff(from, end - 2, bt->unstuffed);
            if (bs_redo_interval(f, bt->unstuffed, nb, mcu0, mcu1,
                                 &next, plan_end, t, w) != 0)
                return -1;
            from = end - 2;                      /* the marker is left */
        }
        bs_put_bytes(w, from, (size_t)(end - from));
    }
    out_at[nint] = (uint32_t)w->len;
    return w->oom ? -1 : nint;
}

/* The bitstream splice of a single frame. Returns 0 with *out / *out_len,
 * or -1 if the caller should use the coefficient path. */
static int splice_bitstream(const uint8_t *jpeg, size_t jpeg_len,
                            const struct trvm_splice_plan *plan,
                            uint8_t **out, size_t *out_len)
{
    /* Setting up for one frame and rewriting an interval costs more than
     * libjpeg spends on the same MCUs, so here the bitstream path only
     * wins when widgets leave most intervals alone. Past 60% touched, the
     * coefficient path is faster (measured on the packaged themes); both
     * give identical pixels. Decide before any real work. */
    const unsigned restart = bs_restart_interval(jpeg, jpeg_len);
    if (restart == 0)
        return -1;
    const int nint = (BS_MCUS + (int)restart - 1) / (int)restart;
    int touched_n = 0, last_int = -1;
    for (size_t k = 0; plan && k < plan->n; k++) {
        const int iv = (plan->mcus[k].mr * BS_MCU_COLS + plan->mcus[k].mc) /
                       (int)restart;
        touched_n += iv != last_int;
        last_int = iv;
    }
    if (touched_n * 10 > nint * 6)
        return -1;

    struct bs_tables *bt = calloc(1, sizeof *bt);
    if (!bt)
        return -1;
    struct bs_writer w = { 0 };
    uint32_t src_at[BS_MCUS + 1], out_at[BS_MCUS + 1];
    const int rc = bs_splice(bt, jpeg, jpeg_len, plan, NULL, src_at, out_at,
                             &w);
    bs_tables_free(bt);
    free(bt);
    if (rc < 0) {
        free(w.buf);
        return -1;
    }
    *out = w.buf;
    *out_len = w.len;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Splicing a clip that loops                                          */
/* ------------------------------------------------------------------ */

/*
 * A clip shows the same frames over and over, and between two showings of
 * a frame most of the overlay stays as it was: the labels, the panels,
 * the clock's digits but one. So the splicer keeps every frame it has
 * spliced. When the clip comes around to that frame again, only the
 * restart intervals whose overlay changed since are made again, from the
 * original frame, and the others are copied from the kept one.
 *
 * Nothing is ever spliced onto a spliced frame, so the picture is the
 * same as from trvm_jpeg_splice however long the clip has been running.
 */
struct trvm_splicer {
    struct bs_tables bt;
    struct bs_writer w;
    struct kept_frame **kept;    /* [n_frames], NULL where none is kept   */
    size_t n_frames;
    size_t kept_bytes, max_bytes;
};

int trvm_splicer_open(struct trvm_splicer **out, size_t n_frames,
                      size_t max_bytes)
{
    struct trvm_splicer *s = calloc(1, sizeof *s);
    *out = NULL;
    if (!s)
        return -1;
    s->kept = calloc(n_frames ? n_frames : 1, sizeof *s->kept);
    if (!s->kept) {
        free(s);
        return -1;
    }
    s->n_frames = n_frames;
    s->max_bytes = max_bytes;
    *out = s;
    return 0;
}

static void kept_drop(struct trvm_splicer *s, size_t index)
{
    struct kept_frame *k = s->kept[index];
    if (!k)
        return;
    s->kept_bytes -= sizeof *k + k->cap;
    free(k->jpeg);
    free(k);
    s->kept[index] = NULL;
}

void trvm_splicer_close(struct trvm_splicer *s)
{
    if (!s)
        return;
    for (size_t i = 0; i < s->n_frames; i++)
        kept_drop(s, i);
    free(s->kept);
    free(s->w.buf);
    bs_tables_free(&s->bt);
    free(s);
}

size_t trvm_splicer_kept_bytes(const struct trvm_splicer *s)
{
    return s->kept_bytes;
}

/* Keep the frame just spliced (in s->w), if there is room for it. */
static void kept_store(struct trvm_splicer *s, size_t index,
                       const uint8_t *src, size_t src_len, uint64_t stamp,
                       const uint32_t *src_at, const uint32_t *jpeg_at)
{
    struct kept_frame *k = s->kept[index];
    if (!k || k->cap < s->w.len) {
        /* A little slack, so a frame that grows by a few bytes (one more
         * digit) doesn't need new memory. */
        const size_t cap = s->w.len + s->w.len / 16;
        kept_drop(s, index);
        if (s->kept_bytes + sizeof *k + cap > s->max_bytes)
            return;
        k = malloc(sizeof *k);
        uint8_t *buf = malloc(cap);
        if (!k || !buf) {
            free(k);
            free(buf);
            return;
        }
        k->jpeg = buf;
        k->cap = cap;
        s->kept[index] = k;
        s->kept_bytes += sizeof *k + cap;
    }
    k->src = src;
    k->src_len = src_len;
    k->stamp = stamp;
    memcpy(k->jpeg, s->w.buf, s->w.len);
    k->len = s->w.len;
    memcpy(k->src_at, src_at, sizeof k->src_at);
    memcpy(k->jpeg_at, jpeg_at, sizeof k->jpeg_at);
}

int trvm_splicer_frame(struct trvm_splicer *s, size_t index,
                       const uint8_t *jpeg, size_t jpeg_len,
                       const struct trvm_splice_plan *plan,
                       const uint8_t **out, size_t *out_len)
{
    *out = NULL;
    *out_len = 0;
    if (!plan || index >= s->n_frames)
        return -1;
    struct kept_frame *k = s->kept[index];
    if (k && (k->src != jpeg || k->src_len != jpeg_len)) {
        kept_drop(s, index);
        k = NULL;
    }
    if (k && plan->newest <= k->stamp) {
        *out = k->jpeg;
        *out_len = k->len;
        return 0;
    }
    uint32_t src_at[BS_MCUS + 1], out_at[BS_MCUS + 1];
    const int nint = bs_splice(&s->bt, jpeg, jpeg_len, plan, k, src_at,
                               out_at, &s->w);
    if (nint < 0) {
        kept_drop(s, index);
        return -1;
    }
    if (nint == KEPT_INTS)
        kept_store(s, index, jpeg, jpeg_len, plan->newest, src_at, out_at);
    *out = s->w.buf;
    *out_len = s->w.len;
    return 0;
}

int trvm_jpeg_splice(const uint8_t *jpeg, size_t jpeg_len,
                     const struct trvm_splice_plan *plan,
                     uint8_t **out, size_t *out_len)
{
    struct jpeg_error_mgr jerr_d, jerr_c;
    struct jpeg_decompress_struct d;
    struct jpeg_compress_struct c;
    jmp_buf err_jmp;

    *out = NULL;
    *out_len = 0;

    /* Frames with restart markers (the video cache) take the fast path. */
    if (splice_bitstream(jpeg, jpeg_len, plan, out, out_len) == 0)
        return 0;

    struct mem_out *mo = calloc(1, sizeof *mo);   /* see encode_impl */
    if (mo == NULL)
        return -1;

    init_error_mgr(&jerr_d);
    d.err = &jerr_d;
    d.client_data = &err_jmp;
    jpeg_create_decompress(&d);
    init_error_mgr(&jerr_c);
    c.err = &jerr_c;
    c.client_data = &err_jmp;
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &mo->buf, &mo->len);

    if (setjmp(err_jmp) != 0) {
        jpeg_destroy_compress(&c);
        jpeg_destroy_decompress(&d);
        free(mo->buf);
        free(mo);
        return -1;
    }

    jpeg_mem_src(&d, jpeg, (unsigned long)jpeg_len);
    jpeg_read_header(&d, TRUE);
    if (!splice_layout_ok(&d)) {
        jpeg_destroy_compress(&c);
        jpeg_destroy_decompress(&d);
        free(mo->buf);
        free(mo);
        return -1;
    }
    jvirt_barray_ptr *coefs = jpeg_read_coefficients(&d);

    /* The plan is in the frame's color space but not its quantization;
     * the tables come from the frame (normally the same for every frame,
     * but a frame stepped down in quality for size has its own). */
    struct aan_tables ty, tcb, tcr;
    aan_tables_init(&ty, d.comp_info[0].quant_table->quantval);
    aan_tables_init(&tcb, d.comp_info[1].quant_table->quantval);
    aan_tables_init(&tcr, d.comp_info[2].quant_table->quantval);

    int cur_mr = -1;
    JBLOCKARRAY yrows = NULL, cbrow = NULL, crrow = NULL;
    for (size_t k = 0; plan && k < plan->n; k++) {
        const struct sp_mcu *m = &plan->mcus[k];
        if (m->mr != cur_mr) {
            /* The arrays were requested with v_samp_factor rows of access
             * (2 luma, 1 chroma): exactly one MCU row at a time. */
            yrows = (*d.mem->access_virt_barray)(
                (j_common_ptr)&d, coefs[0], (JDIMENSION)(2 * m->mr), 2, TRUE);
            cbrow = (*d.mem->access_virt_barray)(
                (j_common_ptr)&d, coefs[1], (JDIMENSION)m->mr, 1, TRUE);
            crrow = (*d.mem->access_virt_barray)(
                (j_common_ptr)&d, coefs[2], (JDIMENSION)m->mr, 1, TRUE);
            cur_mr = m->mr;
        }
        splice_mcu(m, yrows, &cbrow[0][m->mc], &crrow[0][m->mc],
                   &ty, &tcb, &tcr);
    }

    jpeg_copy_critical_parameters(&d, &c);
    jpeg_write_coefficients(&c, coefs);
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    jpeg_finish_decompress(&d);
    jpeg_destroy_decompress(&d);

    *out = mo->buf;
    *out_len = (size_t)mo->len;
    free(mo);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Still pictures: encode only what changed                            */
/* ------------------------------------------------------------------ */

/*
 * A still theme sends a picture twice a second, and from one picture to
 * the next very little changes: a digit of the clock, the end of a bar.
 * On the packaged themes that is 1 to 2 percent of the picture. Encoding
 * the whole picture each time spends nearly all of its work on pixels
 * that came out the same.
 *
 * So the encoder keeps the last JPEG and a 64-bit hash of every MCU of
 * the picture that JPEG holds. For a new picture the encoder hashes the
 * MCUs again (those the caller says may have changed). Where no hash changed, the last JPEG is still right. Where
 * a few changed, those MCUs are transformed from their new pixels and
 * written into the last JPEG by the bitstream splice above, which
 * rewrites only the restart intervals they sit in. Where much changed
 * (the first picture, a different theme) the whole picture is encoded.
 *
 * A patched MCU is made from the new pixels alone, with the JPEG's own
 * quantization tables, so the picture is as good as a full encode however
 * long the patching goes on: nothing is decoded and encoded again.
 *
 * Two MCUs with different pixels get the same hash once in 2^64 tries.
 * The MCU would then stay stale until its pixels change again.
 */

/* Past this many changed MCUs the whole picture is encoded instead. A
 * tick of a packaged theme changes 15 to 40 MCUs of 1620. The limit also
 * bounds the scratch memory for the changed MCUs, about 3 KB each. */
#define STILL_MAX_PATCH_MCUS 128

struct trvm_still {
    uint8_t *jpeg;             /* the last picture, encoded            */
    size_t   len, jpeg_cap;
    int      valid;            /* jpeg and hash describe one picture   */
    uint64_t hash[BS_MCUS];    /* per MCU of that picture, raster order */
    struct trvm_splice_plan plan;  /* scratch: the changed MCUs        */
    size_t   cap;              /* entries allocated in plan.mcus       */
    struct bs_tables bt;       /* the bitstream splice's tables        */
    struct bs_writer w;        /* and its output, reused every time    */
};

int trvm_still_open(struct trvm_still **out)
{
    *out = calloc(1, sizeof **out);
    return *out ? 0 : -1;
}

void trvm_still_close(struct trvm_still *s)
{
    if (!s)
        return;
    free(s->jpeg);
    free(s->plan.mcus);
    free(s->w.buf);
    bs_tables_free(&s->bt);
    free(s);
}

/*
 * Hash one MCU of the wire picture, read from the upright portrait.
 * Wire (row y, col x) is portrait (row 853 - x, col y), so 16 portrait
 * pixels in a row (48 bytes) are the MCU's share of one wire column. The
 * hash takes in the MCU's 16 portrait rows in turn (6 for the last,
 * narrower wire column), eight bytes at a time.
 */
static uint64_t still_hash_mcu(const uint8_t *portrait, int mr, int mc)
{
    const uint64_t mult = 0x9E3779B97F4A7C15ull;
    const size_t stride = (size_t)TRVM_PORTRAIT_W * 3;
    const int bottom = TRVM_PORTRAIT_H - 1 - 16 * mc;
    const int top = bottom > 15 ? bottom - 15 : 0;
    uint64_t h = mult;
    for (int py = top; py <= bottom; py++) {
        const uint8_t *row = portrait + (size_t)py * stride + (size_t)mr * 48;
        for (int k = 0; k < 48; k += 8) {
            uint64_t w;
            memcpy(&w, row + k, sizeof w);
            h = (h ^ w) * mult;
            h ^= h >> 29;
        }
    }
    return h;
}

/*
 * Digest one MCU of the picture for the splice: every block opaque, made
 * from the portrait's pixels. Past the right edge of the wire picture
 * (the last MCU column holds 6 real pixels of 16) the last real pixel is
 * repeated, as libjpeg does when it encodes the whole picture. The luma
 * blocks that lie wholly past the edge are left as the JPEG has them.
 */
static void still_plan_mcu(struct sp_mcu *m, const uint8_t *portrait)
{
    float yv[16][16], cb[16][16], cr[16][16];
    for (int ly = 0; ly < 16; ly++)
        for (int lx = 0; lx < 16; lx++) {
            const int wy = 16 * m->mr + ly;
            int wx = 16 * m->mc + lx;
            if (wx > TRVM_WIRE_W - 1)
                wx = TRVM_WIRE_W - 1;
            const uint8_t *p = portrait +
                ((size_t)(TRVM_PORTRAIT_H - 1 - wx) * TRVM_PORTRAIT_W + wy) * 3;
            const float R = p[0], G = p[1], B = p[2];
            yv[ly][lx] = 0.299f * R + 0.587f * G + 0.114f * B - 128.0f;
            cb[ly][lx] = -0.168736f * R - 0.331264f * G + 0.5f * B;
            cr[ly][lx] = 0.5f * R - 0.418688f * G - 0.081312f * B;
        }

    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            struct sp_block *blk = &m->y[i][j];
            if (2 * m->mc + j >= TRVM_WIRE_BLK_COLS) {
                blk->kind = SP_UNTOUCHED;
                continue;
            }
            for (int r = 0; r < 8; r++)
                for (int c = 0; c < 8; c++)
                    blk->p.f[r * 8 + c] = yv[8 * i + r][8 * j + c];
            blk->kind = SP_OPAQUE;
            block_fdct_raw(&blk->p);
        }

    for (int cy = 0; cy < 8; cy++)
        for (int cx = 0; cx < 8; cx++) {
            m->cb.f[cy * 8 + cx] = 0.25f *
                (cb[2 * cy][2 * cx] + cb[2 * cy][2 * cx + 1] +
                 cb[2 * cy + 1][2 * cx] + cb[2 * cy + 1][2 * cx + 1]);
            m->cr.f[cy * 8 + cx] = 0.25f *
                (cr[2 * cy][2 * cx] + cr[2 * cy][2 * cx + 1] +
                 cr[2 * cy + 1][2 * cx] + cr[2 * cy + 1][2 * cx + 1]);
        }
    m->ckind = SP_OPAQUE;
    block_fdct_raw(&m->cb);
    block_fdct_raw(&m->cr);
}

/* Write the MCUs whose hash changed into the last JPEG. Returns 0 with
 * the JPEG replaced, or -1 with the JPEG as it was (the caller then
 * encodes the whole picture). */
static int still_patch(struct trvm_still *s, const uint8_t *portrait,
                       const uint64_t *hash, size_t n_changed)
{
    if (n_changed > s->cap) {
        struct sp_mcu *m = realloc(s->plan.mcus, n_changed * sizeof *m);
        if (!m)
            return -1;
        s->plan.mcus = m;
        s->cap = n_changed;
    }
    size_t k = 0;
    for (int i = 0; i < BS_MCUS; i++) {
        if (hash[i] == s->hash[i])
            continue;
        struct sp_mcu *m = &s->plan.mcus[k++];
        m->mr = i / BS_MCU_COLS;
        m->mc = i % BS_MCU_COLS;
        still_plan_mcu(m, portrait);
    }
    s->plan.n = k;

    uint32_t src_at[BS_MCUS + 1], out_at[BS_MCUS + 1];
    if (bs_splice(&s->bt, s->jpeg, s->len, &s->plan, NULL, src_at, out_at,
                  &s->w) < 0 ||
        s->w.len > (size_t)TRVM_JPEG_PAYLOAD_CAP)
        return -1;
    /* The new JPEG takes the old one's place, and the old one's memory is
     * the output of the next patch. */
    uint8_t *old = s->jpeg;
    s->jpeg = s->w.buf;
    s->len = s->w.len;
    s->w.buf = old;
    s->w.len = 0;
    const size_t cap = s->jpeg_cap;
    s->jpeg_cap = s->w.cap;
    s->w.cap = cap;
    return 0;
}

int trvm_still_encode(struct trvm_still *s, const uint8_t *portrait,
                      const uint8_t *dirty,
                      const uint8_t **jpeg, size_t *jpeg_len)
{
    uint64_t hash[BS_MCUS];
    for (int i = 0; i < BS_MCUS; i++)
        hash[i] = (s->valid && dirty && !dirty[i])
            ? s->hash[i]
            : still_hash_mcu(portrait, i / BS_MCU_COLS, i % BS_MCU_COLS);

    size_t n_changed = 0;
    for (int i = 0; s->valid && i < BS_MCUS; i++)
        n_changed += hash[i] != s->hash[i];

    if (!s->valid || n_changed > STILL_MAX_PATCH_MCUS ||
        (n_changed > 0 && still_patch(s, portrait, hash, n_changed) != 0)) {
        /* The whole picture, with the restart markers the patching
         * needs (the layout of a cached video frame). */
        uint8_t *buf = NULL;
        size_t len = 0;
        if (trvm_jpeg_encode_video_frame(portrait, &buf, &len) != 0) {
            s->valid = 0;
            return -1;
        }
        free(s->jpeg);
        s->jpeg = buf;
        s->len = s->jpeg_cap = len;
        s->valid = 1;
    }
    memcpy(s->hash, hash, sizeof hash);
    *jpeg = s->jpeg;
    *jpeg_len = s->len;
    return 0;
}
