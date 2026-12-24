/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * font.c: FreeType text rendering (see font.h).
 *
 * Design notes:
 *   - The face is rasterized on demand, per draw call. A frame has at
 *     most a few dozen short strings; re-rasterizing them twice a second is
 *     single-digit milliseconds and keeps the module free of glyph
 *     cache lifetime logic. If that ever stops being true, add a small
 *     (codepoint, size) -> bitmap cache here.
 *   - Text is UTF-8: field output is ASCII, literal text= values may be
 *     anything. We decode codepoints by hand (no locale dependency) and
 *     hand them to FT_Load_Char.
 *   - Anti-aliasing: each glyph is an 8-bit grayscale bitmap in
 *     FreeType's native pen coordinates. The baseline runs at buffer row
 *     y; the bitmap's top row lands at y - bitmap_top (above the
 *     baseline), its left at x + bitmap_left. We alpha-blend the glyph
 *     onto the RGB buffer: out = dst*(1-a/255) + fg*(a/255)
 * ------------------------------------------------------------------ */
#include "font.h"
#include "errors.h"    /* TRVM_ERR_FONT_MISSING */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <unistd.h>

#include <stdint.h>
#include <string.h>

#include <freetype/freetype.h>
#include <fontconfig/fontconfig.h>

struct trvm_font {
    FT_Library library;   /* owns the face */
    FT_Face    face;
    int       px;         /* last size set on the face (0 = none) */
};

/* Used when fontconfig can't answer (no configuration at all). */
static const char *kDefaultFont =
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf";
static const char *kDefaultName = "DejaVu Sans Mono";

const char *trvm_font_default_path(void)
{
    return kDefaultFont;
}

static int fc_ready(void)
{
    static int state;               /* 0 untried, 1 ok, -1 failed */
    if (state == 0)
        state = FcInit() ? 1 : -1;
    return state == 1;
}

static int copy_path(const char *src, char *out, size_t n)
{
    size_t len = strlen(src);
    if (len >= n)
        return TRVM_ERR_FONT_MISSING;
    memcpy(out, src, len + 1);
    return 0;
}

/* An installed font file whose name (after the last '/') is `base`. */
static int fc_find_by_file_name(const char *base, char *out, size_t n)
{
    if (!fc_ready())
        return TRVM_ERR_FONT_MISSING;
    FcPattern *pat = FcPatternCreate();
    FcObjectSet *os = FcObjectSetBuild(FC_FILE, (char *)0);
    FcFontSet *fs = (pat && os) ? FcFontList(NULL, pat, os) : NULL;
    int rc = TRVM_ERR_FONT_MISSING;
    for (int i = 0; fs && i < fs->nfont && rc != 0; i++) {
        FcChar8 *file;
        if (FcPatternGetString(fs->fonts[i], FC_FILE, 0, &file) != FcResultMatch)
            continue;
        const char *slash = strrchr((const char *)file, '/');
        const char *name = slash ? slash + 1 : (const char *)file;
        if (strcmp(name, base) == 0)
            rc = copy_path((const char *)file, out, n);
    }
    if (fs) FcFontSetDestroy(fs);
    if (os) FcObjectSetDestroy(os);
    if (pat) FcPatternDestroy(pat);
    return rc;
}

/* Generic family names, which fontconfig maps to whatever is installed. */
static int is_generic_family(const char *f)
{
    static const char *k[] = { "monospace", "mono", "sans-serif", "sans",
                               "serif", "system-ui", "emoji" };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        if (strcasecmp(f, k[i]) == 0)
            return 1;
    return 0;
}

/* A fontconfig name ("DejaVu Sans:bold") -> the best installed file, and
 * the face inside that file. Without the face, "Family:bold" would open
 * the first face of a collection or the regular style of a variable font
 * whatever fontconfig matched. */
