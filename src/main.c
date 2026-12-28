/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* main.c: trvisionmaxd's entry point, with the command line, theme lookup,
 * the main loop, --preview, --list-themes, --fields and the --pick menu.
 *
 * The main loop samples the system every 0.5 s, draws the theme, and
 * sends the screen a JPEG at least twice a second. Left without a new
 * picture for a couple of seconds, the screen shows its built-in logo
 * again, so the steady stream also keeps the theme on screen. When the
 * screen is missing, the daemon waits and retries, and a
 * missing or broken theme falls back to the default one.
 *
 * The options and exit codes are documented in usage() below and in
 * man/trvisionmaxd.1.
 */
#include <errno.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "fields.h"
#include "frame.h"
#include "render.h"
#include "theme.h"
#include "usb_lcd.h"
#include "jpeg.h"
#include "video.h"

/* Back-off after a render failure. */
#define TICK_US          (2 * 1000 * 1000)

/* Static themes redraw twice a second, on each half second of the wall
 * clock, so a clock with seconds changes right as the second turns, and
 * the data fields (sampled every TRVM_SAMPLE_PERIOD_S) show each new
 * sample. The small offset makes sure localtime() already reports the new
 * second when we render. Sending this often also keeps the screen from
 * falling back to its built-in logo. */
#define STATIC_TICK_NS        (500 * 1000 * 1000)
#define STATIC_TICK_OFFSET_NS (5 * 1000 * 1000)

/* Nanoseconds until STATIC_TICK_OFFSET_NS past the next half second of
 * the wall clock: always more than 0 and at most one tick plus the
 * offset. */
static long ns_to_next_tick(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        return STATIC_TICK_NS;
    long slot = now.tv_nsec / STATIC_TICK_NS + 1;   /* next tick */
    return slot * STATIC_TICK_NS + STATIC_TICK_OFFSET_NS - now.tv_nsec;
}

/* Sleep until the next tick. The wait is worked out fresh each time, so
 * the ticks stay aligned even if a frame took a while, and the sleep
 * returns early (EINTR) on SIGINT/SIGTERM. The sleep is a relative one on
 * purpose: an absolute CLOCK_REALTIME sleep waits for the wall clock to
 * reach the target, so a clock set back by an hour would stop the frames
 * for an hour and the screen would show its logo. A relative sleep ends
 * after one tick whatever happens to the wall clock. */
static void sleep_to_next_tick(void)
{
    const long ns = ns_to_next_tick();
    const struct timespec d = { ns / 1000000000L, ns % 1000000000L };
    nanosleep(&d, NULL);
}

/* How long to wait before re-attempting a (re)connect while the device is
 * not available (e.g. still re-enumerating). Keeps a missing panel from
 * turning the connect path into a hot spin. */
#define RECONNECT_SETTLE_MS 500

/* Static flag so the handler is async-signal-safe: it only sets a bool. */
static volatile sig_atomic_t g_quit;

static void on_sigint(int sig)
{
    (void)sig;
    g_quit = 1;
}

/* ── Argument handling ────────────────────────────────────────────── */

static const char *err_code_msg(int code)
{
    switch (code) {
    case -1:  return "no 87ad:70db USB device found";
    case -2:  return "could not open or claim the device (permissions? udev rule?)";
    case -3:  return "handshake produced no reply (firmware not ready?)";
    case -4:  return "device rejected the handshake (not a Vision Max)";
    case -5:  return "USB unavailable (libusb init failed or device not connected)";
    case -6:  return "JPEG encoding failed";
    case -7:  return "USB write cut short (the frame was not fully sent)";
    case -8:  return "USB write I/O failure";
    case -9:  return "could not allocate the frame buffer";
    case -10: return "out of memory";
    case -20: return "theme not found";
    case -21: return "theme structure error (see message above)";
    case -22: return "theme references an unknown field";
    case -23: return "theme has a bad color value (expected #RRGGBB)";
    case -24: return "background.jpg missing or undecodable";
    case -25: return "theme has a bad / missing widget property";
    case -26: return "no usable font (theme font file or system default)";
    case -27: return "background video missing or undecodable";
    default:  return "internal error";
    }
}

static void print_version(void)
{
    printf("trvisionmaxd %s\n", VERSION);
    printf("Copyright (C) 2026 Christopher Straut\n");
    printf("License: MIT <https://opensource.org/license/mit>.\n");
    printf("This is free software: you are free to change and redistribute it.\n");
    printf("There is NO WARRANTY, to the extent permitted by law.\n");
    printf("\n");
    printf("trvisionmaxd is an independent project. It is not affiliated with,\n");
    printf("endorsed by, or supported by Thermalright. Product names and trademarks\n");
    printf("belong to their owners, and this project uses those names only to\n");
    printf("identify the hardware it works with.\n");
}

static void usage(FILE *out)
{
    fprintf(out,
        "usage: trvisionmaxd [options]\n"
        "\n"
        "Options:\n"
        "  --theme T         theme directory, or a name resolved against\n"
        "                    /etc/trvisionmaxd/themes/<name> and\n"
        "                    /usr/share/trvisionmaxd/themes/<name>\n"
        "                    (default: \"ridges\")\n"
        "  --preview FILE    render the theme once to FILE (JPEG) and exit\n"
        "  --list-themes     list discovered themes and exit\n"
        "  --pick            choose the service's theme from a menu, with a\n"
        "                    live preview on the panel (run with sudo)\n"
        "  --fields          print every data field a theme can show, with\n"
        "                    its current value (including each drive)\n"
        "  --version         print version information and exit\n"
        "  -h, --help        show this help\n"
        "\n"
        "The installed service reads its theme from\n"
        "/etc/trvisionmaxd/trvisionmaxd.conf. See trvisionmaxd(1).\n");
}

/* Parse argv into *theme, *preview, and *do_list.
 * Exit codes: 0 ok, 1 usage. (1 is also the "usage" exit per header.) */
static void parse_args(int argc, char **argv, const char **theme_out,
                       const char **preview_out, int *do_list, int *do_pick,
                       int *do_fields)
{
    const char *theme = NULL;
    *do_list = 0;
    *do_pick = 0;
    *do_fields = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(stdout);
            exit(0);
        } else if (strcmp(a, "--version") == 0 || strcmp(a, "-v") == 0) {
            print_version();
            exit(0);
        } else if (strcmp(a, "--list-themes") == 0) {
            *do_list = 1;
        } else if (strcmp(a, "--pick") == 0) {
            *do_pick = 1;
        } else if (strcmp(a, "--fields") == 0) {
            *do_fields = 1;
        } else if (strcmp(a, "--preview") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --preview requires a file name\n");
                usage(stderr);
                exit(1);
            }
            *preview_out = argv[++i];
        } else if (strcmp(a, "--theme") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --theme requires an argument\n");
                usage(stderr);
                exit(1);
            }
            theme = argv[++i];
        } else if (strncmp(a, "--theme=", 8) == 0) {
            theme = a + 8;
        } else {
            fprintf(stderr, "error: unknown option '%s'\n", a);
            usage(stderr);
            exit(1);
        }
    }
    *theme_out = theme;
}

