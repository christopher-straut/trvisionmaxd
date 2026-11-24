/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* frame.c: the 64-byte picture frame header. (The portrait-to-wire
 * rotation is folded into the JPEG encoder/decoder in jpeg.c.) */
#include "frame.h"

#include <string.h>

/*
 * Picture frame header (64 bytes; 32-bit fields little-endian).
 *
 *   [0..3]   magic 0x12345678 (bytes 12 34 56 78)
 *   [4..7]   cmd = TRVM_CMD_PICTURE (2)
 *   [8..11]  width  = 854
 *   [12..15] height = 480
 *   [16..55] zero
 *   [56..59] 2 (constant; meaning undocumented)
 *   [60..63] payload_len (JPEG byte count that follows the header)
 *
 * The firmware decodes the JPEG with these dimensions, so they must
 * match the actual payload.
 */
void trvm_build_frame_header(uint8_t *header, size_t payload_len)
{
    memset(header, 0, TRVM_FRAME_HDR_LEN);

    header[0] = 0x12;
    header[1] = 0x34;
    header[2] = 0x56;
    header[3] = 0x78;

    uint32_t cmd = (uint32_t)TRVM_CMD_PICTURE;
    uint32_t w = (uint32_t)TRVM_WIRE_W;
    uint32_t h = (uint32_t)TRVM_WIRE_H;
    uint32_t flag2 = 2u;
    uint32_t len = (uint32_t)payload_len;

    /* Store each 32-bit field little-endian (least significant byte
     * first), as laid out above. */
    header[4] = (uint8_t)(cmd & 0xff);
    header[5] = (uint8_t)((cmd >> 8) & 0xff);
    header[6] = (uint8_t)((cmd >> 16) & 0xff);
    header[7] = (uint8_t)((cmd >> 24) & 0xff);

    header[8] = (uint8_t)(w & 0xff);
    header[9] = (uint8_t)((w >> 8) & 0xff);
    header[10] = (uint8_t)((w >> 16) & 0xff);
    header[11] = (uint8_t)((w >> 24) & 0xff);

    header[12] = (uint8_t)(h & 0xff);
    header[13] = (uint8_t)((h >> 8) & 0xff);
    header[14] = (uint8_t)((h >> 16) & 0xff);
    header[15] = (uint8_t)((h >> 24) & 0xff);

    header[56] = (uint8_t)(flag2 & 0xff);
    header[57] = (uint8_t)((flag2 >> 8) & 0xff);
    header[58] = (uint8_t)((flag2 >> 16) & 0xff);
    header[59] = (uint8_t)((flag2 >> 24) & 0xff);

    header[60] = (uint8_t)(len & 0xff);
    header[61] = (uint8_t)((len >> 8) & 0xff);
    header[62] = (uint8_t)((len >> 16) & 0xff);
    header[63] = (uint8_t)((len >> 24) & 0xff);
}