static int fc_find_by_name(const char *name, char *out, size_t n, int *index)
{
    if (!fc_ready())
        return TRVM_ERR_FONT_MISSING;
    FcPattern *pat = FcNameParse((const FcChar8 *)name);
    if (!pat)
        return TRVM_ERR_FONT_MISSING;
    FcChar8 *want = NULL;
    FcPatternGetString(pat, FC_FAMILY, 0, &want);
    char want_family[128] = "";
    if (want)
        snprintf(want_family, sizeof want_family, "%s", (const char *)want);

    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res;
    FcPattern *match = FcFontMatch(NULL, pat, &res);
    FcPatternDestroy(pat);
    if (!match)
        return TRVM_ERR_FONT_MISSING;

    int rc = TRVM_ERR_FONT_MISSING;
    FcChar8 *file;
    if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch)
        rc = copy_path((const char *)file, out, n);
    int idx = 0;
    if (rc == 0 && FcPatternGetInteger(match, FC_INDEX, 0, &idx) ==
                   FcResultMatch && idx > 0)
        *index = idx;

    /* Say so when the family asked for isn't what was found: usually a
     * font that isn't installed, or "Family Bold" for "Family:bold". */
    if (rc == 0 && want_family[0] && !is_generic_family(want_family)) {
        int same = 0;
        FcChar8 *got;
        for (int i = 0; FcPatternGetString(match, FC_FAMILY, i, &got) ==
                        FcResultMatch; i++)
            if (strcasecmp((const char *)got, want_family) == 0)
                same = 1;
        if (!same && FcPatternGetString(match, FC_FAMILY, 0, &got) ==
                     FcResultMatch)
            fprintf(stderr, "note: font \"%s\" isn't installed; using %s "
                    "(styles are written \"Family:bold\")\n",
                    want_family, (const char *)got);
    }
    FcPatternDestroy(match);
    return rc;
}

static int ends_with_ci(const char *s, const char *suffix)
{
    size_t ls = strlen(s), lx = strlen(suffix);
    return ls >= lx && strcasecmp(s + ls - lx, suffix) == 0;
}

int trvm_font_find(const char *spec, const char *theme_dir,
                   char *out, size_t n, int *index)
{
    int unused;
    if (!index)
        index = &unused;
    *index = 0;
    if (!spec || !spec[0])
        return TRVM_ERR_FONT_MISSING;
    const int is_file = strchr(spec, '/') || ends_with_ci(spec, ".ttf") ||
                        ends_with_ci(spec, ".otf") || ends_with_ci(spec, ".ttc");
    if (!is_file)
        return fc_find_by_name(spec, out, n, index);

    char path[PATH_MAX];
    int len = (spec[0] == '/' || !theme_dir)
        ? snprintf(path, sizeof path, "%s", spec)
        : snprintf(path, sizeof path, "%s/%s", theme_dir, spec);
    if (len < 0 || (size_t)len >= sizeof path)
        return TRVM_ERR_FONT_MISSING;
    if (access(path, R_OK) == 0)
        return copy_path(path, out, n);
    /* An absolute path from another system: the same font file installed
     * somewhere else here (DejaVu lives in a different folder on Fedora). */
    if (spec[0] == '/') {
        const char *base = strrchr(spec, '/') + 1;
        return fc_find_by_file_name(base, out, n);
    }
    return TRVM_ERR_FONT_MISSING;
}