/* ── Theme discovery ──────────────────────────────────────────────── */

/* Theme roots, searched in this order after a literal path:
 *   /etc/trvisionmaxd/themes        local themes
 *   /usr/share/trvisionmaxd/themes  the packaged themes */
#define TRVM_DEFAULT_THEME "ridges"
#ifndef TRVM_THEME_LOCAL_DIR      /* overridable at build time (tests) */
#define TRVM_THEME_LOCAL_DIR  "/etc/trvisionmaxd/themes"
#endif
#ifndef TRVM_THEME_SYSTEM_DIR
#define TRVM_THEME_SYSTEM_DIR "/usr/share/trvisionmaxd/themes"
#endif
static const char *THEME_LOCAL_DIR  = TRVM_THEME_LOCAL_DIR;
static const char *THEME_SYSTEM_DIR = TRVM_THEME_SYSTEM_DIR;

/* "<a>/<b>" into out. Returns 1, or 0 if the result would not fit (a
 * truncated path must never be used: the cut-off path names some other
 * file). */
static int path_join(char *out, size_t n, const char *a, const char *b)
{
    int r = snprintf(out, n, "%s/%s", a, b);
    return r >= 0 && (size_t)r < n;
}

/* Is `dir` a valid theme directory? (theme.txt present and readable.) */
static int theme_dir_valid(const char *dir)
{
    char path[PATH_MAX];
    return path_join(path, sizeof path, dir, "theme.txt") &&
           access(path, R_OK) == 0;
}

/* Resolve a user-supplied theme spec ("ridges", a relative path, or an
 * absolute path) into `out`. Returns 1 on success (and fills `out`), 0 if
 * no candidate resolved to a valid theme dir (an over-long candidate
 * counts as not found). */
static int resolve_theme(const char *spec, char *out, size_t n)
{
    if (spec == NULL || spec[0] == '\0')
        spec = TRVM_DEFAULT_THEME;

    /* 1) If the spec already points at a valid theme dir, use the spec. */
    if (theme_dir_valid(spec)) {
        int r = snprintf(out, n, "%s", spec);
        return r >= 0 && (size_t)r < n;
    }

    /* 2) Local (/etc), then 3) packaged themes. */
    if (path_join(out, n, THEME_LOCAL_DIR, spec) && theme_dir_valid(out))
        return 1;
    return path_join(out, n, THEME_SYSTEM_DIR, spec) && theme_dir_valid(out);
}

/* ── Commands ─────────────────────────────────────────────────────── */

/* Print "name  path" for every valid theme directory directly under
 * `root`, sorted by name; returns the number printed. A name already
 * printed from an earlier root is shadowed (that's the one --theme NAME
 * picks), so the later one is marked as shadowed. */
static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static char *g_listed[256];
static int   g_n_listed;

static int list_themes_in(const char *root)
{
    char *names[256];
    int n = 0, printed = 0;
    DIR *d = opendir(root);
    if (!d)
        return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 256) {
        if (e->d_name[0] == '.')   /* ".", "..", hidden */
            continue;
        char full[PATH_MAX];
        if (path_join(full, sizeof full, root, e->d_name) &&
            theme_dir_valid(full) && (names[n] = strdup(e->d_name)) != NULL)
            n++;
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof names[0], name_cmp);

    for (int i = 0; i < n; i++) {
        int shadowed = 0;
        for (int j = 0; j < g_n_listed; j++)
            if (strcmp(g_listed[j], names[i]) == 0)
                shadowed = 1;
        printf("%-14s %s/%s%s\n", names[i], root, names[i],
               shadowed ? "  (hidden by the one above)" : "");
        printed++;
        if (!shadowed && g_n_listed < 256)
            g_listed[g_n_listed++] = names[i];
        else
            free(names[i]);
    }
    return printed;
}

static int cmd_list_themes(void)
{
    int printed = 0;
    printed += list_themes_in(THEME_LOCAL_DIR);
    printed += list_themes_in(THEME_SYSTEM_DIR);
    for (int i = 0; i < g_n_listed; i++)
        free(g_listed[i]);

    if (!printed)
        fprintf(stderr, "no themes found (looked in %s and %s)\n",
                THEME_LOCAL_DIR, THEME_SYSTEM_DIR);
    return 0;
}

static int exit_for_theme_error(int code)
{
    /* Theme-not-found -> exit 2; other theme errors -> exit 3. */
    return (code == TRVM_ERR_THEME_MISSING) ? 2 : 3;
}

/* Resolve and load a theme. Returns 0, or an exit code (2 not found,
 * 3 invalid, 4 out of memory) after printing why. */
static int load_theme(const char *theme_spec, struct trvm_theme **th_out,
                      char *dir_out, size_t dir_len)
{
    char dir[PATH_MAX];
    if (!resolve_theme(theme_spec, dir, sizeof(dir))) {
        fprintf(stderr, "error: theme '%s' not found\n",
                theme_spec && theme_spec[0] ? theme_spec : TRVM_DEFAULT_THEME);
        return 2;
    }
    char err[256] = {0};
    struct trvm_theme *th = NULL;
    int rc = trvm_theme_load(dir, &th, err, sizeof(err));
    if (rc == TRVM_ERR_NO_MEM) {
        fprintf(stderr, "error: out of memory\n");
        return 4;
    }
    if (rc != 0) {
        fprintf(stderr, "error: theme '%s' invalid: %s\n",
                dir, err[0] ? err : err_code_msg(rc));
        return exit_for_theme_error(rc);
    }
    *th_out = th;
    snprintf(dir_out, dir_len, "%s", dir);
    return 0;
}

/* Load a theme and open its renderer. A theme can fail at either step:
 * theme.txt is checked by the load, and the files the theme names (the
 * background picture, the fonts) are opened by the renderer. Returns 0,
 * or an exit code (2 not found, 3 invalid, 4 out of memory) after
 * printing why. */
static int open_theme(const char *theme_spec, struct trvm_theme **th_out,
                      struct trvm_render **r_out,
                      char *dir_out, size_t dir_len)
{
    struct trvm_theme *th = NULL;
    int rc = load_theme(theme_spec, &th, dir_out, dir_len);
    if (rc != 0)
        return rc;
    struct trvm_render *r = NULL;
    rc = trvm_render_open(&r, th);
    if (rc != 0) {
        trvm_theme_free(th);
        if (rc == TRVM_ERR_NO_MEM) {
            fprintf(stderr, "error: out of memory\n");
            return 4;
        }
        fprintf(stderr, "error: theme '%s' invalid: %s\n",
                dir_out, err_code_msg(rc));
        return 3;
    }
    *th_out = th;
    *r_out = r;
    return 0;
}

