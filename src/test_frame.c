/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* test_frame.c: unit tests for the wire helpers (frame.c).
 *
 * Builds a small known portrait buffer, rotates the buffer, and checks that the
 * rotation is the exact 90-degree turn the panel needs (output dimensions
 * and hand-checked pixels, plus a header build). Run via `make test`.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include <math.h>

#include <time.h>

#include <jpeglib.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#include "frame.h"
#include "jpeg.h"
#include "render.h"
#include "font.h"
#include "video.h"
#include "video_decode.h"   /* trvm_video_rotation_tag */
#include "errors.h"      /* TRVM_ERR_* codes */
#include "theme.h"
#include "fields.h"

/* Small stand-in portrait buffer: 480 wide x 854 tall, RGB. We never fill all
 * 1,229,760 pixels; we fill a few known ones and the rest is 0. */
#define PW TRVM_PORTRAIT_W /* 480 */
#define PH TRVM_PORTRAIT_H /* 854 */

static int g_failures;

#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stdout, "FAIL: %s\n", msg);                           \
            g_failures++;                                                 \
        } else {                                                          \
            fprintf(stdout, "ok:   %s\n", msg);                           \
        }                                                                 \
    } while (0)

/* Pixel accessors for the row-major RGB buffers. */
static void px_put(uint8_t *buf, int w, int x, int y, uint8_t r, uint8_t g,
                   uint8_t b)
{
    uint8_t *p = buf + (size_t)y * (size_t)w * 3 + (size_t)x * 3;
    p[0] = r; p[1] = g; p[2] = b;
}

static void px_get(const uint8_t *buf, int w, int x, int y,
                   uint8_t *r, uint8_t *g, uint8_t *b)
{
    const uint8_t *p = buf + (size_t)y * (size_t)w * 3 + (size_t)x * 3;
    *r = p[0]; *g = p[1]; *b = p[2];
}

static void test_header(void)
{
    uint8_t h[TRVM_FRAME_HDR_LEN];
    trvm_build_frame_header(h, 12345);

    /* Magic. */
    CHECK(h[0] == 0x12 && h[1] == 0x34 && h[2] == 0x56 && h[3] == 0x78,
          "header magic 12 34 56 78");

    /* cmd = 2 (little-endian: 02 00 00 00). */
    CHECK(h[4] == 0x02 && h[5] == 0x00 && h[6] == 0x00 && h[7] == 0x00,
          "header cmd = 2 (LE)");

    /* width = 854 (LE), height = 480 (LE). */
    uint32_t w = (uint32_t)h[8] | ((uint32_t)h[9] << 8) |
                 ((uint32_t)h[10] << 16) | ((uint32_t)h[11] << 24);
    uint32_t hh = (uint32_t)h[12] | ((uint32_t)h[13] << 8) |
                  ((uint32_t)h[14] << 16) | ((uint32_t)h[15] << 24);
    CHECK(w == TRVM_WIRE_W, "header width = 854");
    CHECK(hh == TRVM_WIRE_H, "header height = 480");

    /* Reserved 16..55 zero. */
    int zero = 1;
    for (int i = 16; i < 56; i++)
        if (h[i] != 0)
            zero = 0;
    CHECK(zero, "header bytes 16..55 zero");

    /* Constant 2 at 56..59. */
    CHECK(h[56] == 0x02 && h[57] == 0 && h[58] == 0 && h[59] == 0,
          "header constant 2 at 56");

    /* payload_len = 12345 (LE). */
    uint32_t len = (uint32_t)h[60] | ((uint32_t)h[61] << 8) |
                   ((uint32_t)h[62] << 16) | ((uint32_t)h[63] << 24);
    CHECK(len == 12345, "header payload_len LE round-trip");
}

/* Mean color of a size x size block at (x, y) in an RGB buffer of width w
 * (JPEG is lossy, so tests compare block averages, not single pixels). */
static void block_mean(const uint8_t *buf, int w, int x, int y, int size,
                       int *r, int *g, int *b)
{
    long sr = 0, sg = 0, sb = 0;
    for (int dy = 0; dy < size; dy++)
        for (int dx = 0; dx < size; dx++) {
            uint8_t pr, pg, pb;
            px_get(buf, w, x + dx, y + dy, &pr, &pg, &pb);
            sr += pr; sg += pg; sb += pb;
        }
    long n = (long)size * size;
    *r = (int)(sr / n); *g = (int)(sg / n); *b = (int)(sb / n);
}

static int near(int v, int want) { return v > want - 40 && v < want + 40; }

static void fill_block(uint8_t *buf, int w, int x, int y, int size,
                       uint8_t r, uint8_t g, uint8_t b)
{
    for (int dy = 0; dy < size; dy++)
        for (int dx = 0; dx < size; dx++)
            px_put(buf, w, x + dx, y + dy, r, g, b);
}

/* Plain (non-rotating) decode of an in-memory JPEG, for checking what the
 * panel actually receives. Returns a malloc'd RGB buffer or NULL. */
static uint8_t *raw_decode(const uint8_t *jpeg, size_t len, int *w, int *h)
{
    struct jpeg_decompress_struct c;
    struct jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, jpeg, (unsigned long)len);
    jpeg_read_header(&c, TRUE);
    c.out_color_space = JCS_RGB;
    jpeg_start_decompress(&c);
    *w = (int)c.output_width;
    *h = (int)c.output_height;
    uint8_t *out = malloc((size_t)*w * *h * 3);
    while (out && c.output_scanline < c.output_height) {
        JSAMPROW row = out + (size_t)c.output_scanline * *w * 3;
        jpeg_read_scanlines(&c, &row, 1);
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    return out;
}

/* Write an RGB buffer as a JPEG file (test fixture for image backgrounds),
 * with an APP1 marker (where a camera puts its EXIF block) if `app1` is
 * not NULL. */
static int write_jpeg_file_app1(const char *path, const uint8_t *rgb,
                                int w, int h,
                                const uint8_t *app1, unsigned app1_len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    jpeg_stdio_dest(&c, f);
    c.image_width = (JDIMENSION)w;
    c.image_height = (JDIMENSION)h;
    c.input_components = 3;
    c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 95, TRUE);
    jpeg_start_compress(&c, TRUE);
    if (app1)
        jpeg_write_marker(&c, JPEG_APP0 + 1, app1, app1_len);
    for (int y = 0; y < h; y++) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)y * w * 3);
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    fclose(f);
    return 0;
}

static int write_jpeg_file(const char *path, const uint8_t *rgb, int w, int h)
{
    return write_jpeg_file_app1(path, rgb, w, h, NULL, 0);
}

/* The wire encoder rotates the upright portrait 90deg CW into 854x480: portrait
 * (px, py) lands at wire (853 - py, px). The firmware turns the picture back
 * CCW onto the glass. Check orientation on the real JPEG path, and that the
 * rotating decoder undoes the rotation. */
static void test_wire_jpeg(void)
{
    uint8_t *portrait = calloc((size_t)PW * PH * 3, 1);
    uint8_t *back = calloc((size_t)PW * PH * 3, 1);
    if (!portrait || !back) {
        g_failures++;
        free(portrait);
        free(back);
        return;
    }
    /* 16x16 markers: top-left RED, top-right GREEN, bottom-left BLUE. */
    fill_block(portrait, PW, 0, 0, 16, 255, 0, 0);
    fill_block(portrait, PW, PW - 16, 0, 16, 0, 255, 0);
    fill_block(portrait, PW, 0, PH - 16, 16, 0, 0, 255);

    uint8_t *jpeg = NULL;
    size_t len = 0;
    int rc = trvm_jpeg_encode_portrait_capped(portrait, &jpeg, &len);
    CHECK(rc == 0 && jpeg && len > 0 && len <= TRVM_JPEG_PAYLOAD_CAP,
          "wire jpeg: capped encode fits the payload cap");
    if (rc != 0) {
        free(portrait);
        free(back);
        return;
    }

    int ww = 0, wh = 0, r, g, b;
    uint8_t *wire = raw_decode(jpeg, len, &ww, &wh);
    CHECK(wire && ww == TRVM_WIRE_W && wh == TRVM_WIRE_H,
          "wire jpeg: image is 854x480");
    if (wire && ww == TRVM_WIRE_W && wh == TRVM_WIRE_H) {
        /* portrait top-left (0..15, 0..15) -> wire x 838..853, y 0..15 */
        block_mean(wire, ww, ww - 12, 4, 8, &r, &g, &b);
        CHECK(near(r, 255) && near(g, 0) && near(b, 0),
              "wire jpeg: portrait top-left -> wire top-right");
        /* portrait top-right (464..479, 0..15) -> wire x 838..853, y
         * 464..479 */
        block_mean(wire, ww, ww - 12, wh - 12, 8, &r, &g, &b);
        CHECK(near(r, 0) && near(g, 255) && near(b, 0),
              "wire jpeg: portrait top-right -> wire bottom-right");
        /* portrait bottom-left (0..15, 838..853) -> wire x 0..15, y 0..15 */
        block_mean(wire, ww, 4, 4, 8, &r, &g, &b);
        CHECK(near(r, 0) && near(g, 0) && near(b, 255),
              "wire jpeg: portrait bottom-left -> wire top-left");
    }
    free(wire);

    /* The non-rotating decoder the widgeted-video path uses must give the
     * same wire layout. (`back` has the same byte size as a wire frame.) */
    rc = trvm_jpeg_decode_wire(jpeg, len, back);
    CHECK(rc == 0, "wire jpeg: wire decode succeeds");
    block_mean(back, TRVM_WIRE_W, TRVM_WIRE_W - 12, 4, 8, &r, &g, &b);
    CHECK(near(r, 255) && near(g, 0) && near(b, 0),
          "wire jpeg: wire decode keeps the wire layout");
    block_mean(back, TRVM_WIRE_W, 400, 200, 8, &r, &g, &b);
    CHECK(r < 20 && g < 20 && b < 20, "wire jpeg: wire decode interior black");

    /* Garbage and wrong-size input fail cleanly (no exit(), no crash). */
    static const uint8_t junk[] = { 0xFF, 0xD8, 0xFF, 0x00, 1, 2, 3 };
    CHECK(trvm_jpeg_decode_wire(junk, sizeof junk, back) == -1,
          "wire jpeg: corrupt input -> -1");

    free(jpeg);
    free(portrait);
    free(back);
}

/* ------------------------------------------------------------------ */
/* Shared helpers for the hwmon / theme / field test groups            */
/* ------------------------------------------------------------------ */

/* Kept deliberately small (real tmp paths are < 40 bytes) so that gcc, which
 * bounds a char[] of declared size N to at most N-1 chars, sees snprintf
 * concatenations of the buffer into PATH_MAX buffers as always-fitting (no
 * -Wformat-truncation). Bumping this above ~4000 re-triggers the warning. */
static char g_tmpdir[128];

/* One sysfs/hwmon-shaped temp dir, unique per process, under /tmp. */
static const char *tmp_root(void)
{
    if (g_tmpdir[0] == '\0') {
        const char *base = getenv("TMPDIR");
        const char *p = (base && base[0]) ? base : "/tmp";
        int n = snprintf(g_tmpdir, sizeof g_tmpdir,
                          "%s/trvm_test_%d", p, (int)getpid());
        if (n <= 0 || (size_t)n >= sizeof g_tmpdir) {
            fprintf(stdout, "FAIL: cannot form temp path\n");
            g_failures++;
            return g_tmpdir; /* zeroed */
        }
        if (mkdir(g_tmpdir, 0700) != 0) {
            perror("mkdir temp");
            g_failures++;
        }
    }
    return g_tmpdir;
}

/* Write `contents` (a NUL-terminated string) to `path`, creating every
 * missing ancestor directory (mkdir -p semantics). Returns 0 on success. */
static int write_file(const char *path, const char *contents)
{
    char cur[PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof cur)
        return -1;
    memcpy(cur, path, n + 1);

    /* Create each directory prefix: walk the path, and at every '/' mkdir
     * the path up to (and including) that slash. Consecutive slashes are
     * skipped. The final component is the file, so its parent (created at
     * the last slash) already exists by the time we open the file. */
    size_t i = 0;
    while (cur[i] == '/') i++;                /* skip leading slashes */
    for (; cur[i]; i++) {
        if (cur[i] == '/') {
            cur[i] = '\0';
            if (mkdir(cur, 0700) != 0 && errno != EEXIST)
                return -1;
            cur[i] = '/';
            while (cur[i + 1] == '/') i++;    /* collapse "//" */
        }
    }

    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    size_t w = fwrite(contents, 1, strlen(contents), f);
    fclose(f);
    return w == strlen(contents) ? 0 : -1;
}

/* Write `contents` to <dir>/theme.txt (the fixed theme filename). */
static int write_theme(const char *dir, const char *contents)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/theme.txt", dir) <= 0)
        return -1;
    return write_file(path, contents);
}

/* Remove everything under `dir` recursively (best effort). */
static void rm_rf(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char path[PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name)
            >= (int)sizeof path)
            continue;
        rm_rf(path);
    }
    closedir(d);
    rmdir(dir);
}

/* ------------------------------------------------------------------ */
/* hwmon adapter tests (pure over a synthetic sysfs tree)              */
/* ------------------------------------------------------------------ */

#define HW(root, nm, f, c) do {                                    \
        char _p[PATH_MAX];                                        \
        if (snprintf(_p, sizeof _p, "%s/hwmon%s/" f, root, nm)    \
            < 0) { g_failures++; return; }                        \
        if (write_file(_p, c) != 0) {                             \
            fprintf(stdout, "FAIL: writing %s\n", _p);            \
            g_failures++; return;                                 \
        }                                                         \
    } while (0)

/* A k10temp adapter with temp2 ABSENT (the real-world case the code
 * must survive): temp1 = package, temp3/4 = core highs. Expect
 * package=40, max = max(40, 48, 52) = 52. */
static void test_hwmon_k10temp_no_temp2(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-k10-notmp2", tmp_root());

    HW(root, "0", "name",        "k10temp\n");
    HW(root, "0", "temp1_input", "40000\n");
    HW(root, "0", "temp3_input", "48000\n");
    HW(root, "0", "temp4_input", "52000\n");
    /* no temp2_input on purpose */

    struct trvm_hwmon_info info;
    memset(&info, 0, sizeof info);
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_cpu_temp && info.cpu_temp_c == 40.0,
          "hwmon k10temp (no temp2): cpu temp = 40 C");
    CHECK(info.have_cpu_temp_max && info.cpu_temp_max_c == 52.0,
          "hwmon k10temp (no temp2): max = 52 C");
}

/* coretemp is the other recognised CPU adapter name. Only temp1
 * present here -> package = max = 61. */
static void test_hwmon_coretemp_only_t1(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-ct-t1", tmp_root());

    HW(root, "1", "name",        "coretemp\n");
    HW(root, "1", "temp1_input", "61000\n");

    struct trvm_hwmon_info info;
    memset(&info, 0, sizeof info);
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_cpu_temp && info.cpu_temp_c == 61.0,
          "hwmon coretemp: cpu temp = 61 C");
    CHECK(info.have_cpu_temp_max && info.cpu_temp_max_c == 61.0,
          "hwmon coretemp: max = 61 C (t1 only)");
}

/* Every drive counts (NVMe and SATA via drivetemp) and the hottest
 * wins; a jc42 (RAM) adapter is ignored. */
static void test_hwmon_hottest_drive(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-nvme", tmp_root());

    HW(root, "2", "name",            "nvme\n");
    HW(root, "2", "temp1_input",     "35000\n");
    HW(root, "2", "temp2_input",     "60000\n");   /* a sub-sensor, not used */
    HW(root, "3", "name",            "jc42\n");
    HW(root, "3", "temp1_input",     "71000\n");   /* RAM: ignored    */
    HW(root, "4", "name",            "nvme\n");
    HW(root, "4", "temp1_input",     "55000\n");   /* hottest drive   */
    HW(root, "5", "name",            "drivetemp\n");
    HW(root, "5", "temp1_input",     "41000\n");   /* SATA            */

    struct trvm_hwmon_info info;
    memset(&info, 0, sizeof info);
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_disk_temp && info.disk_temp_c == 55.0,
          "hwmon: disk temp = hottest drive (55 C; jc42 ignored)");
    CHECK(!info.have_cpu_temp && !info.have_cpu_temp_max,
          "hwmon: no k10temp/coretemp -> no cpu temps");

    char root2[PATH_MAX];
    snprintf(root2, sizeof root2, "%s/hw-sata", tmp_root());
    HW(root2, "0", "name",        "drivetemp\n");
    HW(root2, "0", "temp1_input", "38000\n");
    trvm_hwmon_scan(root2, &info);
    CHECK(info.have_disk_temp && info.disk_temp_c == 38.0,
          "hwmon: a SATA drive alone gives the disk temp (38 C)");
}

/* Each drive is named the way lsblk names the drive: an NVMe controller's
 * namespace (device/nvme0n1), a SATA drive's device/block/<name>. The
 * names give the per-drive fields; disk.temp_c stays the hottest. */
static void test_hwmon_drive_names(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-drives", tmp_root());

    HW(root, "0", "name",                     "nvme\n");
    HW(root, "0", "temp1_input",              "45850\n");
    HW(root, "0", "device/nvme0n1/size",      "1\n");
    HW(root, "0", "device/hwmon/x",           "1\n");   /* not a namespace */
    HW(root, "1", "name",                     "nvme\n");
    HW(root, "1", "temp1_input",              "42850\n");
    HW(root, "1", "device/nvme1n1/size",      "1\n");
    HW(root, "2", "name",                     "drivetemp\n");
    HW(root, "2", "temp1_input",              "39000\n");
    HW(root, "2", "device/block/sda/size",    "1\n");
    HW(root, "3", "name",                     "nvme\n");      /* no device dir */
    HW(root, "3", "temp1_input",              "30000\n");

    struct trvm_hwmon_info info;
    trvm_hwmon_scan(root, &info);

    CHECK(info.n_drives == 3 &&
          !strcmp(info.drives[0].name, "nvme0n1") && info.drives[0].temp_c == 45.85 &&
          !strcmp(info.drives[1].name, "nvme1n1") && info.drives[1].temp_c == 42.85 &&
          !strcmp(info.drives[2].name, "sda") && info.drives[2].temp_c == 39.0,
          "hwmon: drives named nvme0n1, nvme1n1, sda (an unnamed one skipped)");
    CHECK(info.have_disk_temp && info.disk_temp_c == 45.85,
          "hwmon: disk temp is still the hottest drive");

    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    snap.n_drives = info.n_drives;
    memcpy(snap.drives, info.drives, sizeof snap.drives);
    struct trvm_field_ref r1 = trvm_field_lookup(&snap, "disk.nvme1n1.temp_c");
    struct trvm_field_ref r2 = trvm_field_lookup(&snap, "disk.sdb.temp_c");
    CHECK(r1.kind == TRVM_FIELD_NUM && r1.present && r1.num == 42.85,
          "field disk.nvme1n1.temp_c = 42.85");
    CHECK(r2.kind == TRVM_FIELD_NUM && !r2.present,
          "field disk.sdb.temp_c: valid but absent (no such drive)");
    CHECK(trvm_field_valid_name("disk.nvme0n1.temp_c") &&
          trvm_field_valid_name("disk.sda.temp_c") &&
          !trvm_field_valid_name("disk..temp_c") &&
          !trvm_field_valid_name("disk.SDA.temp_c") &&
          !trvm_field_valid_name("disk.sda/x.temp_c") &&
          !trvm_field_valid_name("disk.sda.temp"),
          "field names: disk.<drive>.temp_c accepted, malformed ones rejected");
    CHECK(trvm_field_kind_of("disk.sda.temp_c") == TRVM_FIELD_NUM,
          "field disk.sda.temp_c is numeric (graphs / thresholds allowed)");
}

