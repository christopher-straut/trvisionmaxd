/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * fields.h: system data sampling for theme fields.
 *
 * One `trvm_sampler` owns all state (previous deltas, hwmon cache,
 * the NVML handle). `trvm_sampler_poll` fills a flat snapshot where
 * every field carries a "present" bit, because hwmon/NVML fields only
 * exist when the hardware/drivers are here (docs/theme-format.md).
 *
 * Sources:
 *   - /proc/stat, /proc/loadavg, /proc/meminfo, /proc/uptime, wall clock
 *   - /proc/diskstats and /proc/net/dev, filtered to physical disks /
 *     NICs via sysfs (no double counting of partitions, dm, veth, ...)
 *   - hwmon sysfs trees (k10temp/coretemp -> CPU temps, nvme/drivetemp
 *     -> drive temps, amdgpu -> AMD GPU stats)
 *   - NVIDIA NVML via dlopen (no build dependency, see nvml_shim.h);
 *     when NVML finds a GPU, NVML takes precedence over amdgpu
 * ------------------------------------------------------------------ */
#ifndef TRVM_FIELDS_H
#define TRVM_FIELDS_H

#include <stddef.h>
#include <stdio.h>
#include <time.h>   /* struct tm */

/* One sampling instant. `present` fields hold valid data; a field's
 * `present` bit is what widgets' `fallback` keys consult. */
/* One drive's temperature, by the drive's block device name as lsblk
 * shows the name
 * ("nvme0n1", "sda"): the field disk.<name>.temp_c. */
#define TRVM_MAX_DRIVES     16
#define TRVM_DRIVE_NAME_MAX 32
struct trvm_drive_temp {
    char   name[TRVM_DRIVE_NAME_MAX];
    double temp_c;
};

/* One GPU's readings: the fields gpu.<N>.percent / .temp_c / .vram_gb.
 * Numbered NVIDIA first (in nvidia-smi's order), then AMD by PCI slot. */
#define TRVM_MAX_GPUS 8
struct trvm_gpu {
    char   name[64];          /* model, for --fields */
    int    have_util, have_temp, have_vram;
    double util, temp_c, vram_gb;
};

struct trvm_snap {
    int  have_cpu_pct;
    double cpu_pct;

    int  have_load1, have_load5, have_load15;
    double load1, load5, load15;

    int  have_mem_pct, have_mem_free_gb, have_mem_total_gb;
    double mem_pct, mem_free_gb, mem_total_gb;

    int  have_disk_rbps, have_disk_wbps;
    double disk_rbps, disk_wbps;

    int  have_net_rbps, have_net_tx_bps;
    double net_rbps, net_tx_bps;

    int  have_cpu_temp, have_cpu_temp_max;
    double cpu_temp_c, cpu_temp_max_c;

    int  have_disk_temp;
    double disk_temp_c;
    int  n_drives;                      /* per-drive temperatures */
    struct trvm_drive_temp drives[TRVM_MAX_DRIVES];

    int  have_gpu_util, have_gpu_temp, have_gpu_vram;   /* the main GPU */
    double gpu_util, gpu_temp_c, gpu_vram_gb;
    int  n_gpus;                                         /* every GPU */
    struct trvm_gpu gpus[TRVM_MAX_GPUS];

    int  have_uptime, have_time;
    char uptime_str[32];
    char time_str[16];
    struct tm time_tm;  /* local time, for strftime `time` widgets */

    unsigned long seq;  /* increments with every sampler poll: lets the
                           renderer tell a new sample from a re-render
                           (graph widgets append one point per sample) */
};

/* How often the daemon samples (seconds), and the sliding window the rate
 * fields (cpu %, disk / network I/O) are averaged over: each poll measures
 * against the reading ~TRVM_RATE_WINDOW_S earlier. So the numbers refresh
 * every TRVM_SAMPLE_PERIOD_S but are as steady as a 2 s sample. Rates are
 * absent until a poll is at least ~0.4 s after the first reading. */
#define TRVM_SAMPLE_PERIOD_S 0.5
#define TRVM_RATE_WINDOW_S   2.0

struct trvm_sampler;

/* Set up state and prime the delta baselines (first real rates appear
 * on the second poll, ~2 s later; the first poll reports cpu/mem/net
 * rates as absent). Returns 0 or a negative TRVM_ERR_* code. */
int  trvm_sampler_init(struct trvm_sampler **out);
void trvm_sampler_free(struct trvm_sampler *s);

/* Sample now into *snap: every source the sampler has been told to
 * read (all of them unless trvm_sampler_want said otherwise). The fields
 * of a source that isn't read are absent, as they are on a machine
 * without that hardware. */
void trvm_sampler_poll(struct trvm_sampler *s, struct trvm_snap *snap);

/* The places the readings come from. Some cost more than their numbers
 * suggest: a drive's temperature is a command to the drive, about 5 ms
 * each on an NVMe drive, and the daemon samples twice a second. So the
 * daemon reads only the sources its theme shows. */