/* The sources the theme's widgets read (TRVM_SRC_* bits). */
static unsigned theme_sources(const struct trvm_theme *th)
{
    unsigned sources = 0;
    for (int i = 0; i < th->n_widgets; i++)
        sources |= trvm_field_sources(th->widgets[i].field);
    return sources;
}

/* Does any widget show a gpu.* field? Only then is NVIDIA's library
 * loaded (the library costs about 25 MB while loaded). */
static int theme_uses_gpu(const struct trvm_theme *th)
{
    return (theme_sources(th) & TRVM_SRC_GPU) != 0;
}

/* Point the sampler at the sources the theme shows. That includes
 * starting GPU sampling if the theme shows GPU readings, and logging why
 * those readings are empty when there's no GPU to read. */
static void sampler_prepare(struct trvm_sampler *s, const struct trvm_theme *th)
{
    /* Read only what the theme shows. (The picker keeps reading every
     * source, so the readings are there the moment a theme is picked.) */
    trvm_sampler_want(s, theme_sources(th));
    if (!theme_uses_gpu(th))
        return;
    trvm_sampler_use_gpu(s);
    const char *note = trvm_sampler_note(s);
    if (note[0])
        fprintf(stderr, "note: %s\n", note);
}

static void init_sampler_or_die(struct trvm_sampler **s_out,
                                const struct trvm_theme *th)
{
    struct trvm_sampler *s = NULL;
    if (trvm_sampler_init(&s) != 0) {
        fprintf(stderr, "error: out of memory initializing sampler\n");
        exit(4);
    }
    *s_out = s;
    sampler_prepare(s, th);
}

/* How long (ms) to keep retrying a video background open before falling
 * back to the theme's default background color. */
#define VIDEO_REOPEN_SETTLE_MS 5000

/* Monotonic clock in milliseconds. Paces the sampler and the video
 * open retries. (Whole seconds were too coarse: a "2 s" sample window
 * could really be anywhere from 1 s to 3 s.) */
static long long mono_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Try once to open the panel. Returns 1 (and sets *lcd) when connected;
 * on failure logs why and returns 0. */
static int lcd_try_connect(struct usb_lcd **lcd)
{
    uint8_t pm = 0, sub = 0;
    const char *cerr = NULL;
    /* Retries come every couple of seconds while the panel is missing:
     * log each distinct reason once (the journal of a
     * service with the cooler unplugged would fill with copies). */
    static char last_err[256];
    if (usb_lcd_open(lcd, &pm, &sub, &cerr) != 0) {
        const char *msg = cerr ? cerr : "unknown error";
        if (strcmp(msg, last_err) != 0) {
            fprintf(stderr, "not connected: %s (retrying quietly)\n", msg);
            snprintf(last_err, sizeof last_err, "%s", msg);
        }
        *lcd = NULL;
        return 0;
    }
    last_err[0] = '\0';
    printf("handshake OK: PM=%u SUB=%u (Peerless Assassin 120 Vision Max)\n",
           (unsigned)pm, (unsigned)sub);
    return 1;
}

/* How a run of one theme is controlled. The daemon runs until a signal
 * (stop = &g_quit, wait = NULL: plain sleeps); the theme picker passes a
 * wait function that reads the keyboard while waiting, and sets *stop to
 * move on to another theme. wait(user, ms) must return within about `ms`;
 * the loop also calls wait with 0 between video frames and during a
 * video's pre-pass,
 * so keys are handled promptly there too. */
struct run_ctl {
    volatile sig_atomic_t *stop;
    void (*wait)(void *user, long ms);
    void *user;
    int keep_decoder;   /* more videos will follow: keep the decoder loaded */
};

static int run_stopped(const struct run_ctl *ctl)
{
    return g_quit || *ctl->stop;
}

static void run_wait(const struct run_ctl *ctl, long ms)
{
    if (ctl->wait)
        ctl->wait(ctl->user, ms);
    else if (ms > 0)
        usleep((useconds_t)ms * 1000);
}

/* Milliseconds until the next static-theme tick (see sleep_to_next_tick). */
static long ms_to_next_tick(void)
{
    return ns_to_next_tick() / 1000000 + 1;
}

/* Loading screen while a video background builds its frame cache (which
 * can take a minute for a long clip): the pre-pass reports progress after
 * every decoded frame, and this pushes a "Loading video" frame at most
 * every LOADING_PUSH_MS, fast enough to keep the panel off its logo. */
#define LOADING_PUSH_MS     500
#define LOADING_RECONNECT_MS 2000

struct loading_ctx {
    struct usb_lcd   **lcd;
    struct trvm_render *r;
    uint8_t           *portrait;
    long long          next_push_ms;
    long long          next_connect_ms;
    const struct run_ctl *ctl;
};

static void loading_progress(void *user, double fraction)
{
    struct loading_ctx *c = user;
    if (c->ctl->wait)
        c->ctl->wait(c->ctl->user, 0);   /* keys, during a long pre-pass */
    const long long now = mono_now_ms();
    if (now < c->next_push_ms)
        return;
    c->next_push_ms = now + LOADING_PUSH_MS;
    if (*c->lcd == NULL) {
        if (now < c->next_connect_ms)
            return;
        c->next_connect_ms = now + LOADING_RECONNECT_MS;
        if (!lcd_try_connect(c->lcd))
            return;
    }
    trvm_render_loading(c->r, fraction, c->portrait);
    if (usb_lcd_send_frame(*c->lcd, c->portrait) != 0) {
        usb_lcd_close(*c->lcd);
        *c->lcd = NULL;
    }
}

/* The most memory the splicer may use for finished frames of a looping
 * video. The packaged themes need 5 to 12 MB. A longer clip keeps the
 * frames that fit and splices the rest in full every time. */
#define SPLICER_MAX_BYTES ((size_t)32 * 1024 * 1024)

/* Widgets over video, fast path: splice the widget overlay into the cached
 * frame's DCT coefficients (jpeg.h). Returns 1 with *out / *out_len set
 * (and *owned to what the caller must free, or NULL), or 0 if the caller
 * should use the pixel path instead (no plan, a frame layout the splice
 * doesn't handle, or a result over the payload cap), logged once, since
 * the message would repeat for every frame. */
static int splice_frame(const struct trvm_render *r, struct trvm_splicer *sp,
                        size_t index, const uint8_t *jpeg, size_t len,
                        const uint8_t **out, size_t *out_len, uint8_t **owned)
{
    static int warned;
    const struct trvm_splice_plan *plan = trvm_render_splice_plan(r);
    *owned = NULL;
    if (sp && plan &&
        trvm_splicer_frame(sp, index, jpeg, len, plan, out, out_len) == 0 &&
        *out_len <= (size_t)TRVM_JPEG_PAYLOAD_CAP)
        return 1;
    if (plan && trvm_jpeg_splice(jpeg, len, plan, owned, out_len) == 0) {
        *out = *owned;
        if (*out_len <= (size_t)TRVM_JPEG_PAYLOAD_CAP)
            return 1;
        free(*owned);
        *owned = NULL;
    }
    if (!warned) {
        fprintf(stderr, "note: widget splice unavailable for this video; "
                "using the slower decode/re-encode path\n");
        warned = 1;
    }
    return 0;
}