/* Several AMD cards: every one is listed, numbered by PCI address (the
 * device links point at PCI-named directories, as in real sysfs), and
 * the main one is the card with the most VRAM. */
static void test_hwmon_amdgpu_many(void)
{
    char root[PATH_MAX], pci[PATH_MAX], link[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-amd-many", tmp_root());

    /* hwmon order: 0b, 03, 0e; PCI order: 03, 0b, 0e. */
    static const struct { const char *hw, *pci, *busy, *total, *prod; } k[3] = {
        { "1", "0000:0b:00.0", "20", "8589934592",  NULL },
        { "2", "0000:03:00.0", "50", "17179869184", "Radeon Pro W7800" },
        { "3", "0000:0e:00.0", "70", "536870912",   NULL },
    };
    for (int i = 0; i < 3; i++) {
        static const char *files[4] = { "gpu_busy_percent", "mem_info_vram_total",
                                        "mem_info_vram_used", "product_name" };
        const char *vals[4] = { k[i].busy, k[i].total, "1073741824\n", k[i].prod };
        HW(root, k[i].hw, "name",        "amdgpu\n");
        HW(root, k[i].hw, "temp1_input", "50000\n");
        for (int f = 0; f < 4; f++) {
            if (!vals[f])
                continue;
            if (snprintf(pci, sizeof pci, "%s/pci/%s/%s", root, k[i].pci,
                         files[f]) >= (int)sizeof pci ||
                write_file(pci, vals[f]) != 0) {
                g_failures++;
                return;
            }
        }
        if (snprintf(pci, sizeof pci, "%s/pci/%s", root, k[i].pci) >= (int)sizeof pci ||
            snprintf(link, sizeof link, "%s/hwmon%s/device", root, k[i].hw) >= (int)sizeof link ||
            symlink(pci, link) != 0) {
            perror("symlink");
            g_failures++;
            return;
        }
    }

    struct trvm_hwmon_info info;
    trvm_hwmon_scan(root, &info);

    CHECK(info.n_amd == 3 &&
          info.amd[0].util == 50 && info.amd[1].util == 20 &&
          info.amd[2].util == 70,
          "hwmon amdgpu x3: numbered by PCI address (03, 0b, 0e)");
    CHECK(info.amd_main == 0 && info.gpu_util == 50.0,
          "hwmon amdgpu x3: main GPU = most VRAM (16 GiB card)");
    CHECK(!strcmp(info.amd[0].name, "Radeon Pro W7800 0000:03:00.0") &&
          !strcmp(info.amd[1].name, "AMD GPU 0000:0b:00.0"),
          "hwmon amdgpu x3: names from product_name, else \"AMD GPU\", plus PCI address");
}

/* NVIDIA and AMD together: NVIDIA first (NVML order), then AMD; the main
 * GPU is the first NVIDIA one, else the AMD main; gpu.N.* finds each. */
static void test_gpus_merge(void)
{
    struct trvm_gpu nv[2];
    memset(nv, 0, sizeof nv);
    snprintf(nv[0].name, sizeof nv[0].name, "NVIDIA A");
    nv[0].util = 10; nv[0].have_util = 1; nv[0].temp_c = 40; nv[0].have_temp = 1;
    snprintf(nv[1].name, sizeof nv[1].name, "NVIDIA B");
    nv[1].util = 90; nv[1].have_util = 1;     /* no temp reading */

    struct trvm_hwmon_info hw;
    memset(&hw, 0, sizeof hw);
    hw.n_amd = 2;
    hw.amd[0].util = 30; hw.amd[0].have_util = 1;
    hw.amd[1].util = 60; hw.amd[1].have_util = 1;
    hw.amd[1].temp_c = 66; hw.amd[1].have_temp = 1;
    hw.amd_main = 1;

    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    trvm_gpus_merge(nv, 2, &hw, &snap);
    CHECK(snap.n_gpus == 4 && snap.gpus[0].util == 10 &&
          snap.gpus[1].util == 90 && snap.gpus[2].util == 30 &&
          snap.gpus[3].util == 60,
          "gpu merge: NVIDIA 0, 1 then AMD 2, 3");
    CHECK(snap.have_gpu_util && snap.gpu_util == 10 && snap.gpu_temp_c == 40,
          "gpu merge: main GPU = first NVIDIA");

    struct trvm_field_ref r3 = trvm_field_lookup(&snap, "gpu.3.temp_c");
    struct trvm_field_ref r1 = trvm_field_lookup(&snap, "gpu.1.temp_c");
    struct trvm_field_ref r7 = trvm_field_lookup(&snap, "gpu.7.percent");
    CHECK(r3.present && r3.num == 66, "field gpu.3.temp_c = 66 (second AMD)");
    CHECK(r1.kind == TRVM_FIELD_NUM && !r1.present,
          "field gpu.1.temp_c absent (that GPU gave no temperature)");
    CHECK(r7.kind == TRVM_FIELD_NUM && !r7.present,
          "field gpu.7.percent absent (no such GPU)");

    memset(&snap, 0, sizeof snap);
    trvm_gpus_merge(NULL, 0, &hw, &snap);
    CHECK(snap.n_gpus == 2 && snap.gpu_util == 60 && snap.gpu_temp_c == 66,
          "gpu merge: no NVIDIA -> main GPU = AMD main");

    memset(&snap, 0, sizeof snap);
    memset(&hw, 0, sizeof hw);
    hw.amd_main = -1;
    trvm_gpus_merge(NULL, 0, &hw, &snap);
    CHECK(snap.n_gpus == 0 && !snap.have_gpu_util && !snap.have_gpu_temp,
          "gpu merge: no GPUs -> gpu.* absent");

    CHECK(trvm_field_valid_name("gpu.0.percent") &&
          trvm_field_valid_name("gpu.1.temp_c") &&
          trvm_field_valid_name("gpu.12.vram_gib") &&
          !trvm_field_valid_name("gpu.x.percent") &&
          !trvm_field_valid_name("gpu..percent") &&
          !trvm_field_valid_name("gpu.0.watts") &&
          !trvm_field_valid_name("gpu.100.percent") &&
          !trvm_field_valid_name("gpu.0percent") &&
          !trvm_field_valid_name("gpu.-1.percent"),
          "field names: gpu.<N>.percent|temp_c|vram_gib accepted, others rejected");
}

/* An adapter we don't know (hidpp_battery etc.) contributes nothing. */
static void test_hwmon_unknown_ignored(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-unknown", tmp_root());

    HW(root, "5", "name",            "hidpp_battery\n");
    HW(root, "5", "temp1_input",     "25000\n");

    struct trvm_hwmon_info info;
    memset(&info, 0, sizeof info);
    trvm_hwmon_scan(root, &info);

    CHECK(!info.have_cpu_temp && !info.have_cpu_temp_max &&
          !info.have_disk_temp,
          "hwmon: unknown adapter ignored (all bits clear)");
}

/* No adapters at all -> everything absent. */
static void test_hwmon_empty_dir(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-empty", tmp_root());
    if (mkdir(root, 0700) != 0 && errno != EEXIST)
        g_failures++;

    struct trvm_hwmon_info info;
    memset(&info, 0, sizeof info);
    trvm_hwmon_scan(root, &info);

    CHECK(!info.have_cpu_temp && !info.have_cpu_temp_max &&
          !info.have_disk_temp,
          "hwmon: empty dir -> all bits clear");
}

/* coretemp on an 8-core Intel: temp1 = package, temp2..temp9 = cores
 * (plus a two-digit index and files that only look like inputs). The max
 * covers every core, not just temp3 / temp4. */
static void test_hwmon_coretemp_all_cores(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-ct-8core", tmp_root());

    HW(root, "0", "name",         "coretemp\n");
    HW(root, "0", "temp1_input",  "60000\n");
    HW(root, "0", "temp2_input",  "55000\n");
    HW(root, "0", "temp3_input",  "57000\n");
    HW(root, "0", "temp4_input",  "58000\n");
    HW(root, "0", "temp5_input",  "61000\n");
    HW(root, "0", "temp6_input",  "59000\n");
    HW(root, "0", "temp7_input",  "88000\n");   /* the hot core */
    HW(root, "0", "temp8_input",  "56000\n");
    HW(root, "0", "temp9_input",  "54000\n");
    HW(root, "0", "temp12_input", "70000\n");
    HW(root, "0", "temp1_label",  "Package id 0\n");
    HW(root, "0", "temp7_max",    "100000\n");  /* not an input */
    HW(root, "0", "temp2_input.bak", "99000\n"); /* not an input */

    struct trvm_hwmon_info info;
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_cpu_temp && info.cpu_temp_c == 60.0,
          "hwmon coretemp 8-core: package = temp1 (60 C)");
    CHECK(info.have_cpu_temp_max && info.cpu_temp_max_c == 88.0,
          "hwmon coretemp 8-core: max covers every core (88 C on temp7)");
}

/* Two sockets: one coretemp adapter each. Hottest package, hottest
 * sensor overall. */
static void test_hwmon_coretemp_two_sockets(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-ct-2s", tmp_root());

    HW(root, "0", "name",        "coretemp\n");
    HW(root, "0", "temp1_input", "55000\n");
    HW(root, "0", "temp2_input", "80000\n");   /* hottest core, socket 0 */
    HW(root, "1", "name",        "coretemp\n");
    HW(root, "1", "temp1_input", "65000\n");   /* hottest package */
    HW(root, "1", "temp2_input", "70000\n");

    struct trvm_hwmon_info info;
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_cpu_temp && info.cpu_temp_c == 65.0,
          "hwmon two sockets: package = hottest temp1 (65 C)");
    CHECK(info.have_cpu_temp_max && info.cpu_temp_max_c == 80.0,
          "hwmon two sockets: max over both adapters (80 C)");
}

/* No temp1: the hottest sensor stands in for the package. */
static void test_hwmon_cpu_no_temp1(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-ct-not1", tmp_root());

    HW(root, "0", "name",        "coretemp\n");
    HW(root, "0", "temp2_input", "50000\n");
    HW(root, "0", "temp3_input", "63000\n");

    struct trvm_hwmon_info info;
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_cpu_temp && info.cpu_temp_c == 63.0 &&
          info.have_cpu_temp_max && info.cpu_temp_max_c == 63.0,
          "hwmon coretemp without temp1: package = max = 63 C");
}

/* An AMD GPU: edge temp from the adapter, load and VRAM from its
 * device link (a plain directory in the synthetic tree). */
static void test_hwmon_amdgpu(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-amdgpu", tmp_root());

    HW(root, "4", "name",                       "amdgpu\n");
    HW(root, "4", "temp1_input",                "55000\n");
    HW(root, "4", "temp2_input",                "71000\n");  /* junction */
    HW(root, "4", "device/gpu_busy_percent",    "37\n");
    HW(root, "4", "device/mem_info_vram_used",  "2147483648\n");
    HW(root, "4", "device/mem_info_vram_total", "8589934592\n");

    struct trvm_hwmon_info info;
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_gpu_temp && info.gpu_temp_c == 55.0,
          "hwmon amdgpu: gpu temp = edge (temp1, 55 C)");
    CHECK(info.have_gpu_util && info.gpu_util == 37.0,
          "hwmon amdgpu: gpu load = gpu_busy_percent (37)");
    CHECK(info.have_gpu_vram && info.gpu_vram_gb == 2.0,
          "hwmon amdgpu: vram used = 2 GiB");
    CHECK(!info.have_cpu_temp && !info.have_disk_temp,
          "hwmon amdgpu: no cpu / disk temps from a GPU adapter");
}

/* An APU plus a discrete card, in both orders: the card with the most
 * VRAM (the discrete one) is reported. */
static void test_hwmon_amdgpu_apu_and_discrete(void)
{
    for (int order = 0; order < 2; order++) {
        char root[PATH_MAX];
        snprintf(root, sizeof root, "%s/hw-amdgpu2-%d", tmp_root(), order);
        const char *apu = order ? "6" : "2", *dgpu = order ? "2" : "6";

        HW(root, apu,  "name",                       "amdgpu\n");
        HW(root, apu,  "temp1_input",                "45000\n");
        HW(root, apu,  "device/gpu_busy_percent",    "5\n");
        HW(root, apu,  "device/mem_info_vram_used",  "268435456\n");
        HW(root, apu,  "device/mem_info_vram_total", "536870912\n");
        HW(root, dgpu, "name",                       "amdgpu\n");
        HW(root, dgpu, "temp1_input",                "70000\n");
        HW(root, dgpu, "device/gpu_busy_percent",    "80\n");
        HW(root, dgpu, "device/mem_info_vram_used",  "4294967296\n");
        HW(root, dgpu, "device/mem_info_vram_total", "17179869184\n");

        struct trvm_hwmon_info info;
        trvm_hwmon_scan(root, &info);

        CHECK(info.have_gpu_util && info.gpu_util == 80.0 &&
              info.gpu_temp_c == 70.0 && info.gpu_vram_gb == 4.0,
              order ? "hwmon amdgpu: discrete card wins (listed first)"
                    : "hwmon amdgpu: discrete card wins (listed second)");
    }
}

/* An amdgpu adapter whose device files are missing: only what exists is
 * reported, the rest stays absent (not a confident 0). */
static void test_hwmon_amdgpu_partial(void)
{
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-amdgpu-part", tmp_root());

    HW(root, "1", "name",        "amdgpu\n");
    HW(root, "1", "temp1_input", "48000\n");

    struct trvm_hwmon_info info;
    trvm_hwmon_scan(root, &info);

    CHECK(info.have_gpu_temp && info.gpu_temp_c == 48.0 &&
          !info.have_gpu_util && !info.have_gpu_vram,
          "hwmon amdgpu without device files: temp only");
}

/* ------------------------------------------------------------------ */
/* Field-catalog tests                                                 */
/* ------------------------------------------------------------------ */

static void test_field_catalog(void)
{
    static const char *kAll[] = {
        "cpu.percent", "cpu.load1", "cpu.load5", "cpu.load15",
        "mem.percent", "mem.free_gib", "mem.total_gib",
        "disk.read_bps", "disk.write_bps", "disk.temp_c",
        "net.rx_bps", "net.tx_bps",
        "cpu.temp_package_c", "cpu.temp_max_c",
        "gpu.percent", "gpu.temp_c", "gpu.vram_gib",
        "uptime", "time",
    };
    CHECK(sizeof kAll / sizeof kAll[0] == 19,
          "field catalog has 19 entries");

    for (size_t i = 0; i < sizeof kAll / sizeof kAll[0]; i++) {
        char msg[64];
        snprintf(msg, sizeof msg,
                 "field catalog: %s is a valid name", kAll[i]);
        CHECK(trvm_field_valid_name(kAll[i]), msg);
    }

    /* A few names that look plausible but are NOT in the catalog. */
    static const char *kBad[] = {
        "cpu.load", "mem.used_gb", "cpu.temp", "gpu.vram_mb",
        "net.recv_bps", "disk.read_bytes", "", "CPU.percent",
    };
    for (size_t i = 0; i < sizeof kBad / sizeof kBad[0]; i++) {
        char msg[64];
        snprintf(msg, sizeof msg,
                 "field catalog: %s is rejected", kBad[i]);
        CHECK(!trvm_field_valid_name(kBad[i]), msg);
    }

    /* lookup(): every numeric field is NUM, uptime/time are STR, and
     * an unknown name is NONE with present = 0. (present reflects the
     * snapshot; with a zeroed snapshot nothing is present.) */
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);

    int n_ok = 0, n_bad = 0;
    for (size_t i = 0; i < 17; i++) {
        struct trvm_field_ref r = trvm_field_lookup(&snap, kAll[i]);
        char msg[64];
        snprintf(msg, sizeof msg, "lookup NUM: %s", kAll[i]);
        if (r.kind == TRVM_FIELD_NUM && !r.present)
            n_ok++;
        else
            n_bad++;
    }
    CHECK(n_ok == 17 && n_bad == 0,
          "lookup: 17 numeric fields are NUM, absent in empty snap");

    struct trvm_field_ref ru = trvm_field_lookup(&snap, "uptime");
    CHECK(ru.kind == TRVM_FIELD_STR, "lookup: uptime is STR");
    struct trvm_field_ref rt = trvm_field_lookup(&snap, "time");
    CHECK(rt.kind == TRVM_FIELD_STR, "lookup: time is STR");

    struct trvm_field_ref rnone = trvm_field_lookup(&snap, "nope");
    CHECK(rnone.kind == TRVM_FIELD_NONE && !rnone.present,
          "lookup: unknown name is NONE, absent");
}

/* ------------------------------------------------------------------ */
/* Rate formatter (unit= widgets) -- pure, no I/O                     */
/* ------------------------------------------------------------------ */

/* Expected = trvm_format_rate(value, fmt, unit) string. */
static void fmt_rate_check(double value, const char *fmt, const char *unit,
                           const char *expect, char *msg)
{
    char out[48];
    int ok = trvm_format_rate(value, fmt, unit, out, sizeof out);
    snprintf(msg, 96,
             "unit=%s fmt=%s val=%.4f expect=%s got=%s",
             unit, fmt, value, expect,
             ok ? out : "<fail>");
    CHECK(ok && !strcmp(out, expect), msg);
}

static void test_rate_format(void)
{
    char msg[128];

    /* No unit -> plain printf. */
    fmt_rate_check(12345, "%.0f", "", "12345", msg);
    fmt_rate_check(12345.6, "%.1f", "", "12345.6", msg);
    fmt_rate_check(12345, "", "", "12345", msg);      /* empty fmt -> %.0f */

    /* Decimal bytes: /1000^n, suffix always shown. */
    fmt_rate_check(1234567, "%.0f", "kb", "1235 KB/s", msg);
    fmt_rate_check(1234567, "%.0f", "mb", "1 MB/s", msg);   /* %.0f rounds 1.23 -> 1 */
    fmt_rate_check(1234567, "%.1f", "mb", "1.2 MB/s", msg);
    fmt_rate_check(2.5e9, "%.2f", "gb", "2.50 GB/s", msg);

    /* Bit (link) units: x8 /1000^n. 8 B/s == 64 bps == 0.000064 Mbps
     * (rounds to 0.0 at one decimal). */
    fmt_rate_check(8.0, "%.1f", "mbit", "0.0 Mbps", msg);
    fmt_rate_check(1.25e8, "%.2f", "gbit", "1.00 Gbps", msg);   /* 1.25 GB/s */
    fmt_rate_check(500000.0, "%.1f", "mbit", "4.0 Mbps", msg);   /* 5e5 B/s */

    /* Binary: /1024^n. 1024 B/s == 1 KiB/s. */
    fmt_rate_check(1024.0, "%.1f", "kib", "1.0 KiB/s", msg);
    fmt_rate_check(5.0 * 1048576.0, "%.1f", "mib", "5.0 MiB/s", msg);

    /* auto: decimal B/KB/MB/GB, largest unit that keeps value >= 1.
     * Trickle -> B; >=1kB -> KB; >=1MB -> MB; >=10GB -> GB. */
    fmt_rate_check(5, "%.0f", "auto", "5 B/s", msg);
    fmt_rate_check(999, "%.0f", "auto", "999 B/s", msg);
    fmt_rate_check(1000, "%.0f", "auto", "1 KB/s", msg);       /* exact 1.0 boundary */
    fmt_rate_check(10000, "%.0f", "auto", "10 KB/s", msg);
    fmt_rate_check(1234567, "%.0f", "auto", "1 MB/s", msg);    /* 1.23 rounds to 1 */
    fmt_rate_check(9999999, "%.0f", "auto", "10 MB/s", msg);   /* 9.9999 rounds to 10 */
    fmt_rate_check(1e10, "%.0f", "auto", "10 GB/s", msg);

    /* auto + decimals: the format applies before the suffix. */
    fmt_rate_check(1234567, "%.1f", "auto", "1.2 MB/s", msg);
    fmt_rate_check(987654321, "%.2f", "auto", "987.65 MB/s", msg);

    /* The widget default is "%.0f" via the renderer, but the helper
     * treats an empty/NULL fmt identically. */
    fmt_rate_check(1536.0, "%.1f", "kib", "1.5 KiB/s", msg);

    /* A format whose width makes the number too long fails, and leaves
     * an empty string behind, not whatever the buffer held before. */
    char out[64];
    memset(out, 'x', sizeof out);
    CHECK(trvm_format_rate(1234567, "%60.0f", "kb", out, sizeof out) == 0 &&
          out[0] == '\0',
          "rate: a number too long for its unit fails with an empty string");
    memset(out, 'x', sizeof out);
    CHECK(trvm_format_rate(1234567, "%60.0f", "auto", out, sizeof out) == 0 &&
          out[0] == '\0',
          "rate: the same with unit=auto");
}

