/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * fields.c: see fields.h.
 *
 * All readers are defensive: any /proc line that doesn't parse is
 * skipped, and a missing/failed source simply leaves its present bit
 * clear (widgets then honor their `fallback` setting).
 *
 * Rates (cpu %, disk/net bps) use a sliding window: every poll measures
 * the counter deltas against the reading ~TRVM_RATE_WINDOW_S earlier,
 * divided by the measured (monotonic) time between the two. The daemon
 * polls every TRVM_SAMPLE_PERIOD_S, so rates refresh often but stay as
 * steady as a 2 s sample.
 * ------------------------------------------------------------------ */
#include "fields.h"
#include "nvml_shim.h"
#include "errors.h"    /* TRVM_ERR_* */

#include <dirent.h>
#include <limits.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* (TRVM_SAMPLE_PERIOD_S and TRVM_RATE_WINDOW_S are defined in fields.h.) */

/* ------------------------------------------------------------------ */
/* /proc readers                                                       */
/* ------------------------------------------------------------------ */

/* cpu: aggregate line of /proc/stat; returns idle+iowait and total
 * jiffies (both monotonically non-decreasing for our purposes). */
static int cpu_sample(long long *idle, long long *total)
{
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return 0;
    char line[256];
    int ok = 0;
    if (fgets(line, sizeof line, f) && strncmp(line, "cpu ", 4) == 0) {
        unsigned long long user, nice, sys, idlev, iow, irq, sirq, stl = 0;
        if (sscanf(line + 4, "%llu %llu %llu %llu %llu %llu %llu %llu",
                   &user, &nice, &sys, &idlev, &iow, &irq, &sirq, &stl) == 8) {
            unsigned long long tot = user + nice + sys + idlev + iow +
                                     irq + sirq + stl;
            *idle  = (long long)(idlev + iow);
            *total = (long long)tot;
            ok = 1;
        }
    }
    fclose(f);
    return ok;
}

static int loadavg_sample(double *l1, double *l5, double *l15)
{
    FILE *f = fopen("/proc/loadavg", "r");
    if (!f) return 0;
    int ok = (fscanf(f, "%lf %lf %lf", l1, l5, l15) == 3);
    fclose(f);
    return ok;
}

/* memory: used = total - available; free_gb = MemAvailable. */
static int meminfo_sample(double *pct, double *free_gb, double *total_gb)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[128];
    unsigned long long total = 0, avail = 0;
    /* Parse line-by-line against the literal "Key:" prefix. This avoids the
     * token-scanning trap where a value's trailing " kB" unit is left in the
     * stream and eaten as the next key (which breaks the loop). */
    while (fgets(line, sizeof line, f)) {
        unsigned long long v;
        if (sscanf(line, "MemTotal: %llu", &v) == 1)
            total = v;
        else if (sscanf(line, "MemAvailable: %llu", &v) == 1)
            avail = v;
    }
    fclose(f);
    if (total == 0) return 0;
    /* /proc/meminfo reports kB; kB -> GB is /1048576 (= 1024*1024), NOT
     * 1024^3. */
    double gb = 1.0 / (1024.0 * 1024.0);
    *total_gb = total * gb;
    *free_gb  = avail * gb;
    *pct      = (double)((long long)total - (long long)avail) /
                (double)total * 100.0;
    return 1;
}

/* Is `dev` (a /proc/diskstats name) a physical whole disk? Whole disks
 * are the entries of /sys/block; of those, only real hardware has a
 * `device` link (loop, dm-*, md*, zram*, ram* do not). Partitions are not
 * in /sys/block at all. Counting only these avoids the double counting
 * of summing a disk with its partitions (or a dm volume with the disk
 * under the parent device). sysfs spells a '/' in a device name as '!'. */
static int is_physical_disk(const char *sys_block_root, const char *dev)
{
    char name[64], path[512];
    snprintf(name, sizeof name, "%s", dev);
    for (char *c = name; *c; c++)
        if (*c == '/')
            *c = '!';
    if (snprintf(path, sizeof path, "%s/%s/device", sys_block_root, name)
            >= (int)sizeof path)
        return 0;
    return access(path, F_OK) == 0;
}

int trvm_diskstats_sum(const char *diskstats_path, const char *sys_block_root,
                       unsigned long long *rd, unsigned long long *wr)
{
    FILE *f = fopen(diskstats_path, "r");
    if (!f) return 0;
    char line[512];
    unsigned long long total_rd = 0, total_wr = 0;
    while (fgets(line, sizeof line, f)) {
        char dev[32];
        unsigned long major, minor;
        unsigned long long rsect, wsect;
        if (sscanf(line, "%lu %lu %31s %*u %*u %llu %*u %*u %*u %llu",
                   &major, &minor, dev, &rsect, &wsect) == 5 &&
            is_physical_disk(sys_block_root, dev)) {
            total_rd += rsect;
            total_wr += wsect;
        }
    }
    fclose(f);
    *rd = total_rd;
    *wr = total_wr;
    return 1;
}

static int diskstats_sample(unsigned long long *rd, unsigned long long *wr)
{
    return trvm_diskstats_sum("/proc/diskstats", "/sys/block", rd, wr);
}

/* Is `ifname` a hardware NIC? Physical interfaces (ethernet, wifi, USB
 * tethering, virtio in a VM) have a `device` link under /sys/class/net;
 * loopback, bridges, veth pairs, docker/podman, VPN tunnels, and bonds
 * do not. Their traffic also crosses a physical NIC (or never leaves the
 * host), so counting them would double count. */
static int is_physical_nic(const char *sys_class_net_root, const char *ifname)
{
    char path[512];
    if (snprintf(path, sizeof path, "%s/%s/device", sys_class_net_root,
                 ifname) >= (int)sizeof path)
        return 0;
    return access(path, F_OK) == 0;
}

int trvm_netdev_sum(const char *netdev_path, const char *sys_class_net_root,
                    unsigned long long *rx, unsigned long long *tx)
{
    FILE *f = fopen(netdev_path, "r");
    if (!f) return 0;
    char line[512];
    unsigned long long total_rx = 0, total_tx = 0;
    while (fgets(line, sizeof line, f)) {
        char dev[64];
        unsigned long long rbytes, tbytes;
        /* Line: "  iface:  rx_bytes rx_pkts ... tx_bytes ..." (the two
         * header rows never match). %63[^:] stops at the colon; the seven
         * %*u are the rx counters between rx_bytes and tx_bytes. */
        if (sscanf(line, " %63[^:]: %llu %*u %*u %*u %*u %*u %*u %*u %llu",
                   dev, &rbytes, &tbytes) == 3 &&
            is_physical_nic(sys_class_net_root, dev)) {
            total_rx += rbytes;
            total_tx += tbytes;
        }
    }
    fclose(f);
    *rx = total_rx;
    *tx = total_tx;
    return 1;
}

static int netdev_sample(unsigned long long *rx, unsigned long long *tx)
{
    return trvm_netdev_sum("/proc/net/dev", "/sys/class/net", rx, tx);
}

