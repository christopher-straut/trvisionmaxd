/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/*
 * video.c: the background video engine.
 *
 * All decoding happens once, when the video opens: the pre-pass decodes
 * the clip with ffmpeg and stores every frame the screen will show as a
 * finished wire JPEG in one block of memory, then frees the decoder.
 * Playback only reads that cache, so a looping video costs one USB write
 * per frame (widgets are spliced in by jpeg.c; see render.h).
 *
 * The decoding itself is in video_decode.c, which is the only file that
 * uses ffmpeg. That file is built as a shared object of its own, and this
 * file loads the object the first time a video opens. A theme with a
 * still background never loads ffmpeg at all.
 *
 * The cache holds one playthrough: the presentation rate (the theme's fps when
 * that fps is below the clip's own, capped at TRVM_VIDEO_MAX_FPS) times the
 * clip's length, one frame per evenly spaced time slot. Each kept frame is
 * turned upright by the camera's display-matrix tag, cropped to the screen's
 * 480:854 shape, scaled, and JPEG-encoded
 * straight into the 854x480 wire layout.
 *
 * Pacing: each cached frame stays on screen for as long as the clip shows
 * that frame, which is the time from the frame's own timestamp to the next
 * cached frame's timestamp. The clip therefore plays at 1x speed whatever
 * its frame rate does (a held frame stays held), and a lower fps only
 * means fewer frames. Frames wait for their time on the monotonic clock.
 * After a hiccup, the schedule restarts from now instead of rushing
 * through the missed frames. A frame that stays up for longer than
 * TRVM_VIDEO_RESEND_NS is handed out again meanwhile, so the screen keeps
 * getting pictures (the screen shows its logo otherwise) and the widgets
 * over the video keep changing.
 *
 * A clip whose cache would pass trvm_video_cache_limit() fails to open,
 * and the daemon falls back to the theme's background color.
 */

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#ifdef __GLIBC__
#include <malloc.h>  /* malloc_trim */
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef TRVM_VIDEO_BUILTIN
#include <dlfcn.h>
#endif

#include "jpeg.h"     /* wire JPEG encode */
#include "video.h"
#include "video_decode.h"

/*
 * The cached wire JPEGs are encoded at TRVM_JPEG_QUALITY (jpeg.h),
 * stepping down by 5 until the payload fits TRVM_JPEG_PAYLOAD_CAP,
 * the same rule usb_lcd_send_frame applies.
 */

/* ------------------------------------------------------------------ */
/* Engine internals                                                    */
/* ------------------------------------------------------------------ */

/*
 * One cached frame: its finished wire JPEG (the exact bytes the panel
 * accepts) plus its byte count. The cache is a plain growing array of
 * these, one entry per source frame, so steady state is an indexed read.
 */
struct trvm_video_frame {
    uint8_t *jpeg;     /* wire JPEG payload (see ctx->packed)  */
    size_t    len;     /* bytes in jpeg                        */
    long long dur_ns;  /* how long the frame stays on screen   */
};

struct trvm_video_ctx {
    /* The pre-built frame cache: one wire JPEG per source frame.
     * Owned and freed entirely by the engine; the caller only reads
     * the cache through trvm_video_present_frame(). */
    struct trvm_video_frame *cache; /* NULL or the frame array    */
    size_t          n_frames;  /* frames in the cache            */
    size_t          cap_frames;/* allocated slots                */
    size_t          cursor;    /* next frame to present          */
    size_t          shown;     /* the frame on screen now        */
    int             have_shown;/* a frame has been presented     */
    size_t          cache_bytes; /* sum of cached JPEG sizes     */
    size_t          cache_limit; /* trvm_video_cache_limit() at open */
    uint8_t        *packed;    /* after open: every cached JPEG, back to
                                * back (cache[i].jpeg points into the block);
                                * NULL while building, when each is malloc'd */
};

/*
 * Grow the frame cache to at least need slots. On success returns the
 * (possibly new) array and updates the ctx's cache pointer and
 * capacity; on OOM returns NULL and leaves both untouched.
 */
