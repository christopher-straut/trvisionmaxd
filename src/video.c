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
#ifdef __GLIBC__
#include <malloc.h>  /* malloc_trim */
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/rational.h>
#include <libswscale/swscale.h>

#include "jpeg.h"     /* wire JPEG encode/decode */
#include "video.h"

/* Bilinear is plenty for a 480x854 panel and is the cheapest quality
 * tier that looks clean. */
#define TRVM_SWS_FLAGS SWS_BILINEAR

/*
 * The cached wire JPEGs are encoded at TRVM_JPEG_QUALITY (jpeg.h),
 * stepping down by 5 until the payload fits TRVM_JPEG_PAYLOAD_CAP,
 * the same rule usb_lcd_send_frame applies.
 */

/* Two decoding threads: the one-time pre-pass stays quick on
 * modest hardware. */
#define TRVM_DEC_THREADS 2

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
    AVFormatContext *fmt;     /* demuxer                            */
    AVCodecContext  *dec;     /* video decoder                      */
    AVFrame         *frame;   /* reused decoded frame               */
    AVPacket        *pkt;     /* reused demuxed packet              */
    int             vidx;     /* index of the chosen video stream   */
    struct SwsContext *scaler; /* native-size -> RGB24 scaler     */
    int             srcW, srcH; /* size the current scaler is for  */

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
    int             draining;  /* EOF reached; decoder being flushed */
    uint8_t        *packed;    /* after open: every cached JPEG, back to
                                * back (cache[i].jpeg points into the block);
                                * NULL while building, when each is malloc'd */
    volatile sig_atomic_t *abort_flag; /* pre-pass stop request (or NULL) */
    trvm_video_progress_fn progress;   /* pre-pass progress (or NULL)    */
    void           *progress_user;
    double          prog_total;  /* bounded playtime being cached (s), 0 = unknown */
    double          prog_base;   /* playtime of the segments already cached (s)    */
    double          start_s;   /* stream start_time, seconds (pts of t=0) */
    double          frame_s;   /* one frame at the clip's own rate, seconds:
                                * stands in for a frame length the file
                                * doesn't give */
    double          next_s;    /* where the next frame belongs if that frame
                                * carries no timestamp: the end of the frame
                                * before. NAN when unknown (after a seek) */
    int             trust_end; /* the clip's length came from the video
                                * stream itself, not from the container */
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

static void errstr(char *buf, size_t len, int rc)
{
    snprintf(buf, len, "%s", av_err2str(rc));
}

int trvm_video_rotation_tag(double degrees)
{
    if (!isfinite(degrees))
        return 0;
    const long turns = lround(degrees / 90.0);
    if (fabs(degrees - (double)turns * 90.0) > 1.0)
        return 0;                  /* not a quarter turn: leave as is */
    switch (((turns % 4) + 4) % 4) {
    case 1:  return 90;
    case 2:  return 180;
    case 3:  return -90;
    default: return 0;
    }
}

/*
 * CCW rotation tag in degrees (0, +90, 180, -90) taken from the frame's
 * AV_FRAME_DATA_DISPLAYMATRIX side data. Returns 0 when the frame carries
 * no display matrix, the matrix is truncated, or av_display_rotation_get
 * reports NaN (singular matrix / no info). av_display_rotation_get
 * answers anywhere in [-180, 180] (a half turn comes back as -180), so
 * the answer goes through trvm_video_rotation_tag.
 */
static int display_matrix_angle(const AVFrame *frm)
{
    int i;

    for (i = 0; i < frm->nb_side_data; i++) {
        const AVFrameSideData *sd = frm->side_data[i];
        if (sd->type != AV_FRAME_DATA_DISPLAYMATRIX ||
            sd->size < 36)
            continue;
        return trvm_video_rotation_tag(
            av_display_rotation_get((const int32_t *)sd->data));
    }
    return 0;
}

/*
 * Rotate a tightly-packed RGB24 buffer by `tag`.
 *   src: H rows x W cols, row-major, H*W*3 bytes.
 *   dst: must hold H*W*3 bytes. Final dims: W x H for tag ±90,
 *        H x W for tag 0 / 180.
 * Mapping (dst row r, col c):
 *   tag  0  -> dst[r][c] = src[r][c]
 *   tag +90 -> dst[r][c] = src[c][W-1-r]      (90deg CCW)
 *   tag 180 -> dst[r][c] = src[H-1-r][W-1-c]  (180deg)
 *   tag -90 -> dst[r][c] = src[H-1-c][r]      (90deg CW)
 */
