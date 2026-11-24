/*
 * Copyright (C) 2026 Christopher Straut
 * SPDX-License-Identifier: MIT
 */
/* ------------------------------------------------------------------
 * nvml_shim.h: minimal NVIDIA NVML surface, resolved at runtime.
 *
 * We dlopen("libnvidia-ml.so.1") instead of linking against the NVIDIA
 * development headers, so the daemon builds on systems with no NVIDIA
 * stack at all (AMD / iGPU hosts). The versioned soname is stable
 * across driver upgrades, so this keeps working after driver updates.
 * Signatures below are the public NVML ABI (v2-suffixed symbols).
 * ------------------------------------------------------------------ */
#ifndef TRVM_NVML_SHIM_H
#define TRVM_NVML_SHIM_H

typedef int nvmlReturn_t;
typedef void *nvmlDevice_t;

#define NVML_SUCCESS            0
#define NVML_ERROR_NO_INIT      (9)   /* nvmlInit not called (we won't)  */
#define NVML_ERROR_NOT_FOUND    (11)  /* no compatible driver / GPU     */

#define NVML_TEMPERATURE_GPU    0

/* Stable-layout public structs (sizes are ABI, not our invention). */
typedef struct {
    unsigned int gpu;      /* GPU core utilization, percent   */
    unsigned int memory;   /* Memory controller utilization, percent */
} nvmlUtilizationRates_t;

typedef struct {
    unsigned long long total;  /* Total framebuffer, bytes  */
    unsigned long long free;   /* Currently free, bytes    */
    unsigned long long used;   /* Currently used, bytes    */
} nvmlMemory_t;

/* Resolved function-pointer types (all v2 symbols). */
typedef nvmlReturn_t (*nvmlInit_fn)(void);
typedef nvmlReturn_t (*nvmlDeviceGetCount_fn)(unsigned int *count);
typedef nvmlReturn_t (*nvmlDeviceGetHandleByIndex_fn)(unsigned int index,
                                                      nvmlDevice_t *device);
typedef nvmlReturn_t (*nvmlDeviceGetUtilizationRates_fn)(nvmlDevice_t device,
                                                         nvmlUtilizationRates_t *u);
typedef nvmlReturn_t (*nvmlDeviceGetTemperature_fn)(nvmlDevice_t device,
                                                    unsigned int type,
                                                    unsigned int *temp);
typedef nvmlReturn_t (*nvmlDeviceGetMemoryInfo_fn)(nvmlDevice_t device,
                                                   nvmlMemory_t *mem);
typedef nvmlReturn_t (*nvmlShutdown_fn)(void);
typedef nvmlReturn_t (*nvmlDeviceGetName_fn)(nvmlDevice_t device,
                                             char *name, unsigned int length);

#endif /* TRVM_NVML_SHIM_H */