/* ------------------------------------------------------------------ */
/* Theme-load tests (fixtures written under a temp dir)                */
/* ------------------------------------------------------------------ */

/* A full, valid theme: gradient background, three widgets covering
 * the text/bar/rect shapes, with defaults and per-widget props. */
static void test_theme_valid_full(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-ok", tmp_root());
    const char *txt =
        "# a comment line\n"
        "background = gradient #102030 #405060 horizontal\n"
        "font = mono.ttf\n"
        "[widgets]\n"
        "cpu = type=text x=5 y=10 w=90 h=10 field=cpu.percent scale=2 "
        "align=left\n"
        "bar = type=bar x=5 y=30 w=90 h=8 field=mem.percent "
        "overlay=yes fg_bar=#112233 min=0 max=100\n"
        "rect = type=rect x=50 y=60 w=10 h=10 fill=#ff0000 "
        "fallback=n/a\n";
    if (write_theme(dir, txt) != 0) {
        fprintf(stdout, "FAIL: writing theme fixture\n");
        g_failures++;
        return;
    }

    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == 0, "theme: full theme loads (rc=0)");
    if (rc == 0) {
        CHECK(th->bg.kind == TRVM_BG_GRADIENT && th->bg.horizontal,
              "theme: gradient bg, horizontal axis");
        CHECK(th->font_set && !strcmp(th->font, "mono.ttf"),
              "theme: font line recorded");
        CHECK(th->n_widgets == 3, "theme: 3 widgets parsed");

        struct trvm_widget *w = trvm_theme_find(th, "cpu");
        CHECK(w && w->wtype == TRVM_W_TEXT && !strcmp(w->field,
              "cpu.percent") && w->scale == 2 &&
              w->align == TRVM_ALIGN_LEFT,
              "theme: text widget props recorded");

        w = trvm_theme_find(th, "bar");
        CHECK(w && w->wtype == TRVM_W_BAR && !strcmp(w->field,
              "mem.percent") && w->overlay &&
              w->fg_bar.r == 0x11 && w->fg_bar.g == 0x22 &&
              w->fg_bar.b == 0x33 && w->min_set && w->max_set,
              "theme: bar widget props recorded");

        w = trvm_theme_find(th, "rect");
        CHECK(w && w->wtype == TRVM_W_RECT && w->fill.r == 0xff &&
              w->fill.g == 0 && w->fill.b == 0 &&
              w->fallback == TRVM_FB_NA,
              "theme: rect widget props recorded");
    }
    trvm_theme_free(th);
}

/* Minimal theme: no background line -> defaults; defaults apply. */
static void test_theme_defaults(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-def", tmp_root());
    const char *txt = "[widgets]\n"
                       "t = type=text x=0 y=0 w=50 h=50 field=uptime\n";
    if (write_theme(dir, txt) != 0) {
        g_failures++;
        return;
    }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == 0, "theme: minimal theme loads");
    if (rc == 0) {
        CHECK(th->bg.kind == TRVM_BG_COLOR,
              "theme: default bg is a color");
        CHECK(th->bg.c1.r == 0x0d && th->bg.c1.g == 0x11 &&
              th->bg.c1.b == 0x17,
              "theme: default bg color is #0d1117");
        struct trvm_widget *w = trvm_theme_find(th, "t");
        CHECK(w && w->scale == 0 && w->align == TRVM_ALIGN_CENTER &&
              w->fallback == TRVM_FB_HIDE,
              "theme: widget defaults (scale auto, center, hide)");
    }
    trvm_theme_free(th);
}

static void test_theme_missing_file(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-none", tmp_root());
    /* Do not create theme.txt. */
    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
        g_failures++;
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_THEME_MISSING, "theme: missing theme.txt -> -20");
    trvm_theme_free(th);
}

static void test_theme_bad_color(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-badcol", tmp_root());
    const char *txt =
        "background = color #12345\n"  /* not 6 hex digits */
        "[widgets]\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_COLOR_BAD,
          "theme: bad background color -> -23");
    trvm_theme_free(th);
}

static void test_theme_unknown_field(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-badfield", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=0 y=0 w=10 h=10 field=no.such.field\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_FIELD_UNKNOWN,
          "theme: unknown widget field -> -22");
    trvm_theme_free(th);
}

/* Geometry violations: x+w > 100. */
static void test_theme_bad_geometry(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-badgeo", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=90 y=0 w=20 h=10 field=uptime\n";  /* 90+20=110 */
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_THEME_STRUCTURE,
          "theme: x+w > 100 -> -21");
    trvm_theme_free(th);
}

static void test_theme_duplicate_name(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-dup", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=0 y=0 w=10 h=10 field=uptime\n"
        "t = type=rect x=0 y=20 w=10 h=10 fill=#ffffff\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_THEME_STRUCTURE,
          "theme: duplicate widget name -> -21");
    trvm_theme_free(th);
}

/* Missing type= is a structure error. */
static void test_theme_missing_type(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-notype", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = x=0 y=0 w=10 h=10 field=uptime\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_THEME_STRUCTURE,
          "theme: missing type -> -21");
    trvm_theme_free(th);
}

static void test_theme_unknown_key(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-badkey", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=0 y=0 w=10 h=10 field=uptime notakey=1\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_WIDGET_PROP,
          "theme: unknown widget key -> -25");
    trvm_theme_free(th);
}

/* A bar widget with no field= is invalid. */
static void test_theme_bar_no_field(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-bar", tmp_root());
    const char *txt =
        "[widgets]\n"
        "b = type=bar x=0 y=0 w=10 h=10\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_WIDGET_PROP,
          "theme: bar without field -> -25");
    trvm_theme_free(th);
}

/* A rect widget without fill= is invalid. */
static void test_theme_rect_no_fill(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-rect", tmp_root());
    const char *txt =
        "[widgets]\n"
        "r = type=rect x=0 y=0 w=10 h=10\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_WIDGET_PROP,
          "theme: rect without fill -> -25");
    trvm_theme_free(th);
}

/* A text widget with both field= and text= is invalid (must be one). */
static void test_theme_text_both(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-txtboth", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=0 y=0 w=10 h=10 field=uptime text=\"hi\"\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_WIDGET_PROP,
          "theme: text widget with field AND text -> -25");
    trvm_theme_free(th);
}

/* A quoted literal (text with a space) parses correctly. */
static void test_theme_quoted_literal(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-quote", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=0 y=0 w=30 h=10 text=\"hello world\"\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == 0, "theme: quoted literal loads");
    if (rc == 0) {
        struct trvm_widget *w = trvm_theme_find(th, "t");
        CHECK(w && !strcmp(w->text, "hello world") && w->field[0] == '\0',
              "theme: quoted literal text recorded, field empty");
    }
    trvm_theme_free(th);
}

/* A unit= value is recorded on the widget. */
static void test_theme_unit_ok(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-unitok", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=0 y=0 w=10 h=10 field=net.rx_bps unit=mb\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == 0, "theme: unit=mb loads");
    if (rc == 0) {
        struct trvm_widget *w = trvm_theme_find(th, "t");
        CHECK(w && w->unit_set && !strcmp(w->unit, "mb"),
              "theme: unit=mb recorded on widget");
    }
    trvm_theme_free(th);
}

/* An unknown unit= value is a widget-property error. */
static void test_theme_unit_bad(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-unitbad", tmp_root());
    const char *txt =
        "[widgets]\n"
        "t = type=text x=0 y=0 w=10 h=10 field=net.rx_bps unit=mBs\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_WIDGET_PROP,
          "theme: unknown unit= -> -25");
    trvm_theme_free(th);
}

/* `clip =` lines are parsed into the video background's segment list. */
static void test_theme_clips(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-clips", tmp_root());
    const char *txt =
        "background = video /tmp/movie.mkv\n"
        "clip = 0 - 120\n"
        "clip = 2:00 - 2:30.5\n"
        "clip = 1:30:00 - 1:40:00\n"
        "font = mono.ttf\n"
        "[widgets]\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == 0, "theme: video bg with 3 clips loads");
    if (rc == 0) {
        CHECK(th->bg.kind == TRVM_BG_VIDEO &&
              th->bg.n_segs == 3,
              "theme: 3 segments recorded");
        CHECK(th->bg.seg_start[0] == 0.0 &&
              th->bg.seg_end[0] == 120.0,
              "theme: clip 0 = [0, 120) s");
        CHECK(th->bg.seg_start[1] == 120.0 &&
              th->bg.seg_end[1] == 150.5,
              "theme: clip 1 = [120, 150.5) s");
        CHECK(th->bg.seg_start[2] == 5400.0 &&
              th->bg.seg_end[2] == 6000.0,
              "theme: clip 2 = [5400, 6000) s (later in source, still last)");
        CHECK(th->font_set, "theme: font line after clips still parsed");
    }
    trvm_theme_free(th);
}

/* A video background with no `clip =` lines means the whole clip. */
static void test_theme_video_no_clips(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-noclips", tmp_root());
    const char *txt =
        "background = video /tmp/movie.mkv\n"
        "[widgets]\n"
        "t = type=text x=0 y=0 w=10 h=10 field=uptime\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == 0, "theme: video bg without clips loads");
    if (rc == 0) {
        CHECK(th->bg.n_segs == 0,
              "theme: no segments -> whole clip");
    }
    trvm_theme_free(th);
}

/* `clip =` lines without a video background are a structure error. */
static void test_theme_clip_no_video(void)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-clipbad", tmp_root());
    const char *txt =
        "background = color #102030\n"
        "clip = 0 - 60\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == TRVM_ERR_THEME_STRUCTURE,
          "theme: clip without video bg -> -21");
    trvm_theme_free(th);
}

/* Malformed clip lines are structure errors. */
static void test_theme_clip_bad(void)
{
    static const struct {
        const char *name;
        const char *line;
    } cases[] = {
        { "no-dash",      "clip = 90\n" },
        { "empty-sides",  "clip = -\n" },
        { "bad-start",    "clip = x - 90\n" },
        { "bad-end",      "clip = 0 - 9x\n" },
        { "end-before",   "clip = 120 - 60\n" },
        { "equal",        "clip = 60 - 60\n" },
        { "too-many",     "clip = 0 - 60\nclip = 0 - 60\nclip = 0 - 60\n"
                           "clip = 0 - 60\nclip = 0 - 60\nclip = 0 - 60\n"
                           "clip = 0 - 60\nclip = 0 - 60\nclip = 0 - 60\n"
                           "clip = 0 - 60\n" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s/theme-clipbad%zu", tmp_root(), i);
        char txt[256];
        snprintf(txt, sizeof txt,
                 "background = video /tmp/m.mkv\n%s"
                 "[widgets]\n"
                 "t = type=text x=0 y=0 w=10 h=10 field=uptime\n",
                 cases[i].line);
        if (write_theme(dir, txt) != 0) { g_failures++; return; }
        struct trvm_theme *th = NULL;
        char err[192];
        int rc = trvm_theme_load(dir, &th, err, sizeof err);
        char msg[96];
        snprintf(msg, sizeof msg, "theme: bad clip (%s) -> -21",
                 cases[i].name);
        CHECK(rc == TRVM_ERR_THEME_STRUCTURE, msg);
        trvm_theme_free(th);
    }
}

/* `fps =` takes a number from 1 to 100. */
static void test_theme_fps_range(void)
{
    static const struct { const char *fps; int ok; } cases[] = {
        { "1", 1 }, { "20", 1 }, { "29.97", 1 }, { "100", 1 },
        { "0.3", 0 }, { "0.99", 0 }, { "0", 0 }, { "-5", 0 },
        { "101", 0 }, { "nan", 0 }, { "inf", 0 }, { "20x", 0 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char dir[PATH_MAX], txt[160], msg[96], err[192];
        snprintf(dir, sizeof dir, "%s/theme-fps%zu", tmp_root(), i);
        snprintf(txt, sizeof txt, "background = video /tmp/m.mkv\n"
                 "fps = %s\n[widgets]\n", cases[i].fps);
        if (write_theme(dir, txt) != 0) { g_failures++; return; }
        struct trvm_theme *th = NULL;
        int rc = trvm_theme_load(dir, &th, err, sizeof err);
        snprintf(msg, sizeof msg, "theme: fps = %s %s", cases[i].fps,
                 cases[i].ok ? "loads" : "is rejected");
        CHECK(cases[i].ok ? rc == 0 : rc == TRVM_ERR_THEME_STRUCTURE, msg);
        trvm_theme_free(th);
    }
}

/* ------------------------------------------------------------------ */
/* Format-string safety (format= reaches printf)                        */
/* ------------------------------------------------------------------ */

static void test_format_validation(void)
{
    static const char *good[] = { "%.0f", "%.1f%%", "CPU %.0fC", "%5.2lf",
                                  "%e", "%-8g", "%%%f%%" };
    static const char *bad[]  = { "%s", "%d", "%n", "%.0f %.0f", "plain",
                                  "%*f", "%Lf", "%", "%.0f%" };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        char msg[96];
        snprintf(msg, sizeof msg, "format ok: \"%s\"", good[i]);
        CHECK(trvm_format_valid_number(good[i]), msg);
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char msg[96];
        snprintf(msg, sizeof msg, "format rejected: \"%s\"", bad[i]);
        CHECK(!trvm_format_valid_number(bad[i]), msg);
    }
    /* The renderer's last line of defense: an unsafe format falls back
     * to %.0f instead of reaching printf. */
    char out[64];
    CHECK(trvm_format_rate(12.6, "%s", NULL, out, sizeof out) &&
          !strcmp(out, "13"), "format_rate: unsafe format -> %.0f");
}

/* Load `txt` as a theme in a fresh fixture dir; returns the rc. */
static int load_txt(const char *name, const char *txt)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/%s", tmp_root(), name);
    if (write_theme(dir, txt) != 0)
        return 999;
    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    if (rc != 0 && th != NULL)
        rc = 998;              /* failure must leave *out NULL */
    trvm_theme_free(th);
    return rc;
}

static void test_theme_format_checked(void)
{
    CHECK(load_txt("fmt-s", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 field=cpu.percent "
                   "format=%s\n") == TRVM_ERR_WIDGET_PROP,
          "theme: format=%s on a numeric field -> -25");
    CHECK(load_txt("fmt-bar", "[widgets]\n"
                   "b = type=bar x=0 y=0 w=50 h=10 field=cpu.percent "
                   "overlay=yes format=%n\n") == TRVM_ERR_WIDGET_PROP,
          "theme: bar format=%n -> -25");
    CHECK(load_txt("fmt-time", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 field=time "
                   "format=\"%a %d %b\"\n") == 0,
          "theme: strftime format on the time field is allowed");
    CHECK(load_txt("fmt-ok", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 field=cpu.percent "
                   "format=\"CPU %.0f%%\"\n") == 0,
          "theme: literal text around one %f is allowed");
}