/* Show one theme on the panel: poll -> compose -> push, until run_stopped(ctl).
 * For a static theme that's every 0.5 s; for a video background the loop is
 * frame-paced (one push per cached frame, at 1x), with the sampler throttled to
 * every 0.5 s. *lcdp is the caller's connection (NULL = not connected yet),
 * and run_theme changes *lcdp itself each time the panel connects or drops,
 * so the caller (the picker's status line) always sees the current state.
 * The connection stays open on return. */
static void run_theme(struct trvm_theme *th, struct trvm_render *r,
                      struct trvm_sampler *s, struct usb_lcd **lcdp,
                      const struct run_ctl *ctl)
{
    /* Prime the delta baselines before the first displayed frame (the
     * daemon's cadence would do this naturally; this poll does the
     * priming up front). */
    struct trvm_snap snap;
    trvm_sampler_poll(s, &snap);

    /* `portrait` is the loading screen of a video. `wire` is the decoded video frame the
     * widget overlay is blended onto, already in wire layout. */
    static uint8_t portrait[TRVM_PORTRAIT_W * TRVM_PORTRAIT_H * 3];
    static uint8_t wire[TRVM_WIRE_W * TRVM_WIRE_H * 3];

    struct trvm_video *vv = NULL;
    if (th->bg.kind == TRVM_BG_VIDEO) {
        char verr[160];
        /* Connect first and show a loading screen during the pre-pass. */
        struct loading_ctx lc = { lcdp, r, portrait, 0, 0, ctl };
        loading_progress(&lc, 0.0);
        /* Keep retrying while the video can't open (e.g. still being copied
         * in, or temporarily locked); fall back to the default color after
         * VIDEO_REOPEN_SETTLE_MS. */
        long long open_deadline = mono_now_ms() + VIDEO_REOPEN_SETTLE_MS;
        while (!run_stopped(ctl)) {
            if (trvm_video_open(th->bg.path, th->bg.seg_start,
                                th->bg.seg_end, th->bg.n_segs, th->bg.fps,
                                ctl->stop, loading_progress, &lc,
                                &vv, verr, sizeof verr) == 0 &&
                vv) {
                printf("video: %s\n", th->bg.path);
                break;
            }
            vv = NULL;
            if (run_stopped(ctl))
                break;
            fprintf(stderr, "video: cannot open %s (%s); retrying...\n",
                    th->bg.path, verr[0] ? verr : "unknown");
            run_wait(ctl, 500);   /* 500 ms between tries */
            if (mono_now_ms() >= open_deadline)
                break;
        }
        if (!vv && !run_stopped(ctl))
            fprintf(stderr,
                    "video: giving up on %s, using the default background color\n",
                    th->bg.path);
        /* The frames are cached (or the video is given up on), so the
         * decoder and ffmpeg have nothing left to do. */
        if (!ctl->keep_decoder)
            trvm_video_unload_decoder();
    }

    /* Sample every TRVM_SAMPLE_PERIOD_S and reuse `snap` between samples
     * (video frames come far faster). Rates first appear ~0.5 s in. */
    long long last_sample_ms = mono_now_ms();

    /* The encoder for still frames, which re-encodes only the parts of the
     * picture that changed since the frame before. Opened at the first
     * still frame. */
    struct trvm_still *still = NULL;

    /* Puts the widgets on the video's frames. (Without it, on OOM, each
     * frame is spliced on its own.) */
    struct trvm_splicer *splicer = NULL;
    if (vv && th->n_widgets > 0) {
        const size_t spare = trvm_video_spare_bytes(vv);
        trvm_splicer_open(&splicer, trvm_video_frame_count(vv),
                          spare < SPLICER_MAX_BYTES ? spare
                                                    : SPLICER_MAX_BYTES);
    }

    while (!run_stopped(ctl)) {
        /* (Re)connect if we don't have a live connection yet. */
        if (*lcdp == NULL && !lcd_try_connect(lcdp)) {
            run_wait(ctl, RECONNECT_SETTLE_MS);
            continue;
        }

        /* One frame's worth of work: refresh the sampler if due, compose,
         * push. In video mode the pace is set so the cached clip is
         * walked in its own duration (exactly 1x playback; the theme's
         * fps only thins the cache); in static mode the pace is every half
     * second. */
        long long now_ms = mono_now_ms();
        if (now_ms - last_sample_ms >= (long long)(TRVM_SAMPLE_PERIOD_S * 1000)) {
            trvm_sampler_poll(s, &snap);
            last_sample_ms = now_ms;
            if (trvm_sampler_gpu_arrived(s))
                fprintf(stderr, "note: NVIDIA's library reports a GPU "
                        "now, so the gpu.* fields have readings\n");
        }

        trvm_snap_refresh_clock(&snap);

        if (vv) {
            /*
             * The engine paces this frame's slot and hands back its cached
             * wire JPEG (already rotated, scaled, and encoded at open).
             *
             *  - No widgets: send the cached bytes as they are.
             *  - With widgets: splice the widget overlay into the frame
             *    (or, failing that, decode / blend / re-encode); the
             *    overlay is re-rendered only when the data changes.
             *
             * On an engine error, close the video and fall back to the
             * theme's default background color (render_frame below).
             */
            if (ctl->wait)
                ctl->wait(ctl->user, 0);
            const uint8_t *cached = NULL;
            size_t cached_len = 0;
            const char *verr = NULL;
            if (trvm_video_present_frame(vv, ctl->stop, &cached,
                                         &cached_len) != 0)
                verr = "video present error";
            if (verr == NULL && cached == NULL)
                continue;                   /* stopping */

            /* The frame to send, and what must be freed after that. */
            const uint8_t *send = cached;
            size_t send_len = cached_len;
            uint8_t *composed = NULL;
            if (verr == NULL && th->n_widgets > 0) {
                if (trvm_render_update_overlay(r, &snap) != 0)
                    verr = "out of memory building the widget overlay";
                else if (!splice_frame(r, splicer, trvm_video_shown_index(vv),
                                       cached, cached_len, &send, &send_len,
                                       &composed)) {
                    /* Pixel path: decode, blend, re-encode. */
                    if (trvm_jpeg_decode_wire(cached, cached_len, wire) != 0)
                        verr = "cached video frame failed to decode";
                    else {
                        trvm_render_apply_overlay(r, wire);
                        if (trvm_jpeg_encode_wire_capped(wire, &composed,
                                                         &send_len) != 0)
                            verr = "composited video frame failed to encode";
                        send = composed;
                    }
                }
            }
            if (verr != NULL) {
                fprintf(stderr, "%s: closing the video and falling back to the "
                        "background color\n", verr);
                free(composed);
                trvm_splicer_close(splicer);
                splicer = NULL;
                trvm_video_close(vv);
                vv = NULL;
                continue;
            }

            int jrc = usb_lcd_send_jpeg(*lcdp, send, send_len);
            free(composed);
            if (jrc != 0) {
                fprintf(stderr, "send failed (rc=%d): %s, reconnecting...\n",
                        jrc, err_code_msg(jrc));
                usb_lcd_close(*lcdp);
                *lcdp = NULL;
            }
            continue; /* the engine already slept for this slot */
        }

        const uint8_t *picture = NULL, *dirty = NULL;
        int rr = trvm_render_update_frame(r, &snap, &picture, &dirty);
        if (rr != 0) {
            fprintf(stderr, "render failed (rc=%d): %s\n",
                    rr, err_code_msg(rr));
            run_wait(ctl, TICK_US / 1000);
            continue;
        }
        const uint8_t *jpeg = NULL;
        size_t jpeg_len = 0;
        int rc2 = TRVM_ERR_JPEG;
        if ((still || trvm_still_open(&still) == 0) &&
            trvm_still_encode(still, picture, dirty, &jpeg, &jpeg_len) == 0)
            rc2 = usb_lcd_send_jpeg(*lcdp, jpeg, jpeg_len);
        if (rc2 != 0) {
            fprintf(stderr, "send failed (rc=%d): %s, reconnecting...\n",
                    rc2, err_code_msg(rc2));
            usb_lcd_close(*lcdp);
            *lcdp = NULL;
            run_wait(ctl, RECONNECT_SETTLE_MS);
            continue;
        }

        /* Static themes redraw every half second of the wall clock. */
        if (ctl->wait)
            ctl->wait(ctl->user, ms_to_next_tick());
        else
            sleep_to_next_tick();
    }

    trvm_splicer_close(splicer);
    if (vv)
        trvm_video_close(vv);
    trvm_still_close(still);
}