static void uptime_sample(char *buf, size_t n)
{
    /* The time since boot, counting time asleep: what /proc/uptime shows,
     * without opening a file for every video frame. */
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        buf[0] = '\0';
        return;
    }
    long total_s = (long)ts.tv_sec;
    long d = total_s / 86400, rem = total_s % 86400;
    if (d > 0)
        snprintf(buf, n, "%ldd %02ld:%02ld", d, rem / 3600, (rem % 3600) / 60);
    else
        snprintf(buf, n, "%02ld:%02ld:%02ld",
                 rem / 3600, (rem % 3600) / 60, rem % 60);
}

/* ------------------------------------------------------------------ */
/* hwmon adapter (pure function of a sysfs-shaped tree)                */
/* ------------------------------------------------------------------ */

/* Compose "<root>/<hwmon>/<suffix>" into out. Returns 1 on success, 0 if the
 * result would not fit (never true for real sysfs paths, but we check rather
 * than trust buffer arithmetic, and this keeps the concatenation free of any
 * unbounded format string). */
static int adapter_path(const char *root, const char *hwmon,
                        const char *suffix, char *out, size_t n)
{
    size_t rl = strlen(root), ml = strlen(hwmon), sl = strlen(suffix);
    if (rl + 1 + ml + 1 + sl + 1 > n)
        return 0;
    size_t p = 0;
    memcpy(out + p, root, rl);         p += rl;
    out[p++] = '/';
    memcpy(out + p, hwmon, ml);        p += ml;
    out[p++] = '/';
    memcpy(out + p, suffix, sl);       p += sl;
    out[p] = '\0';
    return 1;
}

/* Extract the trailing numeric index from a "hwmon<N>" name. Returns the
 * digits as a long; if the name has no trailing digits, -1. */
static long hwmon_index(const char *name)
{
    size_t n = strlen(name);
    long val = 0;
    int digits = 0;
    for (size_t i = 0; i < n; i++)
        if (name[i] >= '0' && name[i] <= '9') {
            val = val * 10 + (name[i] - '0');
            digits++;
        }
    return digits ? val : -1;
}

/* List <root>/hwmon*, sorted by numeric index (deterministic regardless of
 * readdir() hash order). Returns the count written to names. */
static int hwmon_list(const char *root, char names[32][64])
{
    DIR *d = opendir(root);
    int n = 0;
    if (!d) return 0;
    for (;;) {
        struct dirent *e = readdir(d);
        if (!e) break;
        if (strncmp(e->d_name, "hwmon", 5) != 0) continue;
        /* Real entries are "hwmon0".."hwmonN"; skip anything pathological
         * that would not fit the names table. */
        if (n < 32 && strlen(e->d_name) < 64) {
            memcpy(names[n], e->d_name, strlen(e->d_name) + 1);
            n++;
        }
    }
    closedir(d);
    /* Order by trailing number so "first adapter" is well-defined: on a
     * real system the first hwmon slot is typically the first CPU/disk
     * sensor, and tests can depend on that without relying on readdir(). */
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            long a = hwmon_index(names[i]), b = hwmon_index(names[j]);
            if (a < 0 && b < 0) continue;
            if ((a < 0 && b >= 0) || (a >= 0 && b < 0) || a > b) {
                char tmp[64];
                memcpy(tmp, names[i], sizeof tmp);
                memcpy(names[i], names[j], sizeof names[j]);
                memcpy(names[j], tmp, sizeof tmp);
            }
        }
    return n;
}

static int hwmon_name_at(const char *root, const char *hwmon,
                         char *out, size_t n)
{
    char path[512];
    if (!adapter_path(root, hwmon, "name", path, sizeof path))
        return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[64];
    int ok = 0;
    if (fgets(line, sizeof line, f)) {
        size_t l = strlen(line);
        if (l > 0 && line[l - 1] == '\n') line[l - 1] = '\0';
        if (l < n) {
            memcpy(out, line, l + 1);
            ok = 1;
        }
    }
    fclose(f);
    return ok;
}

/* tempN_input for one adapter dir, in degrees C; returns 0 on
 * absence/parse-fail (absence is a negative return, since temps are never below -273). */
static double hwmon_temp(const char *root, const char *hwmon, int n)
{
    char suffix[24], path[512], val[32];
    snprintf(suffix, sizeof suffix, "temp%d_input", n);
    if (!adapter_path(root, hwmon, suffix, path, sizeof path))
        return -1e9;
    FILE *f = fopen(path, "r");
    if (!f) return -1e9;
    long l;
    if (fgets(val, sizeof val, f) && sscanf(val, "%ld", &l) == 1) {
        fclose(f);
        return (double)l / 1000.0;
    }
    fclose(f);
    return -1e9;
}

/* Every tempN_input of one adapter: *t1 gets temp1 (or -1e9 if absent)
 * and the return value is the highest reading (-1e9 if none). */
static double hwmon_temps(const char *root, const char *hwmon, double *t1)
{
    char dir[512];
    *t1 = -1e9;
    double mx = -1e9;
    if (!adapter_path(root, hwmon, "", dir, sizeof dir))
        return mx;
    DIR *d = opendir(dir);
    if (!d)
        return mx;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        int n, used = 0;
        if (sscanf(e->d_name, "temp%d_input%n", &n, &used) != 1 ||
            e->d_name[used] != '\0' || n < 1 || n > 999)
            continue;
        double t = hwmon_temp(root, hwmon, n);
        if (t < -1e8)
            continue;
        if (n == 1)
            *t1 = t;
        if (t > mx)
            mx = t;
    }
    closedir(d);
    return mx;
}

/* The block device name of the drive a hwmon adapter belongs to, as
 * lsblk shows the name: SATA (drivetemp) has device/block/<name>; an NVMe
 * controller's device dir holds its namespaces (<ctrl>n1, ...), and the
 * first one names the drive. Returns 1 with `out` set, 0 if unknown. */
static int hwmon_drive_name(const char *root, const char *hwmon,
                            char *out, size_t n)
{
    char path[512];
    if (!adapter_path(root, hwmon, "device/block", path, sizeof path))
        return 0;
    const char *want_prefix = NULL;
    DIR *d = opendir(path);
    if (!d) {
        if (!adapter_path(root, hwmon, "device", path, sizeof path) ||
            !(d = opendir(path)))
            return 0;
        want_prefix = "nvme";
    }
    char best[TRVM_DRIVE_NAME_MAX] = "";
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        if (nm[0] == '.' || strlen(nm) >= sizeof best)
            continue;
        if (want_prefix) {
            /* nvme<digits>n<digits> only (skip hwmon*, power, ...) */
            int c, ns, used = 0;
            if (sscanf(nm, "nvme%dn%d%n", &c, &ns, &used) != 2 ||
                nm[used] != '\0')
                continue;
        }
        if (!best[0] || strcmp(nm, best) < 0)
            memcpy(best, nm, strlen(nm) + 1);   /* fits: checked above */
    }
    closedir(d);
    if (!best[0] || strlen(best) >= n)
        return 0;
    snprintf(out, n, "%s", best);
    return 1;
}

/* One integer from <root>/<hwmon>/<suffix>; returns 1 and sets *v. */
static int hwmon_read_ull(const char *root, const char *hwmon,
                          const char *suffix, unsigned long long *v)
{
    char path[512], val[32];
    if (!adapter_path(root, hwmon, suffix, path, sizeof path))
        return 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    int ok = fgets(val, sizeof val, f) && sscanf(val, "%llu", v) == 1;
    fclose(f);
    return ok;
}