static void test_theme_strict_numbers(void)
{
    CHECK(load_txt("num-junk", "[widgets]\n"
                   "t = type=text x=10abc y=0 w=50 h=10 text=hi\n")
          == TRVM_ERR_THEME_STRUCTURE, "theme: x=10abc rejected");
    CHECK(load_txt("num-max", "[widgets]\n"
                   "b = type=bar x=0 y=0 w=50 h=10 field=cpu.percent "
                   "max=1e3x\n") == TRVM_ERR_WIDGET_PROP,
          "theme: max=1e3x rejected");
    CHECK(load_txt("num-scale", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 text=hi scale=2x\n")
          == TRVM_ERR_WIDGET_PROP, "theme: scale=2x rejected");
    CHECK(load_txt("num-frac", "[widgets]\n"
                   "t = type=text x=2.5 y=0 w=50 h=10 text=hi\n") == 0,
          "theme: fractional percent accepted");
}

static void test_theme_long_line(void)
{
    char txt[2048];
    int n = snprintf(txt, sizeof txt,
                     "[widgets]\nt = type=text x=0 y=0 w=50 h=10 text=\"");
    while (n < 1500)
        txt[n++] = 'a';
    snprintf(txt + n, sizeof txt - (size_t)n, "\"\n");
    CHECK(load_txt("long-line", txt) == TRVM_ERR_THEME_STRUCTURE,
          "theme: over-long line rejected (not split in two)");
}

/* ------------------------------------------------------------------ */
/* Disk I/O: only physical whole disks are summed                       */
/* ------------------------------------------------------------------ */

static void test_diskstats_whole_disks(void)
{
    char root[160], path[PATH_MAX];
    snprintf(root, sizeof root, "%s/sysblock", tmp_root());
    mkdir(root, 0700);
    /* Physical disks: sda, nvme0n1 (have a `device` entry). Virtual:
     * loop0, dm-0 (in /sys/block but no `device`). Partitions: not in
     * /sys/block at all. */
    static const char *phys[] = { "sda", "nvme0n1" };
    for (size_t i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s", root, phys[i]);
        mkdir(path, 0700);
        snprintf(path, sizeof path, "%s/%s/device", root, phys[i]);
        write_file(path, "");
    }
    static const char *virt[] = { "loop0", "dm-0" };
    for (size_t i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s", root, virt[i]);
        mkdir(path, 0700);
    }
    /* major minor name reads rmerged rsect rms writes wmerged wsect ... */
    const char *stats =
        "   8       0 sda 10 0 1000 0 20 0 2000 0 0 0 0\n"
        "   8       1 sda1 5 0 600 0 10 0 1200 0 0 0 0\n"
        "   8       2 sda2 5 0 400 0 10 0 800 0 0 0 0\n"
        " 259       0 nvme0n1 1 0 100 0 2 0 200 0 0 0 0\n"
        " 259       1 nvme0n1p1 1 0 100 0 2 0 200 0 0 0 0\n"
        "   7       0 loop0 1 0 5000 0 0 0 0 0 0 0 0\n"
        " 253       0 dm-0 1 0 900 0 1 0 1900 0 0 0 0\n";
    char sp[PATH_MAX];
    snprintf(sp, sizeof sp, "%s/diskstats", tmp_root());
    write_file(sp, stats);

    unsigned long long rd = 0, wr = 0;
    int ok = trvm_diskstats_sum(sp, root, &rd, &wr);
    CHECK(ok && rd == 1100 && wr == 2200,
          "diskstats: whole physical disks only (no partitions/loop/dm)");
}

static void test_netdev_physical_only(void)
{
    char root[160], path[PATH_MAX];
    snprintf(root, sizeof root, "%s/sysnet", tmp_root());
    mkdir(root, 0700);
    static const char *phys[] = { "enp3s0", "wlan0" };
    for (size_t i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s/device", root, phys[i]);
        write_file(path, "");
    }
    static const char *virt[] = { "lo", "docker0", "veth1a2b", "tun0" };
    for (size_t i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", root, virt[i]);
        mkdir(path, 0700);
    }
    const char *netdev =
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
        "    lo: 9000 1 0 0 0 0 0 0 9000 1 0 0 0 0 0 0\n"
        "enp3s0: 1000 1 0 0 0 0 0 0 100 1 0 0 0 0 0 0\n"
        " wlan0: 20 1 0 0 0 0 0 0 2 1 0 0 0 0 0 0\n"
        "docker0: 500 1 0 0 0 0 0 0 50 1 0 0 0 0 0 0\n"
        "veth1a2b: 500 1 0 0 0 0 0 0 50 1 0 0 0 0 0 0\n"
        "  tun0: 700 1 0 0 0 0 0 0 70 1 0 0 0 0 0 0\n";
    char np[PATH_MAX];
    snprintf(np, sizeof np, "%s/netdev", tmp_root());
    write_file(np, netdev);
    unsigned long long rx = 0, tx = 0;
    int ok = trvm_netdev_sum(np, root, &rx, &tx);
    CHECK(ok && rx == 1020 && tx == 102,
          "netdev: physical NICs only (no lo/bridge/veth/tun)");
}

/* ------------------------------------------------------------------ */
/* Image background: decode + cover-scale (render.c)                    */
/* ------------------------------------------------------------------ */

static void test_render_image_background(void)
{
    char dir[160], img[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/theme-img", tmp_root());
    if (write_theme(dir, "background = image background.jpg\n[widgets]\n")
            != 0) {
        g_failures++;
        return;
    }
    /* A small 200x100 landscape source (so the cover scale upsamples):
     * left half RED, right half BLUE. Cover-scaling to 480x854 takes the
     * middle ~56 source columns, so the screen's left half is red and
     * its right half blue. */
    const int sw = 200, sh = 100;
    uint8_t *src = malloc((size_t)sw * sh * 3);
    if (!src) { g_failures++; return; }
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++)
            px_put(src, sw, x, y, x < sw / 2 ? 255 : 0, 0,
                   x < sw / 2 ? 0 : 255);
    snprintf(img, sizeof img, "%s/background.jpg", dir);
    write_jpeg_file(img, src, sw, sh);
    free(src);

    struct trvm_theme *th = NULL;
    char err[192];
    int rc = trvm_theme_load(dir, &th, err, sizeof err);
    CHECK(rc == 0, "render: image theme loads");
    if (rc != 0)
        return;
    struct trvm_render *r = NULL;
    rc = trvm_render_open(&r, th);
    CHECK(rc == 0, "render: background.jpg decodes (no libjpeg exit)");
    if (rc == 0) {
        uint8_t *frame = malloc((size_t)PW * PH * 3);
        struct trvm_snap snap;
        memset(&snap, 0, sizeof snap);
        if (frame && trvm_render_frame(r, &snap, frame) == 0) {
            int cr, cg, cb;
            block_mean(frame, PW, 40, 400, 16, &cr, &cg, &cb);
            CHECK(near(cr, 255) && near(cb, 0),
                  "render: cover-scaled left half is red");
            block_mean(frame, PW, PW - 56, 400, 16, &cr, &cg, &cb);
            CHECK(near(cr, 0) && near(cb, 255),
                  "render: cover-scaled right half is blue");
            block_mean(frame, PW, 40, 4, 16, &cr, &cg, &cb);
            CHECK(near(cr, 255), "render: image fills to the top edge");
            block_mean(frame, PW, PW - 56, PH - 20, 16, &cr, &cg, &cb);
            CHECK(near(cb, 255), "render: image fills to the bottom edge");
        } else {
            CHECK(0, "render: frame rendered");
        }
        free(frame);
        trvm_render_close(r);
    }
    trvm_theme_free(th);

    /* A corrupt background.jpg is an error code, not a process exit. */
    write_file(img, "not a jpeg");
    th = NULL;
    rc = trvm_theme_load(dir, &th, err, sizeof err);
    struct trvm_render *r2 = NULL;
    CHECK(rc == 0 && trvm_render_open(&r2, th) == TRVM_ERR_BG_IMAGE,
          "render: corrupt background.jpg -> -24");
    trvm_theme_free(th);
}

/* A theme with a background picture paints its never-changing widgets
 * into the picture once. Its frames must still come out exactly as if
 * every widget were painted in theme order, for every order the theme
 * can put static and changing widgets in. */
static void test_render_baked_widgets(void)
{
    static const char *widgets =
        /* static, before anything else: baked */
        "p1  = type=rect x=5 y=5 w=90 h=20 fill=#203040 opacity=60\n"
        "l1  = type=text x=6 y=6 w=40 h=6 text=\"Label one\"\n"
        /* changing */
        "v1  = type=text x=50 y=6 w=40 h=6 field=cpu.percent format=%.0f%%\n"
        /* static, over the changing text before it: must stay on top */
        "p2  = type=rect x=60 y=4 w=20 h=10 fill=#ff0000 opacity=50\n"
        /* static, over that unbaked rect: must stay on top of it too */
        "l2  = type=text x=62 y=5 w=16 h=4 text=\"Top\" fg=#00ff00\n"
        /* static, clear of every changing widget: baked */
        "p3  = type=rect x=5 y=40 w=90 h=30 fill=#000000 opacity=70\n"
        "l3  = type=text x=8 y=42 w=30 h=5 text=\"Mem\"\n"
        /* changing: a bar with overlay text, a second value */
        "b1  = type=bar x=40 y=42 w=50 h=5 field=mem.percent overlay=yes\n"
        "v2  = type=text x=8 y=50 w=80 h=8 field=time format=%H:%M:%S\n"
        /* static, right under the bar with overlay text: left unbaked */
        "l4  = type=text x=40 y=47.5 w=50 h=3 text=\"under the bar\"\n";
    char dir[160], dir0[160], img[PATH_MAX], txt[2048], err[192];
    snprintf(dir, sizeof dir, "%s/theme-bake", tmp_root());
    snprintf(dir0, sizeof dir0, "%s/theme-bake0", tmp_root());
    snprintf(txt, sizeof txt, "background = image background.jpg\n[widgets]\n%s",
             widgets);

    /* A background with detail, so a wrong blend shows. */
    const int sw = 240, sh = 427;
    uint8_t *src = malloc((size_t)sw * sh * 3);
    uint8_t *bg = malloc((size_t)PW * PH * 3);
    uint8_t *want = malloc((size_t)PW * PH * 3);
    uint8_t *got = malloc((size_t)PW * PH * 3);
    struct trvm_theme *th0 = NULL, *tha = NULL, *thb = NULL;
    struct trvm_render *r0 = NULL, *ra = NULL, *rb = NULL;
    if (!src || !bg || !want || !got) {
        g_failures++;
        goto out;
    }
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++)
            px_put(src, sw, x, y, (uint8_t)(x + y), (uint8_t)(x * 2),
                   (uint8_t)(255 - y / 2));
    int ok = write_theme(dir, txt) == 0 &&
             write_theme(dir0, "background = image background.jpg\n"
                               "[widgets]\n") == 0;
    snprintf(img, sizeof img, "%s/background.jpg", dir);
    ok = ok && write_jpeg_file(img, src, sw, sh) == 0;
    snprintf(img, sizeof img, "%s/background.jpg", dir0);
    ok = ok && write_jpeg_file(img, src, sw, sh) == 0;
    ok = ok && trvm_theme_load(dir0, &th0, err, sizeof err) == 0 &&
         trvm_render_open(&r0, th0) == 0 &&
         trvm_theme_load(dir, &tha, err, sizeof err) == 0 &&
         trvm_render_open(&ra, tha) == 0 &&
         trvm_theme_load(dir, &thb, err, sizeof err) == 0 &&
         trvm_render_open(&rb, thb) == 0;
    if (!ok) {
        CHECK(0, "baked widgets: fixtures build");
        goto out;
    }
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    /* The bare background: what a theme without widgets draws. */
    trvm_render_frame(r0, &snap, bg);

    int same = 1;
    for (int step = 0; step < 4 && same; step++) {
        memset(&snap, 0, sizeof snap);
        snap.seq = (unsigned long)step + 1;
        snap.have_cpu_pct = step != 2;          /* the text goes away once */
        snap.cpu_pct = 7.0 + 31.0 * step;
        snap.have_mem_pct = 1;
        snap.mem_pct = 20.0 + 25.0 * step;
        snap.have_time = 1;
        snap.time_tm.tm_hour = 12;
        snap.time_tm.tm_min = 34;
        snap.time_tm.tm_sec = 50 + step;
        /* Every widget in theme order, over the bare background... */
        memcpy(want, bg, (size_t)PW * PH * 3);
        trvm_render_widgets(rb, &snap, want);
        /* ...against the frame as the daemon draws it. */
        trvm_render_frame(ra, &snap, got);
        same = memcmp(want, got, (size_t)PW * PH * 3) == 0;
    }
    CHECK(same, "baked widgets: frames equal every widget painted in "
                "theme order");
out:
    trvm_render_close(r0);
    trvm_render_close(ra);
    trvm_render_close(rb);
    trvm_theme_free(th0);
    trvm_theme_free(tha);
    trvm_theme_free(thb);
    free(src);
    free(bg);
    free(want);
    free(got);
}

/* ------------------------------------------------------------------ */
/* Widget overlay (video fast path) == painting widgets over the frame  */
/* ------------------------------------------------------------------ */

static void test_overlay_matches_direct_render(void)
{
    char dir[160];
    snprintf(dir, sizeof dir, "%s/theme-overlay", tmp_root());
    /* Every paint kind: opaque rect, plain (coverage-blended) text,
     * boxed text, text stacked on a rect, a bar with a split overlay,
     * a literal with non-ASCII text, and a clock. */
    const char *txt =
        "background = video /nonexistent.mp4\n"
        "[widgets]\n"
        "panel = type=rect x=0 y=0 w=100 h=10 fill=#203040\n"
        "title = type=text x=0 y=0 w=100 h=10 text=\"Overlay ÄÖ\" fg=#f0e0d0\n"
        "cpu   = type=text x=5 y=20 w=60 h=8 field=cpu.percent "
        "format=\"%.1f%%\" fg=#4cd787 align=left\n"
        "boxed = type=text x=10 y=40 w=50 h=6 field=mem.percent bg=#101010 "
        "fg=#ffffff\n"
        "bar   = type=bar x=5 y=60 w=90 h=7 field=cpu.percent overlay=yes "
        "fg_bar=#000000 fg_bar_track=#ffffff\n"
        "clock = type=text x=20 y=80 w=60 h=10 field=time fg=#ff8800\n";
    if (write_theme(dir, txt) != 0) { g_failures++; return; }

    struct trvm_theme *th = NULL;
    char err[192];
    if (trvm_theme_load(dir, &th, err, sizeof err) != 0) {
        CHECK(0, "overlay: theme loads");
        return;
    }
    struct trvm_render *r = NULL;
    if (trvm_render_open(&r, th) != 0) {
        CHECK(0, "overlay: renderer opens");
        trvm_theme_free(th);
        return;
    }

    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    snap.have_cpu_pct = 1; snap.cpu_pct = 42.7;
    snap.have_mem_pct = 1; snap.mem_pct = 63.0;
    trvm_snap_refresh_clock(&snap);

    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    uint8_t *bgw  = malloc(n);   /* a "video frame", wire layout     */
    uint8_t *fast = malloc(n);   /* overlay path result, wire layout */
    uint8_t *ref  = malloc(n);   /* reference, portrait layout       */
    if (!bgw || !fast || !ref) {
        g_failures++;
        goto out;
    }
    /* A busy background so every blend weight matters. */
    for (int y = 0; y < TRVM_WIRE_H; y++)
        for (int x = 0; x < TRVM_WIRE_W; x++) {
            uint8_t *p = bgw + ((size_t)y * TRVM_WIRE_W + x) * 3;
            p[0] = (uint8_t)(x * 3 + y);
            p[1] = (uint8_t)(y * 5 + (x >> 2));
            p[2] = (uint8_t)((x ^ y) * 7);
        }

    /* Reference: rotate the frame upright, paint the widgets directly. */
    for (int pr = 0; pr < PH; pr++)
        for (int pc = 0; pc < PW; pc++)
            memcpy(ref + ((size_t)pr * PW + pc) * 3,
                   bgw + ((size_t)pc * TRVM_WIRE_W + (PH - 1 - pr)) * 3, 3);
    trvm_render_widgets(r, &snap, ref);

    /* Fast path: overlay blended onto the wire-layout frame. */
    memcpy(fast, bgw, n);
    CHECK(trvm_render_update_overlay(r, &snap) == 0, "overlay: builds");
    trvm_render_apply_overlay(r, fast);

    int maxdiff = 0;
    size_t changed = 0, untouched_bad = 0;
    /* Portrait rows 30%..38% and 91%..100% hold no widget. */
    const int gap_a0 = PH * 30 / 100, gap_a1 = PH * 38 / 100;
    const int gap_b0 = PH * 91 / 100;
    for (int y = 0; y < TRVM_WIRE_H; y++)
        for (int x = 0; x < TRVM_WIRE_W; x++) {
            const uint8_t *f = fast + ((size_t)y * TRVM_WIRE_W + x) * 3;
            const uint8_t *o = bgw + ((size_t)y * TRVM_WIRE_W + x) * 3;
            const uint8_t *e = ref + ((size_t)(PH - 1 - x) * PW + y) * 3;
            int pixel_changed = memcmp(e, o, 3) != 0;
            changed += pixel_changed;
            const int prow = PH - 1 - x;
            const int in_gap = (prow >= gap_a0 && prow < gap_a1) ||
                               prow >= gap_b0;
            if (in_gap && memcmp(f, o, 3) != 0)
                untouched_bad++;
            for (int c = 0; c < 3; c++) {
                int d = abs((int)f[c] - (int)e[c]);
                if (d > maxdiff) maxdiff = d;
            }
        }
    char msg[96];
    snprintf(msg, sizeof msg,
             "overlay: matches direct render (max diff %d <= 2)", maxdiff);
    CHECK(maxdiff <= 2, msg);
    CHECK(changed > 10000, "overlay: widgets actually drew something");
    CHECK(untouched_bad == 0,
          "overlay: rows without widgets are left exactly as decoded");

    /* A data change must rebuild the overlay. */
    snap.cpu_pct = 7.0;
    memcpy(fast, bgw, n);
    trvm_render_update_overlay(r, &snap);
    trvm_render_apply_overlay(r, fast);
    memcpy(ref, fast, n);                 /* keep the new result */
    snap.cpu_pct = 42.7;
    memcpy(fast, bgw, n);
    trvm_render_update_overlay(r, &snap);
    trvm_render_apply_overlay(r, fast);
    CHECK(memcmp(ref, fast, n) != 0, "overlay: rebuilt when data changes");

out:
    free(bgw);
    free(fast);
    free(ref);
    trvm_render_close(r);
    trvm_theme_free(th);
}

/* ------------------------------------------------------------------ */
/* Coefficient-level splice (the widgets-over-video fast path)          */
/* ------------------------------------------------------------------ */

static double psnr(const uint8_t *a, const uint8_t *b, size_t n)
{
    double se = 0;
    for (size_t i = 0; i < n; i++) {
        const double d = (double)a[i] - (double)b[i];
        se += d * d;
    }
    return se == 0 ? 99.0 : 10.0 * log10(255.0 * 255.0 * (double)n / se);
}

/* Load `txt` as a video theme and open a renderer on the theme. */
static int open_overlay_theme(const char *name, const char *txt,
                              struct trvm_theme **th, struct trvm_render **r)
{
    char dir[160], err[192];
    snprintf(dir, sizeof dir, "%s/%s", tmp_root(), name);
    if (write_theme(dir, txt) != 0 ||
        trvm_theme_load(dir, th, err, sizeof err) != 0)
        return -1;
    if (trvm_render_open(r, *th) != 0) {
        trvm_theme_free(*th);
        *th = NULL;
        *r = NULL;
        return -1;
    }
    return 0;
}

/* Boxes keep their decimals: h=3.6 is 3.6% of the height, a 0.1%
 * hairline draws one pixel, and boxes that tile in percent tile in pixels
 * (no gap, no overlap), with 33.3 + 66.7 accepted as 100. */
static int count_rows(const uint8_t *buf, int col, uint8_t red)
{
    int n = 0;
    for (int y = 0; y < PH; y++)
        if (buf[((size_t)y * PW + col) * 3] == red)
            n++;
    return n;
}

static void test_fractional_boxes(void)
{
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    uint8_t *buf = malloc((size_t)PW * PH * 3);
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    if (!buf) { g_failures++; return; }

    int rc = open_overlay_theme("frac-boxes",
        "background = color #000000\n[widgets]\n"
        "a = type=rect fill=#100000 x=0 y=0 w=10 h=3.6\n"
        "b = type=rect fill=#200000 x=20 y=50 w=10 h=0.1\n"
        "c = type=rect fill=#300000 x=0 y=80 w=33.3 h=5\n"
        "d = type=rect fill=#400000 x=33.3 y=80 w=33.4 h=5\n"
        "e = type=rect fill=#500000 x=66.7 y=80 w=33.3 h=5\n"
        "f = type=rect fill=#600000 x=33.3 y=90 w=66.7 h=2\n",
        &th, &r);
    CHECK(rc == 0, "boxes: decimal x/y/w/h and 33.3 + 66.7 = 100 load");
    if (rc != 0 || trvm_render_frame(r, &snap, buf) != 0) {
        g_failures++;
        goto out;
    }
    /* 3.6% of 854 = 30.7 -> 31 px (whole-percent rounding gave 34). */
    CHECK(count_rows(buf, 5, 0x10) == 31,
          "boxes: h=3.6 is 31 px tall (not rounded to 4%)");
    CHECK(count_rows(buf, 100, 0x20) == 1,
          "boxes: h=0.1 is a one-pixel hairline");
    int y = (int)(0.82 * PH), gaps = 0, edges = 0;
    uint8_t prev = 0;
    for (int x = 0; x < PW; x++) {
        uint8_t v = buf[((size_t)y * PW + x) * 3];
        if (v < 0x30 || v > 0x50)
            gaps++;
        if (x > 0 && v != prev)
            edges++;
        prev = v;
    }
    CHECK(gaps == 0 && edges == 2,
          "boxes: thirds (33.3 / 33.4 / 33.3) tile the width exactly");
    CHECK(buf[((size_t)(0.91 * PH) * PW + (PW - 1)) * 3] == 0x60,
          "boxes: x=33.3 w=66.7 reaches the right edge");
out:
    trvm_render_close(r);
    trvm_theme_free(th);
    free(buf);
}

/* Fonts by name or file: names go through fontconfig, a missing
 * absolute path finds the same file installed elsewhere, relative files
 * live in the theme folder. Needs DejaVu installed (a build dependency). */
