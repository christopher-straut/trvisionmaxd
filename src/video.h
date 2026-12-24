/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/*
 * video.h: the background video engine.
 *
 * trvm_video_open() decodes the clip once and keeps every frame the
 * screen will show as a finished wire JPEG in memory; playback then only
 * reads that cache. video.c explains the pre-pass and the pacing. Memory
 * use is roughly 30-40 KB per cached frame, so a 6-second clip at 30 fps
 * takes about 15 MB, or about half that with fps = 15.
 */
#ifndef TRVM_VIDEO_H
#define TRVM_VIDEO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <signal.h> /* sig_atomic_t */

#include "errors.h" /* TRVM_ERR_VIDEO */
#include "frame.h"  /* TRVM_PORTRAIT_W/H geometry */

/* The highest frame rate the engine presents. The screen itself tears
 * above about 82 fps; 60 leaves a margin and covers normal video. */
#define TRVM_VIDEO_MAX_FPS 60

/* The most clip segments one open accepts. Themes allow fewer
 * (TRVM_MAX_CLIPS); this bounds the engine's own arrays. */
#define TRVM_VIDEO_MAX_SEGS 16

/*
 * How much RAM the pre-built frame cache may use. A clip whose cache would
 * grow past the limit fails at open (the daemon then falls back to the
 * theme's background color) instead of driving the system into swap or
 * the OOM killer. Use `clip =` or a lower `fps =` to fit long clips.
 *
 * The limit is the smallest of 1 GiB, a quarter of total memory,
 * and half of the memory available when the video opens, but never less
 * than 32 MiB (the packaged clips need 5-15 MB).
 */
#define TRVM_VIDEO_MAX_CACHE_BYTES ((size_t)1024 * 1024 * 1024) /* 1 GiB */
#define TRVM_VIDEO_MIN_CACHE_BYTES ((size_t)32 * 1024 * 1024)   /* 32 MiB */

/* The cache limit for a system with `total_kb` of memory, `avail_kb` of
 * it available (both as /proc/meminfo reports them; 0 = unknown). Pure,
 * for the tests. */
size_t trvm_video_cache_limit_for(unsigned long long total_kb,
                                  unsigned long long avail_kb);

/* The cache limit right now, from /proc/meminfo. */
size_t trvm_video_cache_limit(void);

/* A rotation in degrees, as ffmpeg reads the angle from a clip's display
 * matrix (anywhere in [-180, 180], so a half turn can be 180 or -180),
 * as one of the four tags the engine turns frames by: 0, 90, 180 or -90.
 * An angle more than a degree away from a quarter turn gives 0 (the
 * frame is left as stored). Pure, for the tests. */
int trvm_video_rotation_tag(double degrees);

/* One open, looping background clip. trvm_video_open fills the struct
 * and trvm_video_close releases the struct; the members are internal. */
struct trvm_video {
    const char *path;          /* the source file, as given in the theme  */
    void *ctx;                /* demuxer + decoder + full frame cache    */
    long long period_ns;      /* pacing: nanoseconds per frame slot      */
    long long deadline_ns;    /* pacing: monotonic deadline, next frame  */
};

/*
 * Open `path` and cache the frames to show. The whole pre-pass runs
 * before this returns, so a clip that's too big or can't be decoded
 * fails here, once, rather than during playback.
 *
 *   segs_start, segs_end, n_segs
 *                 The parts of the clip to play, in seconds, in playback
 *                 order (the theme's clip lines). Playback runs through
 *                 them in turn and loops. n_segs == 0 plays the whole
 *                 clip.
 *   target_fps    The theme's fps, or 0 for the clip's own rate. The
 *                 engine presents min(clip rate, target_fps,
 *                 TRVM_VIDEO_MAX_FPS) frames per second; a lower rate
 *                 keeps fewer frames but the clip still plays at 1x.
 *   abort_flag    Optional. When *abort_flag turns non-zero, the
 *                 pre-pass stops and open fails, so a long clip can't
 *                 delay shutdown.
 *   progress      Optional. Called during the pre-pass so the daemon
 *                 can show a loading bar.
 *   err           Optional. On failure, a short reason.
 *
 * Returns 0 with *out set, or TRVM_ERR_VIDEO with *out NULL.
 */
/* Pre-pass progress: `fraction` of the selected playtime decoded so far,
 * 0..1, or -1 when the clip's length is unknown. Called after every
 * decoded frame; the callee decides how often to act on the progress. */
typedef void (*trvm_video_progress_fn)(void *user, double fraction);

int trvm_video_open(const char *path,
                    const double *segs_start,
                    const double *segs_end,
                    int n_segs,
                    double target_fps,
                    volatile sig_atomic_t *abort_flag,
                    trvm_video_progress_fn progress, void *progress_user,
                    struct trvm_video **out,
                    char *err, size_t err_len);

/* Release everything (including the full frame cache). Safe on NULL. */
void trvm_video_close(struct trvm_video *v);

/*
 * Wait for the next frame's time slot, then return that frame's cached
 * wire JPEG. After the last frame, the clip starts again from frame 0.
 *
 *   jpeg, jpeg_len
 *                 The engine's cached bytes, valid until the next call
 *                 or trvm_video_close. The daemon sends them as they are,
 *                 or splices widgets into a copy.
 *   done          Optional. If *done is set, the call returns at once
 *                 without using up a frame, so playback resumes where
 *                 playback stopped.
 *
 * Returns 0 (also when *done was set), or a negative error code; after
 * an error the caller should close the video.
 */
int trvm_video_present_frame(struct trvm_video *v,
                             volatile sig_atomic_t *done,
                             const uint8_t **jpeg,
                             size_t *jpeg_len);

#endif /* TRVM_VIDEO_H */