static void orient_rgb(uint8_t *dst, const uint8_t *src,
                       int H, int W, int tag)
{
    if (tag == 0) {
        memcpy(dst, src, (size_t)H * (size_t)W * 3);
    } else if (tag == 90) {
        for (int r = 0; r < W; r++)
            for (int c = 0; c < H; c++)
                memcpy(dst + ((size_t)r * H + c) * 3,
                       src + ((size_t)c * W + (W - 1 - r)) * 3,
                       3);
    } else if (tag == 180) {
        for (int r = 0; r < H; r++)
            for (int c = 0; c < W; c++)
                memcpy(dst + ((size_t)r * W + c) * 3,
                       src + ((size_t)(H - 1 - r) * W +
                              (W - 1 - c)) * 3,
                       3);
    } else { /* tag == -90 (trvm_video_rotation_tag gives nothing else) */
        for (int r = 0; r < W; r++)
            for (int c = 0; c < H; c++)
                memcpy(dst + ((size_t)r * H + c) * 3,
                       src + ((size_t)(H - 1 - c) * W + r) * 3,
                       3);
    }
}

/* Cut the largest centered 480:854 region out of `src` (oh x ow RGB24)
 * and scale the region bilinearly into `dst` (480x854 RGB24). Returns 0, or -1
 * when out of memory. */
