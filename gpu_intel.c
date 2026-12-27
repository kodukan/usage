// -----------------------------------------------------------------------------
//
// gpu_intel - Intel GPU statistics through the i915 kernel driver on Linux.
// Temperature, power, and VRAM come from the driver's sysfs interface;
// utilization comes from the i915 performance monitoring unit (PMU) opened
// with perf_event_open. The newer xe driver uses a different layout and is
// not supported yet. Windows and macOS have no Intel data source, so the GPU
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
// GNU feature test macro: strict -std=c99 hides the POSIX declarations
// (opendir, struct dirent, readlink, clock_gettime) that glibc would
// otherwise expose by default, and the perf_event_open syscall wrapper
// (syscall and SYS_perf_event_open) is a GNU extension that only
// _GNU_SOURCE exposes.
#define _GNU_SOURCE
#include <dirent.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// The perf_event_attr ABI declaration, transcribed into deps/.
#include <perf_event.h>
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
#define INTEL_PCI_VENDOR_ID   "0x8086"

// The Intel GPU kernel driver whose sysfs interface this tool reads. The
// newer xe driver uses a different layout and is not supported yet.
#define INTEL_DRIVER_NAME     "i915"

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

// -----------------------------------------------------------------------------
// Intel GPU utilization through the i915 performance monitoring unit (PMU).
//
// The i915 driver exports one perf PMU per GPU under
// /sys/bus/event_source/devices/: it is named "i915" for the integrated GPU
// at 0000:00:02.0 and "i915_<bdf>" otherwise, with the colons of the PCI
// address replaced by underscores. Each PMU exposes one counting event per
// engine, named "<engine>-busy", whose config is read from the events/
// directory and whose value is that engine's cumulative busy time in
// nanoseconds. The collector opens one fd per engine, keeps the fds and the
// previous readings across calls, and reports the busiest engine's busy-time
// delta over the elapsed wall-clock time as the utilization percentage.
//
// System-wide PMU events need CAP_PERFMON under the default
// kernel.perf_event_paranoid=2, so an unprivileged run cannot open the fds
// and the utilization degrades to N/A like every other missing metric.
// -----------------------------------------------------------------------------

// Upper bound on the engine busy counters tracked. A GPU has on the order of
// ten engines per graphics tile, so this is generous; extra events are ignored.
#define INTEL_MAX_BUSY_EVENTS 32

// State of the utilization collector. The busy counters are cumulative, so
// the fds and the previous readings live across calls to read_intel_gpu_stats
// and the utilization is the delta over the elapsed time.
enum IntelPmuState {
    INTEL_PMU_UNINITIALIZED = 0, // Not attempted yet; the next call sets up.
    INTEL_PMU_UNAVAILABLE,       // No PMU or no permission; stays N/A.
    INTEL_PMU_READY              // Fds open and a baseline recorded.
};

static enum IntelPmuState intel_pmu_state = INTEL_PMU_UNINITIALIZED;
static int intel_busy_fds[INTEL_MAX_BUSY_EVENTS];
static int32_t intel_busy_fd_count;
static uint64_t intel_busy_prev_counts[INTEL_MAX_BUSY_EVENTS];
static uint64_t intel_busy_prev_wall_ns;

// Reads the first decimal integer of a one-line sysfs file. Used for the PMU
// type (a bare number) and the cpumask (a list, whose first number is the cpu
// to run on). Returns false when the file cannot be read or holds no digits.
static bool read_leading_uint32(const char* path, uint32_t* value)
{
    char line[64] = { 0 };
    FILE* file = NULL;
    const char* cursor = NULL;
    uint32_t result = 0;
    uint32_t digit_count = 0;
    bool in_number = false;

    file = fopen(path, "r");

    if (file == NULL) return false;

    if (fgets(line, sizeof(line), file) == NULL)
    {
        fclose(file);
        return false;
    }

    fclose(file);

    for (cursor = line; *cursor != '\0'; ++cursor)
    {
        if ((*cursor >= '0') && (*cursor <= '9'))
        {
            // Guard against an absurd digit run overflowing the accumulator.
            if (digit_count < 9)
            {
                result = (result * 10) + (uint32_t)(*cursor - '0');
                ++digit_count;
            }

            in_number = true;
        }
        else if (in_number != false)
        {
            // The first number ended. A cpumask list may continue, but only
            // the first cpu is wanted, so stop here.
            break;
        }
    }

    if (in_number == false) return false;

    *value = result;
    return true;
}