/* First line of <root>/<hwmon>/<suffix>, trimmed; returns 1 if any. */
static int hwmon_read_line(const char *root, const char *hwmon,
                           const char *suffix, char *out, size_t n)
{
    char path[512];
    if (!adapter_path(root, hwmon, suffix, path, sizeof path))
        return 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    int ok = fgets(out, (int)n, f) != NULL;
    fclose(f);
    if (!ok)
        return 0;
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == ' '))
        out[--l] = '\0';
    return l > 0;
}

/* The PCI address of the GPU behind an amdgpu adapter ("0000:03:00.0"):
 * the name of the directory its device link points at. */
static void amd_pci_address(const char *root, const char *hwmon,
                            char *out, size_t n)
{
    char path[512], real[PATH_MAX];
    out[0] = '\0';
    if (!adapter_path(root, hwmon, "device", path, sizeof path) ||
        !realpath(path, real))
        return;
    const char *base = strrchr(real, '/');
    base = base ? base + 1 : real;
    size_t len = strlen(base);
    if (strchr(base, ':') && len < n)   /* looks like a PCI address */
        memcpy(out, base, len + 1);
}

/* The adapters of a hwmon tree that a scan reads, in hwmon order, each
 * with the kind its `name` file gives. Finding them means listing the
 * folder and opening every adapter's `name`, which costs about as much
 * as reading the sensors, and the answer only changes when hardware
 * comes or goes. So the sampler keeps the list for a while (see
 * HWMON_RELIST_S) and reads only the sensors on each poll. */
enum { HW_CPU = 1, HW_DRIVE, HW_AMDGPU };
struct hwmon_adapters {
    int     n;
    char    dir[32][64];
    uint8_t kind[32];
};

static void hwmon_find_adapters(const char *root, struct hwmon_adapters *a)
{
    char names[32][64];
    const int n = hwmon_list(root, names);
    a->n = 0;
    for (int i = 0; i < n; i++) {
        char adapter[64];
        int kind = 0;
        if (!hwmon_name_at(root, names[i], adapter, sizeof adapter))
            continue;
        if (!strcmp(adapter, "k10temp") || !strcmp(adapter, "coretemp"))
            kind = HW_CPU;
        else if (!strcmp(adapter, "nvme") || !strcmp(adapter, "drivetemp"))
            kind = HW_DRIVE;
        else if (!strcmp(adapter, "amdgpu"))
            kind = HW_AMDGPU;
        else
            continue;   /* jc42 (RAM), hidpp_battery, unknown: ignored */
        memcpy(a->dir[a->n], names[i], sizeof a->dir[0]);
        a->kind[a->n++] = (uint8_t)kind;
    }
}

static void hwmon_read(const char *root, const struct hwmon_adapters *a,
                       unsigned sources, struct trvm_hwmon_info *out);

void trvm_hwmon_scan(const char *root, struct trvm_hwmon_info *out)
{
    trvm_hwmon_scan_for(root, TRVM_SRC_ALL, out);
}

void trvm_hwmon_scan_for(const char *root, unsigned sources,
                         struct trvm_hwmon_info *out)
{
    struct hwmon_adapters a = { 0 };
    if (sources & (TRVM_SRC_CPU_TEMP | TRVM_SRC_DISK_TEMP | TRVM_SRC_GPU))
        hwmon_find_adapters(root, &a);
    hwmon_read(root, &a, sources, out);
}

/* Read the sensors of the listed adapters that feed `sources`. An adapter
 * that has gone since the list was made reads as absent. */
static void hwmon_read(const char *root, const struct hwmon_adapters *a,
                       unsigned sources, struct trvm_hwmon_info *out)
{
    memset(out, 0, sizeof *out);
    out->amd_main = -1;
    char  *amd_pci[TRVM_MAX_GPUS] = { 0 };
    double amd_total[TRVM_MAX_GPUS];

    const char (*names)[64] = a->dir;
    for (int i = 0; i < a->n; i++) {
        if (a->kind[i] == HW_CPU) {
            if (!(sources & TRVM_SRC_CPU_TEMP))
                continue;
            /* temp1 is the package (AMD Tctl, Intel "Package id N"); the
             * rest are dies / cores, numbered differently per chip, so
             * the max covers every sensor. Several adapters (one per
             * socket) combine: hottest package, hottest sensor. */
            double t1, mx = hwmon_temps(root, names[i], &t1);
            if (mx < -1e8)
                continue;
            if (t1 < -1e8)
                t1 = mx;            /* no temp1: the hottest stands in */
            if (!out->have_cpu_temp || t1 > out->cpu_temp_c)
                out->cpu_temp_c = t1;
            if (!out->have_cpu_temp_max || mx > out->cpu_temp_max_c)
                out->cpu_temp_max_c = mx;
            out->have_cpu_temp = out->have_cpu_temp_max = 1;
        } else if (a->kind[i] == HW_DRIVE) {
            if (!(sources & TRVM_SRC_DISK_TEMP))
                continue;
            /* One adapter per drive (NVMe, or SATA with the drivetemp
             * module); temp1 is the drive's own reading (NVMe calls the reading
             * "Composite"). The hottest drive is the one to watch. */
            double t1 = hwmon_temp(root, names[i], 1);
            if (t1 < -1e8)
                continue;
            if (!out->have_disk_temp || t1 > out->disk_temp_c) {
                out->disk_temp_c = t1;
                out->have_disk_temp = 1;
            }
            struct trvm_drive_temp *dt = &out->drives[out->n_drives];
            if (out->n_drives < TRVM_MAX_DRIVES &&
                hwmon_drive_name(root, names[i], dt->name, sizeof dt->name)) {
                dt->temp_c = t1;
                out->n_drives++;
            }
        } else if (a->kind[i] == HW_AMDGPU && out->n_amd < TRVM_MAX_GPUS) {
            if (!(sources & TRVM_SRC_GPU))
                continue;
            /* AMD GPU: temp1 is the edge temperature; load and VRAM are
             * in the PCI device the adapter links to. */
            struct trvm_gpu *g = &out->amd[out->n_amd];
            char pci[64] = "";
            amd_pci_address(root, names[i], pci, sizeof pci);
            unsigned long long busy, used, total = 0;
            hwmon_read_ull(root, names[i], "device/mem_info_vram_total",
                           &total);
            double t = hwmon_temp(root, names[i], 1);
            if (t > -1e8) {
                g->temp_c = t;
                g->have_temp = 1;
            }
            if (hwmon_read_ull(root, names[i], "device/gpu_busy_percent",
                               &busy)) {
                g->util = (double)busy;
                g->have_util = 1;
            }
            if (hwmon_read_ull(root, names[i], "device/mem_info_vram_used",
                               &used)) {
                g->vram_gb = (double)used / (1024.0 * 1024.0 * 1024.0);
                g->have_vram = 1;
            }
            char model[48] = "";
            if (!hwmon_read_line(root, names[i], "device/product_name",
                                 model, sizeof model))
                snprintf(model, sizeof model, "AMD GPU");
            if (snprintf(g->name, sizeof g->name, "%s%s%s", model,
                         pci[0] ? " " : "", pci) >= (int)sizeof g->name)
                g->name[sizeof g->name - 1] = '\0';   /* cut a long name */
            amd_pci[out->n_amd] = strdup(pci);
            amd_total[out->n_amd] = (double)total;
            out->n_amd++;
        }
    }

    /* Number AMD cards by PCI address (stable across boots), then pick
     * the main one: the most VRAM, so a discrete card beats an APU. */
    for (int i = 1; i < out->n_amd; i++)
        for (int j = i; j > 0 && strcmp(amd_pci[j - 1] ? amd_pci[j - 1] : "",
                                        amd_pci[j] ? amd_pci[j] : "") > 0; j--) {
            struct trvm_gpu tg = out->amd[j];
            out->amd[j] = out->amd[j - 1];
            out->amd[j - 1] = tg;
            char *tp = amd_pci[j]; amd_pci[j] = amd_pci[j - 1]; amd_pci[j - 1] = tp;
            double tt = amd_total[j]; amd_total[j] = amd_total[j - 1]; amd_total[j - 1] = tt;
        }
    for (int i = 0; i < out->n_amd; i++) {
        if (out->amd_main < 0 || amd_total[i] > amd_total[out->amd_main])
            out->amd_main = i;
        free(amd_pci[i]);
    }
    if (out->amd_main >= 0) {
        const struct trvm_gpu *g = &out->amd[out->amd_main];
        out->gpu_util = g->util;     out->have_gpu_util = g->have_util;
        out->gpu_temp_c = g->temp_c; out->have_gpu_temp = g->have_temp;
        out->gpu_vram_gb = g->vram_gb; out->have_gpu_vram = g->have_vram;
    }
}