/* The daemon: show the theme until SIGINT / SIGTERM. A theme that is
 * missing (say, removed by an upgrade) or broken (a bad edit, a missing
 * background picture or font) falls back to the default theme, so the
 * panel keeps working; the daemon gives up only if the default can't be
 * used either. */
static void daemon_run(const char *theme_spec)
{
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    char dir[PATH_MAX];
    int lrc = open_theme(theme_spec, &th, &r, dir, sizeof(dir));
    if (lrc == 2 || lrc == 3) {
        const int is_default = !theme_spec || !theme_spec[0] ||
                               strcmp(theme_spec, TRVM_DEFAULT_THEME) == 0;
        if (!is_default) {
            fprintf(stderr, "warning: showing the default theme '%s' "
                    "instead of '%s' (see the error above)\n",
                    TRVM_DEFAULT_THEME, theme_spec);
            lrc = open_theme(TRVM_DEFAULT_THEME, &th, &r, dir, sizeof(dir));
        }
    }
    if (lrc != 0)
        exit(lrc);
    struct trvm_sampler *s = NULL;
    init_sampler_or_die(&s, th);

    printf("theme: %s\n", dir);

    struct usb_lcd *lcd = NULL;
    const struct run_ctl ctl = { &g_quit, NULL, NULL, 0 };
    run_theme(th, r, s, &lcd, &ctl);

    usb_lcd_close(lcd);
    trvm_render_close(r);
    trvm_theme_free(th);
    trvm_sampler_free(s);
    printf("\nbye\n");
}

/* --preview: one frame of the theme with live data, written as a JPEG.
 * Samples twice a second apart so the rate fields have values, and a
 * video theme is composited over the first frame of its clip. */
static int cmd_preview(const char *theme_spec, const char *out_path)
{
    struct trvm_theme *th = NULL;
    struct trvm_render *r = NULL;
    char dir[PATH_MAX];
    int orc = open_theme(theme_spec, &th, &r, dir, sizeof(dir));
    if (orc != 0)
        exit(orc);
    struct trvm_sampler *s = NULL;
    init_sampler_or_die(&s, th);

    static uint8_t portrait[TRVM_PORTRAIT_W * TRVM_PORTRAIT_H * 3];
    static uint8_t wire[TRVM_WIRE_W * TRVM_WIRE_H * 3];
    struct trvm_snap snap;
    trvm_sampler_poll(s, &snap);
    usleep(1000 * 1000);
    trvm_sampler_poll(s, &snap);
    trvm_snap_refresh_clock(&snap);

    int rc = 0;
    struct trvm_video *vv = NULL;
    const uint8_t *jpeg = NULL;
    size_t jlen = 0;
    char verr[160] = "";
    if (th->bg.kind == TRVM_BG_VIDEO) {
        /* A preview that silently drew the plain background color instead
         * of the video would look like a working theme, so a video that
         * can't be used is an error, and no picture is written. */
        if (trvm_video_open(th->bg.path, th->bg.seg_start, th->bg.seg_end,
                            th->bg.n_segs, th->bg.fps, &g_quit, NULL, NULL,
                            &vv, verr, sizeof verr) != 0 ||
            trvm_video_present_frame(vv, NULL, &jpeg, &jlen) != 0 || !jpeg ||
            trvm_jpeg_decode_wire(jpeg, jlen, wire) != 0) {
            fprintf(stderr, "error: cannot use the video %s (%s); no preview "
                    "written\n", th->bg.path,
                    verr[0] ? verr : "the first frame could not be decoded");
            rc = 3;
            goto out;
        }
        /* Upright: portrait (row r, col c) = wire (row c, col 853 - r). */
        for (int pr = 0; pr < TRVM_PORTRAIT_H; pr++)
            for (int pc = 0; pc < TRVM_PORTRAIT_W; pc++)
                memcpy(portrait + ((size_t)pr * TRVM_PORTRAIT_W + pc) * 3,
                       wire + ((size_t)pc * TRVM_WIRE_W +
                               (TRVM_PORTRAIT_H - 1 - pr)) * 3, 3);
        trvm_render_widgets(r, &snap, portrait);
    } else {
        trvm_render_frame(r, &snap, portrait);
    }
    if (trvm_jpeg_write_file(out_path, portrait, TRVM_PORTRAIT_W,
                             TRVM_PORTRAIT_H, 90) != 0) {
        fprintf(stderr, "error: cannot write %s\n", out_path);
        rc = 4;
    } else {
        printf("wrote %s (theme: %s)\n", out_path, dir);
    }

out:
    trvm_video_close(vv);
    trvm_render_close(r);
    trvm_theme_free(th);
    trvm_sampler_free(s);
    return rc;
}