static struct trvm_video_frame *grow_cache(struct trvm_video_ctx *ctx,
                                           size_t need)
{
    size_t ncap = ctx->cap_frames ? ctx->cap_frames : need;
    while (ncap < need)
        ncap *= 2;
    struct trvm_video_frame *nc =
        realloc(ctx->cache, ncap * sizeof *nc);
    if (nc == NULL)
        return NULL;
    ctx->cache = nc;
    ctx->cap_frames = ncap;
    return nc;
}

static long long trvm_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ------------------------------------------------------------------ */
/* The decoder's sink: encode each frame and keep the JPEG             */
/* ------------------------------------------------------------------ */

/* Encode one portrait from the decoder (rotating the picture into the
 * 854x480 wire layout while doing so, and stepping quality down until
 * the payload fits the wire cap, the same rule usb_lcd_send_frame uses)
 * and append the JPEG to the cache. */
static int cache_add(void *user, const uint8_t *portrait)
{
    struct trvm_video_ctx *v = user;
    uint8_t *jpeg_buf = NULL;
    size_t jpeg_len = 0;
    if (trvm_jpeg_encode_video_frame(portrait, &jpeg_buf, &jpeg_len) != 0) {
        fprintf(stderr, "trvisionmaxd: video: JPEG encode failed "
            "(frame %zu)\n", v->n_frames);
        return -1;
    }
    if (v->cache_bytes + jpeg_len > v->cache_limit) {
        fprintf(stderr, "trvisionmaxd: video: the video needs more than "
            "the %zu MB memory limit (stopped after %zu frames); "
            "shorten the video with `clip =` or lower `fps =`\n", v->cache_limit / (1024 * 1024),
            v->n_frames);
        free(jpeg_buf);
        return -1;
    }
    struct trvm_video_frame *cache =
        grow_cache(v, v->n_frames + 1);
    if (cache == NULL) {
        fprintf(stderr, "trvisionmaxd: video: OOM (cache)\n");
        free(jpeg_buf);
        return -1;
    }
    cache[v->n_frames].jpeg = jpeg_buf;
    cache[v->n_frames].len = jpeg_len;
    cache[v->n_frames].dur_ns = 0;
    v->cache_bytes += jpeg_len;
    v->n_frames++;
    return 0;
}

static void cache_set_time(void *user, size_t index, long long dur_ns)
{
    struct trvm_video_ctx *v = user;
    if (index < v->n_frames)
        v->cache[index].dur_ns = dur_ns;
}

static void free_ctx(struct trvm_video_ctx *ctx)
{
    if (ctx->packed)
        free(ctx->packed);
    else
        for (size_t i = 0; i < ctx->n_frames; i++)
            free(ctx->cache[i].jpeg);
    free(ctx->cache);
    free(ctx);
}

size_t trvm_video_cache_limit_for(unsigned long long total_kb,
                                  unsigned long long avail_kb)
{
    unsigned long long lim = TRVM_VIDEO_MAX_CACHE_BYTES;
    if (total_kb > 0 && total_kb * 1024 / 4 < lim)
        lim = total_kb * 1024 / 4;
    if (avail_kb > 0 && avail_kb * 1024 / 2 < lim)
        lim = avail_kb * 1024 / 2;
    if (lim < TRVM_VIDEO_MIN_CACHE_BYTES)
        lim = TRVM_VIDEO_MIN_CACHE_BYTES;
    return (size_t)lim;
}

size_t trvm_video_cache_limit(void)
{
    unsigned long long total = 0, avail = 0, v;
    char line[128];
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "MemTotal: %llu", &v) == 1)
                total = v;
            else if (sscanf(line, "MemAvailable: %llu", &v) == 1)
                avail = v;
        }
        fclose(f);
    }
    return trvm_video_cache_limit_for(total, avail);
}

/* ------------------------------------------------------------------ */
/* Finding the decoder                                                 */
/* ------------------------------------------------------------------ */

