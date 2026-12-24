/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* usb_lcd.c: USB transport for trvisionmaxd, the only place that touches
 * the wire. Depends on libusb-1.0; JPEG encoding lives in jpeg.c and the
 * frame header in frame.c. */
#include "usb_lcd.h"
#include "jpeg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libusb-1.0/libusb.h>

/* ── Tunables that live with their consumer (not in the public header) ── */

/* One libusb context for the process (we talk to a single device). */
static struct libusb_context *g_ctx;

/* Last libusb/USB error text, for a stable human-readable failure reason. */
static char s_last_usb_err[160];

static void set_usb_err(int rc)
{
    const char *s = libusb_strerror(rc);
    snprintf(s_last_usb_err, sizeof(s_last_usb_err), "%s (rc=%d)",
             s ? s : "unknown USB error", rc);
}

/* Open the first 87ad:70db device. Unlike libusb_open_device_with_vid_pid,
 * this keeps libusb's error, so "no permission" and "not plugged in" can
 * be told apart. Returns 0, LIBUSB_ERROR_NOT_FOUND, or the open error. */
static int open_device(libusb_device_handle **out)
{
    libusb_device **list;
    ssize_t n = libusb_get_device_list(g_ctx, &list);
    if (n < 0)
        return (int)n;
    int rc = LIBUSB_ERROR_NOT_FOUND;
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) != 0 ||
            d.idVendor != TRVM_VID || d.idProduct != TRVM_PID)
            continue;
        rc = libusb_open(list[i], out);
        if (rc == 0)
            break;
    }
    libusb_free_device_list(list, 1);
    return rc;
}

/* ------------------------------------------------------------------
 * Endpoint discovery: find the first bulk OUT and IN of interface 0 in the
 * active configuration, falling back to the class constants if we cannot
 * read the descriptor.
 * ------------------------------------------------------------------ */
static void detect_endpoints(struct usb_lcd *lcd)
{
    lcd->ep_out = TRVM_EP_OUT; /* fallback constants */
    lcd->ep_in  = TRVM_EP_IN;
    bool found_in = false, found_out = false;

    struct libusb_config_descriptor *cfg;
    /* The descriptor read wants the device object, not the handle. */
    int rc = libusb_get_active_config_descriptor(libusb_get_device(lcd->dev),
                                                 &cfg);
    if (rc != 0 || cfg == NULL)
        return; /* keep the fallback endpoints */

    for (int i = 0; i < (int)cfg->bNumInterfaces; i++) {
        const struct libusb_interface *iface = &cfg->interface[i];
        /* First alternate setting (the one the firmware uses). */
        if (iface->num_altsetting < 1)
            continue;
        const struct libusb_interface_descriptor *id = iface->altsetting;
        if (id->bInterfaceNumber != TRVM_IFACE)
            continue;
        for (int e = 0; e < (int)id->bNumEndpoints; e++) {
            const struct libusb_endpoint_descriptor *ep = &id->endpoint[e];
            if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK)
                    != LIBUSB_TRANSFER_TYPE_BULK)
                continue;
            /* Keep the first bulk of each direction we find. */
            if (ep->bEndpointAddress & 0x80) {          /* IN */
                if (!found_in) {
                    lcd->ep_in = ep->bEndpointAddress;
                    found_in = true;
                }
            } else {                                   /* OUT */
                if (!found_out) {
                    lcd->ep_out = ep->bEndpointAddress;
                    found_out = true;
                }
            }
        }
        break; /* interface 0 is the one we want */
    }
    libusb_free_config_descriptor(cfg);
}

/* ------------------------------------------------------------------
 * Handshake: write the 64-byte init request, read a 1024-byte reply.
 * The firmware needs a moment to boot after we claim the interface, so we
 * retry the exchange a few times. Returns:
 *    0  valid reply received (pm/sub captured into lcd)
 *  -1  no valid reply after all attempts (device still booting / USB error)
 * ------------------------------------------------------------------ */
