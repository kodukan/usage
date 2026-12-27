// -----------------------------------------------------------------------------
//
// gpu_intel - Intel GPU statistics through the i915 and xe kernel drivers on
// Linux. Temperature, power, and VRAM come from the driver's sysfs interface;
// utilization comes from the driver's performance monitoring unit (PMU)
// opened with perf_event_open. The xe driver is the successor to i915 and is
// the default on Meteor Lake and newer; it uses a different layout (energy
// counters instead of instantaneous power, PMU engine events built from a
// DRM engine query) and is handled separately. Windows and macOS have no
// Intel data source, so the GPU fields stay N/A there.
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
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// The perf_event_attr and xe DRM query ABI declarations, transcribed into
// deps/.
#include <perf_event.h>
#include <xe_drm.h>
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
#define INTEL_PCI_VENDOR_ID          "0x8086"

// The Intel GPU kernel drivers whose sysfs interface this tool reads: i915
// (the legacy driver) and xe (its successor, the default on Meteor Lake and
// newer). A device is bound to exactly one of them.
#define INTEL_DRIVER_I915            "i915"
#define INTEL_DRIVER_XE              "xe"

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

// Finds the first Intel GPU, preferring the lowest card index. The Intel
// vendor ID alone also matches non-GPU devices, so a card only counts when
// its bound driver is one of the supported Intel drivers (i915 or xe). On
// success *card_index receives the DRM card number (the N in cardN, used to
// build the sysfs device path and the /dev/dri node) and *driver_name points
// at the name of the bound driver. Returns false when no supported Intel GPU
// is present.
static bool find_intel_gpu(uint32_t* card_index, const char** driver_name)
{
    DIR* drm_directory = opendir("/sys/class/drm");
    struct dirent* entry = NULL;
    uint32_t best_index = 0;
    const char* best_driver = NULL;
    bool has_best = false;

    if (drm_directory == NULL) return false;

    while ((entry = readdir(drm_directory)) != NULL)
    {
        const char* name = entry->d_name;
        uint32_t index = 0;
        uint32_t digit_count = 0;
        bool is_gpu_card = true;
        bool is_intel = false;
        const char* matched_driver = NULL;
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

        if (is_intel == false) continue;

        // A card only counts when it is bound to a supported Intel driver.
        if (device_driver_is(device_dir_path, INTEL_DRIVER_I915) != false)
            matched_driver = INTEL_DRIVER_I915;
        else if (device_driver_is(device_dir_path, INTEL_DRIVER_XE) != false)
            matched_driver = INTEL_DRIVER_XE;
        else
            continue;

        if ((has_best != false) && (index >= best_index)) continue;

        best_index = index;
        best_driver = matched_driver;
        has_best = true;
    }

    closedir(drm_directory);

    if (has_best == false) return false;

    *card_index = best_index;
    *driver_name = best_driver;
    return true;
}

// -----------------------------------------------------------------------------
// PMU helpers shared by the i915 and xe collectors.
//
// Both Intel PMUs are bound to one cpu and reject per-process events, so
// their counters are opened system-wide (pid -1) on the first cpu of the
// PMU's cpumask. System-wide PMU events need CAP_PERFMON under the default
// kernel.perf_event_paranoid=2, so an unprivileged run cannot open the fds
// and the utilization degrades to N/A like every other missing metric.
// -----------------------------------------------------------------------------

// State of a PMU utilization collector. The counters are cumulative, so the
// fds and the previous readings live across calls to read_intel_gpu_stats
// and the utilization is the delta over the elapsed time. Both the i915 and
// the xe collector run this state machine.
enum IntelPmuState {
    INTEL_PMU_UNINITIALIZED = 0, // Not attempted yet; the next call sets up.
    INTEL_PMU_UNAVAILABLE,       // No PMU or no permission; stays N/A.
    INTEL_PMU_READY              // Fds open and a baseline recorded.
};