// Reads the PCI bus-device-function (BDF) of the GPU from its sysfs device
// directory. The device path is a symlink to the PCI device directory, whose
// last path component is the BDF (e.g. 0000:00:02.0). Returns false when the
// link cannot be read.
static bool read_pci_bdf(const char* device_path, char* bdf, size_t bdf_size)
{
    char link_target[192] = { 0 };
    ssize_t target_length = 0;
    const char* slash = NULL;

    target_length = readlink(device_path, link_target, sizeof(link_target) - 1);

    if (target_length <= 0) return false;

    link_target[target_length] = '\0';

    // The target ends in the BDF; only the last path component is wanted.
    slash = strrchr(link_target, '/');

    if (slash == NULL) return false;

    snprintf(bdf, bdf_size, "%s", slash + 1);
    return true;
}

// Builds the name of the i915 PMU of the GPU at the given BDF. The kernel
// names it "i915" for the integrated GPU (0000:00:02.0) and "i915_<bdf>"
// otherwise, with the colons of the PCI address replaced by underscores
// (tools/perf reserves them), e.g. 0000:01:00.0 becomes i915_0000_01_00.0.
static void intel_pmu_name(const char* bdf, char* pmu_name, size_t name_size)
{
    char* cursor = NULL;

    if (strcmp(bdf, "0000:00:02.0") == 0)
    {
        snprintf(pmu_name, name_size, "i915");
        return;
    }

    snprintf(pmu_name, name_size, "i915_%s", bdf);

    for (cursor = pmu_name; *cursor != '\0'; ++cursor)
    {
        if (*cursor == ':') *cursor = '_';
    }
}

// Reads the config of one event file. The file holds a single line of the
// form "config=0x<hex>". Returns false when the file cannot be read or holds
// no hex config.
static bool read_event_config(const char* path, uint64_t* config)
{
    char line[64] = { 0 };
    FILE* file = NULL;
    unsigned long long value = 0;
    int field_count = 0;

    file = fopen(path, "r");

    if (file == NULL) return false;

    if (fgets(line, sizeof(line), file) == NULL)
    {
        fclose(file);
        return false;
    }

    fclose(file);

    field_count = sscanf(line, "config=%llx", &value);

    if (field_count != 1) return false;

    *config = (uint64_t)value;
    return true;
}

// Opens one engine busy counter as a system-wide perf event and returns its
// fd, or -1 when the syscall fails. The event is a plain counting event: no
// sampling, no filters, and enabled by default (the flags stay zero).
static int open_intel_busy_event(uint32_t pmu_type, uint64_t config, uint32_t cpu)
{
    perf_event_attr attr = { 0 };
    long result = 0;

    attr.type = pmu_type;
    attr.size = sizeof(attr); // PERF_ATTR_SIZE_VER0 (64).
    attr.config = config;
    // sample_period, sample_type, read_format, and flags stay zero.

    result = syscall(SYS_perf_event_open, &attr, -1, (int)cpu, -1, 0);

    if (result < 0) return -1;

    return (int)result;
}

// Sets up the utilization collector for the GPU at device_path: discovers the
// PMU, opens one fd per engine busy counter, and records a baseline reading.
// Returns false when no PMU is present or no fd can be opened (e.g. missing
// permission), in which case the utilization stays N/A.
static bool intel_pmu_setup(const char* device_path)
{
    char bdf[32] = { 0 };
    char pmu_name[64] = { 0 };
    char pmu_path[128] = { 0 };
    char events_dir[160] = { 0 };
    char metric_path[256] = { 0 };
    uint32_t pmu_type = 0;
    uint32_t cpu = 0;
    DIR* events_directory = NULL;
    struct dirent* entry = NULL;
    struct timespec now = { 0 };
    int32_t fd_count = 0;

    if (read_pci_bdf(device_path, bdf, sizeof(bdf)) == false) return false;

    intel_pmu_name(bdf, pmu_name, sizeof(pmu_name));

    snprintf(pmu_path, sizeof(pmu_path), "/sys/bus/event_source/devices/%s", pmu_name);

    // The PMU must exist; its type file gives the attr.type for the syscall.
    snprintf(metric_path, sizeof(metric_path), "%s/type", pmu_path);

    if (read_leading_uint32(metric_path, &pmu_type) == false) return false;

    // The PMU is bound to one cpu and the event must run on a cpu in its
    // mask. The mask is printed as a list, so the first number is the cpu.
    snprintf(metric_path, sizeof(metric_path), "%s/cpumask", pmu_path);
    (void)read_leading_uint32(metric_path, &cpu); // Stays 0 on failure.

    // Enumerate the engine busy counters and open one fd per event.
    snprintf(events_dir, sizeof(events_dir), "%s/events", pmu_path);
    events_directory = opendir(events_dir);

    if (events_directory == NULL) return false;

    while ((entry = readdir(events_directory)) != NULL)
    {
        const char* name = entry->d_name;
        size_t name_length = strlen(name);
        uint64_t config = 0;
        int fd = 0;

        // Engine busy counters are named "<engine>-busy"; the matching
        // ".unit" files describe the unit and do not end in "-busy", so
        // they are skipped naturally.
        if (name_length < 5) continue;
        if (strcmp(name + (name_length - 5), "-busy") != 0) continue;

        if (fd_count >= INTEL_MAX_BUSY_EVENTS) break;

        snprintf(metric_path, sizeof(metric_path), "%s/%s", events_dir, name);

        if (read_event_config(metric_path, &config) == false) continue;

        fd = open_intel_busy_event(pmu_type, config, cpu);

        // A failed open is a missing engine or a permission problem; skip
        // it and keep the counters that did open.
        if (fd < 0) continue;

        intel_busy_fds[fd_count] = fd;
        ++fd_count;
    }

    closedir(events_directory);

    // Without a single open counter there is no utilization to report.
    if (fd_count == 0) return false;

    intel_busy_fd_count = fd_count;

    // Record the baseline so the first delta is measured from this point.
    for (int32_t i = 0; i < intel_busy_fd_count; ++i)
    {
        uint64_t count = 0;
        ssize_t bytes_read = 0;

        bytes_read = read(intel_busy_fds[i], &count, sizeof(count));
        intel_busy_prev_counts[i] = (bytes_read == (ssize_t)sizeof(count)) ? count : 0;
    }

    clock_gettime(CLOCK_MONOTONIC, &now);
    intel_busy_prev_wall_ns = ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;

    return true;
}