/* ── --pick: choose a theme, previewed live on the panel ─────────────
 *
 * A small full-screen terminal menu (plain ANSI escapes and termios).
 * The highlighted theme plays on the cooler itself. Enter writes THEME= to
 * the service config and restarts the service; Esc / q / Ctrl-C put everything back,
 * and so does losing the terminal.
 *
 * Only one program can drive the panel, so a running service is stopped for the
 * duration (that, and writing /etc, is why the picker needs root). All of the
 * daemon's own log lines are sent to /dev/null meanwhile so they don't scribble
 * over the menu; the menu itself draws on /dev/tty. */

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>

#define SERVICE_NAME   "trvisionmaxd"
#ifndef TRVM_CONF_PATH
#define TRVM_CONF_PATH "/etc/trvisionmaxd/trvisionmaxd.conf"
#endif
#define PICK_MAX       128
/* A selection must rest this long before the picker loads the theme, so
 * arrowing past an animated theme doesn't start decoding its video. */
#define PICK_SETTLE_MS 250

struct pick_theme {
    char name[64];
    char dir[PATH_MAX];
    char desc[160];
    int  animated;
    int  local;          /* from /etc/trvisionmaxd/themes */
};

enum pick_action { PICK_NONE, PICK_MOVED, PICK_ACCEPT, PICK_CANCEL };

struct picker {
    struct pick_theme t[PICK_MAX];
    int    n, sel, top, current;          /* current: index of THEME=, or -1 */
    char   current_spec[PATH_MAX];
    FILE  *tty;
    int    tty_fd;
    struct termios saved;
    int    raw;
    struct usb_lcd **lcd;
    int    shown_conn;                    /* connection line last drawn */
    long long start_ms;
    char   status[200];
    enum pick_action action;
    volatile sig_atomic_t stop;           /* ends the current theme's run */
};

/* The description is the first line of theme.txt when that line reads
 * "# <name> - <description>", with a hyphen or an em dash. */
static void pick_read_desc(struct pick_theme *pt)
{
    char path[PATH_MAX], line[512];
    pt->desc[0] = '\0';
    if (!path_join(path, sizeof path, pt->dir, "theme.txt"))
        return;
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    int first = 1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        const char *v = line;
        while (*v == ' ' || *v == '\t')
            v++;
        if (first && v[0] == '#') {
            static const char *dashes[] = { "-", "\xe2\x80\x94" };
            for (size_t i = 0; i < sizeof dashes / sizeof dashes[0]; i++) {
                char prefix[96];
                snprintf(prefix, sizeof prefix, "# %s %s ", pt->name,
                         dashes[i]);
                if (strncmp(v, prefix, strlen(prefix)) == 0) {
                    snprintf(pt->desc, sizeof pt->desc, "%s",
                             v + strlen(prefix));
                    break;
                }
            }
        }
        first = 0;
        if (strncmp(v, "background", 10) == 0 && strstr(v, "video"))
            pt->animated = 1;
        if (strncmp(v, "[widgets]", 9) == 0)
            break;
    }
    fclose(f);
    size_t n = strlen(pt->desc);
    if (n && pt->desc[n - 1] == '.')
        pt->desc[n - 1] = '\0';
    if (pt->desc[0] >= 'a' && pt->desc[0] <= 'z')
        pt->desc[0] = (char)(pt->desc[0] - 'a' + 'A');
}

static int pick_cmp(const void *a, const void *b)
{
    return strcmp(((const struct pick_theme *)a)->name,
                  ((const struct pick_theme *)b)->name);
}

/* Themes the service can see: /etc first, then /usr/share (a local theme
 * hides a packaged one of the same name, as in resolve_theme). */
static void pick_collect(struct picker *p)
{
    const char *roots[2] = { THEME_LOCAL_DIR, THEME_SYSTEM_DIR };
    for (int ri = 0; ri < 2; ri++) {
        DIR *d = opendir(roots[ri]);
        if (!d)
            continue;
        struct dirent *e;
        while ((e = readdir(d)) != NULL && p->n < PICK_MAX) {
            if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof p->t[0].name)
                continue;
            int dup = 0;
            for (int i = 0; i < p->n; i++)
                if (strcmp(p->t[i].name, e->d_name) == 0)
                    dup = 1;
            struct pick_theme *pt = &p->t[p->n];
            memset(pt, 0, sizeof *pt);
            if (dup || !path_join(pt->dir, sizeof pt->dir, roots[ri], e->d_name) ||
                !theme_dir_valid(pt->dir))
                continue;
            snprintf(pt->name, sizeof pt->name, "%s", e->d_name);
            pt->local = (ri == 0);
            pick_read_desc(pt);
            p->n++;
        }
        closedir(d);
    }
    qsort(p->t, (size_t)p->n, sizeof p->t[0], pick_cmp);
}

/* THEME= from the config file (the last assignment wins, as in a shell). */
static void conf_read_theme(const char *conf, char *out, size_t n)
{
    out[0] = '\0';
    FILE *f = fopen(conf, "r");
    if (!f)
        return;
    char line[PATH_MAX + 64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "THEME=", 6) != 0)
            continue;
        const char *v = line + 6;
        size_t len = strlen(v);
        if (len >= 2 && (v[0] == '"' || v[0] == '\'') && v[len - 1] == v[0]) {
            v++;
            len -= 2;
        }
        snprintf(out, n, "%.*s", (int)len, v);
    }
    fclose(f);
}

/* Set THEME= in the config, keeping everything else (comments included):
 * the first THEME= line is replaced, later ones dropped, and one is
 * appended if there was none. Written to a temporary file and renamed
 * over the original, so a crash can't leave half a file. */