// Reads the first decimal integer of a one-line sysfs file. Used for the PMU
// type (a bare number) and the cpumask (a list, whose first number is the
// cpu to run on). Returns false when the file cannot be read or holds no
// digits.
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

// Replaces the colons of a PCI address with underscores; tools/perf reserves
// them in PMU names.
static void sanitize_pci_name(char* name)
{
    char* cursor = NULL;

    for (cursor = name; *cursor != '\0'; ++cursor)
    {
        if (*cursor == ':') *cursor = '_';
    }
}

// Reads the hex value of one PMU event file. The i915 PMU writes
// "config=0x<hex>" and the xe PMU writes "event=0x<hex>"; each file holds a
// single key=value pair, so the key is ignored and only the hex value after
// the '=' is parsed. Returns false when the file cannot be read or holds no
// hex value.
static bool read_pmu_event_hex(const char* path, uint64_t* value)
{
    char line[64] = { 0 };
    FILE* file = NULL;
    const char* equals = NULL;
    unsigned long long parsed = 0;

    file = fopen(path, "r");

    if (file == NULL) return false;

    if (fgets(line, sizeof(line), file) == NULL)
    {
        fclose(file);
        return false;
    }

    fclose(file);

    equals = strchr(line, '=');

    if (equals == NULL) return false;

    // %llx accepts the optional 0x prefix both drivers write.
    if (sscanf(equals + 1, "%llx", &parsed) != 1) return false;

    *value = (uint64_t)parsed;
    return true;
}

// Opens one PMU counting event system-wide and returns its fd, or -1 when
// the syscall fails. The event is a plain counting event: no sampling, no
// filters, and enabled by default (the flags stay zero). The cpu must be one
// the PMU is bound to; pid -1 makes the event system-wide, which the
// SYS_WIDE-scoped Intel PMUs require.
static int open_pmu_event(uint32_t pmu_type, uint64_t config, uint32_t cpu)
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
// -----------------------------------------------------------------------------

// Upper bound on the engine busy counters tracked. A GPU has on the order of
// ten engines per graphics tile, so this is generous; extra events are ignored.
#define INTEL_MAX_BUSY_EVENTS        32

static enum IntelPmuState i915_pmu_state = INTEL_PMU_UNINITIALIZED;
static int i915_busy_fds[INTEL_MAX_BUSY_EVENTS];
static int32_t i915_busy_fd_count;
static uint64_t i915_busy_prev_counts[INTEL_MAX_BUSY_EVENTS];
static uint64_t i915_busy_prev_wall_ns;

// Builds the name of the i915 PMU of the GPU at the given BDF. The kernel
// names it "i915" for the integrated GPU (0000:00:02.0) and "i915_<bdf>"
// otherwise, e.g. 0000:01:00.0 becomes i915_0000_01_00.0.
static void i915_pmu_name(const char* bdf, char* pmu_name, size_t name_size)
{
    if (strcmp(bdf, "0000:00:02.0") == 0)
    {
        snprintf(pmu_name, name_size, "i915");
        return;
    }

    snprintf(pmu_name, name_size, "i915_%s", bdf);
    sanitize_pci_name(pmu_name);
}

// Sets up the utilization collector for the GPU at device_path: discovers the
// PMU, opens one fd per engine busy counter, and records a baseline reading.
// Returns false when no PMU is present or no fd can be opened (e.g. missing
// permission), in which case the utilization stays N/A.
static bool i915_pmu_setup(const char* device_path)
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

    i915_pmu_name(bdf, pmu_name, sizeof(pmu_name));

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

        if (read_pmu_event_hex(metric_path, &config) == false) continue;

        fd = open_pmu_event(pmu_type, config, cpu);

        // A failed open is a missing engine or a permission problem; skip
        // it and keep the counters that did open.
        if (fd < 0) continue;

        i915_busy_fds[fd_count] = fd;
        ++fd_count;
    }

    closedir(events_directory);

    // Without a single open counter there is no utilization to report.
    if (fd_count == 0) return false;

    i915_busy_fd_count = fd_count;

    // Record the baseline so the first delta is measured from this point.
    for (int32_t i = 0; i < i915_busy_fd_count; ++i)
    {
        uint64_t count = 0;
        ssize_t bytes_read = 0;

        bytes_read = read(i915_busy_fds[i], &count, sizeof(count));
        i915_busy_prev_counts[i] = (bytes_read == (ssize_t)sizeof(count)) ? count : 0;
    }

    clock_gettime(CLOCK_MONOTONIC, &now);
    i915_busy_prev_wall_ns = ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;

    return true;
}

