// -----------------------------------------------------------------------------
//
// gpu - GPU statistics from NVIDIA, AMD, and Intel, plus the shared result
// type. Each vendor lives in its own translation unit and degrades to false
// when its data source is unavailable.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_GPU_H
#define USAGE_GPU_H

#include <stdbool.h>
#include <stdint.h>

// Statistics of the first supported GPU. Each metric carries its own
// availability flag, so unsupported readings can be shown as N/A.
typedef struct GpuStats {
    bool has_utilization;
    uint32_t utilization_percent;
    bool has_memory;
    uint64_t memory_used_bytes;
    uint64_t memory_total_bytes;
    bool has_power;
    uint32_t power_milliwatts;
    bool has_temperature;
    int32_t temperature_celsius;
} GpuStats;

// Loads and initializes NVML once; returns false when the library or an
// NVIDIA GPU is missing, in which case the GPU fields stay N/A. release_nvml
// shuts the library down again.
bool init_nvml(void);
void release_nvml(void);

// Reads the statistics of the first NVIDIA GPU. Returns false when NVML is
// unavailable or no device is present.
bool read_nvml_gpu_stats(GpuStats* stats);

// Reads the statistics of the first AMD GPU: through the kernel driver's
// sysfs interface on Linux and through the AMD Display Library on Windows.
// Returns false when no AMD GPU or no data source is present.
bool read_amd_gpu_stats(GpuStats* stats);

// Reads the statistics of the first supported Intel GPU through the i915 or
// xe sysfs interface on Linux. Returns false elsewhere or when no supported
// Intel GPU is present.
bool read_intel_gpu_stats(GpuStats* stats);

#endif // USAGE_GPU_H