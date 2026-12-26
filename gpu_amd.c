// -----------------------------------------------------------------------------
//
// gpu_amd - AMD GPU statistics. On Linux the kernel driver's sysfs interface
// serves them; on Windows the AMD Display Library (ADL) does, loaded
// dynamically at runtime so the tool builds and runs without the ADL SDK.
// When no AMD driver or GPU is present the GPU fields stay N/A.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#include "gpu.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// ADL declarations for the dynamically loaded AMD display library
// (transcribed into deps/). Same rule as nvml.h: the declared functions are
// never called directly.
#include <adl.h>

// LoadLibraryExA search-directory flag used by the loader. The Windows
// 8+ SDK headers define it; guard for older ones.
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#elif defined(__APPLE__)
// macOS has no AMD GPU data source yet, so no platform headers are needed.
#else
// POSIX feature test macro: strict -std=c99 hides the POSIX declarations
// (opendir and struct dirent) that glibc would otherwise expose by default.
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sysfs.h"

#ifdef _WIN32

// -----------------------------------------------------------------------------
// AMD GPU statistics on Windows through the AMD Display Library (ADL).
// atiadlxx.dll ships with every AMD display driver and is loaded dynamically
// at runtime, so the tool builds and runs without the ADL SDK. When no AMD
// driver is installed the load fails and the GPU fields stay N/A. The
// statistics come from the PMLog sensor table
// (ADL2_New_QueryPMLogData_Get), which carries no memory-usage sensor, so
// VRAM stays N/A on AMD Windows.
// -----------------------------------------------------------------------------

// Function pointer types for the ADL entry points resolved at runtime.
typedef int (*PfnAdlMainControlCreate)(ADL_MAIN_MALLOC_CALLBACK malloc_callback, int enum_connected_adapters,
                                       ADL_CONTEXT_HANDLE* context);
typedef int (*PfnAdlAdapterNumberOfAdaptersGet)(ADL_CONTEXT_HANDLE context, int* adapter_count);
typedef int (*PfnAdlOverdriveCaps)(ADL_CONTEXT_HANDLE context, int adapter_index, int* supported, int* enabled, int* version);
typedef int (*PfnAdlNewQueryPmLogDataGet)(ADL_CONTEXT_HANDLE context, int adapter_index, ADLPMLogDataOutput* output);

// The loaded ADL library with its resolved entry points and context.
typedef struct AdlApi {
    void* library;    // HMODULE of the loaded atiadlxx.dll
    bool initialized; // ADL2_Main_Control_Create succeeded
    ADL_CONTEXT_HANDLE context;
    PfnAdlMainControlCreate main_control_create;
    PfnAdlAdapterNumberOfAdaptersGet adapter_number_of_adapters_get;
    PfnAdlOverdriveCaps overdrive_caps;
    PfnAdlNewQueryPmLogDataGet new_query_pmlog_data_get;
} AdlApi;

static AdlApi adl_api = { 0 };

// The Overdrive generation a card must report to be tried first during
// adapter selection. Cards below it, and cards that report no Overdrive
// support at all (common on APUs and workstation SKUs), still serve the
// sensor table; they are only tried after the preferred ones.
#define ADL_MIN_OVERDRIVE_VERSION 7

// Plausible ranges for PMLog readings. Values outside them are treated as
// misindexed or wrongly scaled and dropped. The bands are deliberately
// generous, and the lower temperature bound is well below freezing because
// a cold-started machine genuinely reports a negative die temperature.
#define ADL_TEMPERATURE_MIN_C    (-40)
#define ADL_TEMPERATURE_MAX_C    150
#define ADL_POWER_MIN_W          0
#define ADL_POWER_MAX_W          1000
#define ADL_ACTIVITY_MIN_PERCENT 0
#define ADL_ACTIVITY_MAX_PERCENT 100

// Memory allocator handed to ADL2_Main_Control_Create. ADL allocates the
// context structure through it once; see init_adl for why it is never
// freed.
static void* adl_malloc_callback(int size)
{
    if (size <= 0) return NULL;

    return malloc((size_t)size);
}