static int do_handshake(struct usb_lcd *lcd)
{
    uint8_t req[TRVM_HANDSHAKE_REQ_LEN];
    memset(req, 0, sizeof(req));
    req[0] = 0x12; req[1] = 0x34; req[2] = 0x56; req[3] = 0x78; /* magic */
    req[56] = 0x01;                                             /* device info query */

    uint8_t resp[TRVM_HANDSHAKE_RESP_LEN];

    for (int attempt = 0; attempt < TRVM_HANDSHAKE_RETRIES; attempt++) {
        if (attempt > 0)
            usleep(250 * 1000); /* let the firmware settle */

        memset(resp, 0, sizeof(resp));

        int written = 0;
        int rc = libusb_bulk_transfer(lcd->dev, lcd->ep_out,
                                     req, (int)sizeof(req), &written,
                                     TRVM_HANDSHAKE_TIMEOUT);
        if (rc != 0) {
            set_usb_err(rc);
            continue;
        }
        if (written != (int)sizeof(req))
            continue; /* short request write: the firmware won't answer */

        int nread = 0;
        rc = libusb_bulk_transfer(lcd->dev, lcd->ep_in,
                                  resp, (int)sizeof(resp), &nread,
                                  TRVM_HANDSHAKE_TIMEOUT);
        if (rc != 0) {
            set_usb_err(rc);
            continue;
        }

        /* A usable reply reaches byte 36 (the SUB byte read below) and
         * has a non-zero model byte at 24. */
        if (nread >= 37 && resp[24] != 0) {
            lcd->pm  = resp[24];
            lcd->sub = resp[36];
            return 0;
        }
        /* Not valid yet: retry (firmware still booting, or empty reply). */
    }
    return -1;
}

int usb_lcd_open(struct usb_lcd **out, uint8_t *pm_out, uint8_t *sub_out,
                 const char **err_msg)
{
    if (out == NULL)
        return -1;
    *out = NULL;
    if (err_msg != NULL)
        *err_msg = NULL;

    struct usb_lcd *lcd = (struct usb_lcd *)calloc(1, sizeof(*lcd));
    if (lcd == NULL) {
        if (err_msg) *err_msg = "out of memory";
        return TRVM_ERR_NO_MEM;
    }

    if (g_ctx == NULL) {
        int rc = libusb_init(&g_ctx);
        if (rc != 0) {
            set_usb_err(rc);
            free(lcd);
            if (err_msg) *err_msg = s_last_usb_err;
            return TRVM_ERR_USB_IO;
        }
    }

    int orc = open_device(&lcd->dev);
    if (orc != 0) {
        if (err_msg) {
            if (orc == LIBUSB_ERROR_ACCESS)
                *err_msg = "permission denied opening 87ad:70db (the udev rule "
                           "grants access to the trvisionmaxd group and the "
                           "desktop's logged-in user; see trvisionmaxd(1))";
            else if (orc == LIBUSB_ERROR_NOT_FOUND)
                *err_msg = "device not found (is 87ad:70db plugged in? run: lsusb -d 87ad:70db)";
            else {
                set_usb_err(orc);
                *err_msg = s_last_usb_err;
            }
        }
        free(lcd);
        return orc == LIBUSB_ERROR_NOT_FOUND ? TRVM_ERR_NOT_FOUND
                                             : TRVM_ERR_USB_IO;
    }

    /* Reset the endpoints before the handshake: SET_CONFIGURATION(1). On
     * Linux that is libusb's lightweight endpoint reset, so the bulk endpoints
     * start clean. Nothing is claimed yet, so the set is legal. The firmware
     * (and a prior run of ours) can leave the OUT endpoint in a stale state
     * that still swallows a 64-byte handshake but EIOs on a multi-KB frame;
     * the reset clears that. A refused set is non-fatal: log and continue. */
    {
        int rcs = libusb_set_configuration(lcd->dev, TRVM_CONFIG);
        if (rcs != 0 && rcs != LIBUSB_ERROR_BUSY) {
            set_usb_err(rcs);
            fprintf(stderr,
                    "warning: set_configuration(%d) refused: %s, continuing\n",
                    TRVM_CONFIG, s_last_usb_err);
        }
    }

    int rc = libusb_claim_interface(lcd->dev, TRVM_IFACE);
    if (rc != 0) {
        set_usb_err(rc);
        libusb_close(lcd->dev);
        free(lcd);
        if (err_msg)
            *err_msg = rc == LIBUSB_ERROR_BUSY
                ? "device busy: another program has the panel (the "
                  "trvisionmaxd service? stop the service with: "
                  "sudo systemctl stop trvisionmaxd)"
                : s_last_usb_err;
        return TRVM_ERR_CLAIM;
    }

    detect_endpoints(lcd);

    if (do_handshake(lcd) != 0) {
        if (err_msg) *err_msg = "handshake failed: no valid reply (device may still be booting, or USB I/O error)";
        libusb_release_interface(lcd->dev, TRVM_IFACE);
        libusb_close(lcd->dev);
        free(lcd);
        return TRVM_ERR_HANDSHAKE;
    }

    /* Strict hardware scope: only the Peerless Assassin 120 Vision Max. */
    if (lcd->pm != TRVM_EXPECTED_PM || lcd->sub != TRVM_EXPECTED_SUB) {
        /* Static: *err_msg must outlive this call (documented in the
         * header as valid until the next call). */
        static char msg[160];
        snprintf(msg, sizeof(msg),
                 "not a Peerless Assassin 120 Vision Max: got PM=%u SUB=%u "
                 "(expected PM=%u SUB=%u)",
                 (unsigned)lcd->pm, (unsigned)lcd->sub,
                 (unsigned)TRVM_EXPECTED_PM, (unsigned)TRVM_EXPECTED_SUB);
        if (err_msg) *err_msg = msg;
        libusb_release_interface(lcd->dev, TRVM_IFACE);
        libusb_close(lcd->dev);
        free(lcd);
        return TRVM_ERR_WRONG_DEVICE;
    }

    lcd->connected = true;
    if (pm_out) *pm_out = lcd->pm;
    if (sub_out) *sub_out = lcd->sub;
    *out = lcd;
    return 0;
}