// Computes the current utilization from the busy counter deltas and stores it
// in stats. The utilization is the busiest engine's busy-time delta divided by
// the elapsed wall-clock time, as a percentage. The previous readings are
// refreshed for the next call.
static void i915_pmu_compute_utilization(GpuStats* stats)
{
    struct timespec now = { 0 };
    uint64_t wall_ns = 0;
    uint64_t wall_delta_ns = 0;
    uint32_t busiest_percent = 0;
    int32_t i = 0;

    clock_gettime(CLOCK_MONOTONIC, &now);
    wall_ns = ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;
    wall_delta_ns = wall_ns - i915_busy_prev_wall_ns;

    // Without elapsed time there is no delta to compute.
    if (wall_delta_ns == 0) return;

    for (i = 0; i < i915_busy_fd_count; ++i)
    {
        uint64_t count = 0;
        uint64_t busy_delta_ns = 0;
        uint64_t percent = 0;
        ssize_t bytes_read = 0;

        bytes_read = read(i915_busy_fds[i], &count, sizeof(count));

        // A failed read leaves this engine's baseline untouched; skip it.
        if (bytes_read != (ssize_t)sizeof(count)) continue;

        // The counters are cumulative since the fds were opened, so the busy
        // time of this interval is the delta between the two readings.
        busy_delta_ns = count - i915_busy_prev_counts[i];
        i915_busy_prev_counts[i] = count;

        percent = (busy_delta_ns * 100) / wall_delta_ns;

        // An engine cannot be busy for more than the whole interval; clamp
        // against timing jitter before tracking the busiest one.
        if (percent > 100) percent = 100;

        if (percent > busiest_percent) busiest_percent = (uint32_t)percent;
    }

    i915_busy_prev_wall_ns = wall_ns;

    stats->has_utilization = true;
    stats->utilization_percent = busiest_percent;
}

// Reads the GPU utilization from the i915 PMU into stats, driving the
// collector's state machine. The first call discovers the PMU and records a
// baseline, leaving the utilization N/A for that call; every later call
// reports the delta over the elapsed time. When the PMU is absent or cannot
// be opened, the utilization stays N/A.
static void i915_pmu_read_utilization(const char* device_path, GpuStats* stats)
{
    if (i915_pmu_state == INTEL_PMU_UNAVAILABLE) return;

    if (i915_pmu_state == INTEL_PMU_UNINITIALIZED)
    {
        if (i915_pmu_setup(device_path) == false)
        {
            i915_pmu_state = INTEL_PMU_UNAVAILABLE;
            return;
        }

        i915_pmu_state = INTEL_PMU_READY;
        return; // Baseline recorded; utilization is N/A for this call.
    }

    // INTEL_PMU_READY: report the delta since the previous call.
    i915_pmu_compute_utilization(stats);
}

// -----------------------------------------------------------------------------
// Intel xe GPU utilization through the xe performance monitoring unit (PMU).
//
// The xe driver exports one perf PMU per GPU under
// /sys/bus/event_source/devices/: it is always named "xe_<bdf>", with the
// colons of the PCI address replaced by underscores. Each PMU exposes two
// engine event types, "engine-active-ticks" (an engine's cumulative busy
// time) and "engine-total-ticks" (elapsed wall time in the same tick unit),
// but only when the GuC firmware supports engine activity; on older setups
// the event files are missing and the utilization degrades to N/A.
//
// The event files hold only the event id; the full config word combines the
// id with the gt, engine class, and engine instance of one hardware engine,
// which the DRM device query ioctl on the /dev/dri card node lists. The
// collector opens one active/total fd pair per engine, keeps the fds and the
// previous readings across calls, and reports the busiest engine's
// active/total delta ratio as the utilization percentage. Engines whose
// events cannot be opened (kernel-only classes, missing permission) are
// skipped.
// -----------------------------------------------------------------------------