// Loads the AMD display library. Current drivers install atiadlxx.dll into
// the system directory; the load is pinned there so that a same-named DLL
// in the working directory or on the PATH cannot be substituted.
static void* load_adl_library(void)
{
    char path[MAX_PATH] = { 0 };
    UINT directory_length = GetSystemDirectoryA(path, sizeof(path));

    if ((directory_length == 0) || (directory_length >= (UINT)(sizeof(path) - 1))) return NULL;

    snprintf(path + directory_length, sizeof(path) - directory_length, "\\atiadlxx.dll");

    return (void*)LoadLibraryExA(path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static void* get_adl_symbol(void* library, const char* symbol_name)
{
    return (void*)GetProcAddress((HMODULE)library, symbol_name);
}

// Resolves one ADL entry point into the API table and bails out when the
// symbol is missing; a single missing symbol disables the whole GPU section.
#define ADL_RESOLVE(field, function_type, symbol_name)                                                                         \
    do                                                                                                                         \
    {                                                                                                                          \
        adl_api.field = (function_type)get_adl_symbol(adl_api.library, (symbol_name));                                         \
        if (adl_api.field == NULL) return false;                                                                               \
    }                                                                                                                          \
    while (0)

// Loads the ADL library, resolves the needed entry points, and creates the
// ADL context once. Returns false when anything is missing; the tool then
// keeps running and the GPU fields stay N/A.
//
// The context and the library handle are deliberately never released:
// tearing them down races with the display driver unloading, and the
// process is about to exit anyway. ADL2_Main_Control_Destroy exists for
// clients with a longer lifetime; this tool has none.
static bool init_adl(void)
{
    int status = 0;

    adl_api.library = load_adl_library();
    if (adl_api.library == NULL) return false;

    ADL_RESOLVE(main_control_create, PfnAdlMainControlCreate, "ADL2_Main_Control_Create");
    ADL_RESOLVE(adapter_number_of_adapters_get, PfnAdlAdapterNumberOfAdaptersGet, "ADL2_Adapter_NumberOfAdapters_Get");
    ADL_RESOLVE(overdrive_caps, PfnAdlOverdriveCaps, "ADL2_Overdrive_Caps");
    ADL_RESOLVE(new_query_pmlog_data_get, PfnAdlNewQueryPmLogDataGet, "ADL2_New_QueryPMLogData_Get");

    // The 1 requests enumeration of connected adapters only.
    status = adl_api.main_control_create(adl_malloc_callback, 1, &adl_api.context);
    if ((status != ADL_OK) || (adl_api.context == NULL)) return false;

    adl_api.initialized = true;
    return true;
}

// A PMLog output buffer with trailing headroom. ADL2_New_QueryPMLogData_Get
// takes a bare pointer and sizes its write by its own notion of the table
// size, so an exact-fit buffer turns a driver that ships a larger table
// into memory corruption. The headroom gives an oversized write somewhere
// to land; the reported size is then validated against the layout declared
// in deps/adl.h.
typedef struct AdlPmLogDataBuffer {
    ADLPMLogDataOutput output;
    ADLSingleSensorData headroom[ADL_PMLOG_MAX_SENSORS * 3];
} AdlPmLogDataBuffer;

// Queries the PMLog sensor table of one adapter into a padded buffer.
// Returns false when the query fails or the driver reports a table size
// that does not match the declared layout; a reported size of zero is
// accepted because drivers in the field have been observed leaving it
// unset.
static bool read_adl_pmlog_table(int adapter_index, AdlPmLogDataBuffer* buffer)
{
    int status = 0;

    memset(buffer, 0, sizeof(*buffer));

    status = adl_api.new_query_pmlog_data_get(adl_api.context, adapter_index, &buffer->output);
    if (status != ADL_OK) return false;

    if ((buffer->output.size != 0) && (buffer->output.size != (int)sizeof(ADLPMLogDataOutput))) return false;

    return true;
}

// Reads one PMLog sensor entry. Returns false unless the card marks the
// sensor as supported and the value falls inside the given range; the
// range check is the guard against a misindexed or wrongly scaled reading.
static bool read_pmlog_sensor(const ADLPMLogDataOutput* table, int sensor_index, int min_value, int max_value, int* value)
{
    const ADLSingleSensorData* entry = NULL;

    if ((sensor_index < 0) || (sensor_index >= ADL_PMLOG_MAX_SENSORS)) return false;

    entry = &table->sensors[sensor_index];

    if (entry->supported == 0) return false;
    if ((entry->value < min_value) || (entry->value > max_value)) return false;

    *value = entry->value;
    return true;
}

// Finds the first adapter that answers the PMLog query and returns its
// index. ADL2_Overdrive_Caps is consulted but deliberately not a gate:
// APUs and workstation cards commonly report no Overdrive support while
// still serving the sensor table, so caps only decides which adapters to
// try first (the tuning-capable discrete cards on hybrid systems ahead of
// the rest). A successful PMLog read is the only real capability test.
static bool find_adl_adapter(int* adapter_index)
{
    int adapter_count = 0;
    int preferred_count = 0;
    int fallback_count = 0;
    int preferred[ADL_MAX_ADAPTERS] = { 0 };
    int fallback[ADL_MAX_ADAPTERS] = { 0 };
    int list_index = 0;
    int cursor = 0;

    if (adl_api.adapter_number_of_adapters_get(adl_api.context, &adapter_count) != ADL_OK) return false;
    if (adapter_count <= 0) return false;

    // Clamp the driver's count instead of trusting it; ADL_MAX_ADAPTERS is
    // the most the SDK ever enumerates.
    if (adapter_count > ADL_MAX_ADAPTERS) adapter_count = ADL_MAX_ADAPTERS;

    for (cursor = 0; cursor < adapter_count; ++cursor)
    {
        int supported = 0;
        int enabled = 0;
        int version = 0;
        int status = adl_api.overdrive_caps(adl_api.context, cursor, &supported, &enabled, &version);

        // enabled reports whether the user turned Overdrive tuning on;
        // reading sensors does not require it, so it is ignored.
        (void)enabled;

        if ((status == ADL_OK) && (supported != 0) && (version >= ADL_MIN_OVERDRIVE_VERSION))
        {
            preferred[preferred_count++] = cursor;
        }
        else
        {
            fallback[fallback_count++] = cursor;
        }
    }

    for (list_index = 0; list_index < 2; ++list_index)
    {
        const int* list = (list_index == 0) ? preferred : fallback;
        int count = (list_index == 0) ? preferred_count : fallback_count;
        int probe_index = 0;

        for (probe_index = 0; probe_index < count; ++probe_index)
        {
            AdlPmLogDataBuffer probe;

            if (read_adl_pmlog_table(list[probe_index], &probe) != false)
            {
                *adapter_index = list[probe_index];
                return true;
            }
        }
    }

    return false;
}

// Reduces a PMLog sensor table to the GPU statistics this tool displays.
// PMLog carries no memory-usage sensor, so has_memory stays false.
static void extract_adl_stats(const ADLPMLogDataOutput* table, GpuStats* stats)
{
    int value = 0;

    *stats = (GpuStats){ 0 };

    if (read_pmlog_sensor(table, PMLOG_INFO_ACTIVITY_GFX, ADL_ACTIVITY_MIN_PERCENT, ADL_ACTIVITY_MAX_PERCENT, &value) != false)
    {
        stats->has_utilization = true;
        stats->utilization_percent = (uint32_t)value;
    }

    // Edge first because nvidia-smi and the Linux amdgpu reader report it,
    // so the number stays comparable across platforms; the graphics-die
    // sensor stands in on RDNA-era parts that omit edge, and hotspot is
    // the last resort.
    if (read_pmlog_sensor(table, PMLOG_TEMPERATURE_EDGE, ADL_TEMPERATURE_MIN_C, ADL_TEMPERATURE_MAX_C, &value) != false)
    {
        stats->has_temperature = true;
        stats->temperature_celsius = value;
    }
    else if (read_pmlog_sensor(table, PMLOG_TEMPERATURE_GFX, ADL_TEMPERATURE_MIN_C, ADL_TEMPERATURE_MAX_C, &value) != false)
    {
        stats->has_temperature = true;
        stats->temperature_celsius = value;
    }
    else if (read_pmlog_sensor(table, PMLOG_TEMPERATURE_HOTSPOT, ADL_TEMPERATURE_MIN_C, ADL_TEMPERATURE_MAX_C, &value) != false)
    {
        stats->has_temperature = true;
        stats->temperature_celsius = value;
    }

    // Board power first: on RDNA3 and later it is the whole-card figure
    // while ASIC power still reports supported but measures a narrower
    // domain. GFX power covers the graphics block alone.
    if (read_pmlog_sensor(table, PMLOG_BOARD_POWER, ADL_POWER_MIN_W, ADL_POWER_MAX_W, &value) != false)
    {
        stats->has_power = true;
        stats->power_milliwatts = (uint32_t)value * 1000;
    }
    else if (read_pmlog_sensor(table, PMLOG_ASIC_POWER, ADL_POWER_MIN_W, ADL_POWER_MAX_W, &value) != false)
    {
        stats->has_power = true;
        stats->power_milliwatts = (uint32_t)value * 1000;
    }
    else if (read_pmlog_sensor(table, PMLOG_GFX_POWER, ADL_POWER_MIN_W, ADL_POWER_MAX_W, &value) != false)
    {
        stats->has_power = true;
        stats->power_milliwatts = (uint32_t)value * 1000;
    }
}

// Reads the statistics of the first AMD GPU. Returns false when the ADL
// library is unavailable or no adapter answers the PMLog query.
static bool read_amd_adl_gpu_stats(GpuStats* stats)
{
    static int adapter_index = -1;
    AdlPmLogDataBuffer buffer;

    *stats = (GpuStats){ 0 };

    if (adl_api.initialized == false) return false;

    if (adapter_index < 0)
    {
        int found = -1;

        if (find_adl_adapter(&found) == false) return false;

        adapter_index = found;
    }

    if (read_adl_pmlog_table(adapter_index, &buffer) == false)
    {
        // The remembered adapter stopped answering (driver update, TDR
        // reset); forget it so the next call scans again.
        adapter_index = -1;
        return false;
    }

    extract_adl_stats(&buffer.output, stats);

    return true;
}
#elif defined(__APPLE__)
// macOS has no AMD GPU data source yet.
#else

// -----------------------------------------------------------------------------
// AMD GPU statistics on Linux through the kernel driver's sysfs interface.
// -----------------------------------------------------------------------------

// PCI vendor ID of AMD GPUs, as stored in the device vendor file.
#define AMD_PCI_VENDOR_ID "0x1002"

// Finds the sysfs device directory of the first AMD GPU, preferring the
// lowest card index. Returns false when no AMD GPU is present.
static bool find_amd_device_path(char* device_path, size_t path_size)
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
        bool is_amd = false;
        char vendor_path[128] = { 0 };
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

        snprintf(vendor_path, sizeof(vendor_path), "/sys/class/drm/%s/device/vendor", entry->d_name);
        vendor_file = fopen(vendor_path, "r");

        // The entry may have vanished between readdir and fopen.
        if (vendor_file == NULL) continue;

        if (fgets(line, sizeof(line), vendor_file) != NULL)
        {
            line[strcspn(line, "\r\n")] = '\0';
            is_amd = (strcmp(line, AMD_PCI_VENDOR_ID) == 0);
        }
        fclose(vendor_file);

        if ((is_amd == false) || ((has_best != false) && (index >= best_index))) continue;

        best_index = index;
        has_best = true;
    }

    closedir(drm_directory);

    if (has_best == false) return false;

    snprintf(device_path, path_size, "/sys/class/drm/card%" PRIu32 "/device", best_index);
    return true;
}