static int ends_with(const char *s, const char *suffix)
{
    size_t ls = strlen(s), lx = strlen(suffix);
    return ls >= lx && strcmp(s + ls - lx, suffix) == 0;
}

/* A photo's EXIF orientation tag is honored: the decoder returns the
 * picture upright. The fixture is 48x32 with one color per quarter, and
 * each orientation moves the quarters to known corners. */
static void test_jpeg_exif_orientation(void)
{
    enum { TL, TR, BL, BR };
    static const uint8_t color[4][3] = {
        { 255, 0, 0 }, { 0, 0, 255 }, { 0, 255, 0 }, { 255, 255, 255 },
    };
    /* For each orientation: which stored quarter shows at the upright
     * picture's top left, top right, bottom left, bottom right. */
    static const int expect[9][4] = {
        { 0 },
        { TL, TR, BL, BR },   /* 1: stored upright           */
        { TR, TL, BR, BL },   /* 2: mirrored left to right   */
        { BR, BL, TR, TL },   /* 3: half turn                */
        { BL, BR, TL, TR },   /* 4: mirrored top to bottom   */
        { TL, BL, TR, BR },   /* 5: flipped over a diagonal  */
        { BL, TL, BR, TR },   /* 6: quarter turn             */
        { BR, TR, BL, TL },   /* 7: the other diagonal       */
        { TR, BR, TL, BL },   /* 8: quarter turn, other way  */
    };
    const int sw = 48, sh = 32;
    uint8_t src[48 * 32 * 3];
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            const uint8_t *c = color[(y >= sh / 2) * 2 + (x >= sw / 2)];
            px_put(src, sw, x, y, c[0], c[1], c[2]);
        }
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/exif.jpg", tmp_root());

    for (int o = 1; o <= 8; o++) {
        /* "Exif\0\0", then a TIFF file with one directory entry: tag
         * 0x0112 (orientation), type 3 (SHORT), count 1, the value.
         * Odd orientations are written little-endian ("II"), even ones
         * big-endian ("MM"), so both byte orders are read. */
        const uint8_t le[] = { 'E','x','i','f',0,0, 'I','I',42,0, 8,0,0,0,
                               1,0, 0x12,0x01, 3,0, 1,0,0,0,
                               (uint8_t)o,0,0,0, 0,0,0,0 };
        const uint8_t be[] = { 'E','x','i','f',0,0, 'M','M',0,42, 0,0,0,8,
                               0,1, 0x01,0x12, 0,3, 0,0,0,1,
                               0,(uint8_t)o,0,0, 0,0,0,0 };
        write_jpeg_file_app1(path, src, sw, sh, (o & 1) ? le : be,
                             sizeof le);
        uint8_t *px = NULL;
        int w = 0, h = 0;
        int ok = trvm_jpeg_decode_file(path, &px, &w, &h) == 0 &&
                 w == (o >= 5 ? sh : sw) && h == (o >= 5 ? sw : sh);
        for (int q = 0; ok && q < 4; q++) {
            int r, g, b;
            block_mean(px, w, (q & 1) ? w * 3 / 4 - 3 : w / 4 - 3,
                       (q & 2) ? h * 3 / 4 - 3 : h / 4 - 3, 6, &r, &g, &b);
            const uint8_t *c = color[expect[o][q]];
            ok = near(r, c[0]) && near(g, c[1]) && near(b, c[2]);
        }
        char msg[64];
        snprintf(msg, sizeof msg, "jpeg: EXIF orientation %d is upright", o);
        CHECK(ok, msg);
        free(px);
    }

    /* No EXIF block, and a broken one (the directory offset points past
     * the block): the picture comes back as stored. */
    const uint8_t bad[] = { 'E','x','i','f',0,0, 'I','I',42,0, 0xF0,0,0,0,
                            1,0, 0x12,0x01, 3,0, 1,0,0,0, 6,0,0,0 };
    for (int broken = 0; broken < 2; broken++) {
        write_jpeg_file_app1(path, src, sw, sh, broken ? bad : NULL,
                             sizeof bad);
        uint8_t *px = NULL;
        int w = 0, h = 0, r = 0, g = 0, b = 0;
        int ok = trvm_jpeg_decode_file(path, &px, &w, &h) == 0 &&
                 w == sw && h == sh;
        if (ok)
            block_mean(px, w, w / 4 - 3, h / 4 - 3, 6, &r, &g, &b);
        CHECK(ok && near(r, 255) && near(g, 0) && near(b, 0),
              broken ? "jpeg: a broken EXIF block leaves the picture as stored"
                     : "jpeg: no EXIF block leaves the picture as stored");
        free(px);
    }
}

/* A clip's rotation angle becomes one of the four turns the engine does.
 * ffmpeg reports a half turn as -180, which once fell through to the
 * quarter-turn code and scrambled the picture. */
static void test_video_rotation_tag(void)
{
    static const struct { double deg; int tag; } cases[] = {
        { 0, 0 }, { 90, 90 }, { -90, -90 }, { 180, 180 }, { -180, 180 },
        { 270, -90 }, { -270, 90 }, { 360, 0 }, { 89.6, 90 },
        { -179.5, 180 }, { 45, 0 }, { 100, 0 }, { NAN, 0 },
    };
    int ok = 1;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (trvm_video_rotation_tag(cases[i].deg) != cases[i].tag) {
            fprintf(stdout, "      angle %g gave %d, expected %d\n",
                    cases[i].deg, trvm_video_rotation_tag(cases[i].deg),
                    cases[i].tag);
            ok = 0;
        }
    CHECK(ok, "video: rotation angles map to 0, 90, 180 or -90");
}

/* Write a small MJPEG-in-Matroska clip (64x48, a different gray per
 * frame) whose frame i has the timestamp pts_ms[i]. Returns 0, or -1 when
 * this ffmpeg build can't write one (the caller then skips its checks). */
static int write_test_clip(const char *path, const int *pts_ms, int n)
{
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    AVFormatContext *oc = NULL;
    AVCodecContext *enc = NULL;
    AVFrame *fr = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    AVStream *st = NULL;
    int ok = -1, header = 0;

    if (!codec || !fr || !pkt ||
        avformat_alloc_output_context2(&oc, NULL, "matroska", path) < 0 ||
        !oc || !(st = avformat_new_stream(oc, NULL)) ||
        !(enc = avcodec_alloc_context3(codec)))
        goto done;
    enc->width = 64;
    enc->height = 48;
    enc->pix_fmt = AV_PIX_FMT_YUVJ420P;
    enc->time_base = (AVRational){ 1, 1000 };
    if (oc->oformat->flags & AVFMT_GLOBALHEADER)
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(enc, codec, NULL) < 0 ||
        avcodec_parameters_from_context(st->codecpar, enc) < 0)
        goto done;
    st->time_base = enc->time_base;
    st->avg_frame_rate = (AVRational){ 30, 1 };
    if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0 ||
        avformat_write_header(oc, NULL) < 0)
        goto done;
    header = 1;
    fr->format = enc->pix_fmt;
    fr->width = enc->width;
    fr->height = enc->height;
    if (av_frame_get_buffer(fr, 0) < 0)
        goto done;
    for (int i = 0; i <= n; i++) {          /* i == n drains the encoder */
        if (i < n) {
            if (av_frame_make_writable(fr) < 0)
                goto done;
            memset(fr->data[0], 40 + i * 6, (size_t)fr->linesize[0] * 48);
            memset(fr->data[1], 128, (size_t)fr->linesize[1] * 24);
            memset(fr->data[2], 128, (size_t)fr->linesize[2] * 24);
            fr->pts = pts_ms[i];
        }
        if (avcodec_send_frame(enc, i < n ? fr : NULL) < 0)
            goto done;
        while (avcodec_receive_packet(enc, pkt) == 0) {
            av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
            pkt->stream_index = st->index;
            if (av_interleaved_write_frame(oc, pkt) < 0)
                goto done;
        }
    }
    ok = 0;
done:
    if (header && av_write_trailer(oc) < 0)
        ok = -1;
    if (oc && oc->pb)
        avio_closep(&oc->pb);
    avformat_free_context(oc);
    avcodec_free_context(&enc);
    av_frame_free(&fr);
    av_packet_free(&pkt);
    return ok;
}

static double test_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Each cached frame stays on screen for as long as the clip shows the
 * frame, and a frame held for long is handed out again meanwhile. */
static void test_video_frame_times(void)
{
    char path[PATH_MAX], err[160];
    const double ms = 1e6;   /* nanoseconds */

    /* A clip with a changing frame rate: one frame held for 3 seconds,
     * then five frames 1/30 s apart. Every frame once got the same share
     * of the clip's length, so the held frame flashed by. */
    static const int vfr[] = { 0, 3000, 3033, 3067, 3100, 3133 };
    snprintf(path, sizeof path, "%s/vfr.mkv", tmp_root());
    if (write_test_clip(path, vfr, 6) != 0) {
        fprintf(stdout, "skip: this ffmpeg can't write the test clip\n");
        return;
    }
    struct trvm_video *v = NULL;
    int rc = trvm_video_open(path, NULL, NULL, 0, 0.0, NULL, NULL, NULL,
                             &v, err, sizeof err);
    CHECK(rc == 0 && trvm_video_frame_count(v) == 6,
          "video: a clip with a changing frame rate opens, all 6 frames");
    if (rc == 0) {
        CHECK(fabs((double)trvm_video_frame_ns(v, 0) - 3000 * ms) < 2 * ms,
              "video: the frame held for 3 s stays up for 3 s");
        int ok = 1;
        for (size_t i = 1; i < 5; i++)
            if (fabs((double)trvm_video_frame_ns(v, i) - 33.5 * ms) > 2 * ms)
                ok = 0;
        CHECK(ok, "video: the frames 1/30 s apart stay up for 1/30 s");
        CHECK(trvm_video_frame_ns(v, 5) >= 1 * ms &&
              trvm_video_frame_ns(v, 5) <= 1000 * ms,
              "video: the last frame gets a sane time");

        /* The held frame is handed out again after half a second (the
         * screen shows its logo if nothing arrives for a couple of
         * seconds), not only once its 3 seconds are over. */
        const uint8_t *j0 = NULL, *j1 = NULL;
        size_t l0 = 0, l1 = 0;
        int p0 = trvm_video_present_frame(v, NULL, &j0, &l0);
        const double t0 = test_now_s();
        int p1 = trvm_video_present_frame(v, NULL, &j1, &l1);
        const double waited = test_now_s() - t0;
        CHECK(p0 == 0 && p1 == 0 && j0 && j1 == j0 && l1 == l0,
              "video: a held frame is handed out again");
        CHECK(waited > 0.4 && waited < 2.0,
              "video: the wait for a held frame is about half a second");
    }
    trvm_video_close(v);

    /* A steady 30 fps clip thinned to fps = 10: about a third of the
     * frames, each up for a tenth of a second, the clip's length in all. */
    int cfr[30];
    for (int i = 0; i < 30; i++)
        cfr[i] = (i * 1000 + 15) / 30;
    snprintf(path, sizeof path, "%s/cfr.mkv", tmp_root());
    v = NULL;
    if (write_test_clip(path, cfr, 30) != 0 ||
        trvm_video_open(path, NULL, NULL, 0, 10.0, NULL, NULL, NULL,
                        &v, err, sizeof err) != 0) {
        CHECK(0, "video: the steady test clip opens");
        return;
    }
    const size_t n = trvm_video_frame_count(v);
    double total = 0.0;
    int even = 1;
    for (size_t i = 0; i < n; i++) {
        const double d = (double)trvm_video_frame_ns(v, i);
        total += d;
        if (fabs(d - 100 * ms) > 6 * ms)
            even = 0;
    }
    CHECK(n >= 9 && n <= 11, "video: fps = 10 keeps a third of 30 fps");
    CHECK(even, "video: thinned frames each stay up for a tenth of a second");
    CHECK(total > 930 * ms && total < 1070 * ms,
          "video: the thinned clip still plays for its own length");
    trvm_video_close(v);
}

static void test_font_find(void)
{
    char path[PATH_MAX], dir[PATH_MAX], file[PATH_MAX + 16];

    CHECK(trvm_font_find("DejaVu Sans:bold", NULL, path, sizeof path, NULL) == 0 &&
          ends_with(path, "/DejaVuSans-Bold.ttf"),
          "font: name \"DejaVu Sans:bold\" -> DejaVuSans-Bold.ttf");
    CHECK(trvm_font_find("DejaVu Sans Mono", NULL, path, sizeof path, NULL) == 0 &&
          ends_with(path, "/DejaVuSansMono.ttf"),
          "font: name \"DejaVu Sans Mono\" -> DejaVuSansMono.ttf");
    CHECK(trvm_font_find("/no/such/dir/DejaVuSans.ttf", NULL, path,
                         sizeof path, NULL) == 0 &&
          ends_with(path, "/DejaVuSans.ttf") && access(path, R_OK) == 0,
          "font: a missing absolute path finds the same file installed elsewhere");
    CHECK(trvm_font_find("/no/such/dir/NoSuchFontAnywhere.ttf", NULL, path,
                         sizeof path, NULL) != 0,
          "font: a missing file that isn't installed anywhere is an error");
    CHECK(trvm_font_find("Surely Not An Installed Family", NULL, path,
                         sizeof path, NULL) == 0 && access(path, R_OK) == 0,
          "font: an uninstalled family falls back to fontconfig's match");

    /* A font file in the theme folder, by relative name. */
    snprintf(dir, sizeof dir, "%s/font-theme", tmp_root());
    snprintf(file, sizeof file, "%s/mine.ttf", dir);
    char src[PATH_MAX];
    int ok = trvm_font_find("DejaVu Serif", NULL, src, sizeof src, NULL) == 0 &&
             mkdir(dir, 0700) == 0 && symlink(src, file) == 0;
    CHECK(ok && trvm_font_find("mine.ttf", dir, path, sizeof path, NULL) == 0 &&
          strcmp(path, file) == 0,
          "font: a relative file is found in the theme folder");
    CHECK(trvm_font_find("missing.ttf", dir, path, sizeof path, NULL) != 0,
          "font: a relative file that isn't there is an error");

    /* Quoted and unquoted names in a theme, theme-wide and per widget. */
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    int rc;
    rc = open_overlay_theme("font-names2",
        "background = color #000000\n"
        "font = \"DejaVu Sans:bold\"\n[widgets]\n"
        "a = type=text text=Hi x=0 y=0 w=50 h=10\n"
        "b = type=text text=Hi font=\"DejaVu Serif\" x=50 y=0 w=50 h=10\n",
        &th, &r);
    CHECK(rc == 0 && !strcmp(th->font, "DejaVu Sans:bold"),
          "font: quoted theme font and widget font names load and render");
    trvm_render_close(r);
    trvm_theme_free(th);
}

/* The video cache limit follows the system's memory: the smallest
 * of 1 GiB, a quarter of all memory and half of the available memory,
 * but at least 32 MiB. Inputs are kB, as /proc/meminfo reports them. */
static void test_video_cache_limit(void)
{
    const unsigned long long GB = 1024ULL * 1024;      /* in kB */
    const size_t MiB = 1024 * 1024;
    CHECK(trvm_video_cache_limit_for(64 * GB, 40 * GB) == 1024 * MiB,
          "video cache limit: 64 GB machine -> 1 GiB ceiling");
    CHECK(trvm_video_cache_limit_for(2 * GB, 3 * GB / 2) == 512 * MiB,
          "video cache limit: 2 GB machine -> a quarter, 512 MiB");
    CHECK(trvm_video_cache_limit_for(8 * GB, 600 * 1024) == 300 * MiB,
          "video cache limit: 600 MB available -> half, 300 MiB");
    CHECK(trvm_video_cache_limit_for(256 * 1024, 50 * 1024) == 32 * MiB,
          "video cache limit: tiny machine -> 32 MiB floor");
    CHECK(trvm_video_cache_limit_for(0, 0) == 1024 * MiB,
          "video cache limit: unknown memory -> 1 GiB");
    size_t here = trvm_video_cache_limit();
    CHECK(here >= 32 * MiB && here <= 1024 * MiB,
          "video cache limit: the live limit is within 32 MiB..1 GiB");
}

/* The memory fields are named _gib, and the _gb spellings are not fields. */
static void test_field_gib_names(void)
{
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    snap.mem_free_gb = 12.5;  snap.have_mem_free_gb = 1;
    snap.gpu_vram_gb = 3.25;  snap.have_gpu_vram = 1;
    snap.n_gpus = 1;
    snap.gpus[0].vram_gb = 3.25; snap.gpus[0].have_vram = 1;
    struct {
        const char *name;
        double want;
    } k[] = {
        { "mem.free_gib", 12.5 },
        { "gpu.vram_gib", 3.25 },
        { "gpu.0.vram_gib", 3.25 },
    };
    int ok = 1;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        struct trvm_field_ref r = trvm_field_lookup(&snap, k[i].name);
        if (!trvm_field_valid_name(k[i].name) || !r.present ||
            r.num != k[i].want)
            ok = 0;
    }
    CHECK(ok, "fields: the _gib names read memory in GiB");
    CHECK(!trvm_field_valid_name("mem.free_gb") &&
          !trvm_field_valid_name("gpu.vram_gb"),
          "fields: the _gb spellings are not fields");
}