int trvm_font_open(struct trvm_font **out, const char *path, int index)
{
    FT_Library lib;
    if (FT_Init_FreeType(&lib) != 0)
        return TRVM_ERR_FONT_MISSING;

    /* No path: DejaVu Sans Mono wherever the font is installed (or the closest
     * monospace font), else the Debian location as a last resort. */
    char def[PATH_MAX];
    const char *file = path;
    if (!file || !file[0]) {
        file = kDefaultFont;
        index = 0;
        if (trvm_font_find(kDefaultName, NULL, def, sizeof def, &index) == 0)
            file = def;
        else
            index = 0;
    }
    /* The index is FreeType's own: the face in the low 16 bits, a
     * variable font's named style above them. If FreeType won't take the
     * style (fontconfig also lists a variable font's whole range, which
     * has no style number FreeType knows), open the plain face. */
    FT_Face face;
    if (FT_New_Face(lib, file, index, &face) != 0 &&
        (index <= 0xFFFF ||
         FT_New_Face(lib, file, index & 0xFFFF, &face) != 0)) {
        FT_Done_FreeType(lib);
        return TRVM_ERR_FONT_MISSING;
    }

    struct trvm_font *f = calloc(1, sizeof *f);
    if (!f) {
        FT_Done_Face(face);
        FT_Done_FreeType(lib);
        return TRVM_ERR_FONT_MISSING;
    }
    f->library = lib;
    f->face = face;
    f->px = 0;
    *out = f;
    return 0;
}

void trvm_font_close(struct trvm_font *f)
{
    if (!f) return;
    FT_Done_Face(f->face);
    FT_Done_FreeType(f->library);
    free(f);
}

/* Reconfigure the face for `px` only when the size actually changed. `f->px` is
 * a mutable cache, so the const-correct API casts the const away here. */
static void ensure_px(const struct trvm_font *f, int px)
{
    struct trvm_font *m = (struct trvm_font *)(uintptr_t)f;
    if (m->px != px) {
        FT_Set_Pixel_Sizes(f->face, 0, px);
        m->px = px;
    }
}

int trvm_font_text_height(const struct trvm_font *f, int px)
{
    (void)f;
    /* A line is one em-box tall: the full point size in pixels. */
    return px;
}

int trvm_font_ascent_px(const struct trvm_font *f, int px)
{
    /* `ascender` is expressed in font units, where the em is
     * `units_per_EM` units tall. Convert to pixels for a face
     * rasterized at `px`:  ascent = ascender * px / units_per_EM.
     * (With FT_Set_Pixel_Sizes, which is how we rasterize, the
     * face metrics stay in design units, not 26.6.) */
    long long units = f->face->units_per_EM;
    if (units <= 0) units = 2048; /* defensive; real fonts report > 0 */
    return (int)(((long long)f->face->ascender * px) / units);
}

/* Decode one UTF-8 codepoint at *p and advance *p past it. Returns 1 on
 * success; on an invalid / truncated sequence advances one byte and
 * returns 0. Never reads past a NUL (a NUL fails the continuation test). */
static int utf8_next(const char **p, unsigned int *cp)
{
    const unsigned char *s = (const unsigned char *)*p;
    if (s[0] < 0x80) {
        *cp = s[0];
        *p += 1;
        return 1;
    }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *cp = ((s[0] & 0x1Fu) << 6) | (s[1] & 0x3Fu);
        *p += 2;
        return 1;
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 &&
        (s[2] & 0xC0) == 0x80) {
        *cp = ((s[0] & 0x0Fu) << 12) | ((s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu);
        *p += 3;
        return 1;
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 &&
        (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *cp = ((s[0] & 0x07u) << 18) | ((s[1] & 0x3Fu) << 12) |
              ((s[2] & 0x3Fu) << 6) | (s[3] & 0x3Fu);
        *p += 4;
        return 1;
    }
    *p += 1;
    return 0;
}

int trvm_font_text_width(const struct trvm_font *f, const char *utf8, int px)
{
    ensure_px(f, px);
    FT_Face face = f->face;

    int x = 0;
    while (*utf8) {
        unsigned int cp;
        if (!utf8_next(&utf8, &cp)) {
            x += px / 2;       /* invalid byte: same advance as draw */
            continue;
        }
        if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) == 0)
            x += face->glyph->advance.x >> 6;
        else
            x += px / 2;       /* .notdef: advance by half an em */
    }
    return x;
}

/* Core blit with an extra horizontal clip: only buffer columns in
 * [clip_x0, clip_x1) are written. Passing clip_x0 = 0 and clip_x1 = buf_w
 * (the usual case) means the clip never bites. */