// Reads the statistics of the first AMD GPU from the kernel driver's sysfs
// interface. Returns false when no AMD GPU is present; individual metrics
// the driver does not expose stay unset and are shown as N/A.
static bool read_amd_sysfs_gpu_stats(GpuStats* stats)
{
    char device_path[64] = { 0 };
    char hwmon_path[128] = { 0 };
    char metric_path[192] = { 0 };
    uint64_t utilization = 0;
    uint64_t memory_used_bytes = 0;
    uint64_t memory_total_bytes = 0;
    uint64_t temperature_millidegrees = 0;
    uint64_t power_microwatts = 0;
    bool has_memory_used = false;
    bool has_memory_total = false;
    bool has_power = false;

    *stats = (GpuStats){ 0 };

    if (find_amd_device_path(device_path, sizeof(device_path)) == false) return false;

    snprintf(metric_path, sizeof(metric_path), "%s/gpu_busy_percent", device_path);

    if (read_sysfs_uint64(metric_path, &utilization) != false)
    {
        stats->has_utilization = true;
        stats->utilization_percent = (uint32_t)utilization;
    }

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

// Reads the statistics of the first AMD GPU. The data source depends on the
// platform: the AMD Display Library on Windows, the kernel driver's sysfs
// interface on Linux. Returns false when no AMD GPU or no data source is
// present.
bool read_amd_gpu_stats(GpuStats* stats)
{
#ifdef _WIN32
    // ADL is initialized on first use and deliberately never released; see
    // init_adl. The flag keeps a failed load from being retried on every
    // print.
    static bool init_attempted = false;

    if (init_attempted == false)
    {
        init_attempted = true;
        (void)init_adl();
    }

    return read_amd_adl_gpu_stats(stats);
#elif defined(__APPLE__)
    (void)stats;
    return false;
#else
    return read_amd_sysfs_gpu_stats(stats);
#endif
}