typedef int (*video_decode_fn)(const char *path,
                               const double *segs_start,
                               const double *segs_end,
                               int n_segs,
                               double target_fps,
                               volatile sig_atomic_t *abort_flag,
                               trvm_video_progress_fn progress,
                               void *progress_user,
                               const struct trvm_video_sink *sink,
                               int *thinned,
                               char *err, size_t err_len);

#ifdef TRVM_VIDEO_BUILTIN

/* The decoder is linked in (the unit tests). */
static video_decode_fn decoder(char *err, size_t err_len)
{
    (void)err;
    (void)err_len;
    return trvm_video_decode;
}

void trvm_video_unload_decoder(void)
{
}

#else

/* The decoder's shared object, and the folder the package installs the
 * object in. */
#define TRVM_VIDEO_OBJECT "trvisionmaxd-video.so"
#ifndef TRVM_PLUGIN_DIR
#define TRVM_PLUGIN_DIR "/usr/lib/trvisionmaxd"
#endif

/* The loaded decoder, until trvm_video_unload_decoder. */
static void           *decoder_object;
static video_decode_fn decoder_fn;

/*
 * Load the decoder when a video opens, unless the decoder is loaded
 * already. The object is looked for next to the program itself first, so
 * a build tree runs its own decoder, and then in the folder the package
 * installs the object in. Returns NULL with the reason in `err` if
 * neither loads.
 */
static video_decode_fn decoder(char *err, size_t err_len)
{
    if (decoder_fn)
        return decoder_fn;

    video_decode_fn fn = NULL;
    void *h = NULL;
    char exe[PATH_MAX], path[PATH_MAX + sizeof TRVM_VIDEO_OBJECT + 1];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            snprintf(path, sizeof path, "%s/%s", exe, TRVM_VIDEO_OBJECT);
            h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        }
    }
    if (!h)
        h = dlopen(TRVM_PLUGIN_DIR "/" TRVM_VIDEO_OBJECT,
                   RTLD_NOW | RTLD_LOCAL);
    if (h)
        fn = (video_decode_fn)dlsym(h, "trvm_video_decode");
    if (!fn) {
        /* dlerror names the file it could not open. */
        const char *why = dlerror();
        if (err)
            snprintf(err, err_len, "the video decoder can't be loaded: %s",
                     why ? why : TRVM_PLUGIN_DIR "/" TRVM_VIDEO_OBJECT);
        if (h)
            dlclose(h);
        return NULL;
    }
    decoder_object = h;
    decoder_fn = fn;
    return fn;
}