// Upper bound on the engines tracked. A GPU has on the order of ten engines
// per graphics tile, so this is generous; extra engines are ignored.
#define XE_MAX_ENGINES               32

// Upper bound on the size of the DRM engines reply. The reply is 8 bytes of
// header plus 32 bytes per engine, so a few kilobytes cover any real GPU;
// the bound only guards the allocation against an absurd reported size.
#define XE_MAX_QUERY_SIZE            65536

// Bit layout of the xe PMU config word (drivers/gpu/drm/xe/xe_pmu.c):
// gt[63:60], function[59:44], engine_class[27:20], engine_instance[19:12],
// and event id[11:0]. The function field stays zero: SR-IOV virtual
// functions register no PMU, so only physical functions reach this code.
#define XE_PMU_GT_SHIFT              60
#define XE_PMU_ENGINE_CLASS_SHIFT    20
#define XE_PMU_ENGINE_INSTANCE_SHIFT 12

static enum IntelPmuState xe_pmu_state = INTEL_PMU_UNINITIALIZED;
static int xe_active_fds[XE_MAX_ENGINES];
static int xe_total_fds[XE_MAX_ENGINES];
static int32_t xe_engine_count;
static uint64_t xe_active_prev_ticks[XE_MAX_ENGINES];
static uint64_t xe_total_prev_ticks[XE_MAX_ENGINES];
static uint64_t xe_util_prev_wall_ns;

// Builds the name of the xe PMU of the GPU at the given BDF. Unlike i915,
// the xe driver has no special case for the integrated GPU: every PMU is
// named "xe_<bdf>".
static void xe_pmu_name(const char* bdf, char* pmu_name, size_t name_size)
{
    snprintf(pmu_name, name_size, "xe_%s", bdf);
    sanitize_pci_name(pmu_name);
}

// The xe PMU config words are per engine, and the engine list comes from the
// DRM device query ioctl on the card node. The kernel builds the ioctl
// number from the DRM base, the command number, and the struct size; the
// same encoding is rebuilt here from sys/ioctl.h's _IOWR because
// deps/xe_drm.h stays a pure ABI declaration. DRM_XE_DEVICE_QUERY is the
// command number of the query ioctl, not to be confused with the
// DRM_XE_DEVICE_QUERY_* query types.
#define DRM_IOCTL_BASE               'd'
#define DRM_COMMAND_BASE             0x40
#define DRM_XE_DEVICE_QUERY          0x00

#define DRM_IOCTL_XE_DEVICE_QUERY _IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_XE_DEVICE_QUERY, drm_xe_device_query)