static void test_splice(void)
{
    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    uint8_t *portrait = malloc((size_t)PW * PH * 3);
    uint8_t *orig = malloc(n), *ideal = malloc(n), *got = malloc(n);
    uint8_t *jpeg = NULL;
    size_t jlen = 0;
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    if (!portrait || !orig || !ideal || !got) {
        g_failures++;
        goto out;
    }

    /* A detailed "video frame": smooth gradients plus fine texture. */
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++)
            px_put(portrait, PW, x, y, (uint8_t)(x / 2 + (y & 15) * 4),
                   (uint8_t)(y * 255 / PH), (uint8_t)((x * y) >> 6));
    if (trvm_jpeg_encode_portrait_capped(portrait, &jpeg, &jlen) != 0 ||
        trvm_jpeg_decode_wire(jpeg, jlen, orig) != 0) {
        CHECK(0, "splice: fixture frame encodes");
        goto out;
    }

    /* Text straight over video (blended blocks), text on a rect (opaque),
     * a bar, and a clock. */
    if (open_overlay_theme("theme-splice",
            "background = video /nonexistent.mp4\n[widgets]\n"
            "band  = type=rect x=0 y=0 w=100 h=6 fill=#102030\n"
            "title = type=text x=0 y=0 w=100 h=6 text=\"Splice test\"\n"
            "glass = type=rect x=3 y=44 w=94 h=14 fill=#101830 opacity=55\n"
            "free  = type=text x=5 y=30 w=90 h=10 text=\"over video\" fg=#ffee00\n"
            "bar   = type=bar x=5 y=60 w=90 h=6 field=cpu.percent overlay=yes\n"
            "clock = type=text x=10 y=85 w=80 h=10 field=time\n",
            &th, &r) != 0) {
        CHECK(0, "splice: theme loads");
        goto out;
    }
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    snap.have_cpu_pct = 1;
    snap.cpu_pct = 61.0;
    trvm_snap_refresh_clock(&snap);
    CHECK(trvm_render_update_overlay(r, &snap) == 0 &&
          trvm_render_splice_plan(r) != NULL, "splice: plan builds");

    /* Ideal result: the overlay over the decoded frame, never encoded. */
    memcpy(ideal, orig, n);
    trvm_render_apply_overlay(r, ideal);

    /* Pixel path, for comparison: blend + full re-encode. */
    uint8_t *pj = NULL;
    size_t plen = 0;
    memcpy(got, ideal, n);
    trvm_jpeg_encode_wire_capped(got, &pj, &plen);
    trvm_jpeg_decode_wire(pj, plen, got);
    const double psnr_pixel = psnr(got, ideal, n);
    free(pj);

    uint8_t *sj = NULL;
    size_t slen = 0;
    int rc = trvm_jpeg_splice(jpeg, jlen, trvm_render_splice_plan(r),
                              &sj, &slen);
    CHECK(rc == 0 && sj && slen > 0 && slen <= TRVM_JPEG_PAYLOAD_CAP,
          "splice: produces a frame under the payload cap");
    if (rc != 0)
        goto out;
    CHECK(trvm_jpeg_decode_wire(sj, slen, got) == 0,
          "splice: output is a valid wire JPEG");
    const double psnr_splice = psnr(got, ideal, n);
    char msg[128];
    snprintf(msg, sizeof msg, "splice: quality %.2f dB >= pixel path "
             "%.2f dB (vs the unencoded composite)", psnr_splice, psnr_pixel);
    CHECK(psnr_splice >= psnr_pixel - 0.25, msg);

    /* MCUs no widget touches are copied coefficient-for-coefficient, so
     * they decode bit-identically to the original frame. Widget-free
     * MCUs are found by blending the overlay onto black and white. */
    {
        uint8_t *bk = calloc(n, 1), *wh = malloc(n);
        size_t diff = 0, checked = 0;
        if (bk && wh) {
            memset(wh, 0xFF, n);
            trvm_render_apply_overlay(r, bk);
            trvm_render_apply_overlay(r, wh);
            for (int mr = 0; mr < TRVM_WIRE_MCU_ROWS; mr++)
                for (int mc = 0; mc < TRVM_WIRE_MCU_COLS; mc++) {
                    int touched = 0;
                    for (int y = 16 * mr; y < 16 * mr + 16 && y < TRVM_WIRE_H; y++)
                        for (int x = 16 * mc; x < 16 * mc + 16 && x < TRVM_WIRE_W; x++) {
                            const size_t o = ((size_t)y * TRVM_WIRE_W + x) * 3;
                            touched |= bk[o] | bk[o + 1] | bk[o + 2] |
                                       (uint8_t)~(wh[o] & wh[o + 1] & wh[o + 2]);
                        }
                    if (touched)
                        continue;
                    for (int y = 16 * mr; y < 16 * mr + 16 && y < TRVM_WIRE_H; y++)
                        for (int x = 16 * mc; x < 16 * mc + 16 && x < TRVM_WIRE_W; x++) {
                            const size_t o = ((size_t)y * TRVM_WIRE_W + x) * 3;
                            diff += memcmp(got + o, orig + o, 3) != 0;
                            checked++;
                        }
                }
        }
        free(bk);
        free(wh);
        CHECK(checked > 100000 && diff == 0,
              "splice: widget-free MCUs are bit-identical to the original");
    }
    free(sj);

    /* No plan (nothing to splice): the frame passes through unchanged. */
    sj = NULL;
    rc = trvm_jpeg_splice(jpeg, jlen, NULL, &sj, &slen);
    CHECK(rc == 0 && trvm_jpeg_decode_wire(sj, slen, got) == 0 &&
          memcmp(got, orig, n) == 0,
          "splice: an empty plan leaves the frame bit-identical");
    free(sj);

    /* A JPEG of another size / layout is refused, not mangled. */
    {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/other.jpg", tmp_root());
        uint8_t small[64 * 32 * 3];
        memset(small, 90, sizeof small);
        write_jpeg_file(path, small, 64, 32);
        FILE *f = fopen(path, "rb");
        uint8_t fbuf[8192];
        size_t fl = f ? fread(fbuf, 1, sizeof fbuf, f) : 0;
        if (f) fclose(f);
        sj = NULL;
        CHECK(fl > 0 && trvm_jpeg_splice(fbuf, fl, trvm_render_splice_plan(r),
                                         &sj, &slen) == -1 && sj == NULL,
              "splice: other-size JPEG refused (-1)");
    }
    {
        /* A JPEG start marker followed by garbage: libjpeg fails while
         * reading the header and longjmps out, after jpeg_mem_dest has
         * allocated the output buffer, which the splice must free (the
         * ASan build of the tests checks for the leak). A truncated
         * frame isn't enough: libjpeg pads the frame and only warns. */
        uint8_t bad[256];
        memset(bad, 0x5a, sizeof bad);
        bad[0] = 0xff; bad[1] = 0xd8; bad[2] = 0xff; bad[3] = 0x01;
        sj = NULL;
        CHECK(trvm_jpeg_splice(bad, sizeof bad, trvm_render_splice_plan(r),
                               &sj, &slen) == -1 && sj == NULL,
              "splice: a corrupt frame fails cleanly (-1)");
        free(sj);
    }

out:
    free(jpeg);
    free(portrait);
    free(orig);
    free(ideal);
    free(got);
    trvm_render_close(r);
    trvm_theme_free(th);
}

/* An opaque widget must come out as exactly its own color, whatever the
 * video underneath (this exercises the precomputed-transform path and the
 * YCbCr conversion end to end). */
/* The bitstream splice: a frame with restart markers is spliced by
 * rewriting only the intervals under widgets. The bitstream path applies the
 * same math to the same coefficients as the libjpeg coefficient path, so both
 * results must decode to identical pixels. */
static int has_marker(const uint8_t *j, size_t n, uint8_t m)
{
    for (size_t i = 0; i + 1 < n; i++)
        if (j[i] == 0xFF && j[i + 1] == m)
            return 1;
    return 0;
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* An overlay that is updated from one snapshot to the next must come out
 * the same as an overlay built from nothing for the same snapshot: the
 * update carries over every part that did not change, and that shortcut
 * must not show. Checked on both paths, the pixel blend and the splice. */
static void test_overlay_incremental(void)
{
    static const char *txt =
        "background = video /nonexistent.mp4\n[widgets]\n"
        "band  = type=rect x=0 y=0 w=100 h=6 fill=#102030\n"
        "title = type=text x=0 y=0 w=100 h=6 text=\"Steady label\"\n"
        "glass = type=rect x=3 y=44 w=94 h=14 fill=#101830 opacity=55\n"
        "load  = type=text x=5 y=46 w=90 h=10 field=cpu.percent "
        "format=%.0f fg=#ffee00\n"
        "bar   = type=bar x=5 y=60 w=90 h=6 field=cpu.percent overlay=yes\n"
        "mem   = type=text x=10 y=85 w=80 h=10 field=mem.percent "
        "format=%.1f\n";
    /* Each step changes something else: a bar and a number, a longer
     * number (more blocks under text), nothing visible (only seq), a
     * widget that goes away (its field has no value), and back. */
    static const struct { int have_cpu; double cpu; int have_mem; double mem;
                          const char *what; } steps[] = {
        { 1,  7.0, 1, 41.5, "first build" },
        { 1, 61.0, 1, 41.5, "a bar and a number change" },
        { 1, 100.0, 1, 41.5, "a number gets wider" },
        { 1, 100.0, 1, 41.5, "nothing visible changes" },
        { 1, 100.0, 0, 0.0, "a widget goes away" },
        { 0,  0.0, 0, 0.0, "every field goes away" },
        { 1, 33.0, 1, 99.9, "the widgets come back" },
    };
    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    uint8_t *portrait = malloc((size_t)PW * PH * 3);
    uint8_t *wa = malloc(n), *wb = malloc(n);
    uint8_t *jpeg = NULL;
    size_t jlen = 0;
    struct trvm_theme *th = NULL, *th2 = NULL;
    struct trvm_render *kept = NULL;
    if (!portrait || !wa || !wb) {
        g_failures++;
        goto out;
    }
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++)
            px_put(portrait, PW, x, y, (uint8_t)(x / 2 + (y & 15) * 4),
                   (uint8_t)(y * 255 / PH), (uint8_t)((x * y) >> 6));
    if (trvm_jpeg_encode_video_frame(portrait, &jpeg, &jlen) != 0 ||
        open_overlay_theme("theme-incr", txt, &th, &kept) != 0) {
        CHECK(0, "overlay update: fixture builds");
        goto out;
    }
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        struct trvm_snap snap;
        memset(&snap, 0, sizeof snap);
        snap.seq = (unsigned long)i + 1;
        snap.have_cpu_pct = steps[i].have_cpu;
        snap.cpu_pct = steps[i].cpu;
        snap.have_mem_pct = steps[i].have_mem;
        snap.mem_pct = steps[i].mem;

        struct trvm_render *fresh = NULL;
        int ok = open_overlay_theme("theme-incr2", txt, &th2, &fresh) == 0 &&
                 trvm_render_update_overlay(kept, &snap) == 0 &&
                 trvm_render_update_overlay(fresh, &snap) == 0;
        if (ok) {
            /* Pixel path: the same picture under both overlays. */
            for (size_t k = 0; k < n; k++)
                wa[k] = wb[k] = (uint8_t)(k * 31 + (k >> 7));
            trvm_render_apply_overlay(kept, wa);
            trvm_render_apply_overlay(fresh, wb);
            ok = memcmp(wa, wb, n) == 0;
        }
        if (ok) {
            /* Splice path: the same frame through both plans. */
            uint8_t *ja = NULL, *jb = NULL;
            size_t la = 0, lb = 0;
            const struct trvm_splice_plan *pa = trvm_render_splice_plan(kept);
            const struct trvm_splice_plan *pb = trvm_render_splice_plan(fresh);
            ok = pa && pb &&
                 trvm_jpeg_splice(jpeg, jlen, pa, &ja, &la) == 0 &&
                 trvm_jpeg_splice(jpeg, jlen, pb, &jb, &lb) == 0 &&
                 la == lb && memcmp(ja, jb, la) == 0;
            free(ja);
            free(jb);
        }
        char msg[96];
        snprintf(msg, sizeof msg, "overlay update: %s, same as built fresh",
                 steps[i].what);
        CHECK(ok, msg);
        trvm_render_close(fresh);
        trvm_theme_free(th2);
        th2 = NULL;
    }
out:
    trvm_render_close(kept);
    trvm_theme_free(th);
    free(jpeg);
    free(portrait);
    free(wa);
    free(wb);
}

/* The still-frame encoder re-encodes only the parts of a picture that
 * changed. Whatever route a picture takes (first encode, no change, a
 * small patch, a long chain of patches, a full re-encode), the JPEG must
 * decode as close to the picture as a fresh full encode does. */
static void still_check(struct trvm_still *st, const uint8_t *portrait,
                        const char *what)
{
    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    uint8_t *src = malloc(n), *got = malloc(n), *ref = malloc(n);
    const uint8_t *jpeg = NULL;
    uint8_t *fresh = NULL;
    size_t len = 0, flen = 0;
    int ok = src && got && ref &&
             trvm_still_encode(st, portrait, NULL, &jpeg, &len) == 0 &&
             trvm_jpeg_encode_video_frame(portrait, &fresh, &flen) == 0 &&
             trvm_jpeg_decode_wire(jpeg, len, got) == 0 &&
             trvm_jpeg_decode_wire(fresh, flen, ref) == 0;
    double d = 0.0;
    if (ok) {
        /* wire (row y, col x) == portrait (row 853 - x, col y) */
        for (int y = 0; y < TRVM_WIRE_H; y++)
            for (int x = 0; x < TRVM_WIRE_W; x++)
                memcpy(src + ((size_t)y * TRVM_WIRE_W + x) * 3,
                       portrait + ((size_t)(PH - 1 - x) * PW + y) * 3, 3);
        d = psnr(got, src, n) - psnr(ref, src, n);
        ok = d > -0.3;
    }
    char msg[128];
    snprintf(msg, sizeof msg, "still encoder: %s decodes as well as a "
             "full encode (%+.2f dB)", what, d);
    CHECK(ok, msg);
    free(src);
    free(got);
    free(ref);
    free(fresh);
}

static void test_still_encoder(void)
{
    uint8_t *p = malloc((size_t)PW * PH * 3);
    struct trvm_still *st = NULL;
    if (!p || trvm_still_open(&st) != 0) {
        g_failures++;
        free(p);
        return;
    }
    /* A detailed picture: smooth gradients plus fine texture. */
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++)
            px_put(p, PW, x, y, (uint8_t)(x / 2 + (y & 15) * 4),
                   (uint8_t)(y * 255 / PH), (uint8_t)((x * y) >> 6));
    still_check(st, p, "the first picture");

    /* The same picture again: the same JPEG, with no work done. */
    const uint8_t *j1 = NULL, *j2 = NULL;
    size_t l1 = 0, l2 = 0;
    CHECK(trvm_still_encode(st, p, NULL, &j1, &l1) == 0 &&
          trvm_still_encode(st, p, NULL, &j2, &l2) == 0 && j1 == j2 && l1 == l2,
          "still encoder: an unchanged picture keeps its JPEG");

    /* A small change, like a digit of a clock. */
    for (int y = 400; y < 430; y++)
        for (int x = 200; x < 240; x++)
            px_put(p, PW, x, y, 250, 250, 250);
    still_check(st, p, "a small change");

    /* Changes at all four edges, where the picture's last MCU column is
     * narrower than the others (portrait rows 0 to 5). */
    for (int i = 0; i < 12; i++) {
        px_put(p, PW, 100 + i, 0, 255, 0, 0);
        px_put(p, PW, 100 + i, PH - 1, 0, 255, 0);
        px_put(p, PW, 0, 300 + i, 0, 0, 255);
        px_put(p, PW, PW - 1, 300 + i, 255, 255, 0);
    }
    still_check(st, p, "a change at each edge");

    /* A long run of small changes, each patched onto the one before. */
    for (int step = 0; step < 60; step++) {
        const int bx = (step * 37) % (PW - 30), by = (step * 101) % (PH - 20);
        for (int y = by; y < by + 20; y++)
            for (int x = bx; x < bx + 30; x++)
                px_put(p, PW, x, y, (uint8_t)(step * 4), (uint8_t)(255 - step),
                       (uint8_t)(x + y));
        const uint8_t *j = NULL;
        size_t l = 0;
        if (step < 59 && trvm_still_encode(st, p, NULL, &j, &l) != 0) {
            CHECK(0, "still encoder: a patch in a long run encodes");
            break;
        }
    }
    still_check(st, p, "the 60th patch in a row");

    /* A change to most of the picture: a full encode again. */
    for (size_t i = 0; i < (size_t)PW * PH * 3; i++)
        p[i] = (uint8_t)(255 - p[i]);
    still_check(st, p, "a picture that changed all over");

    trvm_still_close(st);
    free(p);
}

static void test_splice_bitstream(void)
{
    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    uint8_t *portrait = malloc((size_t)PW * PH * 3);
    uint8_t *a = malloc(n), *b = malloc(n);
    uint8_t *jr = NULL, *jp = NULL, *sr = NULL, *sp = NULL;
    size_t lr = 0, lp = 0, slr = 0, slp = 0;
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    if (!portrait || !a || !b) {
        g_failures++;
        goto out;
    }
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++)
            px_put(portrait, PW, x, y, (uint8_t)(x / 2 + (y & 15) * 4),
                   (uint8_t)(y * 255 / PH), (uint8_t)((x * y) >> 6));
    if (trvm_jpeg_encode_video_frame(portrait, &jr, &lr) != 0 ||
        trvm_jpeg_encode_portrait_capped(portrait, &jp, &lp) != 0) {
        CHECK(0, "splice bitstream: fixture frames encode");
        goto out;
    }
    CHECK(has_marker(jr, lr, 0xDD) && has_marker(jr, lr, 0xD0) &&
          !has_marker(jp, lp, 0xDD),
          "splice bitstream: video frames carry restart markers");

    /* Light enough (under 60% of the intervals touched) for the bitstream
     * path, with every kind of block: opaque, uniform (the glass panel),
     * blended (text over video), and widgets at odd positions. */
    if (open_overlay_theme("theme-splice-bs",
            "background = video /nonexistent.mp4\n[widgets]\n"
            "band  = type=rect x=0 y=0 w=100 h=4 fill=#102030\n"
            "title = type=text x=0 y=0 w=100 h=4 text=\"Splice test\"\n"
            "glass = type=rect x=3 y=44 w=60 h=8 fill=#101830 opacity=55\n"
            "free  = type=text x=5 y=30 w=50 h=6 text=\"over video\" fg=#ffee00\n"
            "dot   = type=rect x=47.3 y=20.1 w=1.3 h=0.9 fill=#ff00ff\n"
            "edge  = type=rect x=97 y=70 w=3 h=5 fill=#00ff00\n"
            "clock = type=text x=10 y=85 w=40 h=6 field=time\n",
            &th, &r) != 0) {
        CHECK(0, "splice bitstream: theme loads");
        goto out;
    }
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    snap.have_cpu_pct = 1;
    snap.cpu_pct = 61.0;
    trvm_snap_refresh_clock(&snap);
    trvm_render_update_overlay(r, &snap);
    const struct trvm_splice_plan *plan = trvm_render_splice_plan(r);

    int ok = trvm_jpeg_splice(jr, lr, plan, &sr, &slr) == 0 &&
             trvm_jpeg_splice(jp, lp, plan, &sp, &slp) == 0;
    CHECK(ok && has_marker(sr, slr, 0xDD) && has_marker(sr, slr, 0xD0),
          "splice bitstream: a frame with restart markers takes the "
          "bitstream path (markers kept)");
    ok = ok && trvm_jpeg_decode_wire(sr, slr, a) == 0 &&
         trvm_jpeg_decode_wire(sp, slp, b) == 0;
    CHECK(ok && memcmp(a, b, n) == 0,
          "splice bitstream: pixels identical to the coefficient path");
    CHECK(slr <= TRVM_JPEG_PAYLOAD_CAP && slr < lr * 2,
          "splice bitstream: output stays a sensible size");

    /* A plan that touches most intervals takes the coefficient path,
     * which is faster then; the pixels are the same either way. */
    {
        struct trvm_theme *th2 = NULL;
        struct trvm_render *r2 = NULL;
        uint8_t *h = NULL, *hp = NULL;
        size_t hl = 0, hpl = 0;
        if (open_overlay_theme("theme-splice-heavy",
                "background = video /nonexistent.mp4\n[widgets]\n"
                "glass = type=rect x=0 y=0 w=100 h=80 fill=#101830 opacity=55\n",
                &th2, &r2) == 0) {
            trvm_render_update_overlay(r2, &snap);
            const struct trvm_splice_plan *p2 = trvm_render_splice_plan(r2);
            int ok2 = trvm_jpeg_splice(jr, lr, p2, &h, &hl) == 0 &&
                      trvm_jpeg_splice(jp, lp, p2, &hp, &hpl) == 0 &&
                      trvm_jpeg_decode_wire(h, hl, a) == 0 &&
                      trvm_jpeg_decode_wire(hp, hpl, b) == 0;
            CHECK(ok2 && !has_marker(h, hl, 0xDD) && memcmp(a, b, n) == 0,
                  "splice bitstream: a plan touching most intervals uses the "
                  "coefficient path (same pixels)");
        } else {
            CHECK(0, "splice bitstream: heavy theme loads");
        }
        free(h);
        free(hp);
        trvm_render_close(r2);
        trvm_theme_free(th2);
    }

    /* Corrupt frames must fail or produce some frame, never crash or read
     * out of bounds (the ASan build of the tests checks the latter). */
    {
        uint8_t *bad = malloc(lr);
        unsigned seed = 12345;
        int survived = bad != NULL;
        for (int it = 0; bad && it < 300; it++) {
            memcpy(bad, jr, lr);
            for (int k = 0; k < 1 + it % 8; k++) {
                seed = seed * 1103515245u + 12345u;
                const size_t at = 600 + (seed >> 8) % (lr - 600);
                bad[at] = (uint8_t)(seed >> 3);
            }
            uint8_t *o = NULL;
            size_t ol = 0;
            if (trvm_jpeg_splice(bad, lr, plan, &o, &ol) == 0 &&
                (o == NULL || ol == 0))
                survived = 0;
            free(o);
        }
        free(bad);
        CHECK(survived, "splice bitstream: 300 corrupted frames handled "
              "without crashing");
    }

    uint8_t *e = NULL;
    size_t el = 0;
    CHECK(trvm_jpeg_splice(jr, lr, NULL, &e, &el) == 0 &&
          el == lr && memcmp(e, jr, lr) == 0,
          "splice bitstream: no widgets leaves the frame byte-identical");
    free(e);

    /* Speed, for the record (not a pass/fail check). */
    const int reps = 200;
    double t0 = now_ms();
    for (int i = 0; i < reps; i++) {
        uint8_t *o; size_t ol;
        if (trvm_jpeg_splice(jr, lr, plan, &o, &ol) == 0) free(o);
    }
    double t1 = now_ms();
    for (int i = 0; i < reps; i++) {
        uint8_t *o; size_t ol;
        if (trvm_jpeg_splice(jp, lp, plan, &o, &ol) == 0) free(o);
    }
    double t2 = now_ms();
    printf("info: splice per frame: bitstream %.3f ms, coefficient %.3f ms\n",
           (t1 - t0) / reps, (t2 - t1) / reps);