void trvm_video_unload_decoder(void)
{
    if (!decoder_object)
        return;
    dlclose(decoder_object);
    decoder_object = NULL;
    decoder_fn = NULL;
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

#endif /* TRVM_VIDEO_BUILTIN */

int trvm_video_open(const char *path,
                    const double *segs_start,
                    const double *segs_end,
                    int n_segs,
                    double target_fps,
                    volatile sig_atomic_t *abort_flag,
                    trvm_video_progress_fn progress, void *progress_user,
                    struct trvm_video **out,
                    char *err, size_t err_len)
{
    struct trvm_video *v;
    struct trvm_video_ctx *ctx;
    struct stat st;

    /* Validate the segments before opening anything (cheap, and a
     * malformed list is a theme-authoring error, not an I/O error). */
    /* Theme.c caps the list at TRVM_MAX_CLIPS (8); the engine
     * allows a little slack in case a future caller grows the list. */
    if (n_segs < 0 || n_segs > TRVM_VIDEO_MAX_SEGS) {
        if (err)
            snprintf(err, err_len, "bad segment count %d", n_segs);
        return TRVM_ERR_VIDEO;
    }
    for (int s = 0; s < n_segs; s++) {
        if (!(segs_start[s] >= 0 && segs_end[s] > segs_start[s])) {
            if (err)
                snprintf(err, err_len,
                    "bad segment %d: [%g, %g]",
                    s, segs_start[s], segs_end[s]);
            return TRVM_ERR_VIDEO;
        }
    }

    if (err)
        err[0] = '\0';
    *out = NULL;

    if (!path || !path[0]) {
        if (err)
            snprintf(err, err_len, "empty video path");
        return TRVM_ERR_VIDEO;
    }
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err)
            snprintf(err, err_len, "no such file: %s", path);
        return TRVM_ERR_VIDEO;
    }

    const video_decode_fn decode = decoder(err, err_len);
    if (!decode)
        return TRVM_ERR_VIDEO;

    v = calloc(1, sizeof *v);
    ctx = calloc(1, sizeof *ctx);
    if (!v || !ctx) {
        if (err)
            snprintf(err, err_len, "out of memory");
        free(v);
        free(ctx);
        return TRVM_ERR_VIDEO;
    }
    ctx->cache_limit = trvm_video_cache_limit();
    v->path = path;
    v->ctx = ctx;
    v->deadline_ns = trvm_now_ns();                  /* first pump immediate */

    /* The pre-pass. The decoder hands each frame to cache_add and tells
     * cache_set_time how long the frame stays up. A failure (a corrupt
     * stream, no memory, the cache limit) is a clean open-time error:
     * the caller falls back to the theme's background color. */
    const struct trvm_video_sink sink = { ctx, cache_add, cache_set_time };
    int thinned = 0;
    if (decode(path, segs_start, segs_end, n_segs, target_fps, abort_flag,
               progress, progress_user, &sink, &thinned,
               err, err_len) != 0 || ctx->n_frames == 0) {
        if (err && !err[0])
            snprintf(err, err_len, "no frames in clip");
        free(v);
        free_ctx(ctx);
        return TRVM_ERR_VIDEO;
    }
    fprintf(stderr,
        "trvisionmaxd: video: %zu frames cached, ~%zu MB RAM "
        "(one-time pre-pass)%s\n",
        ctx->n_frames,
        ctx->cache_bytes / (1024 * 1024),
        thinned ? " (thinned)" : "");

    /* Pack the cache into one block: the per-frame JPEGs were allocated
     * interleaved with the decoder's large buffers, so the heap is full of
     * holes that can't be returned to the OS while any frame sits between them.
     * One contiguous copy lets the scattered memory go. (If the block can't be
     * allocated, the scattered cache still works.) */
    uint8_t *packed = malloc(ctx->cache_bytes ? ctx->cache_bytes : 1);
    if (packed) {
        size_t off = 0;
        for (size_t i = 0; i < ctx->n_frames; i++) {
            memcpy(packed + off, ctx->cache[i].jpeg, ctx->cache[i].len);
            free(ctx->cache[i].jpeg);
            ctx->cache[i].jpeg = packed + off;
            off += ctx->cache[i].len;
        }
        ctx->packed = packed;
    }
    /* Also trim the frame array's growth slack. */
    if (ctx->n_frames < ctx->cap_frames) {
        struct trvm_video_frame *c =
            realloc(ctx->cache, ctx->n_frames * sizeof *c);
        if (c) {
            ctx->cache = c;
            ctx->cap_frames = ctx->n_frames;
        }
    }

#ifdef __GLIBC__
    /* The decoder's buffers were freed, but glibc keeps freed memory in its
     * arenas (the decoder threads each had one); hand the memory back to the OS
     * so the daemon's footprint is the cache, not the pre-pass peak. */
    malloc_trim(0);
#endif

    /* Pacing needs nothing more here: the decoder gave every cached
     * frame its own time on screen (see step_cursor). */

    *out = v;
    return 0;
}

void trvm_video_close(struct trvm_video *v)
{
    if (!v)
        return;
    if (v->ctx) {
        free_ctx((struct trvm_video_ctx *)v->ctx);
        v->ctx = NULL;
    }
    v->path = NULL;
    free(v);
}

size_t trvm_video_frame_count(const struct trvm_video *v)
{
    const struct trvm_video_ctx *ctx = v ? v->ctx : NULL;
    return ctx ? ctx->n_frames : 0;
}