/* ------------------------------------------------------------------ */
/* NVML (dlopen; no NVIDIA build dependency)                            */
/* ------------------------------------------------------------------ */

struct nvml_ctx {
    void *handle;
    nvmlInit_fn                     init;
    nvmlDeviceGetCount_fn           get_count;
    nvmlDeviceGetHandleByIndex_fn   get_handle;
    nvmlDeviceGetUtilizationRates_fn get_util;
    nvmlDeviceGetTemperature_fn     get_temp;
    nvmlDeviceGetMemoryInfo_fn      get_mem;
    nvmlShutdown_fn                 shutdown;
    nvmlDeviceGetName_fn            get_name;   /* optional */
    nvmlDevice_t device[TRVM_MAX_GPUS];
    char         name[TRVM_MAX_GPUS][64];
    int          n_dev;
    int have_gpu;                               /* n_dev > 0 */
};

/* Resolve the NVML ABI symbols. The handle/count getters are the v2
 * symbols (the plain ones are deprecated stubs); the rest are plain. */
static void nvml_resolve(struct nvml_ctx *n)
{
    n->init      = (nvmlInit_fn) dlsym(n->handle, "nvmlInit");
    n->get_count = (nvmlDeviceGetCount_fn) dlsym(n->handle,
                                                 "nvmlDeviceGetCount_v2");
    n->get_handle = (nvmlDeviceGetHandleByIndex_fn) dlsym(n->handle,
                                                 "nvmlDeviceGetHandleByIndex_v2");
    n->get_util  = (nvmlDeviceGetUtilizationRates_fn) dlsym(n->handle,
                                                 "nvmlDeviceGetUtilizationRates");
    n->get_temp  = (nvmlDeviceGetTemperature_fn) dlsym(n->handle,
                                                 "nvmlDeviceGetTemperature");
    n->get_mem   = (nvmlDeviceGetMemoryInfo_fn) dlsym(n->handle,
                                                 "nvmlDeviceGetMemoryInfo");
    n->shutdown  = (nvmlShutdown_fn) dlsym(n->handle, "nvmlShutdown");
    n->get_name  = (nvmlDeviceGetName_fn) dlsym(n->handle, "nvmlDeviceGetName");
}

/* Load NVIDIA's library and find the GPUs (n->have_gpu on success).
 * Returns 1 if a later try could do better: the library is installed
 * and usable, but couldn't start or found no GPU, which is what happens
 * while the nvidia driver is still coming up. Returns 0 when the GPUs
 * were found, and when there is no usable library (trying again won't
 * change that). */
static int nvml_load(struct nvml_ctx *n)
{
    memset(n, 0, sizeof *n);
    n->handle = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!n->handle)
        n->handle = dlopen("libnvidia-ml.so", RTLD_NOW | RTLD_LOCAL);
    if (!n->handle)
        return 0;
    nvml_resolve(n);
    if (!n->init || !n->get_count || !n->get_handle || !n->get_util ||
        !n->get_temp || !n->get_mem || !n->shutdown) {
        dlclose(n->handle);
        n->handle = NULL;
        return 0;
    }
    if (n->init() != NVML_SUCCESS) {
        dlclose(n->handle);
        n->handle = NULL;
        return 1;
    }
    unsigned int count = 0;
    if (n->get_count(&count) != NVML_SUCCESS)
        count = 0;
    for (unsigned int i = 0; i < count && n->n_dev < TRVM_MAX_GPUS; i++) {
        nvmlDevice_t d;
        if (n->get_handle(i, &d) != NVML_SUCCESS)
            continue;
        char *nm = n->name[n->n_dev];
        if (!n->get_name || n->get_name(d, nm, sizeof n->name[0]) != NVML_SUCCESS)
            snprintf(nm, sizeof n->name[0], "NVIDIA GPU %u", i);
        nm[sizeof n->name[0] - 1] = '\0';
        n->device[n->n_dev++] = d;
    }
    if (n->n_dev > 0) {
        n->have_gpu = 1;
        return 0;
    }
    n->shutdown();
    dlclose(n->handle);
    n->handle = NULL;
    return 1;
}

/* Each value is present only if its own NVML call succeeded (a GPU that
 * fell off the bus, or a driver that doesn't report one metric, must not
 * show up as a confident 0). Fills one entry per NVIDIA GPU; returns how
 * many. */
static int nvml_sample(const struct nvml_ctx *n, struct trvm_gpu *out)
{
    if (!n || !n->have_gpu) return 0;
    for (int i = 0; i < n->n_dev; i++) {
        struct trvm_gpu *g = &out[i];
        memset(g, 0, sizeof *g);
        snprintf(g->name, sizeof g->name, "%s", n->name[i]);
        nvmlUtilizationRates_t u;
        if (n->get_util(n->device[i], &u) == NVML_SUCCESS) {
            g->util = (double)u.gpu;
            g->have_util = 1;
        }
        unsigned int t = 0;
        if (n->get_temp(n->device[i], NVML_TEMPERATURE_GPU, &t) == NVML_SUCCESS) {
            g->temp_c = (double)t;
            g->have_temp = 1;
        }
        nvmlMemory_t m;
        if (n->get_mem(n->device[i], &m) == NVML_SUCCESS) {
            g->vram_gb = (double)m.used / (1024.0 * 1024.0 * 1024.0);
            g->have_vram = 1;
        }
    }
    return n->n_dev;
}