#define TRVM_SRC_CPU        (1u << 0)   /* /proc/stat: cpu.percent        */
#define TRVM_SRC_LOAD       (1u << 1)   /* /proc/loadavg: cpu.load*       */
#define TRVM_SRC_MEM        (1u << 2)   /* /proc/meminfo: mem.*           */
#define TRVM_SRC_DISK_IO    (1u << 3)   /* /proc/diskstats: disk.*_bps    */
#define TRVM_SRC_NET        (1u << 4)   /* /proc/net/dev: net.*           */
#define TRVM_SRC_CPU_TEMP   (1u << 5)   /* hwmon: cpu.temp_*              */
#define TRVM_SRC_DISK_TEMP  (1u << 6)   /* hwmon: disk.temp_c and drives  */
#define TRVM_SRC_GPU        (1u << 7)   /* NVIDIA's library, hwmon: gpu.* */
#define TRVM_SRC_ALL        0xFFu

/* The sources field `name` is read from: 0 for `time` and `uptime`
 * (the clock fields, which every snapshot has) and for an empty name (a
 * widget that shows no field), and TRVM_SRC_ALL for a name that isn't a
 * field, so a caller that adds the answers up for a theme errs on the
 * side of reading too much. */
unsigned trvm_field_sources(const char *name);

/* Tell the sampler which sources to read from now on (TRVM_SRC_* bits
 * or'ed together). A new sampler reads them all. A rate field (cpu.percent,
 * the disk and network speeds) needs two readings about half a second
 * apart, so it stays absent for that long after its source is added. */
void trvm_sampler_want(struct trvm_sampler *s, unsigned sources);

/* Re-read just the clock fields (`time`, `uptime`) into *snap, leaving the
 * sampled values alone. The daemon calls this before every render so a clock
 * with seconds ticks exactly on the second, between samples. Cheap: one
 * clock_gettime + one small /proc read. */
void trvm_snap_refresh_clock(struct trvm_snap *snap);

/* Start reading NVIDIA GPUs. Loading NVIDIA's library costs about 19 MB
 * for as long as the library stays loaded, so the sampler only loads the
 * library when a
 * theme shows gpu.* fields; until then (and on machines without NVIDIA) the
 * GPU fields come from AMD cards only. Safe to call repeatedly. */
void trvm_sampler_use_gpu(struct trvm_sampler *s);

/* One-shot startup note for logging, after trvm_sampler_use_gpu ("" if
 * nothing to report, e.g. "no NVIDIA or AMD GPU found; gpu.* fields stay
 * empty"). */
const char *trvm_sampler_note(const struct trvm_sampler *s);

/* NVIDIA's library can be installed and still report no GPU at
 * trvm_sampler_use_gpu (the service can start before the nvidia driver is
 * ready at boot). trvm_sampler_poll then tries the library again now and
 * then. This returns 1 once, after the poll in which a later try found
 * the GPUs, so the caller can log that the gpu.* fields have readings
 * now. Every other call returns 0. */
int trvm_sampler_gpu_arrived(struct trvm_sampler *s);

/* ── Field lookup (name -> value in a snapshot) ─────────────────────
 * The renderer asks "what is `cpu.percent` right now?" by name. kind
 * is NUM for double-valued fields, STR for text fields (uptime, time),
 * and NONE for an unknown name (theme validation rejects those anyway). */
enum trvm_field_kind {
    TRVM_FIELD_NONE = 0,
    TRVM_FIELD_NUM,
    TRVM_FIELD_STR,
};
struct trvm_field_ref {
    enum trvm_field_kind kind;
    double num;
    const char *str;   /* valid only when kind == TRVM_FIELD_STR */
    int present;
};
struct trvm_field_ref trvm_field_lookup(const struct trvm_snap *snap,
                                        const char *name);

/* Is `name` a valid catalog field name at all? (theme-load validation,
 * before any sampling exists.) */
/* Fill snap's GPU fields from the NVIDIA GPUs (nv, in NVML order) and
 * the AMD ones in hw: gpus[] numbers NVIDIA first, then AMD; the main GPU
 * (gpu.*) is the first NVIDIA GPU, else the AMD GPU with the most VRAM.
 * Pure, for the tests. */
struct trvm_hwmon_info;
void trvm_gpus_merge(const struct trvm_gpu *nv, int n_nv,
                     const struct trvm_hwmon_info *hw, struct trvm_snap *snap);

/* Print every field and its current value (for `--fields`): the fixed
 * catalog, then one disk.<name>.temp_c per drive found. */
void trvm_fields_print(const struct trvm_snap *snap, FILE *out);

int  trvm_field_valid_name(const char *name);

/* The kind a valid field name produces (NUM or STR); NONE if unknown. */
enum trvm_field_kind trvm_field_kind_of(const char *name);