out:
    free(portrait); free(a); free(b);
    free(jr); free(jp); free(sr); free(sp);
    trvm_render_close(r);
    trvm_theme_free(th);
}

/* A theme with every kind of widget, for the tests that change the data
 * step by step: widgets on panels, over each other, and on their own, and
 * a thin bar whose text reaches past the bar. */
#define STEP_WIDGETS \
    "glass = type=rect x=3 y=44 w=94 h=30 fill=#101830 opacity=55\n" \
    "label = type=text x=5 y=45 w=40 h=5 text=\"Steady\" fg=#ffee00\n" \
    "load  = type=text x=50 y=45 w=45 h=5 field=cpu.percent format=%.0f " \
        "warn=60 crit=90\n" \
    "over  = type=rect x=60 y=43 w=10 h=5 fill=#ff0000 opacity=40\n" \
    "graph = type=graph x=5 y=52 w=90 h=9 field=cpu.percent fill=#6fe3ff " \
        "window=20\n" \
    "bar   = type=bar x=5 y=66 w=90 h=1 field=mem.percent overlay=yes " \
        "scale=2\n" \
    "near  = type=text x=5 y=67.2 w=60 h=4 text=\"by the bar\"\n" \
    "clock = type=text x=0 y=3 w=100 h=12 field=time format=\"%I:%M:%S %p\" " \
        "ampm=small shadow=#05020f\n" \
    "boxed = type=text x=10 y=20 w=30 h=5 field=net.rx_bps unit=auto " \
        "format=%.1f bg=#203040\n" \
    "gone  = type=text x=50 y=20 w=30 h=5 field=gpu.percent fallback=hide\n" \
    "empty = type=bar x=10 y=30 w=80 h=3 field=gpu.percent fallback=n/a\n"

/* The data of step `i`: some values change at every step, some now and
 * then, some come and go. */
static void step_snap(struct trvm_snap *snap, int i)
{
    memset(snap, 0, sizeof *snap);
    snap->seq = (unsigned long)(i / 2) + 1;    /* some steps: clock only */
    const int k = i / 2;
    snap->have_cpu_pct = k % 7 != 6;
    snap->cpu_pct = (k * 37) % 101;
    snap->have_mem_pct = 1;
    snap->mem_pct = 40.0 + k / 5;
    snap->have_net_rbps = 1;
    snap->net_rbps = k % 3 ? 1.5e6 : 12.0;
    snap->have_gpu_util = k % 9 > 4;
    snap->gpu_util = 50.0;
    snap->have_time = 1;
    snap->time_tm.tm_hour = 11 + (i > 20);
    snap->time_tm.tm_min = 59;
    snap->time_tm.tm_sec = i % 60;
}

/* trvm_render_update_frame paints only what changed. Its picture must be
 * the picture trvm_render_frame draws from nothing, and the MCUs it calls
 * unchanged must be. */
static void test_update_frame(void)
{
    static const char *bgs[][2] = {
        { "gradient #0d1117 #461b72", "a gradient" },
        { "gradient #0d1117 #461b72 horizontal", "a horizontal gradient" },
        { "color #204060", "a color" },
        { "image background.jpg", "a picture" },
    };
    const size_t n = (size_t)PW * PH * 3;
    uint8_t *want = malloc(n), *last = malloc(n);
    uint8_t *img = malloc((size_t)240 * 427 * 3);
    if (!want || !last || !img) {
        g_failures++;
        goto out;
    }
    for (int y = 0; y < 427; y++)
        for (int x = 0; x < 240; x++)
            px_put(img, 240, x, y, (uint8_t)(x + y), (uint8_t)(x * 2),
                   (uint8_t)(255 - y / 2));
    for (size_t b = 0; b < sizeof bgs / sizeof bgs[0]; b++) {
        char dir[160], file[PATH_MAX], txt[2048], err[192] = "", msg[128];
        snprintf(dir, sizeof dir, "%s/theme-update%zu", tmp_root(), b);
        snprintf(txt, sizeof txt, "background = %s\n[widgets]\n%s",
                 bgs[b][0], STEP_WIDGETS);
        struct trvm_theme *th = NULL;
        struct trvm_render *kept = NULL, *fresh = NULL;
        int ok = write_theme(dir, txt) == 0;
        snprintf(file, sizeof file, "%s/background.jpg", dir);
        ok = ok && write_jpeg_file(file, img, 240, 427) == 0 &&
             trvm_theme_load(dir, &th, err, sizeof err) == 0 &&
             trvm_render_open(&kept, th) == 0 &&
             trvm_render_open(&fresh, th) == 0;
        snprintf(msg, sizeof msg, "update frame: the theme on %s loads",
                 bgs[b][1]);
        CHECK(ok, msg);
        int same = ok, map_ok = ok, skipped = 0;
        for (int i = 0; i < 60 && same && map_ok; i++) {
            struct trvm_snap snap;
            step_snap(&snap, i);
            const uint8_t *got = NULL, *dirty = NULL;
            same = trvm_render_update_frame(kept, &snap, &got, &dirty) == 0 &&
                   trvm_render_frame(fresh, &snap, want) == 0 &&
                   memcmp(got, want, n) == 0;
            for (int y = 0; same && i > 0 && y < PH; y++)
                for (int x = 0; x < PW; x++) {
                    const size_t o = ((size_t)y * PW + x) * 3;
                    if (memcmp(got + o, last + o, 3) != 0 &&
                        !dirty[(x / 16) * TRVM_WIRE_MCU_COLS +
                               (PH - 1 - y) / 16])
                        map_ok = 0;
                }
            for (int m = 0; same && i > 0 &&
                 m < TRVM_WIRE_MCU_ROWS * TRVM_WIRE_MCU_COLS; m++)
                skipped += !dirty[m];
            if (same)
                memcpy(last, got, n);
        }
        snprintf(msg, sizeof msg, "update frame: on %s, 60 updates equal "
                 "frames drawn from nothing", bgs[b][1]);
        CHECK(same, msg);
        snprintf(msg, sizeof msg, "update frame: on %s, every changed pixel "
                 "is in an MCU marked dirty", bgs[b][1]);
        CHECK(map_ok && skipped > 0, msg);
        trvm_render_close(kept);
        trvm_render_close(fresh);
        trvm_theme_free(th);
    }
out:
    free(want);
    free(last);
    free(img);
}

/* The splicer reuses what it made the last time a frame was shown. Over a
 * looping clip with changing widgets, its frames must have the pixels
 * trvm_jpeg_splice gives, with room for every frame, for some, and for
 * none. */
static void test_splicer(void)
{
    enum { FRAMES = 5, STEPS = 60 };
    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    uint8_t *portrait = malloc((size_t)PW * PH * 3);
    uint8_t *a = malloc(n), *b = malloc(n);
    uint8_t *jpeg[FRAMES] = { NULL };
    size_t len[FRAMES] = { 0 };
    struct trvm_theme *th = NULL;
    struct trvm_render *kept = NULL, *fresh = NULL, *other = NULL;
    int ok = portrait && a && b;
    for (int f = 0; f < FRAMES && ok; f++) {
        for (int y = 0; y < PH; y++)
            for (int x = 0; x < PW; x++)
                px_put(portrait, PW, x, y,
                       (uint8_t)(x / 2 + (y & 15) * 4 + f * 9),
                       (uint8_t)(y * 255 / PH), (uint8_t)((x * (y + f)) >> 6));
        ok = trvm_jpeg_encode_video_frame(portrait, &jpeg[f], &len[f]) == 0;
    }
    ok = ok && open_overlay_theme("theme-splicer",
                   "background = video /nonexistent.mp4\n[widgets]\n"
                   STEP_WIDGETS, &th, &kept) == 0 &&
         trvm_render_open(&fresh, th) == 0 && trvm_render_open(&other, th) == 0;
    CHECK(ok, "splicer: fixtures build");
    if (!ok)
        goto out;

    const size_t limits[3] = { (size_t)1 << 30, len[0] * 3, 0 };
    static const char *what[3] = { "room for every frame",
                                   "room for some frames", "no room" };
    for (int l = 0; l < 3; l++) {
        struct trvm_splicer *sp = NULL;
        int same = trvm_splicer_open(&sp, FRAMES, limits[l]) == 0;
        size_t most = 0;
        for (int i = 0; i < STEPS && same; i++) {
            struct trvm_snap snap;
            step_snap(&snap, i / 2);     /* two frames for each change */
            /* The splicer sees one overlay that is updated in place. The
             * other result comes from an overlay that is redrawn in full:
             * drawing a frame in between makes the renderer start over. */
            const uint8_t *frame = NULL, *dirty = NULL;
            const int f = i % FRAMES;
            const uint8_t *got = NULL;
            uint8_t *want = NULL;
            size_t gl = 0, wl = 0;
            same = trvm_render_update_overlay(kept, &snap) == 0 &&
                   trvm_render_update_frame(fresh, &snap, &frame,
                                            &dirty) == 0 &&
                   trvm_render_update_overlay(fresh, &snap) == 0 &&
                   trvm_splicer_frame(sp, (size_t)f, jpeg[f], len[f],
                                      trvm_render_splice_plan(kept),
                                      &got, &gl) == 0 &&
                   trvm_jpeg_splice(jpeg[f], len[f],
                                    trvm_render_splice_plan(fresh),
                                    &want, &wl) == 0 &&
                   trvm_jpeg_decode_wire(got, gl, a) == 0 &&
                   trvm_jpeg_decode_wire(want, wl, b) == 0 &&
                   memcmp(a, b, n) == 0;
            free(want);
            if (trvm_splicer_kept_bytes(sp) > most)
                most = trvm_splicer_kept_bytes(sp);
        }
        char msg[128];
        snprintf(msg, sizeof msg, "splicer: with %s, %d frames equal "
                 "trvm_jpeg_splice", what[l], STEPS);
        CHECK(same, msg);
        snprintf(msg, sizeof msg, "splicer: with %s, stays in its memory "
                 "limit", what[l]);
        CHECK(most <= limits[l] && (most > 0) == (l < 2), msg);

        /* The same frame with another overlay's plan: nothing kept from
         * the first overlay may show. */
        struct trvm_snap snap;
        step_snap(&snap, 3);
        const uint8_t *got = NULL;
        uint8_t *want = NULL;
        size_t gl = 0, wl = 0;
        if (l == 0) {
            same = trvm_render_update_overlay(other, &snap) == 0 &&
                   trvm_splicer_frame(sp, 0, jpeg[0], len[0],
                                      trvm_render_splice_plan(other),
                                      &got, &gl) == 0 &&
                   trvm_jpeg_splice(jpeg[0], len[0],
                                    trvm_render_splice_plan(other),
                                    &want, &wl) == 0 &&
                   trvm_jpeg_decode_wire(got, gl, a) == 0 &&
                   trvm_jpeg_decode_wire(want, wl, b) == 0 &&
                   memcmp(a, b, n) == 0;
            CHECK(same, "splicer: another overlay's plan starts afresh");
            const uint8_t *again = NULL;
            size_t al = 0;
            CHECK(trvm_splicer_frame(sp, 0, jpeg[0], len[0],
                                     trvm_render_splice_plan(other),
                                     &again, &al) == 0 && al == gl &&
                  trvm_jpeg_decode_wire(again, al, a) == 0 &&
                  memcmp(a, b, n) == 0,
                  "splicer: an unchanged overlay gives the same frame");
        }
        free(want);
        CHECK(trvm_splicer_frame(sp, FRAMES, jpeg[0], len[0],
                                 trvm_render_splice_plan(kept), &got,
                                 &gl) == -1 &&
              trvm_splicer_frame(sp, 0, (const uint8_t *)"\xFF\xD8", 2,
                                 trvm_render_splice_plan(kept), &got,
                                 &gl) == -1,
              "splicer: a bad index and a bad frame are refused");
        trvm_splicer_close(sp);
    }
out:
    trvm_render_close(kept);
    trvm_render_close(fresh);
    trvm_render_close(other);
    trvm_theme_free(th);
    for (int f = 0; f < FRAMES; f++)
        free(jpeg[f]);
    free(portrait);
    free(a);
    free(b);
}

static void test_splice_opaque_color(void)
{
    const size_t n = (size_t)TRVM_WIRE_W * TRVM_WIRE_H * 3;
    uint8_t *portrait = malloc((size_t)PW * PH * 3), *got = malloc(n);
    uint8_t *jpeg = NULL, *sj = NULL;
    size_t jlen = 0, slen = 0;
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    if (!portrait || !got) { g_failures++; goto out; }
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++)
            px_put(portrait, PW, x, y, (uint8_t)(x * 7), (uint8_t)(y * 3),
                   (uint8_t)((x ^ y) * 5));
    if (trvm_jpeg_encode_portrait_capped(portrait, &jpeg, &jlen) != 0 ||
        open_overlay_theme("theme-splice-rect",
            "background = video /nonexistent.mp4\n[widgets]\n"
            "r = type=rect x=10 y=10 w=50 h=40 fill=#3366cc\n", &th, &r) != 0) {
        CHECK(0, "splice opaque: fixture");
        goto out;
    }
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    trvm_render_update_overlay(r, &snap);
    if (trvm_jpeg_splice(jpeg, jlen, trvm_render_splice_plan(r), &sj,
                         &slen) != 0 ||
        trvm_jpeg_decode_wire(sj, slen, got) != 0) {
        CHECK(0, "splice opaque: splice + decode");
        goto out;
    }
    /* The rect's interior, away from its edges (portrait x 15%..55%,
     * y 15%..45%), in wire coordinates. */
    int worst = 0;
    for (int py = PH * 15 / 100; py < PH * 45 / 100; py++)
        for (int px = PW * 15 / 100; px < PW * 55 / 100; px++) {
            const uint8_t *p = got + ((size_t)px * TRVM_WIRE_W +
                                      (size_t)(PH - 1 - py)) * 3;
            const int d = abs(p[0] - 0x33) + abs(p[1] - 0x66) +
                          abs(p[2] - 0xcc);
            if (d > worst) worst = d;
        }
    char msg[96];
    snprintf(msg, sizeof msg, "splice opaque: rect decodes as #3366cc "
             "(worst channel-sum error %d <= 6)", worst);
    CHECK(worst <= 6, msg);
out:
    free(jpeg);
    free(sj);
    free(portrait);
    free(got);
    trvm_render_close(r);
    trvm_theme_free(th);
}

/* ------------------------------------------------------------------ */
/* Sampler: sliding-window rates                                        */
/* ------------------------------------------------------------------ */

static void test_sampler_window(void)
{
    struct trvm_sampler *s = NULL;
    if (trvm_sampler_init(&s) != 0) {
        CHECK(0, "sampler: init");
        return;
    }
    struct trvm_snap snap;
    trvm_sampler_poll(s, &snap);
    CHECK(!snap.have_cpu_pct && !snap.have_net_rbps,
          "sampler: no rates right after init (window too short)");
    usleep(600 * 1000);
    trvm_sampler_poll(s, &snap);
    CHECK(snap.have_cpu_pct && snap.cpu_pct >= 0.0 && snap.cpu_pct <= 100.0,
          "sampler: cpu percent present and in range after 0.6 s");
    /* Polling again at once still has a valid (older) reference, so the
     * rates stay present between samples instead of dropping out. */
    trvm_sampler_poll(s, &snap);
    CHECK(snap.have_cpu_pct, "sampler: rates stay present on rapid polls");
    trvm_sampler_free(s);
}

/* The sampler reads only the sources it is told to: each field name maps
 * to its source, a hwmon scan skips the adapters nobody asked for, and a
 * poll leaves the fields of a skipped source absent. */
static void test_sampler_sources(void)
{
    static const struct { const char *name; unsigned src; } map[] = {
        { "cpu.percent", TRVM_SRC_CPU },
        { "cpu.load1", TRVM_SRC_LOAD }, { "cpu.load15", TRVM_SRC_LOAD },
        { "mem.percent", TRVM_SRC_MEM }, { "mem.free_gib", TRVM_SRC_MEM },
        { "disk.read_bps", TRVM_SRC_DISK_IO },
        { "disk.write_bps", TRVM_SRC_DISK_IO },
        { "disk.temp_c", TRVM_SRC_DISK_TEMP },
        { "disk.nvme0n1.temp_c", TRVM_SRC_DISK_TEMP },
        { "net.rx_bps", TRVM_SRC_NET }, { "net.tx_bps", TRVM_SRC_NET },
        { "cpu.temp_package_c", TRVM_SRC_CPU_TEMP },
        { "cpu.temp_max_c", TRVM_SRC_CPU_TEMP },
        { "gpu.percent", TRVM_SRC_GPU }, { "gpu.1.temp_c", TRVM_SRC_GPU },
        { "time", 0 }, { "uptime", 0 }, { "", 0 },
        { "no.such.field", TRVM_SRC_ALL },
    };
    int ok = 1;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (trvm_field_sources(map[i].name) != map[i].src) {
            fprintf(stdout, "      %s gave %#x, expected %#x\n", map[i].name,
                    trvm_field_sources(map[i].name), map[i].src);
            ok = 0;
        }
    CHECK(ok, "sources: every field name maps to the source it reads");

    /* A hwmon tree with a CPU sensor and a drive. */
    char root[PATH_MAX];
    snprintf(root, sizeof root, "%s/hw-sources", tmp_root());
    HW(root, "0", "name",        "k10temp\n");
    HW(root, "0", "temp1_input", "47000\n");
    HW(root, "1", "name",        "nvme\n");
    HW(root, "1", "temp1_input", "39000\n");
    struct trvm_hwmon_info info;
    trvm_hwmon_scan_for(root, TRVM_SRC_CPU_TEMP, &info);
    CHECK(info.have_cpu_temp && info.cpu_temp_c == 47.0 &&
          !info.have_disk_temp && info.n_drives == 0,
          "sources: a scan for the CPU temperature leaves the drives alone");
    trvm_hwmon_scan_for(root, TRVM_SRC_DISK_TEMP, &info);
    CHECK(!info.have_cpu_temp && info.have_disk_temp &&
          info.disk_temp_c == 39.0,
          "sources: a scan for drive temperatures leaves the CPU alone");
    trvm_hwmon_scan_for(root, TRVM_SRC_MEM | TRVM_SRC_NET, &info);
    CHECK(!info.have_cpu_temp && !info.have_disk_temp && info.amd_main == -1,
          "sources: a scan for no hwmon source reads nothing");
    trvm_hwmon_scan(root, &info);
    CHECK(info.have_cpu_temp && info.have_disk_temp,
          "sources: the plain scan still reads everything");

    /* A sampler told to read memory only. */
    struct trvm_sampler *s = NULL;
    if (trvm_sampler_init(&s) != 0) {
        CHECK(0, "sources: sampler init");
        return;
    }
    trvm_sampler_want(s, TRVM_SRC_MEM);
    struct trvm_snap snap;
    usleep(600 * 1000);
    trvm_sampler_poll(s, &snap);
    CHECK(snap.have_mem_pct && !snap.have_cpu_pct && !snap.have_load1 &&
          !snap.have_net_rbps && !snap.have_disk_rbps &&
          !snap.have_cpu_temp && !snap.have_disk_temp && snap.n_drives == 0 &&
          snap.n_gpus == 0 && snap.have_time,
          "sources: a poll for memory alone has memory, the clock, "
          "and nothing else");
    trvm_sampler_want(s, TRVM_SRC_ALL);
    trvm_sampler_poll(s, &snap);
    CHECK(snap.have_load1 && snap.have_mem_pct,
          "sources: asking for every source again brings the rest back");
    trvm_sampler_free(s);
}