static int cover_scale(uint8_t *dst, const uint8_t *src,
                       int oh, int ow)
{
    /* Largest crop of exactly the panel ratio (TRVM_PORTRAIT_W :
     * TRVM_PORTRAIT_H = 480 : 854). If the source is "wider" (larger
     * ow/oh than 480/854) the crop spans the full height; otherwise
     * the crop spans the full width. */
    int cropW, cropH;
    if ((long long)ow * TRVM_PORTRAIT_H > (long long)oh * TRVM_PORTRAIT_W) {
        /* source wider than panel ratio: fit to height */
        cropH = oh;
        cropW = (int)((long long)oh * TRVM_PORTRAIT_W / TRVM_PORTRAIT_H);
    } else {
        /* source taller than panel ratio: fit to width */
        cropW = ow;
        cropH = (int)((long long)ow * TRVM_PORTRAIT_H / TRVM_PORTRAIT_W);
    }
    if (cropW < 1)
        cropW = 1;
    if (cropH < 1)
        cropH = 1;

    int x0 = (ow - cropW) / 2;
    int y0 = (oh - cropH) / 2;

    /* Tight-pack the centered crop row by row. A few extra tail bytes keep
     * libswscale's SIMD tail-reads (a few bytes past the final row) inside
     * the allocation. */
    uint8_t *crop = malloc((size_t)cropH * cropW * 3 + 64);
    if (!crop) {
        fprintf(stderr, "trvisionmaxd: video: OOM in cover_scale\n");
        return -1;
    }
    for (int r = 0; r < cropH; r++)
        memcpy(crop + (size_t)r * cropW * 3,
               src + (size_t)(y0 + r) * ow * 3 + (size_t)x0 * 3,
               (size_t)cropW * 3);

    /* Bilinear scale crop -> portrait. RGB24 is a single interleaved
     * plane, so only index 0 of each array matters. */
    uint8_t *const dsts[4] = { dst, NULL, NULL, NULL };
    int dstStrides[4] = { TRVM_PORTRAIT_W * 3, 0, 0, 0 };
    const uint8_t *const srcs[4] = { crop, NULL, NULL, NULL };
    int srcStrides[4] = { cropW * 3, 0, 0, 0 };

    struct SwsContext *sws = sws_getContext(cropW, cropH,
                                                AV_PIX_FMT_RGB24,
                                                TRVM_PORTRAIT_W,
                                                TRVM_PORTRAIT_H,
                                                AV_PIX_FMT_RGB24,
                                                TRVM_SWS_FLAGS, NULL,
                                                NULL, NULL);
    if (!sws) {
        fprintf(stderr, "trvisionmaxd: video: sws_getContext failed\n");
        free(crop);
        return -1;
    }
    int rc = sws_scale(sws, srcs, srcStrides, 0, cropH, dsts, dstStrides);
    sws_freeContext(sws);
    free(crop);
    if (rc < 0) {
        fprintf(stderr, "trvisionmaxd: video: sws_scale failed (%d)\n",
            rc);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Demux + decode one frame                                            */
/* ------------------------------------------------------------------ */

/*
 * Feed packets to the decoder until a frame comes out (one HEVC frame can
 * span many packets). At the end of the file, drain the decoder: the
 * decoder holds
 * frames back for reordering, and without draining, every clip would lose
 * its last few frames.
 *
 * Returns 0 with the frame in v->frame, -1 when no frames are left, or a
 * negative avcodec error.
 */
static int decode_one(struct trvm_video_ctx *v)
{
    for (;;) {
        int rc = avcodec_receive_frame(v->dec, v->frame);
        if (rc == 0)
            return 0;
        if (rc != AVERROR(EAGAIN))
            return -1;             /* AVERROR_EOF: fully drained */
        if (v->draining)
            return -1;             /* defensive: nothing more coming */

        rc = av_read_frame(v->fmt, v->pkt);
        if (rc < 0) {
            /* End of file: flush the decoder's held-back frames. */
            avcodec_send_packet(v->dec, NULL);
            v->draining = 1;
            continue;
        }
        if (v->pkt->stream_index == v->vidx) {
            int sr = avcodec_send_packet(v->dec, v->pkt);
            av_packet_unref(v->pkt);
            if (sr < 0 && sr != AVERROR(EAGAIN) && sr != AVERROR_EOF)
                return sr;
        } else {
            /* Non-video packet: drop it (no audio/subs). */
            av_packet_unref(v->pkt);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Cache building: turn one decoded frame into a cached wire JPEG      */
/* ------------------------------------------------------------------ */

/*
 * Turn one decoded frame into a cached wire JPEG: convert to RGB, turn the
 * frame upright, crop and scale the frame to 480x854, and encode the
 * frame into the wire
 * layout with the same size cap as live frames. Returns 0, or -1 on any
 * failure (with the reason on stderr). Always unrefs `frm`.
 */
static int build_frame_from(struct trvm_video_ctx *v, AVFrame *frm)
{
    /* Capture everything we need from the frame before releasing it
     * (side data and buffer pointers are only valid while the frame is
     * referenced). */
    int H = frm->height, W = frm->width;
    int fmt = frm->format;
    const uint8_t *const *const data =
        (const uint8_t *const *const)frm->data;
    const int *const linesize =
        (const int *const)frm->linesize;
    int tag = display_matrix_angle(frm);
    /* The frame (its pixel buffers AND its side data, where the display-
     * matrix tag lives) is valid only until the unref at the
     * end of step 1, so every frm-> read happens before the unref. */
    if (H <= 0 || W <= 0) {
        av_frame_unref(frm);
        return -1;
    }

    /* 1. Native-size RGB24. Recreate the scaler only if the size
     * changed (rare, since most clips are one size). */
    uint8_t *native = malloc((size_t)H * (size_t)W * 3);
    if (native == NULL) {
        fprintf(stderr, "trvisionmaxd: video: OOM (native %dx%d)\n",
            W, H);
        av_frame_unref(frm);
        return -1;
    }
    if (!v->scaler || v->srcW != W || v->srcH != H) {
        if (v->scaler)
            sws_freeContext(v->scaler);
        v->scaler = sws_getContext(W, H, fmt,
                                    W, H, AV_PIX_FMT_RGB24,
                                    TRVM_SWS_FLAGS, NULL, NULL,
                                    NULL);
        if (v->scaler == NULL) {
            fprintf(stderr, "trvisionmaxd: video: "
                "sws_getContext failed\n");
            free(native);
            av_frame_unref(frm);
            return -1;
        }
        v->srcW = W;
        v->srcH = H;
    }

    uint8_t *const dsts[4] = { native, NULL, NULL, NULL };
    int dstStrides[4] = { W * 3, 0, 0, 0 };
    int rc = sws_scale(v->scaler,
                       (const uint8_t *const *)data,
                       linesize, 0, H,
                       dsts, dstStrides);
    /* Now that sws_scale has copied out what it needs, the frame's
     * pixel buffers and side data may be released. */
    av_frame_unref(frm);
    if (rc < 0) {
        fprintf(stderr, "trvisionmaxd: video: sws_scale failed (%d)\n",
            rc);
        free(native);
        return -1;
    }

    /* 2. Orient by the tag. The oriented buffer is W x H (tag ±90)
     * or H x W (tag 0 / 180); either way H*W*3 bytes. */
    uint8_t *oriented = malloc((size_t)H * (size_t)W * 3);
    if (oriented == NULL) {
        fprintf(stderr, "trvisionmaxd: video: OOM (oriented)\n");
        free(native);
        return -1;
    }
    orient_rgb(oriented, native, H, W, tag);
    free(native);

    /* 3. Cover-crop + scale to 480x854 portrait. The oriented frame's
     * dimensions are oh rows x ow cols. */
    int oh = (tag == 90 || tag == -90) ? W : H;
    int ow = (tag == 90 || tag == -90) ? H : W;
    uint8_t *portrait = malloc((size_t)TRVM_PORTRAIT_W * TRVM_PORTRAIT_H * 3);
    if (portrait == NULL) {
        fprintf(stderr, "trvisionmaxd: video: OOM (portrait)\n");
        free(oriented);
        return -1;
    }
    int rc2 = cover_scale(portrait, oriented, oh, ow);
    free(oriented);
    if (rc2 != 0) {
        free(portrait);
        return -1;
    }

    /* 4. JPEG-encode (rotating into the 854x480 wire layout while
     * doing so), stepping quality down until the payload fits the
     * wire cap (the same rule usb_lcd_send_frame uses). */
    uint8_t *jpeg_buf = NULL;
    size_t jpeg_len = 0;
    int erc = trvm_jpeg_encode_video_frame(portrait, &jpeg_buf,
                                               &jpeg_len);
    free(portrait);
    if (erc != 0) {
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

    /* 5. Append to the cache. */
    struct trvm_video_frame *cache =
        grow_cache(v, v->n_frames + 1);
    if (cache == NULL) {
        fprintf(stderr, "trvisionmaxd: video: OOM (cache)\n");
        free(jpeg_buf);
        return -1;
    }
    cache[v->n_frames].jpeg = jpeg_buf;
    cache[v->n_frames].len = jpeg_len;
    v->cache_bytes += jpeg_len;
    v->n_frames++;
    return 0;
}

/*
 * The one-time pre-pass: for each segment, seek to just before its start
 * and decode forward, caching the frames to keep (see cache_segment).
 * Returns 0, or TRVM_ERR_VIDEO on a decode failure or when out of memory
 * (free_ctx then releases the partial cache). `err` may be NULL.
 */

/* Seconds -> the video stream's time_base units (for av_seek_frame). */
static long long s_to_tb(const struct trvm_video_ctx *v, double s)
{
    const AVRational tb = v->fmt->streams[v->vidx]->time_base;
    return (long long)(s / av_q2d(tb));
}

/* Seconds -> the nanoseconds a cached frame stays on screen. A length
 * that isn't a positive number (timestamps that stand still or run
 * backwards) becomes one frame at the clip's own rate. At least 1 ms, so
 * playback never spins, and at most a day. */
static long long screen_time_ns(const struct trvm_video_ctx *v, double s)
{
    if (!(s > 0.0))
        s = v->frame_s;
    if (s > 86400.0)
        s = 86400.0;
    const long long ns = (long long)(s * 1e9);
    return ns < 1000000LL ? 1000000LL : ns;
}

/*
 * Decode the frames whose timestamp falls in [start_s, end_s) and cache
 * the ones to keep. The seek lands at or before start_s, so frames before
 * start_s are decoded and dropped.
 *
 * With keep == 0, every frame is kept. Otherwise the span is split into
 * `keep` equal time slots, and the first frame in each slot is kept; a
 * frame that follows empty slots stands in for them. *dropped counts the
 * frames thinned out this way.
 *
 * Each kept frame's time on screen runs from its own timestamp (when
 * thinning, from the start of its slot) to the next kept frame's. The
 * first kept frame starts at start_s and the last one ends where the
 * segment ends, so the segment plays for its own length.
 *
 * Returns 0 if any frame was cached, 1 if none was (an empty segment, or
 * already at the end of the file), or a negative decode error.
 */
static int cache_segment(struct trvm_video_ctx *v,
                                                 double start_s, double end_s,
                                                 size_t keep,
                                                 size_t *stored,
                                                 size_t *dropped,
                                                 char *err, size_t err_len)
{
    const AVRational tb = v->fmt->streams[v->vidx]->time_base;
    *stored = 0;
    *dropped = 0;
    const double cellw = (keep > 0) ? (end_s - start_s) / (double)keep
                                     : 1.0;
    size_t cell = 0; /* cells 0..cell-1 already have a representative */
    double shown_from = start_s; /* when the last kept frame went on screen */
    double seen_end = start_s;   /* where the last decoded frame ends */
    int cut = 0;                 /* stopped at end_s, not at the end of the file */
    for (;;) {
        if (v->abort_flag && *v->abort_flag) {
            if (err)
                snprintf(err, err_len, "interrupted");
            return TRVM_ERR_VIDEO;
        }
        int dr = decode_one(v);
        if (dr == -1)
            break; /* EOF */
        if (dr < 0) {
            errstr(err, err_len, dr);
            return TRVM_ERR_VIDEO;
        }
        /* The frame's time: its pts, else ffmpeg's best guess (frames
         * of an AVI with B-frames carry only a dts), else the end of the
         * frame before (a raw H.264 stream carries no times at all).
         * Seconds from the start of the stream (clip times are relative
         * to the stream's start, whatever the container's first pts is). */
        int64_t ts = v->frame->pts;
        if (ts == AV_NOPTS_VALUE)
            ts = v->frame->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE && isnan(v->next_s)) {
            av_frame_unref(v->frame);   /* no way to place this frame */
            continue;
        }
        const double pts_s = (ts != AV_NOPTS_VALUE)
            ? av_q2d(tb) * (double)ts - v->start_s : v->next_s;
        const double len_s = v->frame->duration > 0
            ? av_q2d(tb) * (double)v->frame->duration : v->frame_s;
        v->next_s = pts_s + len_s;
        if (v->progress) {
            double done = pts_s - start_s;
            if (done < 0) done = 0;
            if (isfinite(end_s) && done > end_s - start_s)
                done = end_s - start_s;
            v->progress(v->progress_user,
                        v->prog_total > 0.0
                    ? (v->prog_base + done) / v->prog_total
                    : -1.0);
        }
        if (pts_s < start_s || pts_s >= end_s) {
            /* Out of range: drop the frame's reference (the frame holds
             * its own pixel buffers until the next decode
             * reuses the frame). */
            av_frame_unref(v->frame);
            if (pts_s >= end_s) {
                cut = 1;
                break; /* segment done */
            }
            continue; /* seek landed early; keep decoding */
        }
        seen_end = pts_s + len_s;
        double at_s = pts_s; /* when this frame goes on screen */
        if (keep > 0) {
            /* Even time cells: this frame represents the cell
             * the frame falls in; a frame in an already-represented
             * cell is a later duplicate and is dropped; a
             * frame whose cell skipped empty cells stands in
             * for all of them (cell jumps to the frame's cell). */
            size_t c = (size_t)((pts_s - start_s) / cellw);
            if (c >= keep)
                c = keep - 1; /* defensive: pts < end_s */
            if (c < cell) {
                av_frame_unref(v->frame);
                (*dropped)++;
                continue;
            }
            cell = c + 1;
            /* A thinned frame goes on screen when its slot starts, so
             * the kept frames come at an even pace. */
            at_s = start_s + (double)c * cellw;
        }
        int rc = build_frame_from(v, v->frame); /* consumes the frame */
        if (rc != 0) {
            if (err)
                snprintf(err, err_len, "could not build frame cache "
                         "(see messages above)");
            return TRVM_ERR_VIDEO;
        }
        /* The frame before this one stays up until this one's time. */
        if (*stored > 0) {
            v->cache[v->n_frames - 2].dur_ns =
                screen_time_ns(v, at_s - shown_from);
            shown_from = at_s;
        }
        (*stored)++;
        if (keep > 0 && cell >= keep) {
            cut = 1;
            break; /* the last cell is represented; stop */
        }
    }
    if (*stored > 0) {
        /* The last kept frame stays up until the segment ends. A segment
         * that stopped at end_s ends there. One that ran to the end of
         * the file ends there too if the video stream itself gave the
         * clip's length. A length taken from the container can include
         * sound that runs on after the last picture, so in that case
         * (and when no length is known) the segment ends where the last
         * decoded frame does. */
        double fin = end_s;
        if (!cut && !(v->trust_end && isfinite(end_s)) && seen_end < end_s)
            fin = seen_end;
        v->cache[v->n_frames - 1].dur_ns =
            screen_time_ns(v, fin - shown_from);
    }
    return *stored > 0 ? 0 : 1;
}

static int cache_all_frames(struct trvm_video_ctx *v,
                                                 const double *segs_start,
                                                 const double *segs_end,
                                                 int n_segs,
                                                 size_t total_quota,
                                                 char *err, size_t err_len)
{
    size_t total = 0;
    size_t total_dropped = 0; /* frames decoded but dropped by thinning */
    for (int s = 0; s < n_segs; s++) {
        const double start_s = segs_start[s];
        const double end_s = segs_end[s];
        /* This segment's share of the frame budget Q, by cumulative
         * rounding over the stitched timeline of length T:
         * round(Q * end / T) - round(Q * start / T). The shares add up
         * to exactly Q. A segment with no known length keeps every
         * frame (quota 0). */
        size_t quota = 0;
        if (total_quota > 0 && isfinite(end_s) && end_s > start_s) {
            double total_dur = 0.0, before = 0.0;
            for (int i = 0; i < n_segs; i++) {
                double d = (isfinite(segs_end[i]) &&
                            segs_end[i] > segs_start[i])
                                   ? segs_end[i] - segs_start[i]
                                   : 0.0;
                if (i < s)
                    before += d;
                total_dur += d;
            }
            if (total_dur > 0.0) {
                double q = (double)total_quota / total_dur;
                long long lo = llround(q * before);
                long long hi = llround(q * (before + (end_s - start_s)));
                quota = (hi > lo) ? (size_t)(hi - lo) : 1;
            }
        }

        /* Seek to the last keyframe at or before the segment start
         * (BACKWARD: decoding must begin on a keyframe, or the first
         * frames come out corrupt) and flush the decoder. The frames
         * before the start are decoded and dropped by cache_segment.
         * The first segment needs no seek when the segment starts at 0. */
        if (s > 0 || start_s > 0.0) {
            int sr = av_seek_frame(v->fmt, v->vidx,
                                   s_to_tb(v, start_s + v->start_s),
                                   AVSEEK_FLAG_BACKWARD);
            if (sr < 0) {
                errstr(err, err_len, sr);
                fprintf(stderr,
                    "trvisionmaxd: video: seek to segment "
                    "start (%.2fs) failed (%s)\n",
                    start_s,
                    err ? err : "(see stderr)");
                return TRVM_ERR_VIDEO;
            }
            avcodec_flush_buffers(v->dec);
            v->draining = 0;   /* the decoder takes packets again */
            v->next_s = NAN;   /* where the seek landed isn't known */
        }
        size_t stored = 0;
        size_t dropped = 0;
        int rc = cache_segment(v, start_s, end_s, quota, &stored,
                                         &dropped, err, err_len);
        if (rc < 0)
            return TRVM_ERR_VIDEO;
        if (rc == 1) {
            if (err)
                snprintf(err, err_len,
                    "segment [%.2f, %.2f) has no frames",
                    start_s, end_s);
            fprintf(stderr,
                "trvisionmaxd: video: %s\n",
                err ? err : "");
            return TRVM_ERR_VIDEO;
        }
        total += stored;
        total_dropped += dropped;
        if (isfinite(end_s) && end_s > start_s)
            v->prog_base += end_s - start_s;
    }
    if (total == 0) {
        if (err)
            snprintf(err, err_len, "no frames in clip");
        return TRVM_ERR_VIDEO;
    }
    fprintf(stderr,
        "trvisionmaxd: video: %zu frames cached, ~%zu MB RAM "
        "(one-time pre-pass)%s\n",
        total,
        v->cache_bytes / (1024 * 1024),
        total_dropped > 0 ? " (thinned)" : "");
    return 0;
}

static void free_ctx(struct trvm_video_ctx *ctx)
{
    if (ctx->packed)
        free(ctx->packed);
    else
        for (size_t i = 0; i < ctx->n_frames; i++)
            free(ctx->cache[i].jpeg);
    free(ctx->cache);
    avformat_close_input(&ctx->fmt);
    avcodec_free_context(&ctx->dec);
    av_frame_free(&ctx->frame);
    av_packet_free(&ctx->pkt);
    if (ctx->scaler)
        sws_freeContext(ctx->scaler);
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
    int vidx, rc;
    const AVCodec *dec = NULL;
    AVCodecParameters *par;
    char eb[128];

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
    ctx->abort_flag = abort_flag;
    ctx->progress = progress;
    ctx->progress_user = progress_user;
    v->deadline_ns = trvm_now_ns();                  /* first pump immediate */

    ctx->pkt = av_packet_alloc();
    ctx->frame = av_frame_alloc();
    if (!ctx->pkt || !ctx->frame) {
        if (err)
            snprintf(err, err_len, "out of memory");
        free(v);
        free_ctx(ctx); /* releases whatever was opened so far */
        return TRVM_ERR_VIDEO;
    }

    rc = avformat_open_input(&ctx->fmt, path, NULL, NULL);
    if (rc < 0) {
        errstr(eb, sizeof eb, rc);
        if (err)
            snprintf(err, err_len, "open: %s", eb);
        free(v);
        free_ctx(ctx); /* releases whatever was opened so far */
        return TRVM_ERR_VIDEO;
    }
    rc = avformat_find_stream_info(ctx->fmt, NULL);
    if (rc < 0) {
        errstr(eb, sizeof eb, rc);
        if (err)
            snprintf(err, err_len, "stream info: %s", eb);
        free(v);
        free_ctx(ctx); /* releases whatever was opened so far */
        return TRVM_ERR_VIDEO;
    }

    vidx = av_find_best_stream(ctx->fmt, AVMEDIA_TYPE_VIDEO, -1, -1,
                               &dec, 0);
    if (vidx < 0 || !dec) {
        if (err)
            snprintf(err, err_len, "no video stream in %s", path);
        free(v);
        free_ctx(ctx); /* releases whatever was opened so far */
        return TRVM_ERR_VIDEO;
    }
    ctx->vidx = vidx;
    par = ctx->fmt->streams[vidx]->codecpar;

    /* Allocate the decoder context; the codec stays owned by the
     * context (released by avcodec_free_context in free_ctx). */
    ctx->dec = avcodec_alloc_context3(dec);
    if (!ctx->dec) {
        if (err)
            snprintf(err, err_len, "avcodec_alloc_context3 failed");
        free(v);
        free_ctx(ctx); /* releases whatever was opened so far */
        return TRVM_ERR_VIDEO;
    }
    rc = avcodec_parameters_to_context(ctx->dec, par);
    if (rc < 0) {
        errstr(eb, sizeof eb, rc);
        if (err)
            snprintf(err, err_len, "parameters_to_context: %s", eb);
        free(v);
        free_ctx(ctx); /* releases whatever was opened so far */
        return TRVM_ERR_VIDEO;
    }
    ctx->dec->thread_count = TRVM_DEC_THREADS;
    rc = avcodec_open2(ctx->dec, dec, NULL);
    if (rc < 0) {
        errstr(eb, sizeof eb, rc);
        if (err)
            snprintf(err, err_len, "open %s decoder: %s",
                avcodec_get_name(par->codec_id), eb);
        free(v);
        free_ctx(ctx); /* releases whatever was opened so far */
        return TRVM_ERR_VIDEO;
    }

    /* The clip's frame rate comes from the video stream: avg_frame_rate,
     * then r_frame_rate, then av_guess_frame_rate. The container's guess
     * alone misreads some files (an iPhone HEVC MOV came out as ~12 fps
     * instead of 30). */
    AVStream *vst = ctx->fmt->streams[vidx];
    if (vst->start_time != AV_NOPTS_VALUE)
        ctx->start_s = (double)vst->start_time * av_q2d(vst->time_base);
    AVRational fps = vst->avg_frame_rate;
    if (fps.num <= 0 || fps.den <= 0)
        fps = vst->r_frame_rate;
    if (fps.num <= 0 || fps.den <= 0)
        fps = av_guess_frame_rate(ctx->fmt, vst, NULL);
    if (fps.num <= 0 || fps.den <= 0)
        fps = (AVRational){ TRVM_VIDEO_MAX_FPS, 1 };
    double src_fps = (double)fps.num / fps.den;
    ctx->frame_s = 1.0 / src_fps;

    /* Present at min(clip rate, target, cap). A target above the clip's
     * rate just plays at the clip's rate. */
    double pres_fps = (target_fps > 0.0 && target_fps < src_fps)
                ? target_fps : src_fps;
    if (pres_fps > TRVM_VIDEO_MAX_FPS)
        pres_fps = TRVM_VIDEO_MAX_FPS;
    if (pres_fps <= 0.0)
        pres_fps = 1.0;

    /* The clip's length: the stream's own duration when known, else the
     * container's (Matroska and some streamed formats leave the stream's
     * unset), else unknown (0). */
    double dur_s = 0.0;
    if (vst->duration > 0 && vst->time_base.den != 0)
        dur_s = (double)vst->duration * av_q2d(vst->time_base);
    ctx->trust_end = dur_s > 0.0;
    if (dur_s <= 0.0 && ctx->fmt->duration > 0)
        dur_s = (double)ctx->fmt->duration / AV_TIME_BASE;

    /* Resolve the requested segments. n_segs == 0 means "whole clip":
     * one segment spanning the duration, or an unbounded end when the
     * duration is unknown (runs the cache to EOF). The end is only a
     * hint for the frame budget and pacing. The real stop is
     * pts >= end or EOF. */
    double seg_start[TRVM_VIDEO_MAX_SEGS];
    double seg_end[TRVM_VIDEO_MAX_SEGS];
    int n = n_segs;
    if (n_segs == 0) {
        seg_start[0] = 0.0;
        seg_end[0] = dur_s > 0.0 ? dur_s : INFINITY;
        n = 1;
    } else {
        for (int i = 0; i < n_segs; i++) {
            seg_start[i] = segs_start[i];
            /* A clip that runs past the end of the file only plays what exists;
             * pacing the segment by the requested length would play the segment
             * in slow motion. (A segment starting past the end caches no frames
             * and fails the open.) */
            seg_end[i] = (dur_s > 0.0 && segs_end[i] > dur_s &&
                          segs_start[i] < dur_s)
                                 ? dur_s : segs_end[i];
        }
    }

    /* Thin only when presenting below the clip's own rate. At the clip's
     * rate every frame is kept: slot-based thinning there would drop a
     * frame whenever two timestamps jitter into one slot, a periodic
     * stutter. Segments of unknown length keep every frame too. */
    size_t total_quota = 0;
    double total_dur = 0.0;
    for (int i = 0; i < n; i++)
        if (isfinite(seg_end[i]))
                total_dur += seg_end[i] - seg_start[i];
    const int thinning = pres_fps < src_fps * 0.999;
    if (thinning && total_dur > 0.0) {
        total_quota = (size_t)lround(pres_fps * total_dur);
        if (total_quota < 1)
            total_quota = 1;
    }

    /* One-time pre-pass: cache the requested segments (stitched into
     * one flat list), keeping one frame per evenly spaced time slot so
     * the total comes out to total_quota. This is the whole memory
     * model: after the pre-pass, playback only sends cached frames from
     * memory. Failure here (OOM or a corrupt stream) is a clean
     * open-time error: the caller falls back to the theme's static
     * background. */
    ctx->prog_total = total_dur;
    ctx->prog_base = 0.0;
    rc = cache_all_frames(ctx, seg_start, seg_end, n, total_quota,
            err, err_len);
    if (rc < 0) {
        free(v);
        free_ctx(ctx);
        return TRVM_ERR_VIDEO;
    }

    /* The cache is complete and steady state never decodes again, so
     * release the demuxer, decoder (and its threads / frame pools), and
     * scaler now rather than holding them for the daemon's lifetime. */
    avformat_close_input(&ctx->fmt);
    avcodec_free_context(&ctx->dec);
    av_frame_free(&ctx->frame);
    av_packet_free(&ctx->pkt);
    if (ctx->scaler) {
        sws_freeContext(ctx->scaler);
        ctx->scaler = NULL;
    }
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

    /* Pacing needs nothing more here: cache_segment gave every cached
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