// Computes the current utilization from the busy counter deltas and stores it
// in stats. The utilization is the busiest engine's busy-time delta divided by
// the elapsed wall-clock time, as a percentage. The previous readings are
// refreshed for the next call.
static void intel_pmu_compute_utilization(GpuStats* stats)
{
    struct timespec now = { 0 };
    uint64_t wall_ns = 0;
    uint64_t wall_delta_ns = 0;
    uint32_t busiest_percent = 0;
    int32_t i = 0;

    clock_gettime(CLOCK_MONOTONIC, &now);
    wall_ns = ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;
    wall_delta_ns = wall_ns - intel_busy_prev_wall_ns;

    // Without elapsed time there is no delta to compute.
    if (wall_delta_ns == 0) return;

    for (i = 0; i < intel_busy_fd_count; ++i)
    {
        uint64_t count = 0;
        uint64_t busy_delta_ns = 0;
        uint64_t percent = 0;
        ssize_t bytes_read = 0;

        bytes_read = read(intel_busy_fds[i], &count, sizeof(count));

        // A failed read leaves this engine's baseline untouched; skip it.
        if (bytes_read != (ssize_t)sizeof(count)) continue;

        // The counters are cumulative since the fds were opened, so the busy
        // time of this interval is the delta between the two readings.
        busy_delta_ns = count - intel_busy_prev_counts[i];
        intel_busy_prev_counts[i] = count;

        percent = (busy_delta_ns * 100) / wall_delta_ns;

        // An engine cannot be busy for more than the whole interval; clamp
        // against timing jitter before tracking the busiest one.
        if (percent > 100) percent = 100;

        if (percent > busiest_percent) busiest_percent = (uint32_t)percent;
    }

    intel_busy_prev_wall_ns = wall_ns;

    stats->has_utilization = true;
    stats->utilization_percent = busiest_percent;
}

// Reads the GPU utilization from the i915 PMU into stats, driving the
// collector's state machine. The first call discovers the PMU and records a
// baseline, leaving the utilization N/A for that call; every later call
// reports the delta over the elapsed time. When the PMU is absent or cannot
// be opened, the utilization stays N/A.
static void intel_pmu_read_utilization(const char* device_path, GpuStats* stats)
{
    if (intel_pmu_state == INTEL_PMU_UNAVAILABLE) return;

    if (intel_pmu_state == INTEL_PMU_UNINITIALIZED)
    {
        if (intel_pmu_setup(device_path) == false)
        {
            intel_pmu_state = INTEL_PMU_UNAVAILABLE;
            return;
        }

        intel_pmu_state = INTEL_PMU_READY;
        return; // Baseline recorded; utilization is N/A for this call.
    }

    // INTEL_PMU_READY: report the delta since the previous call.
    intel_pmu_compute_utilization(stats);
}

// Reads the statistics of the first supported Intel GPU from the kernel
// driver's sysfs interface and the i915 PMU. Returns false when no supported
// Intel GPU is present; individual metrics the driver does not expose stay
// unset and are shown as N/A. Integrated GPUs share system memory and expose
// no VRAM nodes, so their VRAM stays N/A.
//
// The utilization comes from the i915 PMU (see the collector above). System-
// wide PMU events need CAP_PERFMON under the default perf_event_paranoid=2,
// so an unprivileged run cannot open the counters and the utilization
// degrades to N/A like every other missing metric.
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

    // The utilization comes from the i915 PMU, which keeps its fds and the
    // baseline across calls; see the collector above.
    intel_pmu_read_utilization(device_path, stats);

    return true;
}

#endif