// Queries the hardware engine list of the xe GPU through the DRM device
// query ioctl on the card node (e.g. /dev/dri/card0). The two-step protocol
// documented in the uapi header: the first call with size 0 reports the
// required buffer size, the second fills the buffer. Returns a malloc'd
// struct drm_xe_query_engines or NULL when the node cannot be opened, the
// ioctl fails, or the reply is malformed; the caller frees it.
static drm_xe_query_engines* xe_query_engines(const char* card_node_path)
{
    drm_xe_device_query query = { 0 };
    drm_xe_query_engines* engines = NULL;
    uint32_t size = 0;
    uint32_t max_engines = 0;
    int card_fd = -1;

    card_fd = open(card_node_path, O_RDONLY);

    if (card_fd < 0) return NULL;

    query.query = DRM_XE_DEVICE_QUERY_ENGINES;

    if (ioctl(card_fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) != 0)
    {
        close(card_fd);
        return NULL;
    }

    // The first call reported the required buffer size; guard the allocation
    // against an absurd or too-small value.
    size = query.size;

    if ((size < (uint32_t)sizeof(drm_xe_query_engines)) || (size > XE_MAX_QUERY_SIZE))
    {
        close(card_fd);
        return NULL;
    }

    engines = malloc(size);

    if (engines == NULL)
    {
        close(card_fd);
        return NULL;
    }

    query.data = (uint64_t)(uintptr_t)engines;

    if (ioctl(card_fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) != 0)
    {
        free(engines);
        close(card_fd);
        return NULL;
    }

    close(card_fd);

    // Clamp the engine count to what fits in the buffer. The kernel packs
    // num_engines engines of 32 bytes into the reported size, but the bound
    // costs nothing.
    max_engines = (size - (uint32_t)sizeof(drm_xe_query_engines)) / (uint32_t)sizeof(drm_xe_engine);

    if (engines->num_engines > max_engines) engines->num_engines = max_engines;

    return engines;
}

// Builds the 64-bit PMU config word of one engine event: the event id in the
// low 12 bits, the engine instance in bits 12-19, the engine class in bits
// 20-27, and the gt id in bits 60-63. The masks match the kernel's field
// extraction, so values too wide for a field are truncated the same way.
static uint64_t xe_engine_event_config(uint64_t event_id, drm_xe_engine_class_instance engine)
{
    return (((uint64_t)engine.gt_id & 0xFULL) << XE_PMU_GT_SHIFT) |
           (((uint64_t)engine.engine_class & 0xFFULL) << XE_PMU_ENGINE_CLASS_SHIFT) |
           (((uint64_t)engine.engine_instance & 0xFFULL) << XE_PMU_ENGINE_INSTANCE_SHIFT) | (event_id & 0xFFFULL);
}

