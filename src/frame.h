/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* frame.h: wire geometry and the picture frame header builder. */
#ifndef TRVISIONMAXD_FRAME_H
#define TRVISIONMAXD_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Wire geometry. The physical panel is 480x854 (portrait); the firmware
 * speaks 854x480 (landscape). We compose upright in portrait; the JPEG
 * encoder rotates into the wire layout while encoding (see jpeg.h). */
#define TRVM_WIRE_W  854   /* landscape width the firmware expects (JPEG)   */
#define TRVM_WIRE_H  480   /* landscape height                                */

#define TRVM_PORTRAIT_W 480 /* upright compose width  (x)  */
#define TRVM_PORTRAIT_H 854 /* upright compose height (y)  */

#define TRVM_FRAME_HDR_LEN 64 /* bytes in the picture frame header         */
#define TRVM_CMD_PICTURE  2   /* picture frame command (JPEG)             */
void trvm_build_frame_header(uint8_t *header, size_t payload_len);

#endif /* TRVISIONMAXD_FRAME_H */
