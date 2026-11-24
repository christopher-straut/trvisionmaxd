/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* errors.h: the daemon's negative error codes, shared by every module.
 *
 * Transport codes (-1..-9) come from usb_lcd.c; the rest come from the
 * theme, render, font, sampler, and video layers. main.c maps each one
 * to a message (err_code_msg). */
#ifndef TRVISIONMAXD_ERRORS_H
#define TRVISIONMAXD_ERRORS_H

/* USB transport (usb_lcd.c) */
#define TRVM_ERR_NOT_FOUND        -1  /* no 87ad:70db device               */
#define TRVM_ERR_CLAIM            -2  /* could not open / claim interface  */
#define TRVM_ERR_HANDSHAKE        -3  /* handshake: no / short reply       */
#define TRVM_ERR_WRONG_DEVICE     -4  /* handshake: wrong PM / SUB         */
#define TRVM_ERR_USB_IO           -5  /* libusb init / not connected / I/O */
#define TRVM_ERR_JPEG             -6  /* JPEG encode failed / empty        */
#define TRVM_ERR_SHORT_WRITE      -7  /* a write sent fewer bytes than asked */
#define TRVM_ERR_WRITE_IO         -8  /* bulk write I/O failure            */
#define TRVM_ERR_FRAME_ALLOC      -9  /* could not allocate frame buffer   */
#define TRVM_ERR_NO_MEM           -10 /* allocation failure                */

/* Theme / render / video */
#define TRVM_ERR_THEME_MISSING    -20 /* theme dir or theme.txt not found    */
#define TRVM_ERR_THEME_STRUCTURE  -21 /* bad structure / geometry / dup name */
#define TRVM_ERR_FIELD_UNKNOWN    -22 /* widget references an unknown field  */
#define TRVM_ERR_COLOR_BAD        -23 /* not a #RRGGBB color                 */
#define TRVM_ERR_BG_IMAGE         -24 /* background.jpg wrong name / bad     */
#define TRVM_ERR_WIDGET_PROP      -25 /* bad / missing / unknown property    */
#define TRVM_ERR_FONT_MISSING     -26 /* no usable font (theme or system)    */
#define TRVM_ERR_VIDEO            -27 /* background video undecodable/missing */

#endif /* TRVISIONMAXD_ERRORS_H */