void trvm_gpus_merge(const struct trvm_gpu *nv, int n_nv,
                     const struct trvm_hwmon_info *hw, struct trvm_snap *snap)
{
    snap->n_gpus = 0;
    for (int i = 0; i < n_nv && snap->n_gpus < TRVM_MAX_GPUS; i++)
        snap->gpus[snap->n_gpus++] = nv[i];
    for (int i = 0; i < hw->n_amd && snap->n_gpus < TRVM_MAX_GPUS; i++)
        snap->gpus[snap->n_gpus++] = hw->amd[i];

    const struct trvm_gpu *main_gpu =
        n_nv > 0 ? &nv[0] : hw->amd_main >= 0 ? &hw->amd[hw->amd_main] : NULL;
    snap->have_gpu_util = snap->have_gpu_temp = snap->have_gpu_vram = 0;
    if (main_gpu) {
        snap->gpu_util = main_gpu->util;     snap->have_gpu_util = main_gpu->have_util;
        snap->gpu_temp_c = main_gpu->temp_c; snap->have_gpu_temp = main_gpu->have_temp;
        snap->gpu_vram_gb = main_gpu->vram_gb; snap->have_gpu_vram = main_gpu->have_vram;
    }
}

/* ------------------------------------------------------------------ */
/* Sampler state + public API                                          */
/* ------------------------------------------------------------------ */

/* One reading of the cumulative counters the rate fields are built from. */
struct counters {
    double t;                           /* CLOCK_MONOTONIC seconds */
    int    have_cpu, have_disk, have_net;
    long long idle, total;              /* /proc/stat jiffies      */
    unsigned long long rd, wr;          /* disk sectors            */
    unsigned long long rx, tx;          /* net bytes               */
};

/* Readings kept for the sliding window: TRVM_RATE_WINDOW_S at the
 * daemon's TRVM_SAMPLE_PERIOD_S needs 5; the slack covers faster polling
 * (which just shortens the window to what the ring holds). */
#define COUNTER_RING 16

struct trvm_sampler {
    struct counters ring[COUNTER_RING];
    int    head;        /* next slot to write   */
    int    count;       /* readings held (<= COUNTER_RING) */
    unsigned long seq;  /* polls so far (stamped into each snapshot) */
    unsigned want;      /* TRVM_SRC_* bits: the sources each poll reads */
    struct hwmon_adapters hw;   /* the hwmon adapters, as last listed */
    double hw_listed_at;        /* mono_s() of that listing; 0 = never */
    struct trvm_hwmon_info drives;  /* the drive temperatures last read */
    double drives_read_at;          /* mono_s() of that reading; 0 = never */
    int    gpu_wanted;  /* trvm_sampler_use_gpu called: NVML loaded */
    double gpu_retry_gap; /* seconds between tries at loading NVML again;
                           * 0 = no more tries (loaded, or no library) */
    double gpu_retry_at;  /* mono_s() of the next try */
    int    gpu_arrived;   /* a later try found the GPUs; not reported yet */
    struct nvml_ctx nvml;
};

/* NVIDIA's library can be installed and still find no GPU when the theme
 * is loaded: at boot the service can start before the nvidia driver is
 * ready. The sampler then tries again from trvm_sampler_poll, first after
 * GPU_RETRY_FIRST_S and then at doubling gaps up to GPU_RETRY_MAX_S (each
 * try loads and unloads the library, so the tries are kept sparse). */
#define GPU_RETRY_FIRST_S 2.0
#define GPU_RETRY_MAX_S   60.0

/* How long the sampler trusts its list of hwmon adapters. A drive or a
 * GPU that is plugged in while the daemon runs shows up after at most
 * this long. */
#define HWMON_RELIST_S 10.0

/* How often the drive temperatures are read. Every other reading is a
 * file the kernel answers from memory, but a drive's temperature is a
 * command to the drive itself: about 5 ms each on an NVMe drive, and a
 * reason for the drive to stay out of its idle states. A drive warms up
 * over many seconds, so the sampler asks each drive once in this many
 * seconds and repeats the answer in the polls between. */
#define DRIVE_TEMP_PERIOD_S 2.0

/* Shortest window a rate is computed over. A poll closer than this to
 * every reading held (e.g. the daemon's priming poll right after init)
 * reports the rates as absent rather than a near-zero-window spike. */
#define TRVM_MIN_RATE_WINDOW_S 0.4

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void read_counters(struct counters *c, unsigned want)
{
    memset(c, 0, sizeof *c);
    c->t = mono_s();
    c->have_cpu = (want & TRVM_SRC_CPU) && cpu_sample(&c->idle, &c->total);
    c->have_disk = (want & TRVM_SRC_DISK_IO) &&
                   diskstats_sample(&c->rd, &c->wr);
    c->have_net = (want & TRVM_SRC_NET) && netdev_sample(&c->rx, &c->tx);
}

static void push_counters(struct trvm_sampler *s, const struct counters *c)
{
    s->ring[s->head] = *c;
    s->head = (s->head + 1) % COUNTER_RING;
    if (s->count < COUNTER_RING)
        s->count++;
}

/* The reading to measure rates against: the newest one at least
 * TRVM_RATE_WINDOW_S old (so the window is ~2 s however often we poll), else
 * the oldest held if the oldest is at least TRVM_MIN_RATE_WINDOW_S old (the
 * first seconds after startup), else none. */
static const struct counters *rate_reference(const struct trvm_sampler *s,
                                             double now)
{
    const struct counters *oldest = NULL;
    for (int i = 1; i <= s->count; i++) {     /* newest first */
        const struct counters *c =
            &s->ring[(s->head - i + COUNTER_RING) % COUNTER_RING];
        if (now - c->t >= TRVM_RATE_WINDOW_S)
            return c;
        oldest = c;
    }
    if (oldest && now - oldest->t >= TRVM_MIN_RATE_WINDOW_S)
        return oldest;
    return NULL;
}

int trvm_sampler_init(struct trvm_sampler **out)
{
    struct trvm_sampler *s = calloc(1, sizeof *s);
    if (!s) return TRVM_ERR_NO_MEM;

    s->want = TRVM_SRC_ALL;

    /* The first reading: rates appear once a later poll is far enough
     * from that first reading. */
    struct counters c;
    read_counters(&c, s->want);
    push_counters(s, &c);

    *out = s;
    return 0;
}

void trvm_sampler_free(struct trvm_sampler *s)
{
    if (!s) return;
    if (s->nvml.handle) {
        if (s->nvml.shutdown) s->nvml.shutdown();
        dlclose(s->nvml.handle);
    }
    free(s);
}

void trvm_sampler_want(struct trvm_sampler *s, unsigned sources)
{
    s->want = sources;
}

void trvm_sampler_use_gpu(struct trvm_sampler *s)
{
    if (!s->gpu_wanted) {
        s->gpu_wanted = 1;
        if (nvml_load(&s->nvml)) {
            s->gpu_retry_gap = GPU_RETRY_FIRST_S;
            s->gpu_retry_at = mono_s() + s->gpu_retry_gap;
        }
    }
}

/* One more try at NVIDIA's library, if one is due at time `now`. */
static void gpu_retry(struct trvm_sampler *s, double now)
{
    if (s->gpu_retry_gap <= 0.0 || now < s->gpu_retry_at)
        return;
    if (!nvml_load(&s->nvml)) {
        s->gpu_retry_gap = 0.0;
        s->gpu_arrived = s->nvml.have_gpu;
        return;
    }
    s->gpu_retry_gap *= 2.0;
    if (s->gpu_retry_gap > GPU_RETRY_MAX_S)
        s->gpu_retry_gap = GPU_RETRY_MAX_S;
    s->gpu_retry_at = now + s->gpu_retry_gap;
}

