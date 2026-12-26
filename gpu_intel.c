// -----------------------------------------------------------------------------
//
// gpu_intel - Intel GPU statistics through the i915 kernel driver's sysfs
// interface on Linux. The newer xe driver uses a different layout and is not
// supported yet. Windows and macOS have no Intel data source, so the GPU
// fields stay N/A there.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#include "gpu.h"

#if defined(_WIN32) || defined(__APPLE__)
// The Intel collector reads the Linux kernel's sysfs interface, which does
// not exist on these platforms; no platform headers are needed.
#else
// POSIX feature test macro: strict -std=c99 hides the POSIX declarations
// (opendir, struct dirent, readlink) that glibc would otherwise expose by
// default.
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sysfs.h"

#if defined(_WIN32) || defined(__APPLE__)

// Reads the statistics of the first supported Intel GPU. There is no Intel
// data source on these platforms, so this always reports false and the GPU
// fields stay N/A.
bool read_intel_gpu_stats(GpuStats* stats)
{
    (void)stats;
    return false;
}

#else

// PCI vendor ID of Intel GPUs, as stored in the device vendor file.
#define INTEL_PCI_VENDOR_ID "0x8086"

// The Intel GPU kernel driver whose sysfs interface this tool reads. The
// newer xe driver uses a different layout and is not supported yet.
#define INTEL_DRIVER_NAME   "i915"

// Returns true when the PCI device at device_path is bound to the given
// kernel driver. The driver entry is a symlink to
// /sys/bus/pci/drivers/<name>, so the driver name is the last component of
// the link target.
static bool device_driver_is(const char* device_path, const char* expected_driver)
{
    char driver_link_path[192] = { 0 };
    char link_target[192] = { 0 };
    ssize_t target_length = 0;
    const char* slash = NULL;

    snprintf(driver_link_path, sizeof(driver_link_path), "%s/driver", device_path);
    target_length = readlink(driver_link_path, link_target, sizeof(link_target) - 1);

    if (target_length <= 0) return false;

    link_target[target_length] = '\0';

    // The target looks like ../../bus/pci/drivers/i915; only the last path
    // component is the driver name.
    slash = strrchr(link_target, '/');

    if (slash == NULL) return false;

    return (strcmp(slash + 1, expected_driver) == 0);
}

// Finds the sysfs device directory of the first Intel GPU driven by i915,
// preferring the lowest card index. The Intel vendor ID alone also matches
// non-GPU devices, so a card only counts when its bound driver is i915.
// Returns false when no supported Intel GPU is present.
static bool find_intel_device_path(char* device_path, size_t path_size)
{
    DIR* drm_directory = opendir("/sys/class/drm");
    struct dirent* entry = NULL;
    uint32_t best_index = 0;
    bool has_best = false;

    if (drm_directory == NULL) return false;

    while ((entry = readdir(drm_directory)) != NULL)
    {
        const char* name = entry->d_name;
        uint32_t index = 0;
        uint32_t digit_count = 0;
        bool is_gpu_card = true;
        bool is_intel = false;
        char device_dir_path[128] = { 0 };
        char vendor_path[160] = { 0 };
        char line[32] = { 0 };
        FILE* vendor_file = NULL;

        // Only plain cardN entries are GPU devices; connector entries such
        // as card0-DP-1 are skipped.
        if (strncmp(name, "card", 4) != 0) continue;

        name += 4;

        while (name[digit_count] != '\0')
        {
            if ((name[digit_count] < '0') || (name[digit_count] > '9'))
            {
                is_gpu_card = false;
                break;
            }

            // Guard against absurd indices overflowing the accumulator.
            if (digit_count >= 6)
            {
                is_gpu_card = false;
                break;
            }

            index = (index * 10) + (uint32_t)(name[digit_count] - '0');
            ++digit_count;
        }

        if ((is_gpu_card == false) || (digit_count == 0)) continue;

        snprintf(device_dir_path, sizeof(device_dir_path), "/sys/class/drm/%s/device", entry->d_name);

        // The entry may have vanished between readdir and fopen.
        snprintf(vendor_path, sizeof(vendor_path), "%s/vendor", device_dir_path);
        vendor_file = fopen(vendor_path, "r");

        if (vendor_file == NULL) continue;

        if (fgets(line, sizeof(line), vendor_file) != NULL)
        {
            line[strcspn(line, "\r\n")] = '\0';
            is_intel = (strcmp(line, INTEL_PCI_VENDOR_ID) == 0);
        }
        fclose(vendor_file);

        if ((is_intel == false) || (device_driver_is(device_dir_path, INTEL_DRIVER_NAME) == false)) continue;

        if ((has_best != false) && (index >= best_index)) continue;

        best_index = index;
        has_best = true;
    }

    closedir(drm_directory);

    if (has_best == false) return false;

    snprintf(device_path, path_size, "/sys/class/drm/card%" PRIu32 "/device", best_index);
    return true;
}