long long trvm_video_frame_ns(const struct trvm_video *v, size_t i)
{
    const struct trvm_video_ctx *ctx = v ? v->ctx : NULL;
    return (ctx && i < ctx->n_frames) ? ctx->cache[i].dur_ns : 0;
}

size_t trvm_video_shown_index(const struct trvm_video *v)
{
    const struct trvm_video_ctx *ctx = v ? v->ctx : NULL;
    return ctx ? ctx->shown : 0;
}

size_t trvm_video_spare_bytes(const struct trvm_video *v)
{
    const struct trvm_video_ctx *ctx = v ? v->ctx : NULL;
    return ctx && ctx->cache_bytes < ctx->cache_limit
        ? ctx->cache_limit - ctx->cache_bytes : 0;
}

/* ------------------------------------------------------------------ */
/* Steady-state presentation                                           */
/* ------------------------------------------------------------------ */

/*
 * Sleep until the next frame's deadline and move the cursor on, wrapping
 * to frame 0 at the end. If the deadline has already passed (a hiccup),
 * restart the schedule from now rather than rushing through the missed
 * frames. If the deadline is more than TRVM_VIDEO_RESEND_NS away (a slow
 * clip, or a held frame), sleep only that long and hand out the frame on
 * screen once more. Returns the index of the frame to show, or -1 on
 * failure.
 */
static int step_cursor(struct trvm_video *v)
{
    struct trvm_video_ctx *ctx =
        v->ctx ? (struct trvm_video_ctx *)v->ctx : NULL;
    if (!ctx)
        return -1;

    long long now = trvm_now_ns();
    /* The first frame goes out at once, however long ago the clip was
     * opened, and the schedule starts from that moment. */
    if (!ctx->have_shown)
        v->deadline_ns = now;
    if (v->deadline_ns > now) {
        /* Sleep for the *remaining* time as a relative delay.
         * Using nanosleep() would interpret the deadline against
         * CLOCK_REALTIME while deadline_ns is a CLOCK_MONOTONIC
         * value, so we must sleep for (deadline - now)
         * nanoseconds on the monotonic clock instead. */
        long long rem = v->deadline_ns - now;
        const int resend = rem > TRVM_VIDEO_RESEND_NS;
        if (resend)
            rem = TRVM_VIDEO_RESEND_NS;
        struct timespec req;
        req.tv_sec  = rem / 1000000000LL;
        req.tv_nsec = rem % 1000000000LL;
        int rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &req, NULL);
        if (rc != 0 && rc != EINTR)
            return -1;
        if (resend)
            return (int)ctx->shown;
        now = trvm_now_ns();
    }

    size_t idx = ctx->cursor;
    v->deadline_ns += ctx->cache[idx].dur_ns;
    if (v->deadline_ns < now)
        v->deadline_ns = now;
    /* The cache holds exactly the presented frames in playback order,
     * so the cursor advances one and wraps on the cache length. */
    ctx->cursor = (ctx->cursor + 1) % ctx->n_frames;
    ctx->shown = idx;
    ctx->have_shown = 1;
    return (int)idx;
}

int trvm_video_present_frame(struct trvm_video *v,
                             volatile sig_atomic_t *done,
                             const uint8_t **jpeg,
                             size_t *jpeg_len)
{
    struct trvm_video_ctx *ctx =
        v->ctx ? (struct trvm_video_ctx *)v->ctx : NULL;
    if (!ctx || !jpeg || !jpeg_len)
        return -1;

    /* The daemon sets *done to stop; return without consuming a
     * frame slot so a later call continues seamlessly (cursor
     * preserved). */
    if (done && *done)
        return 0;

    int idx = step_cursor(v);
    if (idx < 0)
        return -1;

    struct trvm_video_frame *fr = &ctx->cache[idx];
    *jpeg = fr->jpeg;
    *jpeg_len = fr->len;
    return 0;
}
