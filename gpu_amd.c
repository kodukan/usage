// -----------------------------------------------------------------------------
//
// gpu_amd - AMD GPU statistics. On Linux the kernel driver's sysfs interface
// serves them; on Windows the AMD Display Library (ADL) serves the sensors
// and the DirectX graphics kernel (D3DKMT) plus the Performance Data Helper
// (PDH) serve the VRAM figures. All libraries load dynamically at runtime,
// so the tool builds and runs without their SDKs. When no AMD driver or GPU
// is present the GPU fields stay N/A.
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

// D3DKMT and PDH declarations for the VRAM path, transcribed into deps/ the
// same way, plus wchar.h for the PDH instance-name matching.
#include <d3dkmt.h>
#include <pdh.h>
#include <wchar.h>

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
// AMD GPU statistics on Windows. The sensors come from the AMD Display
// Library (ADL): atiadlxx.dll ships with every AMD display driver and is
// loaded dynamically at runtime, so the tool builds and runs without the ADL
// SDK. When no AMD driver is installed the load fails and the GPU fields
// stay N/A. The sensor data comes from the PMLog table
// (ADL2_New_QueryPMLogData_Get), which carries no memory-usage sensor, so
// the VRAM figures come from D3DKMT and PDH instead; see the VRAM section
// below.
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