/*
 * Send one frame (header and payload in one buffer) to the OUT endpoint
 * as one transfer. libusb and the kernel cut a transfer into USB packets,
 * so the cooler receives the same packets whatever the size of the
 * writes, and one write per frame costs the fewest system calls.
 *
 * A kernel that can't take a whole frame at once refuses the transfer
 * before any byte moves, and libusb reports "out of memory". From then
 * on, this connection sends its frames in 16 KiB writes.
 *
 * Each write must move every byte it is handed; if one moves fewer, the
 * frame is incomplete and the call fails. When the frame length is a
 * multiple of 512, an empty packet follows, which the firmware needs to
 * see where the frame ends. Returns 0, -8 on a USB I/O failure, or -7
 * when a write comes up short. `buf` must outlive the call.
 */
static int push_wire(struct usb_lcd *lcd, const uint8_t *buf, size_t total)
{
    const uint8_t *cursor = buf;
    size_t remaining = total;
    int status = 0;

    while (remaining > 0) {
        size_t n = remaining;
        if (lcd->small_writes && n > TRVM_WRITE_CHUNK)
            n = TRVM_WRITE_CHUNK;

        int transferred = 0;
        int rc = libusb_bulk_transfer(lcd->dev, lcd->ep_out,
                                      (unsigned char *)cursor,
                                      (int)n, &transferred, TRVM_ZLP_TIMEOUT);
        if (rc == LIBUSB_ERROR_NO_MEM && transferred == 0 &&
            !lcd->small_writes && n > TRVM_WRITE_CHUNK) {
            fprintf(stderr, "note: the kernel refused a %zu-byte frame as "
                    "one USB transfer, so frames now go out in %d-byte "
                    "writes\n", n, TRVM_WRITE_CHUNK);
            lcd->small_writes = true;
            continue;                        /* the same bytes again */
        }
        if (rc != 0) {
            set_usb_err(rc); /* I/O error */
            fprintf(stderr,
                    "bulk OUT ep=0x%02x %zu-byte write failed: %s\n",
                    lcd->ep_out, n, s_last_usb_err);
            return TRVM_ERR_WRITE_IO;
        }
        if (transferred < (int)n)
            return TRVM_ERR_SHORT_WRITE;     /* the frame is incomplete */

        cursor    += n;
        remaining -= n;
    }

    /* Zero-length packet delimiter on 512-byte alignment. */
    if (total % 512 == 0) {
        int transferred = 0;
        int rc = libusb_bulk_transfer(lcd->dev, lcd->ep_out, NULL, 0,
                                      &transferred, TRVM_ZLP_TIMEOUT);
        if (rc != 0) {
            set_usb_err(rc);
            status = TRVM_ERR_WRITE_IO;
        }
    }
    return status;
}