// Reads the statistics of the first supported Intel GPU from the kernel
// driver's sysfs interface. Returns false when no supported Intel GPU is
// present; individual metrics the driver does not expose stay unset and are
// shown as N/A. Integrated GPUs share system memory and expose no VRAM
// nodes, so their VRAM stays N/A.
//
// Utilization stays N/A on purpose: mainline i915 exposes no utilization
// counter that an unprivileged process can read. The per-engine sysfs
// directory (cardN/engine/) carries only scheduling knobs, RC6 residency is
// debugfs-only, the drm-i915 PMU that intel_gpu_top reads requires
// CAP_PERFMON for system-wide access, and the per-process fdinfo counters
// are visible only to the process owner. Every candidate source would be
// either privilege-gated or misleading, so the field degrades to N/A like
// every other missing metric.
bool read_intel_gpu_stats(GpuStats* stats)
{
    char device_path[64] = { 0 };
    char hwmon_path[128] = { 0 };
    char metric_path[192] = { 0 };
    uint64_t memory_used_bytes = 0;
    uint64_t memory_total_bytes = 0;
    uint64_t temperature_millidegrees = 0;
    uint64_t power_microwatts = 0;
    bool has_memory_used = false;
    bool has_memory_total = false;
    bool has_power = false;

    *stats = (GpuStats){ 0 };

    if (find_intel_device_path(device_path, sizeof(device_path)) == false) return false;

    snprintf(metric_path, sizeof(metric_path), "%s/mem_info_vram_used", device_path);
    has_memory_used = read_sysfs_uint64(metric_path, &memory_used_bytes);

    snprintf(metric_path, sizeof(metric_path), "%s/mem_info_vram_total", device_path);
    has_memory_total = read_sysfs_uint64(metric_path, &memory_total_bytes);

    if ((has_memory_used != false) && (has_memory_total != false))
    {
        stats->has_memory = true;
        stats->memory_used_bytes = memory_used_bytes;
        stats->memory_total_bytes = memory_total_bytes;
    }

    if (find_hwmon_path(device_path, hwmon_path, sizeof(hwmon_path)) != false)
    {
        snprintf(metric_path, sizeof(metric_path), "%s/temp1_input", hwmon_path);

        if (read_sysfs_uint64(metric_path, &temperature_millidegrees) != false)
        {
            stats->has_temperature = true;
            stats->temperature_celsius = (int32_t)(temperature_millidegrees / 1000);
        }

        // power1_average is the filtered rolling average; power1_input is
        // the instantaneous reading some drivers expose instead.
        snprintf(metric_path, sizeof(metric_path), "%s/power1_average", hwmon_path);
        has_power = read_sysfs_uint64(metric_path, &power_microwatts);

        if (has_power == false)
        {
            snprintf(metric_path, sizeof(metric_path), "%s/power1_input", hwmon_path);
            has_power = read_sysfs_uint64(metric_path, &power_microwatts);
        }

        if (has_power != false)
        {
            stats->has_power = true;
            stats->power_milliwatts = (uint32_t)(power_microwatts / 1000);
        }
    }

    return true;
}

#endif