// Sets up the utilization collector for the xe GPU at device_path: discovers
// the PMU, reads the two engine event ids, queries the engine list through
// the DRM ioctl, opens an active/total fd pair per engine, and records a
// baseline reading. Returns false when no PMU is present, the engine event
// files are missing (no GuC engine-activity support), or no fd pair can be
// opened (e.g. missing permission), in which case the utilization stays N/A.
static bool xe_pmu_setup(const char* device_path, const char* card_node_path)
{
    char bdf[32] = { 0 };
    char pmu_name[64] = { 0 };
    char pmu_path[128] = { 0 };
    char events_dir[160] = { 0 };
    char metric_path[256] = { 0 };
    uint64_t active_event_id = 0;
    uint64_t total_event_id = 0;
    uint32_t pmu_type = 0;
    uint32_t cpu = 0;
    uint32_t i = 0;
    drm_xe_query_engines* engines = NULL;
    struct timespec now = { 0 };
    int32_t engine_count = 0;

    if (read_pci_bdf(device_path, bdf, sizeof(bdf)) == false) return false;

    xe_pmu_name(bdf, pmu_name, sizeof(pmu_name));

    snprintf(pmu_path, sizeof(pmu_path), "/sys/bus/event_source/devices/%s", pmu_name);

    // The PMU must exist; its type file gives the attr.type for the syscall.
    snprintf(metric_path, sizeof(metric_path), "%s/type", pmu_path);

    if (read_leading_uint32(metric_path, &pmu_type) == false) return false;

    // The PMU is SYS_WIDE-scoped: the event must run system-wide on a cpu in
    // the PMU's mask. The mask is printed as a list, so the first number is
    // the cpu.
    snprintf(metric_path, sizeof(metric_path), "%s/cpumask", pmu_path);
    (void)read_leading_uint32(metric_path, &cpu); // Stays 0 on failure.

    // The engine event files are visibility-gated on GuC engine-activity
    // support; when either is missing there are no engine counters.
    snprintf(events_dir, sizeof(events_dir), "%s/events", pmu_path);

    snprintf(metric_path, sizeof(metric_path), "%s/engine-active-ticks", events_dir);

    if (read_pmu_event_hex(metric_path, &active_event_id) == false) return false;

    snprintf(metric_path, sizeof(metric_path), "%s/engine-total-ticks", events_dir);

    if (read_pmu_event_hex(metric_path, &total_event_id) == false) return false;

    // The engine list comes from the DRM device query, not from sysfs.
    engines = xe_query_engines(card_node_path);

    if (engines == NULL) return false;

    // Open one active/total fd pair per engine.
    for (i = 0; (i < engines->num_engines) && (engine_count < XE_MAX_ENGINES); ++i)
    {
        drm_xe_engine_class_instance engine = engines->engines[i].instance;
        int active_fd = 0;
        int total_fd = 0;

        active_fd = open_pmu_event(pmu_type, xe_engine_event_config(active_event_id, engine), cpu);
        total_fd = open_pmu_event(pmu_type, xe_engine_event_config(total_event_id, engine), cpu);

        // Kernel-only engine classes and permission problems fail the open;
        // skip the engine and keep the pairs that did open. The utilization
        // needs both counters of a pair, so a half-open pair is dropped.
        if ((active_fd < 0) || (total_fd < 0))
        {
            if (active_fd >= 0) close(active_fd);
            if (total_fd >= 0) close(total_fd);
            continue;
        }

        xe_active_fds[engine_count] = active_fd;
        xe_total_fds[engine_count] = total_fd;
        ++engine_count;
    }

    free(engines);

    // Without a single open engine pair there is no utilization to report.
    if (engine_count == 0) return false;

    xe_engine_count = engine_count;

    // Record the baseline so the first delta is measured from this point.
    for (int32_t j = 0; j < xe_engine_count; ++j)
    {
        uint64_t active_ticks = 0;
        uint64_t total_ticks = 0;
        ssize_t bytes_read = 0;

        bytes_read = read(xe_active_fds[j], &active_ticks, sizeof(active_ticks));
        xe_active_prev_ticks[j] = (bytes_read == (ssize_t)sizeof(active_ticks)) ? active_ticks : 0;

        bytes_read = read(xe_total_fds[j], &total_ticks, sizeof(total_ticks));
        xe_total_prev_ticks[j] = (bytes_read == (ssize_t)sizeof(total_ticks)) ? total_ticks : 0;
    }

    clock_gettime(CLOCK_MONOTONIC, &now);
    xe_util_prev_wall_ns = ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;

    return true;
}

// Computes the current utilization from the active/total tick deltas and
// stores it in stats. Active ticks count an engine's busy time and total
// ticks the elapsed wall time in the same tick unit, so the busiest engine's
// delta ratio is the utilization percentage. The previous readings are
// refreshed for the next call.
static void xe_pmu_compute_utilization(GpuStats* stats)
{
    struct timespec now = { 0 };
    uint64_t wall_ns = 0;
    uint64_t util_wall_delta_ns = 0;
    uint32_t busiest_percent = 0;
    int32_t i = 0;

    clock_gettime(CLOCK_MONOTONIC, &now);
    wall_ns = ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;
    util_wall_delta_ns = wall_ns - xe_util_prev_wall_ns;

    // Without elapsed time there is no delta to compute.
    if (util_wall_delta_ns == 0) return;

    for (i = 0; i < xe_engine_count; ++i)
    {
        uint64_t active_ticks = 0;
        uint64_t total_ticks = 0;
        uint64_t active_delta = 0;
        uint64_t total_delta = 0;
        uint64_t percent = 0;
        ssize_t bytes_read = 0;

        bytes_read = read(xe_active_fds[i], &active_ticks, sizeof(active_ticks));

        // A failed read leaves this engine's baseline untouched; skip it.
        if (bytes_read != (ssize_t)sizeof(active_ticks)) continue;

        bytes_read = read(xe_total_fds[i], &total_ticks, sizeof(total_ticks));

        if (bytes_read != (ssize_t)sizeof(total_ticks)) continue;

        active_delta = active_ticks - xe_active_prev_ticks[i];
        total_delta = total_ticks - xe_total_prev_ticks[i];
        xe_active_prev_ticks[i] = active_ticks;
        xe_total_prev_ticks[i] = total_ticks;

        // The total counter advances with wall time; a zero delta means two
        // calls landed in the same tick, leaving nothing to report.
        if (total_delta == 0) continue;

        // Busy time cannot exceed elapsed time; clamp against counter
        // resets and timing jitter before the multiply.
        if (active_delta > total_delta) active_delta = total_delta;

        percent = (active_delta * 100) / total_delta;

        if (percent > busiest_percent) busiest_percent = (uint32_t)percent;
    }

    xe_util_prev_wall_ns = wall_ns;

    stats->has_utilization = true;
    stats->utilization_percent = busiest_percent;
}