int trvm_sampler_gpu_arrived(struct trvm_sampler *s)
{
    const int arrived = s->gpu_arrived;
    s->gpu_arrived = 0;
    return arrived;
}

const char *trvm_sampler_note(const struct trvm_sampler *s)
{
    if (!s->gpu_wanted || s->nvml.have_gpu)
        return "";
    struct trvm_hwmon_info hw;
    trvm_hwmon_scan("/sys/class/hwmon", &hw);
    if (hw.n_amd > 0)
        return "";
    if (s->gpu_retry_gap > 0.0)
        return "NVIDIA's library reports no GPU yet (the driver may still "
               "be loading). The gpu.* fields stay empty until the library "
               "reports one";
    return "no NVIDIA or AMD GPU found; gpu.* fields stay empty";
}

/* Rates between reading `a` (older) and `b`: counter deltas over the
 * measured time between them. A counter that went backwards (device
 * removed, counter reset) reads as 0 rather than a huge spike. */
static void compute_rates(const struct counters *a, const struct counters *b,
                          struct trvm_snap *snap)
{
    const double dt_s = b->t - a->t;
    if (dt_s <= 0.0)
        return;

    /* cpu %: busy share of the jiffies elapsed (a ratio; the window
     * length cancels out). */
    if (a->have_cpu && b->have_cpu) {
        const long long dt = b->total - a->total;
        const long long didle = b->idle - a->idle;
        if (dt > 0 && didle >= 0 && didle <= dt) {
            snap->cpu_pct = 100.0 * (double)(dt - didle) / (double)dt;
            snap->have_cpu_pct = 1;
        }
    }
    if (a->have_disk && b->have_disk) {
        const double drd = b->rd >= a->rd ? (double)(b->rd - a->rd) : 0.0;
        const double dwr = b->wr >= a->wr ? (double)(b->wr - a->wr) : 0.0;
        snap->disk_rbps = drd * 512.0 / dt_s;
        snap->disk_wbps = dwr * 512.0 / dt_s;
        snap->have_disk_rbps = snap->have_disk_wbps = 1;
    }
    if (a->have_net && b->have_net) {
        const double drx = b->rx >= a->rx ? (double)(b->rx - a->rx) : 0.0;
        const double dtx = b->tx >= a->tx ? (double)(b->tx - a->tx) : 0.0;
        snap->net_rbps = drx / dt_s;
        snap->net_tx_bps = dtx / dt_s;
        snap->have_net_rbps = snap->have_net_tx_bps = 1;
    }
}

void trvm_sampler_poll(struct trvm_sampler *s, struct trvm_snap *snap)
{
    memset(snap, 0, sizeof *snap);
    snap->seq = ++s->seq;

    /* Rates (cpu %, disk/net bps): a sliding window. Each poll reads the
     * counters and measures against the reading ~TRVM_RATE_WINDOW_S ago,
     * so the numbers refresh every poll but are as steady as a 2 s
     * sample. */
    struct counters now;
    read_counters(&now, s->want);
    const struct counters *ref = rate_reference(s, now.t);
    if (ref)
        compute_rates(ref, &now, snap);
    push_counters(s, &now);

    gpu_retry(s, now.t);

    /* loadavg */
    double l1, l5, l15;
    if ((s->want & TRVM_SRC_LOAD) && loadavg_sample(&l1, &l5, &l15)) {
        snap->load1 = l1;
        snap->load5 = l5;
        snap->load15 = l15;
        snap->have_load1 = snap->have_load5 = snap->have_load15 = 1;
    }

    /* memory */
    double pct, fg, tg;
    if ((s->want & TRVM_SRC_MEM) && meminfo_sample(&pct, &fg, &tg)) {
        snap->mem_pct = pct;
        snap->mem_free_gb = fg;
        snap->mem_total_gb = tg;
        snap->have_mem_pct = snap->have_mem_free_gb =
            snap->have_mem_total_gb = 1;
    }

    /* hwmon: CPU temps (k10temp / coretemp), hottest drive, amdgpu */
    struct trvm_hwmon_info hw;
    if ((s->want & (TRVM_SRC_CPU_TEMP | TRVM_SRC_DISK_TEMP | TRVM_SRC_GPU)) &&
        (s->hw_listed_at == 0.0 || now.t - s->hw_listed_at >= HWMON_RELIST_S)) {
        hwmon_find_adapters("/sys/class/hwmon", &s->hw);
        s->hw_listed_at = now.t;
    }
    /* Drive temperatures: a fresh reading when one is due, else the last
     * one again. (The 0.05 s of slack lets every fourth poll of the
     * daemon, half a second apart, count as two seconds.) */
    const int want_drives = (s->want & TRVM_SRC_DISK_TEMP) != 0;
    const int drives_due = s->drives_read_at == 0.0 ||
        now.t - s->drives_read_at >= DRIVE_TEMP_PERIOD_S - 0.05;
    hwmon_read("/sys/class/hwmon", &s->hw,
               drives_due ? s->want : s->want & ~TRVM_SRC_DISK_TEMP, &hw);
    if (want_drives && drives_due) {
        s->drives = hw;
        s->drives_read_at = now.t;
    } else if (want_drives) {
        hw.have_disk_temp = s->drives.have_disk_temp;
        hw.disk_temp_c = s->drives.disk_temp_c;
        hw.n_drives = s->drives.n_drives;
        memcpy(hw.drives, s->drives.drives, sizeof hw.drives);
    }
    snap->cpu_temp_c = hw.cpu_temp_c;
    snap->have_cpu_temp = hw.have_cpu_temp;
    snap->cpu_temp_max_c = hw.cpu_temp_max_c;
    snap->have_cpu_temp_max = hw.have_cpu_temp_max;
    snap->disk_temp_c = hw.disk_temp_c;
    snap->have_disk_temp = hw.have_disk_temp;
    snap->n_drives = hw.n_drives;
    memcpy(snap->drives, hw.drives, sizeof snap->drives);

    /* GPUs: every NVIDIA (NVML) and AMD (amdgpu) card; the main one
     * fills gpu.* (the first NVIDIA, else the AMD with the most VRAM). */
    struct trvm_gpu nv[TRVM_MAX_GPUS];
    int n_nv = (s->want & TRVM_SRC_GPU) ? nvml_sample(&s->nvml, nv) : 0;
    trvm_gpus_merge(nv, n_nv, &hw, snap);

    /* uptime / wall clock (always present barring /proc oddities) */
    trvm_snap_refresh_clock(snap);
}

void trvm_snap_refresh_clock(struct trvm_snap *snap)
{
    uptime_sample(snap->uptime_str, sizeof snap->uptime_str);
    snap->have_uptime = snap->uptime_str[0] != '\0';

    snap->have_time = 0;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        struct tm tm;
        localtime_r(&ts.tv_sec, &tm);
        snap->time_tm = tm;
        if (strftime(snap->time_str, sizeof snap->time_str,
                     "%H:%M:%S", &tm) > 0)
            snap->have_time = 1;
    }
}

/* ------------------------------------------------------------------ */
/* Field lookup (name -> value)                                        */
/* ------------------------------------------------------------------ */