// Loads a DLL from the system directory. The load is pinned there so that a
// same-named DLL in the working directory or on the PATH cannot be
// substituted; every library this file loads ships with a driver into the
// system directory.
static void* load_system_library(const char* file_name)
{
    char path[MAX_PATH] = { 0 };
    UINT directory_length = GetSystemDirectoryA(path, sizeof(path));

    if ((directory_length == 0) || (directory_length >= (UINT)(sizeof(path) - 1))) return NULL;

    snprintf(path + directory_length, sizeof(path) - directory_length, "\\%s", file_name);

    return (void*)LoadLibraryExA(path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static void* get_symbol(void* library, const char* symbol_name)
{
    return (void*)GetProcAddress((HMODULE)library, symbol_name);
}

// Resolves one ADL entry point into the API table and bails out when the
// symbol is missing; a single missing symbol disables the whole GPU section.
#define ADL_RESOLVE(field, function_type, symbol_name)                                                                         \
    do                                                                                                                         \
    {                                                                                                                          \
        adl_api.field = (function_type)get_symbol(adl_api.library, (symbol_name));                                             \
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

    adl_api.library = load_system_library("atiadlxx.dll");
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
// PMLog carries no memory-usage sensor; read_amd_vram_stats fills the VRAM
// fields separately.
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

// -----------------------------------------------------------------------------
// VRAM on Windows through the DirectX graphics kernel (D3DKMT) and the
// Performance Data Helper (PDH). gdi32.dll and pdh.dll are system DLLs
// resolved at runtime, so the tool builds without the Windows SDK. The
// dedicated video memory total comes from D3DKMT, the current usage from the
// PDH counter, matched to the adapter by its LUID. When no AMD adapter is
// present, or the counter cannot be resolved, the VRAM fields stay N/A.
// -----------------------------------------------------------------------------

// PCI vendor ID of AMD GPUs, as reported by the D3DKMT device id query.
#define AMD_PCI_VENDOR_ID 0x1002u

// Function pointer types for the D3DKMT entry points resolved from gdi32.dll.
typedef int32_t (*PfnD3DKMTEnumAdapters2)(D3DKMT_ENUMADAPTERS2*);
typedef int32_t (*PfnD3DKMTQueryAdapterInfo)(D3DKMT_QUERYADAPTERINFO*);
typedef int32_t (*PfnD3DKMTCloseAdapter)(D3DKMT_CLOSEADAPTER*);

// The loaded D3DKMT library with its resolved entry points. The library
// handle is deliberately never released, like the ADL one.
typedef struct D3DKmtApi {
    void* library;
    bool initialized;
    PfnD3DKMTEnumAdapters2 enum_adapters;
    PfnD3DKMTQueryAdapterInfo query_adapter_info;
    PfnD3DKMTCloseAdapter close_adapter;
} D3DKmtApi;

static D3DKmtApi d3dkmt_api = { 0 };

// Loads the D3DKMT entry points from gdi32.dll. Returns false when the
// library or a single entry point is missing; the VRAM fields then stay N/A.
static bool init_d3dkmt(void)
{
    d3dkmt_api.library = load_system_library("gdi32.dll");
    if (d3dkmt_api.library == NULL) return false;

    d3dkmt_api.enum_adapters = (PfnD3DKMTEnumAdapters2)get_symbol(d3dkmt_api.library, "D3DKMTEnumAdapters2");
    d3dkmt_api.query_adapter_info = (PfnD3DKMTQueryAdapterInfo)get_symbol(d3dkmt_api.library, "D3DKMTQueryAdapterInfo");
    d3dkmt_api.close_adapter = (PfnD3DKMTCloseAdapter)get_symbol(d3dkmt_api.library, "D3DKMTCloseAdapter");

    if ((d3dkmt_api.enum_adapters == NULL) || (d3dkmt_api.query_adapter_info == NULL) || (d3dkmt_api.close_adapter == NULL))
        return false;

    d3dkmt_api.initialized = true;
    return true;
}

// The most adapters the enumeration is trusted with. The first enumeration
// pass has been observed overcounting; the fill pass reports the real
// number, so the count is only ever clamped, never trusted blindly.
#define D3DKMT_MAX_ADAPTERS 64

// The AMD adapter found through D3DKMT. The LUID matches the PDH counter
// instances; the total is the dedicated video memory segment size, zero on
// adapters that carve video memory out of system memory (APUs).
typedef struct AmdVramAdapter {
    bool found;
    D3DKMT_LUID luid;
    bool has_total;
    uint64_t total_bytes;
} AmdVramAdapter;

static AmdVramAdapter amd_vram_adapter = { 0 };

// Runs one D3DKMTQueryAdapterInfo request and returns its NTSTATUS; zero is
// success.
static int32_t query_d3dkmt_adapter(uint32_t h_adapter, int32_t query_type, void* data, uint32_t data_size)
{
    D3DKMT_QUERYADAPTERINFO query = { 0 };

    query.hAdapter = h_adapter;
    query.queryType = query_type;
    query.pPrivateDriverData = data;
    query.cbPrivateDriverData = data_size;

    return d3dkmt_api.query_adapter_info(&query);
}

// Closes one adapter handle returned by the enumeration.
static void close_d3dkmt_adapter(uint32_t h_adapter)
{
    D3DKMT_CLOSEADAPTER close_request = { h_adapter };

    (void)d3dkmt_api.close_adapter(&close_request);
}

// Finds the first AMD adapter through D3DKMT and records its LUID and
// dedicated video memory segment size into amd_vram_adapter. Returns false
// when no AMD adapter is present. The device id query fails on some virtual
// adapters, which are skipped; the vendor check also rules out the Microsoft
// Basic Render Driver, which enumerates with a zero dedicated segment.
static bool find_amd_d3dkmt_adapter(void)
{
    D3DKMT_ENUMADAPTERS2 enumeration = { 0 };
    D3DKMT_ADAPTERINFO* adapters = NULL;
    uint32_t capacity = 0;
    uint32_t count = 0;
    uint32_t cursor = 0;

    // First pass: ask for the adapter count.
    if (d3dkmt_api.enum_adapters(&enumeration) != 0) return false;

    capacity = enumeration.NumAdapters;
    if (capacity == 0) return false;
    if (capacity > D3DKMT_MAX_ADAPTERS) capacity = D3DKMT_MAX_ADAPTERS;

    adapters = (D3DKMT_ADAPTERINFO*)calloc(capacity, sizeof(*adapters));
    if (adapters == NULL) return false;

    // Second pass: fill the array. The fill pass reports how many adapters
    // it actually wrote; that count wins over the first pass'.
    enumeration.NumAdapters = capacity;
    enumeration.PAdapters = adapters;

    if (d3dkmt_api.enum_adapters(&enumeration) != 0)
    {
        free(adapters);
        return false;
    }

    count = enumeration.NumAdapters;
    if (count > capacity) count = capacity;

    for (cursor = 0; cursor < count; ++cursor)
    {
        D3DKMT_ADAPTERINFO* entry = &adapters[cursor];
        D3DKMT_QUERY_DEVICE_IDS device_ids = { 0 };
        D3DKMT_SEGMENTSIZEINFO segment = { 0 };

        // The enumeration can leave empty slots; skip them.
        if (entry->HAdapter == 0) continue;

        if (query_d3dkmt_adapter(entry->HAdapter, KMTQAITYPE_PHYSICALADAPTERDEVICEIDS, &device_ids, sizeof(device_ids)) != 0)
        {
            close_d3dkmt_adapter(entry->HAdapter);
            continue;
        }

        if (device_ids.DeviceIds.VendorID != AMD_PCI_VENDOR_ID)
        {
            close_d3dkmt_adapter(entry->HAdapter);
            continue;
        }

        // AMD adapter found: remember its LUID for the PDH match and read
        // the dedicated video memory segment size.
        amd_vram_adapter.luid = entry->AdapterLUID;

        if (query_d3dkmt_adapter(entry->HAdapter, KMTQAITYPE_GETSEGMENTSIZE, &segment, sizeof(segment)) == 0)
        {
            // A zero dedicated segment means the adapter takes its video
            // memory from system memory; the total then stays N/A.
            if (segment.DedicatedVideoMemorySize != 0)
            {
                amd_vram_adapter.has_total = true;
                amd_vram_adapter.total_bytes = segment.DedicatedVideoMemorySize;
            }
        }

        amd_vram_adapter.found = true;
        close_d3dkmt_adapter(entry->HAdapter);
        break;
    }

    free(adapters);

    return amd_vram_adapter.found;
}

// Function pointer types for the PDH entry points resolved from pdh.dll.
typedef uint32_t (*PfnPdhOpenQueryW)(const wchar_t*, uintptr_t, PDH_HQUERY*);
typedef uint32_t (*PfnPdhAddEnglishCounterW)(PDH_HQUERY, const wchar_t*, uintptr_t, PDH_HCOUNTER*);
typedef uint32_t (*PfnPdhCollectQueryData)(PDH_HQUERY);
typedef uint32_t (*PfnPdhGetFormattedCounterArrayW)(PDH_HCOUNTER, uint32_t, uint32_t*, uint32_t*, PdhFmtCounterValueItemW*);

// The loaded PDH library with its resolved entry points, the open query, and
// the added counter. The query is deliberately never closed, like the ADL
// context: the process is about to exit anyway.
typedef struct PdhApi {
    void* library;
    bool initialized;
    PDH_HQUERY query;
    PDH_HCOUNTER counter;
    PfnPdhOpenQueryW open_query;
    PfnPdhAddEnglishCounterW add_english_counter;
    PfnPdhCollectQueryData collect_query_data;
    PfnPdhGetFormattedCounterArrayW get_formatted_counter_array;
} PdhApi;

static PdhApi pdh_api = { 0 };

// The counter path of the per-adapter dedicated video memory usage. The
// wildcard expands to one instance per adapter, named
// luid_0x<HighPart>_0x<LowPart>_phys_<n>. The English path keeps the lookup
// working on localized Windows systems; a system that cannot resolve it
// leaves the VRAM usage N/A.
#define PDH_DEDICATED_USAGE_PATH L"\\GPU Adapter Memory(*)\\Dedicated Usage"

// Loads the PDH library, resolves the entry points, opens the query, adds
// the wildcard counter, and primes it with one collection. Returns false
// when anything is missing; the VRAM usage then stays N/A.
static bool init_pdh(void)
{
    uint32_t status = 0;

    pdh_api.library = load_system_library("pdh.dll");
    if (pdh_api.library == NULL) return false;

    pdh_api.open_query = (PfnPdhOpenQueryW)get_symbol(pdh_api.library, "PdhOpenQueryW");
    pdh_api.add_english_counter = (PfnPdhAddEnglishCounterW)get_symbol(pdh_api.library, "PdhAddEnglishCounterW");
    pdh_api.collect_query_data = (PfnPdhCollectQueryData)get_symbol(pdh_api.library, "PdhCollectQueryData");
    pdh_api.get_formatted_counter_array =
        (PfnPdhGetFormattedCounterArrayW)get_symbol(pdh_api.library, "PdhGetFormattedCounterArrayW");

    if ((pdh_api.open_query == NULL) || (pdh_api.add_english_counter == NULL) || (pdh_api.collect_query_data == NULL) ||
        (pdh_api.get_formatted_counter_array == NULL))
        return false;

    status = pdh_api.open_query(NULL, 0, &pdh_api.query);
    if ((status != PDH_ERROR_SUCCESS) || (pdh_api.query == NULL)) return false;

    status = pdh_api.add_english_counter(pdh_api.query, PDH_DEDICATED_USAGE_PATH, 0, &pdh_api.counter);
    if ((status != PDH_ERROR_SUCCESS) || (pdh_api.counter == NULL)) return false;

    // Some counters need to be collected twice before they report a value;
    // the read path collects again before every array read.
    (void)pdh_api.collect_query_data(pdh_api.query);

    pdh_api.initialized = true;
    return true;
}

// Parses one 0x-prefixed hexadecimal field of a PDH instance name and
// advances the cursor past it.
static bool parse_hex_field(const wchar_t** cursor, uint32_t* value)
{
    const wchar_t* text = *cursor;
    uint32_t accumulated = 0;
    uint32_t digit_count = 0;

    if ((text[0] != L'0') || (text[1] != L'x')) return false;
    text += 2;

    while (true)
    {
        const wchar_t character = text[0];
        uint32_t digit = 0;

        if ((character >= L'0') && (character <= L'9'))
        {
            digit = (uint32_t)(character - L'0');
        }
        else if ((character >= L'A') && (character <= L'F'))
        {
            digit = (uint32_t)(character - L'A') + 10u;
        }
        else if ((character >= L'a') && (character <= L'f'))
        {
            digit = (uint32_t)(character - L'a') + 10u;
        }
        else
        {
            break;
        }

        accumulated = (accumulated * 16u) + digit;
        ++digit_count;
        ++text;
    }

    if (digit_count == 0) return false;

    *value = accumulated;
    *cursor = text;
    return true;
}

// Matches a PDH GPU counter instance name against an adapter LUID. The
// instance names quote the LUID as luid_0x<HighPart>_0x<LowPart>_phys_<n>,
// high part first; both fields are fixed width, so comparing the parsed
// values numerically is collision free.
static bool pdh_instance_matches_luid(const wchar_t* instance_name, const D3DKMT_LUID* luid)
{
    const wchar_t* luid_token = wcsstr(instance_name, L"luid_");
    const wchar_t* cursor = NULL;
    uint32_t high_part = 0;
    uint32_t low_part = 0;

    if (luid_token == NULL) return false;

    cursor = luid_token + 5; // step over "luid_"

    if (parse_hex_field(&cursor, &high_part) == false) return false;
    if (cursor[0] != L'_') return false;
    ++cursor;
    if (parse_hex_field(&cursor, &low_part) == false) return false;

    return ((high_part == (uint32_t)luid->HighPart) && (low_part == luid->LowPart));
}

// Reads the dedicated video memory currently used by the adapter with the
// given LUID from the PDH counter. Returns false when the instance array
// cannot be read or no instance matches.
static bool read_pdh_dedicated_usage(const D3DKMT_LUID* luid, uint64_t* used_bytes)
{
    uint32_t buffer_size = 0;
    uint32_t item_count = 0;
    uint32_t status = 0;
    PdhFmtCounterValueItemW* items = NULL;
    bool found = false;

    // Collect before reading so that every printed line sees a fresh sample.
    (void)pdh_api.collect_query_data(pdh_api.query);

    // First pass: let PDH size the instance array.
    status = pdh_api.get_formatted_counter_array(pdh_api.counter, PDH_FMT_DOUBLE, &buffer_size, &item_count, NULL);

    if ((status != PDH_MORE_DATA) || (buffer_size == 0)) return false;

    // Second pass into the sized buffer, with slack for instances that
    // appear between the two passes.
    buffer_size += (uint32_t)(sizeof(PdhFmtCounterValueItemW) * 8);

    items = (PdhFmtCounterValueItemW*)malloc(buffer_size);
    if (items == NULL) return false;

    item_count = 0;
    status = pdh_api.get_formatted_counter_array(pdh_api.counter, PDH_FMT_DOUBLE, &buffer_size, &item_count, items);

    if (status == PDH_ERROR_SUCCESS)
    {
        uint32_t cursor = 0;

        for (cursor = 0; cursor < item_count; ++cursor)
        {
            const PdhFmtCounterValueItemW* item = &items[cursor];
            double used = 0.0;

            if ((item->FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) || (item->szName == NULL)) continue;
            if (pdh_instance_matches_luid(item->szName, luid) == false) continue;

            used = item->FmtValue.doubleValue;

            // A negative or NaN reading is a counter glitch; drop it rather
            // than cast it to an unsigned byte count.
            if (used >= 0.0)
            {
                *used_bytes = (uint64_t)used;
                found = true;
            }

            break;
        }
    }

    free(items);

    return found;
}

// Fills the VRAM fields of stats: the dedicated video memory total from
// D3DKMT and the current usage from PDH, matched by the adapter LUID. The
// fields stay unset - and print as N/A - when either source is unavailable
// or the adapter has no dedicated video memory (APUs).
static void read_amd_vram_stats(GpuStats* stats)
{
    static bool init_attempted = false;
    uint64_t used_bytes = 0;

    if (init_attempted == false)
    {
        init_attempted = true;
        (void)init_d3dkmt();
        (void)init_pdh();
    }

    if ((d3dkmt_api.initialized == false) || (pdh_api.initialized == false)) return;

    // The adapter list is stable for the process lifetime; the scan runs once
    // and its result is remembered. A failed scan retries on the next call.
    if ((amd_vram_adapter.found == false) && (find_amd_d3dkmt_adapter() == false)) return;

    if (amd_vram_adapter.has_total == false) return;

    if (read_pdh_dedicated_usage(&amd_vram_adapter.luid, &used_bytes) == false) return;

    stats->has_memory = true;
    stats->memory_total_bytes = amd_vram_adapter.total_bytes;
    stats->memory_used_bytes = used_bytes;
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

    // The VRAM figures come from D3DKMT and PDH rather than ADL, which
    // carries no memory sensor; a failure there leaves the fields N/A.
    read_amd_vram_stats(stats);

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