// Reads the GPU utilization from the xe PMU into stats, driving the
// collector's state machine. The first call discovers the PMU and records a
// baseline, leaving the utilization N/A for that call; every later call
// reports the delta over the elapsed time. When the PMU is absent or cannot
// be opened, the utilization stays N/A.
static void xe_pmu_read_utilization(const char* device_path, const char* card_node_path, GpuStats* stats)
{
    if (xe_pmu_state == INTEL_PMU_UNAVAILABLE) return;

    if (xe_pmu_state == INTEL_PMU_UNINITIALIZED)
    {
        if (xe_pmu_setup(device_path, card_node_path) == false)
        {
            xe_pmu_state = INTEL_PMU_UNAVAILABLE;
            return;
        }

        xe_pmu_state = INTEL_PMU_READY;
        return; // Baseline recorded; utilization is N/A for this call.
    }

    // INTEL_PMU_READY: report the delta since the previous call.
    xe_pmu_compute_utilization(stats);
}

// The xe power state: the hwmon energy counters are cumulative, so the
// previous reading lives across calls and the power is the delta over the
// elapsed time. Client iGPUs expose no energy counter and stay without a
// baseline.
static bool xe_has_energy_baseline;
static uint64_t xe_prev_energy_microjoules;
static uint64_t xe_power_prev_wall_ns;

// Reads the GPU power from the xe hwmon energy counters into stats. The xe
// driver exposes no instantaneous power attribute; instead it exposes
// cumulative energy counters in microjoules: energy2_input for the package
// and, on Battlemage only, energy1_input for the card. The power is the
// energy delta over the elapsed wall-clock time. Client iGPUs expose no
// energy counter at all, so their power stays N/A.
static void xe_read_power(const char* hwmon_path, GpuStats* stats)
{
    char metric_path[256] = { 0 };
    struct timespec now = { 0 };
    uint64_t energy_microjoules = 0;
    uint64_t wall_ns = 0;
    uint64_t wall_delta_ns = 0;
    uint64_t energy_delta_microjoules = 0;
    bool has_energy = false;

    // The package counter exists wherever the driver exposes energy; the
    // card counter is a Battlemage-only fallback.
    snprintf(metric_path, sizeof(metric_path), "%s/energy2_input", hwmon_path);
    has_energy = read_sysfs_uint64(metric_path, &energy_microjoules);

    if (has_energy == false)
    {
        snprintf(metric_path, sizeof(metric_path), "%s/energy1_input", hwmon_path);
        has_energy = read_sysfs_uint64(metric_path, &energy_microjoules);
    }

    if (has_energy == false) return; // No energy counter on this platform.

    clock_gettime(CLOCK_MONOTONIC, &now);
    wall_ns = ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;

    if (xe_has_energy_baseline == false)
    {
        xe_prev_energy_microjoules = energy_microjoules;
        xe_power_prev_wall_ns = wall_ns;
        xe_has_energy_baseline = true;
        return; // First reading is the baseline; power is N/A this call.
    }

    // A driver reload resets the counter; re-baseline instead of reporting
    // a negative delta.
    if (energy_microjoules < xe_prev_energy_microjoules)
    {
        xe_prev_energy_microjoules = energy_microjoules;
        xe_power_prev_wall_ns = wall_ns;
        return;
    }

    wall_delta_ns = wall_ns - xe_power_prev_wall_ns;

    // Without elapsed time there is no delta to compute.
    if (wall_delta_ns == 0) return;

    energy_delta_microjoules = energy_microjoules - xe_prev_energy_microjoules;
    xe_prev_energy_microjoules = energy_microjoules;
    xe_power_prev_wall_ns = wall_ns;

    // Microjoules per nanosecond, scaled by one million, is milliwatts.
    stats->has_power = true;
    stats->power_milliwatts = (uint32_t)((energy_delta_microjoules * 1000000ULL) / wall_delta_ns);
}