static int conf_write_theme(const char *conf, const char *name)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.new", conf) >= (int)sizeof tmp)
        return -1;
    FILE *in = fopen(conf, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in)
            fclose(in);
        return -1;
    }
    int done = 0;
    char line[PATH_MAX + 64];
    while (in && fgets(line, sizeof line, in)) {
        if (strncmp(line, "THEME=", 6) == 0) {
            if (!done)
                fprintf(out, "THEME=%s\n", name);
            done = 1;
            continue;
        }
        fputs(line, out);
    }
    if (!done)
        fprintf(out, "THEME=%s\n", name);
    struct stat st;
    mode_t mode = (in && fstat(fileno(in), &st) == 0) ? (st.st_mode & 0777)
                                                       : 0644;
    if (in)
        fclose(in);
    if (fchmod(fileno(out), mode) != 0 || fflush(out) != 0 ||
        fsync(fileno(out)) != 0) {
        fclose(out);
        unlink(tmp);
        return -1;
    }
    if (fclose(out) != 0 || rename(tmp, conf) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int run_quiet(const char *cmd)
{
    int rc = system(cmd);
    return (rc != -1 && WIFEXITED(rc)) ? WEXITSTATUS(rc) : -1;
}

static int service_active(void)
{
    return run_quiet("systemctl is-active --quiet " SERVICE_NAME
                     " 2>/dev/null") == 0;
}

/* ── drawing ── */

static int tty_cols(const struct picker *p)
{
    struct winsize ws;
    if (ioctl(p->tty_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 20)
        return ws.ws_col;
    return 80;
}

static int tty_rows(const struct picker *p)
{
    struct winsize ws;
    if (ioctl(p->tty_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 8)
        return ws.ws_row;
    return 24;
}

/* Print at most `width` columns of a UTF-8 string (counting code points,
 * which is right for the text in theme descriptions). */
static void put_clipped(FILE *f, const char *s, int width)
{
    int col = 0;
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        if ((*c & 0xC0) != 0x80) {
            if (col >= width)
                break;
            col++;
        }
        fputc(*c, f);
    }
    for (; col < width; col++)
        fputc(' ', f);
}

/* 0 connected, 1 still connecting (first few seconds), 2 not found. */
static int pick_conn_state(const struct picker *p)
{
    if (!p->lcd || *p->lcd != NULL)
        return 0;
    return mono_now_ms() - p->start_ms < 4000 ? 1 : 2;
}

static void pick_draw(struct picker *p)
{
    FILE *f = p->tty;
    const int cols = tty_cols(p), rows = tty_rows(p);
    const int list_rows = rows - 8 > 1 ? rows - 8 : 1;
    if (p->sel < p->top)
        p->top = p->sel;
    if (p->sel >= p->top + list_rows)
        p->top = p->sel - list_rows + 1;

    fputs("\033[H\033[2J", f);
    fputs("\033[1m  Pick a theme for the cooler's screen\033[0m\r\n", f);
    fputs("  \033[2mThe cooler shows the highlighted theme as you move."
          "\033[0m\r\n\r\n", f);

    const int desc_w = cols - 34 > 0 ? cols - 34 : 0;
    for (int i = p->top; i < p->n && i < p->top + list_rows; i++) {
        const struct pick_theme *t = &p->t[i];
        const int on = (i == p->sel);
        fputs(on ? "\033[7m \xe2\x96\xb8 " : "   ", f);
        put_clipped(f, t->name, 13);
        fputs(on ? " " : " \033[2m", f);
        put_clipped(f, t->animated ? "animated" : "still", 9);
        fputs(on ? "" : "\033[0m", f);
        char tail[200];
        snprintf(tail, sizeof tail, "%s%s%s", t->desc,
                 i == p->current ? "  (current)" : "",
                 t->local ? "  [local]" : "");
        put_clipped(f, tail, desc_w);
        fputs("\033[0m\r\n", f);
    }
    if (p->current < 0 && p->current_spec[0])
        fprintf(f, "\r\n  \033[2mcurrent: %s\033[0m", p->current_spec);
    fprintf(f, "\033[%d;1H", rows - 2);
    fputs("  \033[1m\xe2\x86\x91\xe2\x86\x93\033[0m move    "
          "\033[1mEnter\033[0m use this theme    "
          "\033[1mEsc\033[0m cancel\r\n", f);
    fputs("  ", f);
    p->shown_conn = pick_conn_state(p);
    if (p->shown_conn == 1)
        fputs("\033[2mConnecting to the cooler...\033[0m  ", f);
    else if (p->shown_conn == 2)
        fputs("\033[33mWaiting for the cooler "
              "(is the cooler plugged in?)\033[0m  ", f);
    fputs(p->status, f);
    fflush(f);
}

/* ── input ── */

static void pick_key(struct picker *p, const char *buf, ssize_t n)
{
    int old = p->sel;
    if (n == 1 && (buf[0] == 27 || buf[0] == 'q'))
        p->action = PICK_CANCEL;
    else if (n == 1 && (buf[0] == '\r' || buf[0] == '\n'))
        p->action = PICK_ACCEPT;
    else if ((n >= 3 && buf[0] == 27 && buf[2] == 'A') || (n == 1 && buf[0] == 'k'))
        p->sel = p->sel > 0 ? p->sel - 1 : p->n - 1;
    else if ((n >= 3 && buf[0] == 27 && buf[2] == 'B') || (n == 1 && buf[0] == 'j'))
        p->sel = p->sel + 1 < p->n ? p->sel + 1 : 0;
    else if (n >= 3 && buf[0] == 27 && buf[2] == 'H')
        p->sel = 0;
    else if (n >= 3 && buf[0] == 27 && buf[2] == 'F')
        p->sel = p->n - 1;
    if (p->sel != old && p->action == PICK_NONE)
        p->action = PICK_MOVED;
    if (p->action != PICK_NONE)
        p->stop = 1;
}

/* run_ctl.wait: wait up to `ms`, handling keys (and Ctrl-C) as they come. */
static void pick_wait(void *user, long ms)
{
    struct picker *p = user;
    long long deadline = mono_now_ms() + (ms > 0 ? ms : 0);
    for (;;) {
        if (g_quit) {
            p->action = PICK_CANCEL;
            p->stop = 1;
        }
        if (p->stop)
            return;
        if (pick_conn_state(p) != p->shown_conn)
            pick_draw(p);
        long long left = deadline - mono_now_ms();
        struct pollfd pfd = { p->tty_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, left > 0 ? (int)left : 0);
        if (pr > 0) {
            /* A terminal that is gone (closed window, dropped SSH
             * session) shows up as a hangup or an error from poll, or as
             * a failed read. */
            int gone = (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
            if (!gone && (pfd.revents & POLLIN)) {
                char buf[16];
                ssize_t n = read(p->tty_fd, buf, sizeof buf);
                if (n > 0) {
                    pick_key(p, buf, n);
                    if (p->action == PICK_MOVED)
                        pick_draw(p);
                } else if (n < 0 && errno != EINTR && errno != EAGAIN) {
                    gone = 1;
                }
            }
            if (gone) {
                /* Cancel, so the picker starts the service again, and so
                 * this loop doesn't spin on a dead terminal. */
                p->action = PICK_CANCEL;
                p->stop = 1;
                return;
            }
        }
        if (left <= 0)
            return;
    }
}

static void pick_restore_tty(struct picker *p)
{
    if (!p->raw)
        return;
    fputs("\033[?25h\033[?1049l", p->tty);
    fflush(p->tty);
    tcsetattr(p->tty_fd, TCSAFLUSH, &p->saved);
    p->raw = 0;
}

static int cmd_pick(void)
{
    static struct picker p;
    const char *conf = TRVM_CONF_PATH;

    pick_collect(&p);
    if (p.n == 0) {
        fprintf(stderr, "no themes found in %s or %s\n",
                THEME_LOCAL_DIR, THEME_SYSTEM_DIR);
        return 2;
    }

    /* Everything that needs root, checked before touching anything. */
    if (access(conf, W_OK) != 0) {
        fprintf(stderr, "error: can't change %s (%s).\n"
                "Run the picker as root:  sudo trvisionmaxd --pick\n",
                conf, strerror(errno));
        return 1;
    }
    const int was_active = service_active();
    if (was_active && geteuid() != 0) {
        fprintf(stderr, "error: the trvisionmaxd service is running and "
                "only root can pause the service.\n"
                "Run the picker as root:  sudo trvisionmaxd --pick\n");
        return 1;
    }

    conf_read_theme(conf, p.current_spec, sizeof p.current_spec);
    const char *cur = p.current_spec[0] ? p.current_spec : TRVM_DEFAULT_THEME;
    p.current = -1;
    for (int i = 0; i < p.n; i++)
        if (strcmp(p.t[i].name, cur) == 0)
            p.current = i;
    p.sel = p.current >= 0 ? p.current : 0;

    p.tty_fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (p.tty_fd < 0 || !(p.tty = fdopen(p.tty_fd, "r+"))) {
        fprintf(stderr, "error: --pick needs a terminal\n");
        return 1;
    }

    /* From here on the service is stopped, so every way out must go
     * through the end of this function, which starts the service again.
     * A closed terminal (SIGHUP) and Ctrl-\ (SIGQUIT) would kill the
     * picker on the spot and leave the cooler on its logo, so both cancel
     * the picker the way Ctrl-C does. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);

    if (was_active) {
        printf("Pausing the trvisionmaxd service while you choose...\n");
        if (run_quiet("systemctl stop " SERVICE_NAME) != 0) {
            fprintf(stderr, "error: could not stop the service\n");
            return 1;
        }
    }

    /* Keep the daemon's log lines off the menu. */
    fflush(stdout);
    fflush(stderr);
    int saved_out = dup(1), saved_err = dup(2);
    int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (devnull >= 0) {
        dup2(devnull, 1);
        dup2(devnull, 2);
        close(devnull);
    }

    struct termios raw;
    tcgetattr(p.tty_fd, &p.saved);
    raw = p.saved;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);   /* keep ISIG: Ctrl-C cancels */
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
#ifdef VSUSP
    raw.c_cc[VSUSP] = _POSIX_VDISABLE;            /* no Ctrl-Z with a raw tty */
#endif
    tcsetattr(p.tty_fd, TCSAFLUSH, &raw);
    p.raw = 1;
    fputs("\033[?1049h\033[?25l", p.tty);

    struct usb_lcd *lcd = NULL;
    p.lcd = &lcd;
    p.start_ms = mono_now_ms();
    struct trvm_sampler *s = NULL;
    if (trvm_sampler_init(&s) != 0)
        p.action = PICK_CANCEL;
    const struct run_ctl ctl = { &p.stop, pick_wait, &p, 1 };

    while (p.action != PICK_CANCEL && p.action != PICK_ACCEPT) {
        p.action = PICK_NONE;
        p.stop = 0;
        p.status[0] = '\0';
        pick_draw(&p);

        /* Let the selection settle before loading the theme. */
        pick_wait(&p, PICK_SETTLE_MS);
        if (p.action != PICK_NONE)
            continue;

        struct trvm_theme *th = NULL;
        struct trvm_render *r = NULL;
        char err[256] = "";
        int rc = trvm_theme_load(p.t[p.sel].dir, &th, err, sizeof err);
        if (rc == 0)
            rc = trvm_render_open(&r, th);
        if (rc != 0) {
            snprintf(p.status, sizeof p.status,
                     "\033[31mThis theme has an error: %.150s\033[0m",
                     err[0] ? err : err_code_msg(rc));
            pick_draw(&p);
            /* Only a move or a cancel ends this wait. Enter is ignored
             * while the theme has an error, because saving that theme
             * would leave the service showing the default theme. */
            while (p.action == PICK_NONE) {
                pick_wait(&p, 1000);
                if (p.action == PICK_ACCEPT) {
                    p.action = PICK_NONE;
                    p.stop = 0;
                }
            }
        } else {
            if (th->bg.kind == TRVM_BG_VIDEO) {
                snprintf(p.status, sizeof p.status,
                         "\033[2mAnimated themes take a moment to load "
                         "(the cooler shows the progress).\033[0m");
                pick_draw(&p);
            }
            if (theme_uses_gpu(th))
                trvm_sampler_use_gpu(s);
            run_theme(th, r, s, &lcd, &ctl);
        }
        trvm_render_close(r);
        trvm_theme_free(th);
    }

    pick_restore_tty(&p);
    fflush(stdout);
    fflush(stderr);
    if (saved_out >= 0) { dup2(saved_out, 1); close(saved_out); }
    if (saved_err >= 0) { dup2(saved_err, 2); close(saved_err); }
    trvm_sampler_free(s);
    usb_lcd_close(lcd);   /* hand the panel back before the service starts */

    int rc = 0;
    if (p.action == PICK_ACCEPT) {
        const char *name = p.t[p.sel].name;
        if (conf_write_theme(conf, name) != 0) {
            fprintf(stderr, "error: could not write %s: %s\n",
                    conf, strerror(errno));
            rc = 4;
        } else {
            printf("Theme set to %s (in %s).\n", name, conf);
        }
    } else {
        printf("No change.\n");
    }
    if (was_active) {
        if (run_quiet("systemctl restart " SERVICE_NAME) == 0)
            printf("The trvisionmaxd service is running again.\n");
        else {
            fprintf(stderr, "error: could not restart the service; try: "
                    "sudo systemctl restart trvisionmaxd\n");
            rc = rc ? rc : 4;
        }
    } else if (p.action == PICK_ACCEPT) {
        printf("The service isn't running; start the service with: "
               "sudo systemctl start trvisionmaxd\n");
    }
    fclose(p.tty);
    return rc;
}

int main(int argc, char **argv)
{
    const char *theme = NULL;
    int do_list = 0, do_pick = 0, do_fields = 0;
    const char *preview = NULL;
    parse_args(argc, argv, &theme, &preview, &do_list, &do_pick, &do_fields);

    /* Line-buffer stdout so status lines show up promptly in a log or
     * the journal. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(usb_lcd_shutdown);

    if (do_list)
        return cmd_list_themes();
    if (do_fields) {
        /* Two samples a second apart, so the rates have values. */
        struct trvm_sampler *s = NULL;
        struct trvm_snap snap;
        if (trvm_sampler_init(&s) != 0)
            return 4;
        trvm_sampler_use_gpu(s);
        usleep(1000 * 1000);
        trvm_sampler_poll(s, &snap);
        trvm_fields_print(&snap, stdout);
        trvm_sampler_free(s);
        return 0;
    }

    /* No SA_RESTART: a signal should cut short a sleep or a blocking
     * call so the loop sees g_quit promptly. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (preview)
        return cmd_preview(theme, preview);
    if (do_pick)
        return cmd_pick();

    daemon_run(theme);
    return 0;
}