/*
 * Assemble a contiguous 64-byte-header + JPEG-payload buffer for the given
 * JPEG bytes. Returns the malloc'd buffer (caller frees) or NULL on OOM.
 */
static uint8_t *build_wire_frame(const uint8_t *jpeg, size_t jpeg_len)
{
    size_t total = TRVM_FRAME_HDR_LEN + jpeg_len;
    uint8_t *frame = malloc(total);
    if (frame == NULL)
        return NULL;
    trvm_build_frame_header(frame, jpeg_len);          /* [0..63]  */
    memcpy(frame + TRVM_FRAME_HDR_LEN, jpeg, jpeg_len);  /* [64..]  */
    return frame;
}

/* ------------------------------------------------------------------
 * Push one upright 480x854 RGB portrait to the panel:
 *
 *   1. Transpose-encode to an 854x480 wire JPEG at quality 70; if the
 *      payload would exceed the 450,000-byte wire ceiling, step the
 *      quality down until the JPEG fits (never exceed the cap). The
 *      encoder does the 90-degree rotation itself, so no landscape
 *      buffer is ever built.
 *   2. Build the 64-byte header + JPEG into ONE contiguous buffer. The
 *      firmware must receive header and payload as a single unbroken
 *      stream (the header declares the payload length and the JPEG is
 *      decoded as one unit spanning the boundary), so they are
 *      concatenated, never sent from separate buffers.
 *   3. Send the buffer (see push_wire).
 * ------------------------------------------------------------------ */
int usb_lcd_send_frame(struct usb_lcd *lcd, const uint8_t *portrait)
{
    if (lcd == NULL || lcd->dev == NULL || !lcd->connected)
        return TRVM_ERR_USB_IO;

    /* 1. Transpose-encode, stepping quality down to fit the payload cap. */
    uint8_t *jpeg_buf = NULL;
    size_t jpeg_len = 0;
    if (trvm_jpeg_encode_portrait_capped(portrait, &jpeg_buf, &jpeg_len) != 0)
        return TRVM_ERR_JPEG;

    /* 2. Frame buffer from the finished JPEG bytes. */
    uint8_t *frame = build_wire_frame(jpeg_buf, jpeg_len);
    free(jpeg_buf); /* encoder output no longer needed once copied */
    if (frame == NULL)
        return TRVM_ERR_FRAME_ALLOC;

    int status = push_wire(lcd, frame,
        TRVM_FRAME_HDR_LEN + (size_t)jpeg_len);
    free(frame);
    return status;
}

/* ------------------------------------------------------------------
 * Push an already-encoded 854x480 JPEG straight to the panel (no encoder):
 * the engine pre-built these bytes, so steady state is one header build +
 * one bulk write. The header and the writes are the same as in
 * usb_lcd_send_frame, so the firmware can't tell the two apart.
 * ------------------------------------------------------------------ */
int usb_lcd_send_jpeg(struct usb_lcd *lcd,
        const uint8_t *jpeg, size_t jpeg_len)
{
    if (lcd == NULL || lcd->dev == NULL || !lcd->connected)
        return TRVM_ERR_USB_IO;
    if (jpeg == NULL || jpeg_len == 0)
        return TRVM_ERR_JPEG; /* nothing to send */

    uint8_t *frame = build_wire_frame(jpeg, jpeg_len);
    if (frame == NULL)
        return TRVM_ERR_FRAME_ALLOC;

    int status = push_wire(lcd, frame,
        TRVM_FRAME_HDR_LEN + (size_t)jpeg_len);
    free(frame);
    return status;
}

void usb_lcd_close(struct usb_lcd *lcd)
{
    if (lcd == NULL)
        return;
    if (lcd->dev != NULL) {
        if (lcd->connected)
            libusb_release_interface(lcd->dev, TRVM_IFACE);
        libusb_close(lcd->dev);
        lcd->dev = NULL;
    }
    free(lcd);
}

/* libusb starts once, on the first open, and stays up across reconnects;
 * this shuts libusb down when the program exits. */
void usb_lcd_shutdown(void)
{
    if (g_ctx != NULL) {
        libusb_exit(g_ctx);
        g_ctx = NULL;
    }
}