// Reads the statistics of an Intel GPU driven by i915. Integrated GPUs share
// system memory and expose no VRAM nodes, so their VRAM stays N/A.
static void read_i915_gpu_stats(const char* device_path, GpuStats* stats)
{
    char hwmon_path[128] = { 0 };
    char metric_path[192] = { 0 };
    uint64_t memory_used_bytes = 0;
    uint64_t memory_total_bytes = 0;
    uint64_t temperature_millidegrees = 0;
    uint64_t power_microwatts = 0;
    bool has_memory_used = false;
    bool has_memory_total = false;
    bool has_power = false;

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
    i915_pmu_read_utilization(device_path, stats);
}

// Reads the statistics of an Intel GPU driven by xe. The xe driver exposes
// no VRAM sysfs nodes, so VRAM stays N/A. The package temperature and the
// energy-derived power exist only on the platforms that map the underlying
// registers (Battlemage and DG2 so far); client iGPUs leave them N/A.
static void read_xe_gpu_stats(const char* device_path, const char* card_node_path, GpuStats* stats)
{
    char hwmon_path[128] = { 0 };
    char metric_path[192] = { 0 };
    uint64_t temperature_millidegrees = 0;

    if (find_hwmon_path(device_path, hwmon_path, sizeof(hwmon_path)) != false)
    {
        // The package temperature is the second hwmon channel; the card
        // channel exposes no input. Only Battlemage and DG2 map a
        // temperature register, so client iGPUs have no file to read.
        snprintf(metric_path, sizeof(metric_path), "%s/temp2_input", hwmon_path);

        if (read_sysfs_uint64(metric_path, &temperature_millidegrees) != false)
        {
            stats->has_temperature = true;
            stats->temperature_celsius = (int32_t)(temperature_millidegrees / 1000);
        }

        xe_read_power(hwmon_path, stats);
    }

    // The utilization comes from the xe PMU, which keeps its fds and the
    // baseline across calls; see the collector above.
    xe_pmu_read_utilization(device_path, card_node_path, stats);
}

// Reads the statistics of the first supported Intel GPU, whether it is
// driven by i915 or by xe, and returns false when no supported Intel GPU is
// present. Individual metrics the driver does not expose stay unset and are
// shown as N/A.
bool read_intel_gpu_stats(GpuStats* stats)
{
    char device_path[64] = { 0 };
    char card_node_path[32] = { 0 };
    uint32_t card_index = 0;
    const char* driver_name = NULL;

    *stats = (GpuStats){ 0 };

    if (find_intel_gpu(&card_index, &driver_name) == false) return false;

    snprintf(device_path, sizeof(device_path), "/sys/class/drm/card%" PRIu32 "/device", card_index);
    snprintf(card_node_path, sizeof(card_node_path), "/dev/dri/card%" PRIu32, card_index);

    if (strcmp(driver_name, INTEL_DRIVER_XE) == 0)
        read_xe_gpu_stats(device_path, card_node_path, stats);
    else
        read_i915_gpu_stats(device_path, stats);

    return true;
}

#endif