/* ------------------------------------------------------------------ */
/* Theme features: graph, thresholds, opacity, size, fonts, video path   */
/* ------------------------------------------------------------------ */

static void test_theme_feature_parsing(void)
{
    CHECK(load_txt("f-graph-ok", "[widgets]\n"
                   "g = type=graph x=0 y=0 w=50 h=20 field=net.rx_bps "
                   "window=30 line=3 fill=#123456 opacity=40 track=#000000\n")
          == 0, "theme: graph widget loads");
    CHECK(load_txt("f-graph-nofield", "[widgets]\n"
                   "g = type=graph x=0 y=0 w=50 h=20\n")
          == TRVM_ERR_WIDGET_PROP, "theme: graph without field -> -25");
    CHECK(load_txt("f-graph-str", "[widgets]\n"
                   "g = type=graph x=0 y=0 w=50 h=20 field=uptime\n")
          == TRVM_ERR_WIDGET_PROP, "theme: graph of a text field -> -25");
    CHECK(load_txt("f-window", "[widgets]\n"
                   "g = type=graph x=0 y=0 w=50 h=20 field=cpu.percent "
                   "window=4000\n")
          == TRVM_ERR_WIDGET_PROP, "theme: graph window out of range -> -25");
    CHECK(load_txt("f-thr", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 field=cpu.temp_max_c "
                   "warn=70 crit=85 warn_color=#ffff00 crit_color=#ff0000\n")
          == 0, "theme: thresholds load");
    CHECK(load_txt("f-thr-str", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 field=time warn=1\n")
          == TRVM_ERR_WIDGET_PROP, "theme: thresholds on a text field -> -25");
    CHECK(load_txt("f-opacity", "[widgets]\n"
                   "r = type=rect x=0 y=0 w=50 h=10 fill=#000000 opacity=101\n")
          == TRVM_ERR_WIDGET_PROP, "theme: opacity > 100 -> -25");
    CHECK(load_txt("f-size", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 text=hi size=2\n")
          == TRVM_ERR_WIDGET_PROP, "theme: size below 6 px -> -25");
    CHECK(load_txt("f-shadow", "[widgets]\n"
                   "t = type=text x=0 y=0 w=50 h=10 text=hi shadow=black\n")
          == TRVM_ERR_COLOR_BAD, "theme: bad shadow color -> -23");

    /* A relative video path resolves against the theme directory. */
    char dir[160];
    snprintf(dir, sizeof dir, "%s/f-video-rel", tmp_root());
    if (write_theme(dir, "background = video clip.mp4\n") == 0) {
        struct trvm_theme *th = NULL;
        char err[192], want[PATH_MAX];
        snprintf(want, sizeof want, "%s/clip.mp4", dir);
        CHECK(trvm_theme_load(dir, &th, err, sizeof err) == 0 &&
              strcmp(th->bg.path, want) == 0,
              "theme: relative video path is relative to the theme dir");
        trvm_theme_free(th);
    }
}

/* Render one frame of a theme (color background) and return the frame. */
static uint8_t *render_txt(const char *name, const char *txt,
                           struct trvm_snap *snap, int frames)
{
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    char dir[160], err[192];
    snprintf(dir, sizeof dir, "%s/%s", tmp_root(), name);
    if (write_theme(dir, txt) != 0 ||
        trvm_theme_load(dir, &th, err, sizeof err) != 0)
        return NULL;
    uint8_t *buf = NULL;
    if (trvm_render_open(&r, th) == 0) {
        buf = malloc((size_t)PW * PH * 3);
        for (int i = 0; buf && i < frames; i++) {
            if (snap->seq)
                snap->seq++;
            trvm_render_frame(r, snap, buf);
        }
        trvm_render_close(r);
    }
    trvm_theme_free(th);
    return buf;
}

/* The lit area of a rendered frame: columns and rows with a bright pixel.
 * `x0` limits the search to columns at or right of x0. */
struct lit { int x0, x1, y0, y1; };

static struct lit lit_area(const uint8_t *f, int from_x)
{
    struct lit a = { PW, -1, PH, -1 };
    for (int y = 0; y < PH; y++)
        for (int x = from_x; x < PW; x++) {
            if (f[((size_t)y * PW + x) * 3] < 128)
                continue;
            if (x < a.x0) a.x0 = x;
            if (x > a.x1) a.x1 = x;
            if (y < a.y0) a.y0 = y;
            if (y > a.y1) a.y1 = y;
        }
    return a;
}

static uint8_t *render_clock(const char *name, const char *align,
                             const char *ampm)
{
    char txt[256];
    snprintf(txt, sizeof txt, "background = color #000000\n[widgets]\n"
             "c = type=text x=0 y=0 w=100 h=20 field=time "
             "format=\"%%-I:%%M %%p\" size=64 fg=#ffffff align=%s %s\n",
             align, ampm);
    struct trvm_snap snap;
    memset(&snap, 0, sizeof snap);
    snap.have_time = 1;
    snap.time_tm.tm_hour = 21;   /* 9:08 PM */
    snap.time_tm.tm_min = 8;
    return render_txt(name, txt, &snap, 1);
}

static void test_ampm_small(void)
{
    static const char *pre = "[widgets]\nc = type=text x=0 y=0 w=50 h=10 ";
    char txt[256];
    snprintf(txt, sizeof txt, "%sfield=time format=\"%%-I:%%M %%p\" "
             "ampm=small\n", pre);
    CHECK(load_txt("ampm-ok", txt) == 0, "ampm: ampm=small on the time loads");
    snprintf(txt, sizeof txt, "%sfield=time ampm=tiny\n", pre);
    CHECK(load_txt("ampm-bad", txt) == TRVM_ERR_WIDGET_PROP,
          "ampm: unknown value -> -25");
    snprintf(txt, sizeof txt, "%sfield=cpu.percent ampm=small\n", pre);
    CHECK(load_txt("ampm-field", txt) == TRVM_ERR_WIDGET_PROP,
          "ampm: ampm=small on a non-time field -> -25");
    CHECK(load_txt("ampm-bar", "[widgets]\nb = type=bar x=0 y=0 w=50 h=10 "
                   "field=time ampm=small\n") != 0,
          "ampm: ampm=small on a bar is refused");

    uint8_t *same  = render_clock("ampm-same", "left", "");
    uint8_t *small = render_clock("ampm-small", "left", "ampm=small");
    uint8_t *mid   = render_clock("ampm-mid", "center", "ampm=small");
    CHECK(same && small && mid, "ampm: clocks render");
    if (same && small && mid) {
        struct lit a = lit_area(same, 0), b = lit_area(small, 0);
        CHECK(a.x1 > a.x0 && b.x1 > b.x0, "ampm: clocks draw text");
        CHECK(abs(a.x0 - b.x0) <= 1,
              "ampm: left-aligned time starts at the same place");
        CHECK(b.x1 < a.x1, "ampm: a small AM/PM makes the line narrower");
        CHECK(abs(a.y1 - b.y1) <= 1,
              "ampm: the small AM/PM sits on the time's baseline");
        /* The AM/PM alone: the right fifth of the line starts lower. */
        int cut = b.x1 - (b.x1 - b.x0) / 5;
        struct lit tail = lit_area(small, cut);
        CHECK(tail.y0 > b.y0 + 10, "ampm: the AM/PM is drawn smaller");
        struct lit c = lit_area(mid, 0);
        int centre = (c.x0 + c.x1) / 2;
        CHECK(abs(centre - PW / 2) <= 3,
              "ampm: align=center centers the time and AM/PM together");
    }
    free(same);
    free(small);
    free(mid);
}

static void test_render_features(void)
{
    struct trvm_snap snap;
    uint8_t r, g, b;

    /* Threshold colors on a bar fill: below warn, past warn, past crit;
     * and the "low is bad" direction (warn > crit). */
    static const struct { double v; const char *thr; uint8_t er, eg, eb;
                          const char *what; } cases[] = {
        { 30, "warn=50 crit=80", 0x10, 0x20, 0x30, "bar: below warn -> fill" },
        { 60, "warn=50 crit=80", 0xF0, 0xB4, 0x29, "bar: past warn -> amber" },
        { 95, "warn=50 crit=80", 0xEF, 0x44, 0x44, "bar: past crit -> red" },
        { 15, "warn=20 crit=10", 0xF0, 0xB4, 0x29, "bar: low-is-bad warn" },
        {  5, "warn=20 crit=10", 0xEF, 0x44, 0x44, "bar: low-is-bad crit" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char txt[256];
        snprintf(txt, sizeof txt, "background = color #000000\n[widgets]\n"
                 "b = type=bar x=0 y=0 w=100 h=10 field=cpu.percent "
                 "fill=#102030 %s\n", cases[i].thr);
        memset(&snap, 0, sizeof snap);
        snap.have_cpu_pct = 1;
        snap.cpu_pct = cases[i].v;
        uint8_t *f = render_txt("f-thr-bar", txt, &snap, 1);
        int ok = 0;
        if (f) {
            px_get(f, PW, 1, 10, &r, &g, &b);   /* inside the fill */
            ok = r == cases[i].er && g == cases[i].eg && b == cases[i].eb;
        }
        CHECK(ok, cases[i].what);
        free(f);
    }

    /* A bar whose overlay text can't be formatted (the width makes the
     * number too long for its unit) is drawn without the text. The
     * painter once went on to draw whatever its text buffer held. */
    memset(&snap, 0, sizeof snap);
    snap.have_cpu_pct = 1;
    snap.cpu_pct = 50;
    uint8_t *fb = render_txt("f-bar-longfmt", "background = color #000000\n"
                             "[widgets]\nb = type=bar x=0 y=0 w=100 h=10 "
                             "field=cpu.percent fill=#102030 track=#405060 "
                             "overlay=yes unit=kb format=%60.0f\n", &snap, 1);
    int bar_ok = 0;
    if (fb) {
        int clean = 1;
        for (int yy = 0; yy < PH / 10 && clean; yy++)
            for (int xx = 0; xx < PW; xx++) {
                px_get(fb, PW, xx, yy, &r, &g, &b);
                const int fill = (r == 0x10 && g == 0x20 && b == 0x30);
                const int track = (r == 0x40 && g == 0x50 && b == 0x60);
                if (!fill && !track) { clean = 0; break; }
            }
        bar_ok = clean;
    }
    CHECK(bar_ok, "bar: overlay text that can't be formatted is left out");
    free(fb);

    /* A 50 % rect blends halfway into the background. */
    memset(&snap, 0, sizeof snap);
    uint8_t *f = render_txt("f-opacity-r", "background = color #000000\n"
                            "[widgets]\nr = type=rect x=0 y=0 w=50 h=50 "
                            "fill=#c8c8c8 opacity=50\n", &snap, 1);
    if (f) px_get(f, PW, 10, 10, &r, &g, &b);
    CHECK(f && r >= 99 && r <= 101, "rect: opacity=50 blends 50 %");
    free(f);

    /* A graph appends one point per sample (seq), not per frame: 4
     * samples rendered 3 times each must draw a 4-point history, which
     * starts 4 of 11 slots from the right edge (window 5 s = 11 slots). */
    memset(&snap, 0, sizeof snap);
    snap.seq = 1;
    snap.have_cpu_pct = 1;
    snap.cpu_pct = 50;
    struct trvm_theme *th = NULL;
    struct trvm_render *rr = NULL;
    char dir[160], err[192];
    snprintf(dir, sizeof dir, "%s/f-graph-r", tmp_root());
    write_theme(dir, "background = color #000000\n[widgets]\n"
                "g = type=graph x=0 y=0 w=100 h=20 field=cpu.percent "
                "min=0 max=100 window=5 fg=#ffffff\n");
    uint8_t *buf = malloc((size_t)PW * PH * 3);
    if (buf && trvm_theme_load(dir, &th, err, sizeof err) == 0 &&
        trvm_render_open(&rr, th) == 0) {
        for (int smp = 0; smp < 4; smp++, snap.seq++)
            for (int rep = 0; rep < 3; rep++)
                trvm_render_frame(rr, &snap, buf);
        /* Leftmost lit column of the line. */
        int first = -1;
        for (int x = 0; x < PW && first < 0; x++)
            for (int y = 0; y < PH / 5; y++) {
                px_get(buf, PW, x, y, &r, &g, &b);
                if (r > 200) { first = x; break; }
            }
        /* 4 points span 3 of 10 intervals: x ~ 0.7 * 479 = 335. */
        CHECK(first >= 325 && first <= 345,
              "graph: one point per sample, newest at the right edge");
        px_get(buf, PW, PW - 1, (int)(0.5 * (PH / 5 - 1)), &r, &g, &b);
        CHECK(r > 200, "graph: value 50 of 0..100 plots mid-height");
        trvm_render_close(rr);
    } else {
        CHECK(0, "graph: theme opens");
    }
    trvm_theme_free(th);
    free(buf);
}

/* Every theme the package ships must load and open a renderer (fonts and
 * images resolve). Run from the source tree, as `make test` does. Video
 * clips are only checked to exist; decoding is the video engine's job. */
static void test_shipped_themes(void)
{
    static const char *names[] = {
        "system", "nebula", "plasma", "warp", "aurora",
        "lava", "fireflies", "synthwave", "ridges",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char dir[64], err[192], msg[320];
        snprintf(dir, sizeof dir, "themes/%s", names[i]);
        struct trvm_theme *th = NULL;
        struct trvm_render *r = NULL;
        int rc = trvm_theme_load(dir, &th, err, sizeof err);
        int ok = rc == 0 && trvm_render_open(&r, th) == 0;
        if (ok && th->bg.kind == TRVM_BG_VIDEO)
            ok = access(th->bg.path, R_OK) == 0;
        if (ok) {
            /* And the theme renders. */
            uint8_t *buf = malloc((size_t)PW * PH * 3);
            struct trvm_snap snap;
            memset(&snap, 0, sizeof snap);
            snap.seq = 1;
            trvm_snap_refresh_clock(&snap);
            ok = buf && trvm_render_frame(r, &snap, buf) == 0;
            free(buf);
        }
        snprintf(msg, sizeof msg, "shipped theme %s loads and renders%s%s",
                 names[i], rc ? ": " : "", rc ? err : "");
        CHECK(ok, msg);
        trvm_render_close(r);
        trvm_theme_free(th);
    }
}

/* ------------------------------------------------------------------ */
int main(void)
{
    /* Results go to stdout. Many tests feed in bad input on purpose, and
     * libjpeg and the theme parser complain about that input on stderr;
     * collect the messages in a temporary file and show them only if a
     * check fails, where the messages
     * helps explain the failure. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    FILE *diag = tmpfile();
    const int saved_err = dup(2);
    if (diag && saved_err >= 0) {
        fflush(stderr);
        dup2(fileno(diag), 2);
    }

    test_header();
    test_wire_jpeg();

    /* The hwmon / theme / field tests all write under a temp dir and
     * clean the tree up at the end (the temp dir itself is best-effort). */
    test_hwmon_k10temp_no_temp2();
    test_hwmon_coretemp_only_t1();
    test_hwmon_hottest_drive();
    test_hwmon_drive_names();
    test_hwmon_amdgpu_many();
    test_gpus_merge();
    test_hwmon_unknown_ignored();
    test_hwmon_empty_dir();
    test_hwmon_coretemp_all_cores();
    test_hwmon_coretemp_two_sockets();
    test_hwmon_cpu_no_temp1();
    test_hwmon_amdgpu();
    test_hwmon_amdgpu_apu_and_discrete();
    test_hwmon_amdgpu_partial();

    test_field_catalog();
    test_rate_format();

    test_theme_valid_full();
    test_theme_defaults();
    test_theme_missing_file();
    test_theme_bad_color();
    test_theme_unknown_field();
    test_theme_bad_geometry();
    test_theme_duplicate_name();
    test_theme_missing_type();
    test_theme_unknown_key();
    test_theme_bar_no_field();
    test_theme_rect_no_fill();
    test_theme_text_both();
    test_theme_quoted_literal();
    test_theme_unit_ok();
    test_theme_unit_bad();
    test_theme_clips();
    test_theme_video_no_clips();
    test_theme_clip_no_video();
    test_theme_clip_bad();
    test_theme_fps_range();

    test_format_validation();
    test_theme_format_checked();
    test_theme_strict_numbers();
    test_theme_long_line();
    test_diskstats_whole_disks();
    test_netdev_physical_only();
    test_render_image_background();
    test_render_baked_widgets();
    test_overlay_matches_direct_render();
    test_splice();
    test_splice_bitstream();
    test_overlay_incremental();
    test_still_encoder();
    test_fractional_boxes();
    test_font_find();
    test_video_cache_limit();
    test_video_rotation_tag();
    test_video_frame_times();
    test_jpeg_exif_orientation();
    test_field_gib_names();
    test_splice_opaque_color();
    test_update_frame();
    test_splicer();
    test_sampler_window();
    test_sampler_sources();
    test_theme_feature_parsing();
    test_render_features();
    test_ampm_small();
    test_shipped_themes();

    /* Clean up the temp tree we built (the root dir, best-effort). */
    rm_rf(g_tmpdir);

    if (diag && saved_err >= 0) {
        fflush(stderr);
        dup2(saved_err, 2);
        if (g_failures) {
            fprintf(stderr, "\nMessages printed during the tests:\n");
            rewind(diag);
            char line[512];
            while (fgets(line, sizeof line, diag))
                fputs(line, stderr);
        }
        fclose(diag);
    }

    if (g_failures) {
        printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    printf("\nall checks passed\n");
    return 0;
}