/* The catalog, by name. Keep in sync with trvm_field_lookup below;
 * trvm_field_valid_name uses this for theme-load validation (before a
 * snapshot exists), and trvm_field_lookup re-checks the set per sample. */
static const char *kFieldNames[] = {
    "cpu.percent",
    "cpu.load1",
    "cpu.load5",
    "cpu.load15",
    "mem.percent",
    "mem.free_gib",
    "mem.total_gib",
    "disk.read_bps",
    "disk.write_bps",
    "disk.temp_c",
    "net.rx_bps",
    "net.tx_bps",
    "cpu.temp_package_c",
    "cpu.temp_max_c",
    "gpu.percent",
    "gpu.temp_c",
    "gpu.vram_gib",
    "uptime",
    "time",
};

/* "disk.<name>.temp_c" with a plausible device name: copies <name> into
 * out (TRVM_DRIVE_NAME_MAX bytes) and returns 1. Any such name is valid
 * in a theme; a drive that isn't there is simply absent, like a GPU. */
static int drive_field_name(const char *name, char *out)
{
    static const char pre[] = "disk.", suf[] = ".temp_c";
    size_t len = strlen(name), lp = sizeof pre - 1, ls = sizeof suf - 1;
    if (len <= lp + ls || strncmp(name, pre, lp) != 0 ||
        strcmp(name + len - ls, suf) != 0)
        return 0;
    size_t n = len - lp - ls;
    if (n >= TRVM_DRIVE_NAME_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = name[lp + i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_'))
            return 0;
    }
    memcpy(out, name + lp, n);
    out[n] = '\0';
    return 1;
}

/* "gpu.<N>.<metric>": sets *index and *metric (0 percent, 1 temp_c,
 * 2 vram_gib) and returns 1. Any N up to 99 is valid in a theme; a GPU
 * that isn't there is simply absent. */
static int gpu_field_name(const char *name, int *index, int *metric)
{
    static const char *kMetric[3] = { "percent", "temp_c", "vram_gib" };
    int n, used = 0;
    if (strncmp(name, "gpu.", 4) != 0 || name[4] < '0' || name[4] > '9' ||
        sscanf(name + 4, "%2d.%n", &n, &used) != 1 || used == 0 ||
        name[4 + used - 1] != '.')
        return 0;
    for (int m = 0; m < 3; m++)
        if (!strcmp(name + 4 + used, kMetric[m])) {
            *index = n;
            *metric = m;
            return 1;
        }
    return 0;
}

unsigned trvm_field_sources(const char *name)
{
    if (!name || !name[0])
        return 0;
    if (!trvm_field_valid_name(name))
        return TRVM_SRC_ALL;
    if (!strcmp(name, "time") || !strcmp(name, "uptime"))
        return 0;
    if (!strcmp(name, "cpu.percent"))
        return TRVM_SRC_CPU;
    if (!strncmp(name, "cpu.load", 8))
        return TRVM_SRC_LOAD;
    if (!strncmp(name, "cpu.temp_", 9))
        return TRVM_SRC_CPU_TEMP;
    if (!strncmp(name, "mem.", 4))
        return TRVM_SRC_MEM;
    if (!strcmp(name, "disk.read_bps") || !strcmp(name, "disk.write_bps"))
        return TRVM_SRC_DISK_IO;
    if (!strncmp(name, "disk.", 5))
        return TRVM_SRC_DISK_TEMP;       /* disk.temp_c, disk.<name>.temp_c */
    if (!strncmp(name, "net.", 4))
        return TRVM_SRC_NET;
    if (!strncmp(name, "gpu.", 4))
        return TRVM_SRC_GPU;             /* gpu.*, gpu.<N>.* */
    return TRVM_SRC_ALL;
}

int trvm_field_valid_name(const char *name)
{
    if (!name) return 0;
    for (size_t i = 0; i < sizeof kFieldNames / sizeof kFieldNames[0]; i++)
        if (strcmp(name, kFieldNames[i]) == 0)
            return 1;
    char drive[TRVM_DRIVE_NAME_MAX];
    int gi, gm;
    return drive_field_name(name, drive) || gpu_field_name(name, &gi, &gm);
}

enum trvm_field_kind trvm_field_kind_of(const char *name)
{
    if (!trvm_field_valid_name(name))
        return TRVM_FIELD_NONE;
    if (!strcmp(name, "uptime") || !strcmp(name, "time"))
        return TRVM_FIELD_STR;
    return TRVM_FIELD_NUM;
}

int trvm_format_valid_number(const char *fmt)
{
    if (!fmt)
        return 0;
    int conversions = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%')
            continue;
        p++;
        if (*p == '%')
            continue;                          /* literal percent */
        while (*p && strchr("-+ #0", *p))      /* flags */
            p++;
        while (*p >= '0' && *p <= '9')         /* width */
            p++;
        if (*p == '.') {                       /* precision */
            p++;
            while (*p >= '0' && *p <= '9')
                p++;
        }
        if (*p == 'l')                         /* %lf == %f */
            p++;
        if (!*p || !strchr("fFeEgGaA", *p))
            return 0;
        conversions++;
    }
    return conversions == 1;
}