/* Is `fmt` safe to hand to printf with exactly one double argument?
 * True iff the format contains exactly one floating conversion (%f %F %e %E %g
 * %G %a %A, with optional flags "-+ #0", width, .precision, and an
 * optional `l`), any number of literal "%%", and nothing else that
 * printf would interpret. Rejects %s, %d, %n, `*` widths, etc. */
int  trvm_format_valid_number(const char *fmt);

/* ── Rate formatting (unit= widgets) ───────────────────────────────
 * Render a numeric rate (bytes/s) the way a `unit=` theme key asks for.
 * Both `fmt` and `unit` are the widget's raw theme values; the caller
 * does NOT pre-resolve them.
 *
 *   fmt   NULL/empty -> default "%.0f" (same default widget_text uses).
 *         Applied to the value BEFORE the unit suffix is appended, so
 *         `format=%.0f unit=mb` gives "12 MB/s".
 *   unit  NULL/empty -> no conversion, just `fmt` applied to `value`.
 *         "auto"  -> decimal B/KB/MB/GB, largest unit whose value stays
 *                   >= 1 (else B).
 *         kb/mb/gb   -> value / 1000^n   (decimal bytes)
 *         mbit/gbit  -> value*8 / 1000^n (link speed, bits/s)
 *         kib/mib/gib-> value / 1024^n   (binary bytes)
 *
 * A suffix is always appended when a unit is requested, e.g.
 * "12.3 MB/s", "1.23 Gbps", "42 B/s".
 *
 * Returns 1 and fills `out` on success; 0 if the text doesn't fit (the
 * number alone is limited to 47 characters, which a format with a huge
 * width can pass). On 0, `out` holds an empty or cut-off string, never
 * stale bytes. */
int  trvm_format_rate(double value, const char *fmt, const char *unit,
                      char *out, size_t n);

/* ── hwmon adapter (pure over a sysfs tree; unit-tested) ────────────
 * Scans the sysfs hwmon adapter dirs under root (e.g. root/hwmon3/name):
 *   k10temp / coretemp  cpu package temp (temp1; the hottest temp1 over
 *                       several sockets) and the max over every tempN
 *   nvme / drivetemp    each drive's temp1, named by its block device
 *                       (device/<ctrl>nN for NVMe, device/block/<name>
 *                       for SATA); disk temp = the hottest
 *   amdgpu              GPU edge temp (temp1), and from its device link
 *                       gpu_busy_percent and mem_info_vram_used. Every
 *                       card goes in amd[] (ordered by PCI address); the
 *                       one with the most VRAM also fills gpu_*
 * Anything else (jc42, hidpp_battery, unknown) is ignored. Fill bits
 * stay clear until data is found. */
struct trvm_hwmon_info {
    int  have_cpu_temp, have_cpu_temp_max;
    double cpu_temp_c, cpu_temp_max_c;
    int  have_disk_temp;
    double disk_temp_c;
    int  n_drives;
    struct trvm_drive_temp drives[TRVM_MAX_DRIVES];
    int  have_gpu_util, have_gpu_temp, have_gpu_vram;   /* main AMD GPU */
    double gpu_util, gpu_temp_c, gpu_vram_gb;
    int  n_amd;                     /* every AMD GPU, by PCI address */
    struct trvm_gpu amd[TRVM_MAX_GPUS];
    int  amd_main;                  /* index of the most VRAM, or -1 */
};
void trvm_hwmon_scan(const char *root, struct trvm_hwmon_info *out);

/* The same scan, reading only the adapters that feed `sources`
 * (TRVM_SRC_CPU_TEMP, TRVM_SRC_DISK_TEMP, TRVM_SRC_GPU). The rest stay
 * as on a machine without them. */
void trvm_hwmon_scan_for(const char *root, unsigned sources,
                         struct trvm_hwmon_info *out);

/* ── Disk I/O counters (pure over a diskstats file + sysfs tree; tested) ──
 * Sum the sectors read / written in `diskstats_path` (a /proc/diskstats
 * file) over the physical whole disks only: rows whose name has a
 * `<sys_block_root>/<name>/device` entry. Partitions, loop, dm, md, and
 * zram rows are skipped so I/O is not counted twice. Returns 1 on
 * success (sums written), 0 if the file can't be read. */
int trvm_diskstats_sum(const char *diskstats_path, const char *sys_block_root,
                       unsigned long long *rd, unsigned long long *wr);

/* ── Network counters (pure over a net/dev file + sysfs tree; tested) ──
 * Sum rx / tx bytes in `netdev_path` (a /proc/net/dev file) over the
 * physical NICs only: interfaces with a `<sys_class_net_root>/<if>/device`
 * entry. Loopback, bridges, veth, docker, VPN tunnels are skipped so
 * traffic is not counted twice. Returns 1 on success, 0 if unreadable. */
int trvm_netdev_sum(const char *netdev_path, const char *sys_class_net_root,
                    unsigned long long *rx, unsigned long long *tx);

#endif /* TRVM_FIELDS_H */
