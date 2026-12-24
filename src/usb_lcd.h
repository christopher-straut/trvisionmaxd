/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* usb_lcd.h: USB transport for the Thermalright Peerless Assassin 120
 * Vision Max (87AD:70DB), single-device scope.
 */
#ifndef TRVISIONMAXD_USB_LCD_H
#define TRVISIONMAXD_USB_LCD_H

#include "frame.h" /* wire geometry (WIRE_W/H, PORTRAIT_W/H) + frame header */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libusb-1.0/libusb.h>

#include "errors.h" /* TRVM_ERR_* (transport codes -1..-10 live there too) */

/* ── Wire constants ─────────────────────────────────────────────────────
 *
 * The physical screen is 480x854 (portrait); the firmware speaks 854x480
 * (landscape). We compose frames upright in a 480x854 RGB buffer and
 * rotate them 90deg into the 854x480 wire layout while we JPEG-encode,
 * so no temporary landscape buffer is ever built.
 */
#define TRVM_VID      0x87ad   /* ChiZhu Tech */
#define TRVM_PID      0x70db   /* "USBDISPLAY" bulk device */

#define TRVM_EP_OUT   0x01    /* bulk OUT (write) endpoint */
#define TRVM_EP_IN    0x81    /* bulk IN  (read)  endpoint */
#define TRVM_CONFIG   1
#define TRVM_IFACE    0

/* Strict hardware scope: only the Vision Max (PM 11, SUB 5). Any other PM or
 * SUB aborts with a clear diagnostic instead of guessing a geometry. */
#define TRVM_EXPECTED_PM   11
#define TRVM_EXPECTED_SUB  5

#define TRVM_HANDSHAKE_REQ_LEN   64    /* bytes of the init request written  */
#define TRVM_HANDSHAKE_RESP_LEN  1024  /* bytes of the reply we ask for      */
#define TRVM_HANDSHAKE_TIMEOUT  1000   /* ms, per exchange                   */
#define TRVM_HANDSHAKE_RETRIES   3     /* settle time for the firmware to
#boot */

#define TRVM_WRITE_CHUNK  (16 * 1024) /* bytes per write when a frame
                                       * can't go out as one transfer  */
#define TRVM_ZLP_TIMEOUT     5000    /* ms for the (usually fast) writes   */

struct libusb_device_handle;

/*
 * The device connection. Everything the protocol layer needs: the raw libusb
 * handle plus the resolved, handshake-validated identity of the panel.
 */
struct usb_lcd {
    struct libusb_device_handle *dev;
    uint8_t pm;   /* echoed resp[24]: must equal TRVM_EXPECTED_PM          */
    uint8_t sub;  /* echoed resp[36]: must equal TRVM_EXPECTED_SUB         */
    uint8_t ep_out; /* resolved OUT endpoint (expected TRVM_EP_OUT)        */
    uint8_t ep_in;  /* resolved IN  endpoint  (expected TRVM_EP_IN)         */
    bool    connected;
    bool    small_writes; /* frames go out in TRVM_WRITE_CHUNK pieces
                           * (see push_wire in usb_lcd.c)            */
};

/*
 * Open the device, claim interface 0, and perform the init handshake.
 *
 * On success *pm_out and *sub_out are set and 0 is returned. On failure a
 * non-zero code is returned and, when *err_msg is non-NULL, *err_msg points
 * to a statically allocated, NUL-terminated human-readable reason (valid
 * until the next call).
 *
 * Return codes:
 *   0                  success
 *  -1                 device not found
 *  -2                 could not open or claim interface 0
 *  -3                 handshake produced no / short reply
 *  -4                 device rejected: wrong PM or SUB (not a Vision Max)
 *  -5                 libusb could not be initialized
 *  -10                out of memory
 */
int usb_lcd_open(struct usb_lcd **out, uint8_t *pm_out, uint8_t *sub_out,
                 const char **err_msg);

/* Release the connection (interface + handle). Safe on an unopened struct. */
void usb_lcd_close(struct usb_lcd *lcd);

/* Shut libusb down. Call once, when the program exits; usb_lcd_close
 * leaves libusb running so a reconnect doesn't restart libusb. */
void usb_lcd_shutdown(void);

/*
 * Build the full wire frame for an upright 480x854 RGB portrait buffer and
 * write the frame. The buffer must hold TRVM_PORTRAIT_W*TRVM_PORTRAIT_H*3 bytes
 * (480x854 RGB triplets, row-major). This builds the 64-byte picture frame
 * header, JPEG-encodes the payload (rotating 90deg into the 854x480 wire
 * layout while doing so, so no landscape intermediate buffer is needed),
 * and pushes header+payload to the OUT endpoint as one transfer (with a
 * zero-length packet if the total is a multiple of 512).
 *
 * Return 0 on success, or a non-zero error code:
 *  -6                 JPEG encoding failed
 *  -7                 a bulk write sent fewer bytes than requested
 *  -8                 USB write I/O failure
 *  -9                 could not allocate the frame buffer
 */
int usb_lcd_send_frame(struct usb_lcd *lcd, const uint8_t *portrait);

/*
 * Push an already-encoded 854x480 (TRVM_WIRE_W x TRVM_WIRE_H) JPEG payload
 * straight to the panel, skipping the encoder: builds the 64-byte header
 * and bulk-writes header+payload exactly as usb_lcd_send_frame() does:
 * one buffer, written as one transfer, then an empty packet if the
 * length is a multiple of 512.
 *
 * `jpeg` must hold a valid complete JPEG image; the engine pre-encodes
 * each frame once and loops these bytes, so this path is what keeps the
 * steady-state cost down to one USB write per frame.
 *
 * Return 0 on success, -6 if jpeg is NULL/empty, -7 on a short bulk
 * write, -8 on a USB I/O failure, and -9 if the header+payload frame
 * buffer cannot be allocated.
 */
int usb_lcd_send_jpeg(struct usb_lcd *lcd,
                      const uint8_t *jpeg, size_t jpeg_len);

#endif /* TRVISIONMAXD_USB_LCD_H */