struct trvm_field_ref trvm_field_lookup(const struct trvm_snap *snap,
                                        const char *name)
{
    struct trvm_field_ref r = { TRVM_FIELD_NONE, 0, NULL, 0 };
    if (!strcmp(name, "cpu.percent"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->cpu_pct, NULL, snap->have_cpu_pct };
    if (!strcmp(name, "cpu.load1"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->load1,  NULL, snap->have_load1 };
    if (!strcmp(name, "cpu.load5"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->load5,  NULL, snap->have_load5 };
    if (!strcmp(name, "cpu.load15"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->load15, NULL, snap->have_load15 };
    if (!strcmp(name, "mem.percent"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->mem_pct, NULL, snap->have_mem_pct };
    if (!strcmp(name, "mem.free_gib"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->mem_free_gb, NULL, snap->have_mem_free_gb };
    if (!strcmp(name, "mem.total_gib"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->mem_total_gb, NULL, snap->have_mem_total_gb };
    if (!strcmp(name, "disk.read_bps"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->disk_rbps, NULL, snap->have_disk_rbps };
    if (!strcmp(name, "disk.write_bps"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->disk_wbps, NULL, snap->have_disk_wbps };
    if (!strcmp(name, "disk.temp_c"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->disk_temp_c, NULL, snap->have_disk_temp };
    if (!strcmp(name, "net.rx_bps"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->net_rbps, NULL, snap->have_net_rbps };
    if (!strcmp(name, "net.tx_bps"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->net_tx_bps, NULL, snap->have_net_tx_bps };
    if (!strcmp(name, "cpu.temp_package_c"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->cpu_temp_c, NULL, snap->have_cpu_temp };
    if (!strcmp(name, "cpu.temp_max_c"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->cpu_temp_max_c, NULL, snap->have_cpu_temp_max };
    if (!strcmp(name, "gpu.percent"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->gpu_util, NULL, snap->have_gpu_util };
    if (!strcmp(name, "gpu.temp_c"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->gpu_temp_c, NULL, snap->have_gpu_temp };
    if (!strcmp(name, "gpu.vram_gib"))
        return (struct trvm_field_ref){ TRVM_FIELD_NUM, snap->gpu_vram_gb, NULL, snap->have_gpu_vram };
    if (!strcmp(name, "uptime"))
        return (struct trvm_field_ref){ TRVM_FIELD_STR, 0, snap->uptime_str, snap->have_uptime };
    if (!strcmp(name, "time"))
        return (struct trvm_field_ref){ TRVM_FIELD_STR, 0, snap->time_str, snap->have_time };
    int gi, gm;
    if (gpu_field_name(name, &gi, &gm)) {
        r.kind = TRVM_FIELD_NUM;
        if (gi < snap->n_gpus) {
            const struct trvm_gpu *g = &snap->gpus[gi];
            r.num     = gm == 0 ? g->util : gm == 1 ? g->temp_c : g->vram_gb;
            r.present = gm == 0 ? g->have_util : gm == 1 ? g->have_temp
                                                         : g->have_vram;
        }
        return r;
    }
    char drive[TRVM_DRIVE_NAME_MAX];
    if (drive_field_name(name, drive)) {
        r.kind = TRVM_FIELD_NUM;
        for (int i = 0; i < snap->n_drives; i++)
            if (!strcmp(snap->drives[i].name, drive)) {
                r.num = snap->drives[i].temp_c;
                r.present = 1;
            }
    }
    return r;
}

void trvm_fields_print(const struct trvm_snap *snap, FILE *out)
{
    for (size_t i = 0; i < sizeof kFieldNames / sizeof kFieldNames[0]; i++) {
        struct trvm_field_ref r = trvm_field_lookup(snap, kFieldNames[i]);
        if (!r.present)
            fprintf(out, "%-22s (not available)\n", kFieldNames[i]);
        else if (r.kind == TRVM_FIELD_STR)
            fprintf(out, "%-22s %s\n", kFieldNames[i], r.str);
        else
            fprintf(out, "%-22s %.2f\n", kFieldNames[i], r.num);
    }
    static const char *kMetric[3] = { "percent", "temp_c", "vram_gib" };
    for (int i = 0; i < snap->n_gpus; i++)
        for (int m = 0; m < 3; m++) {
            char nm[48];
            snprintf(nm, sizeof nm, "gpu.%d.%s", i, kMetric[m]);
            struct trvm_field_ref r = trvm_field_lookup(snap, nm);
            char val[32];
            if (r.present)
                snprintf(val, sizeof val, "%.2f", r.num);
            else
                snprintf(val, sizeof val, "(not available)");
            if (m == 0)     /* name the GPU once, on its first line */
                fprintf(out, "%-22s %-16s %s\n", nm, val, snap->gpus[i].name);
            else
                fprintf(out, "%-22s %s\n", nm, val);
        }
    for (int i = 0; i < snap->n_drives; i++) {
        char nm[TRVM_DRIVE_NAME_MAX + 16];
        snprintf(nm, sizeof nm, "disk.%s.temp_c", snap->drives[i].name);
        fprintf(out, "%-22s %.2f\n", nm, snap->drives[i].temp_c);
    }
}

/* ── Rate formatting (unit= widgets) ─────────────────────────────── */

/* Fixed-unit table: the divisor applied to the rate, and the suffix.
 * Decimal units divide by 1000^n; binary by 1024^n. Bit units fold the ×8
 * in so a bytes/s rate reads as bits/s for link display: to convert B/s to
 * Mbps we multiply by 8 (bytes→bits) and divide by 1e6, i.e. value / (1e6/8).
 * e.g. 500000 B/s → 500000×8/1e6 = 4.0 Mbps. */
struct rate_unit {
    const char *name;   /* theme value       */
    double div;         /* value / div       */
    const char *suffix; /* appended after the number */
};
static const struct rate_unit kRateUnits[] = {
    { "kb",   1e3,              "KB/s"  },
    { "mb",   1e6,              "MB/s"  },
    { "gb",   1e9,              "GB/s"  },
    { "mbit", 1e6 / 8.0,        "Mbps"  },  /* = 125000 */
    { "gbit", 1e9 / 8.0,        "Gbps"  },  /* = 125000000 */
    { "kib",  1024.0,           "KiB/s" },
    { "mib",  1024.0 * 1024.0,   "MiB/s" },
    { "gib",  1024.0 * 1024.0 * 1024.0, "GiB/s" },
};

int trvm_format_rate(double value, const char *fmt, const char *unit,
                      char *out, size_t n)
{
    /* Every failure below leaves `out` an empty string, so a caller that
     * goes on to use `out` anyway reads nothing stale. */
    if (n > 0)
        out[0] = '\0';
    /* `fmt` is the raw theme format; an empty one means "use the
     * renderer default" (same as widget_text's plain %.0f). */
    const char *use_fmt = (fmt && fmt[0]) ? fmt : "%.0f";
    /* Theme load already rejects unsafe formats; this is the last line of
     * defense, since the format string is user-supplied. */
    if (!trvm_format_valid_number(use_fmt))
        use_fmt = "%.0f";

    /* No unit requested: plain printf. */
    if (!unit || !unit[0]) {
        int r = snprintf(out, n, use_fmt, value);
        return (r >= 0 && (size_t)r < n) ? 1 : 0;
    }

    /* Fixed unit: look the value up in the table. */
    for (size_t i = 0; i < sizeof kRateUnits / sizeof kRateUnits[0]; i++) {
        if (strcmp(unit, kRateUnits[i].name) == 0) {
            double v = value / kRateUnits[i].div;
            char num[48];
            int r = snprintf(num, sizeof num, use_fmt, v);
            if (r < 0 || (size_t)r >= sizeof num)
                return 0;
            r = snprintf(out, n, "%s %s", num, kRateUnits[i].suffix);
            return (r >= 0 && (size_t)r < n) ? 1 : 0;
        }
    }

    /* auto: decimal B/KB/MB/GB, pick the largest unit that keeps the
     * value >= 1 (a 1.2 MB/s download reads "1.2 MB/s", not "1235 KB/s").
     * The picked value is always in [1, 1000), so no format can round the value
     * below 1 -- "0 MB/s" can never appear; the unit just rolls over at
     * exact thresholds (999999 B/s -> "1000 KB/s", then 1e6 -> "1 MB/s"). */
    if (strcmp(unit, "auto") == 0) {
        static const double kAutoDiv[4] = { 1e0, 1e3, 1e6, 1e9 };
        static const char  kAutoSuf[4][8] = { "B/s", "KB/s", "MB/s", "GB/s" };
        int pick = 0;
        for (int i = 0; i < 4; i++)
            if (value >= kAutoDiv[i])
                pick = i;   /* keep raising while value >= 1 still holds */
        double v = value / kAutoDiv[pick];
        char num[48];
        int r = snprintf(num, sizeof num, use_fmt, v);
        if (r < 0 || (size_t)r >= sizeof num)
            return 0;
        r = snprintf(out, n, "%s %s", num, kAutoSuf[pick]);
        return (r >= 0 && (size_t)r < n) ? 1 : 0;
    }

    /* Unknown unit: fall back to plain (theme validation rejects the unit,
     * but the renderer is defensive). */
    int r = snprintf(out, n, use_fmt, value);
    return (r >= 0 && (size_t)r < n) ? 1 : 0;
}