static void trvm_font_draw_clipped(struct trvm_font *f,
                    uint8_t *rgb, int buf_w, int buf_h,
                    int x, int y, int px,
                    uint8_t r, uint8_t g, uint8_t b,
                    const char *utf8,
                    int clip_x0, int clip_x1)
{
    ensure_px(f, px);
    FT_Face face = f->face;

    while (*utf8) {
        unsigned int cp;
        if (!utf8_next(&utf8, &cp)) {
            x += px / 2;       /* invalid byte: skip with a half-em gap */
            continue;
        }

        if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) {
            x += px / 2;       /* .notdef: skip the advance */
            continue;
        }

        FT_GlyphSlot slot = face->glyph;
        FT_Bitmap *bmp = &slot->bitmap;

        /* Pen origin of this glyph in buffer coordinates: the baseline
         * runs at y. In FreeType's pen coordinates the bitmap's top row is
         * `bitmap_top` pixels ABOVE the baseline, so its buffer row is
         * y - bitmap_top (not y + bitmap_top). Left edge is x + bitmap_left.
         * The outer per-row loop below bounds-checks, so glyphs partly above
         * the top of the buffer are simply clipped. */
        if (bmp->pixel_mode == FT_PIXEL_MODE_GRAY && bmp->width > 0 &&
            bmp->rows > 0) {
            int gx0 = x + slot->bitmap_left;
            int gy0 = y - (int)slot->bitmap_top;
            for (unsigned int gy = 0; gy < bmp->rows; gy++) {
                int by = gy0 + gy;
                if (by < 0 || by >= buf_h) continue;
                const uint8_t *row = bmp->buffer + gy * bmp->pitch;
                for (unsigned int gx = 0; gx < bmp->width; gx++) {
                    int bx = gx0 + gx;
                    if (bx < clip_x0 || bx >= clip_x1 || bx >= buf_w)
                        continue;
                    uint8_t a = row[gx];
                    if (a == 0) continue;
                    uint8_t *pxl = rgb + (size_t)by * buf_w * 3 + (size_t)bx * 3;
                    /* Cast the division RESULT to uint8_t (not the sum): the
                     * sum is computed in int (max 255*255 + 255*255, fits
                     * comfortably), divided, then truncated once. Casting the
                     * sum first would fold the sum to 8 bits before the divide
                     * and turn full-coverage pixels black. */
                    pxl[0] = (uint8_t)(((255 - a) * pxl[0] + a * r) / 255);
                    pxl[1] = (uint8_t)(((255 - a) * pxl[1] + a * g) / 255);
                    pxl[2] = (uint8_t)(((255 - a) * pxl[2] + a * b) / 255);
                }
            }
        }
        x += slot->advance.x >> 6;
    }
}

/* Public: full-width draw (no extra clip). */
void trvm_font_draw(struct trvm_font *f,
                    uint8_t *rgb, int buf_w, int buf_h,
                    int x, int y, int px,
                    uint8_t r, uint8_t g, uint8_t b,
                    const char *utf8)
{
    trvm_font_draw_clipped(f, rgb, buf_w, buf_h, x, y, px,
                           r, g, b, utf8, 0, buf_w);
}

/* Public: draw clipped to the column range [clip_x0, clip_x1). */
void trvm_font_draw_xclipped(struct trvm_font *f,
                    uint8_t *rgb, int buf_w, int buf_h,
                    int x, int y, int px,
                    uint8_t r, uint8_t g, uint8_t b,
                    const char *utf8,
                    int clip_x0, int clip_x1)
{
    if (clip_x1 <= clip_x0)
        return;
    if (clip_x0 < 0) clip_x0 = 0;
    if (clip_x1 > buf_w) clip_x1 = buf_w;
    trvm_font_draw_clipped(f, rgb, buf_w, buf_h, x, y, px,
                           r, g, b, utf8, clip_x0, clip_x1);
}
