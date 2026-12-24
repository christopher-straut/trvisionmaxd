/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/*
 * video_decode.h: how the video engine (video.c) and its ffmpeg decoder
 * (video_decode.c) talk to each other. Nothing else includes this file,
 * apart from the unit tests.
 */
#ifndef TRVM_VIDEO_DECODE_H
#define TRVM_VIDEO_DECODE_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#include "video.h"   /* trvm_video_progress_fn, geometry, TRVM_ERR_VIDEO */

/* Where the decoder puts what it decodes: the frame cache in video.c. */
struct trvm_video_sink {
    void *user;
    /* Keep the next frame to show: an upright TRVM_PORTRAIT_W x
     * TRVM_PORTRAIT_H RGB picture, which stays the decoder's. Returns 0,
     * or -1 if the frame can't be kept (out of memory, or the cache has
     * reached its limit), with the reason on stderr. */
    int (*add)(void *user, const uint8_t *portrait);
    /* Set how long frame `index` stays on screen, in nanoseconds. Frames
     * count from 0 in the order they were added. */
    void (*set_time)(void *user, size_t index, long long dur_ns);
};

/*
 * Decode the parts of `path` that the theme plays and feed the frames to
 * show into `sink`. The arguments up to progress_user are those of
 * trvm_video_open. *thinned (if not NULL) is set to 1 when frames were
 * left out to meet target_fps. Returns 0, or TRVM_ERR_VIDEO with a short
 * reason in `err`. The frames added before a failure are the caller's to
 * drop.
 */
int trvm_video_decode(const char *path,
                      const double *segs_start,
                      const double *segs_end,
                      int n_segs,
                      double target_fps,
                      volatile sig_atomic_t *abort_flag,
                      trvm_video_progress_fn progress, void *progress_user,
                      const struct trvm_video_sink *sink,
                      int *thinned,
                      char *err, size_t err_len);

/* A rotation in degrees, as ffmpeg reads the angle from a clip's display
 * matrix (anywhere in [-180, 180], so a half turn can be 180 or -180),
 * as one of the four tags the decoder turns frames by: 0, 90, 180 or -90.
 * An angle more than a degree away from a quarter turn gives 0 (the
 * frame is left as stored). Pure, for the tests. */
int trvm_video_rotation_tag(double degrees);

#endif /* TRVM_VIDEO_DECODE_H */
