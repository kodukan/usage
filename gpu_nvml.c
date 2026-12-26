// -----------------------------------------------------------------------------
//
// gpu_nvml - NVIDIA GPU statistics through NVML, the NVIDIA management
// library. The library is loaded dynamically at runtime (nvml.dll on Windows,
// libnvidia-ml.so on Linux), so the tool builds and runs without the NVIDIA
// SDK. When the library or an NVIDIA GPU is missing, init_nvml fails and the
// GPU fields stay N/A. macOS has no NVIDIA driver support, so the GPU fields
// are always N/A there.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#include "gpu.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <dlfcn.h>
#else
// POSIX feature test macro: strict -std=c99 hides the POSIX declarations
// (dlopen and friends) that glibc would otherwise expose by default.
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

// NVML declarations for the dynamically loaded NVIDIA management library
// (vendored in deps/). The declared functions are never called directly, so
// including the header creates no link-time dependency on the library.
#include <nvml.h>

// Function pointer types for the NVML entry points resolved at runtime.
typedef nvmlReturn_t (*PfnNvmlInit)(void);
typedef nvmlReturn_t (*PfnNvmlShutdown)(void);
typedef nvmlReturn_t (*PfnNvmlDeviceGetHandleByIndex)(unsigned int index, nvmlDevice_t* device);
typedef nvmlReturn_t (*PfnNvmlDeviceGetUtilizationRates)(nvmlDevice_t device, nvmlUtilization_t* utilization);
typedef nvmlReturn_t (*PfnNvmlDeviceGetMemoryInfo)(nvmlDevice_t device, nvmlMemory_v2_t* memory);
typedef nvmlReturn_t (*PfnNvmlDeviceGetPowerUsage)(nvmlDevice_t device, unsigned int* power);
typedef nvmlReturn_t (*PfnNvmlDeviceGetTemperature)(nvmlDevice_t device, nvmlTemperature_t* temperature);

// The loaded NVML library with its resolved entry points.
typedef struct NvmlApi {
    void* library;    // HMODULE on Windows, the dlopen handle elsewhere
    bool initialized; // nvmlInit_v2 succeeded
    PfnNvmlInit init;
    PfnNvmlShutdown shutdown;
    PfnNvmlDeviceGetHandleByIndex device_get_handle_by_index;
    PfnNvmlDeviceGetUtilizationRates device_get_utilization_rates;
    PfnNvmlDeviceGetMemoryInfo device_get_memory_info;
    PfnNvmlDeviceGetPowerUsage device_get_power_usage;
    PfnNvmlDeviceGetTemperature device_get_temperature;
} NvmlApi;

static NvmlApi nvml_api = { 0 };

#ifdef _WIN32
// Loads the NVML library. Current drivers install nvml.dll into System32,
// which is on the default DLL search path; older drivers keep it in the
// NVSMI directory under Program Files, outside the search path.
static void* load_nvml_library(void)
{
    void* library = (void*)LoadLibraryA("nvml.dll");

    if (library != NULL) return library;

    char path[MAX_PATH] = { 0 };
    DWORD directory_length = GetEnvironmentVariableA("ProgramW6432", path, sizeof(path));

    if ((directory_length > 0) && (directory_length < (DWORD)(sizeof(path) - 1)))
    {
        snprintf(path + directory_length, sizeof(path) - directory_length, "\\NVIDIA Corporation\\NVSMI\\nvml.dll");
        library = (void*)LoadLibraryA(path);
    }

    return library;
}

static void unload_nvml_library(void* library)
{
    FreeLibrary((HMODULE)library);
}

static void* get_nvml_symbol(void* library, const char* symbol_name)
{
    return (void*)GetProcAddress((HMODULE)library, symbol_name);
}
#else
// The versioned soname installed by the driver package first, then the
// unversioned development symlink.
static const char* const nvml_library_names[] = {
#if defined(__APPLE__)
    // macOS has no NVIDIA driver support, so no NVML library exists there
    // and the load always fails.
    "libnvml.dylib",
#else
    "libnvidia-ml.so.1",
    "libnvidia-ml.so",
#endif
};

static void* load_nvml_library(void)
{
    for (uint32_t index = 0; index < (sizeof(nvml_library_names) / sizeof(nvml_library_names[0])); ++index)
    {
        void* library = dlopen(nvml_library_names[index], RTLD_LAZY);

        if (library != NULL) return library;
    }

    return NULL;
}

static void unload_nvml_library(void* library)
{
    (void)dlclose(library);
}

static void* get_nvml_symbol(void* library, const char* symbol_name)
{
    return dlsym(library, symbol_name);
}
#endif

// Resolves one NVML entry point into the API table and bails out when the
// symbol is missing; a single missing symbol disables the whole GPU section.
#define NVML_RESOLVE(field, function_type, symbol_name)                                                                        \
    do                                                                                                                         \
    {                                                                                                                          \
        nvml_api.field = (function_type)get_nvml_symbol(nvml_api.library, (symbol_name));                                      \
        if (nvml_api.field == NULL) return false;                                                                              \
    }                                                                                                                          \
    while (0)

// Loads the NVML library, resolves the needed entry points, and initializes
// the library once. Returns false when anything is missing; the tool then
// keeps running and the GPU fields stay N/A.
bool init_nvml(void)
{
    nvml_api.library = load_nvml_library();
    if (nvml_api.library == NULL) return false;

    NVML_RESOLVE(init, PfnNvmlInit, "nvmlInit_v2");
    NVML_RESOLVE(shutdown, PfnNvmlShutdown, "nvmlShutdown");
    NVML_RESOLVE(device_get_handle_by_index, PfnNvmlDeviceGetHandleByIndex, "nvmlDeviceGetHandleByIndex_v2");
    NVML_RESOLVE(device_get_utilization_rates, PfnNvmlDeviceGetUtilizationRates, "nvmlDeviceGetUtilizationRates");
    NVML_RESOLVE(device_get_memory_info, PfnNvmlDeviceGetMemoryInfo, "nvmlDeviceGetMemoryInfo_v2");
    NVML_RESOLVE(device_get_power_usage, PfnNvmlDeviceGetPowerUsage, "nvmlDeviceGetPowerUsage");
    NVML_RESOLVE(device_get_temperature, PfnNvmlDeviceGetTemperature, "nvmlDeviceGetTemperatureV");

    // Without a successful initialization every query would fail.
    if (nvml_api.init() != NVML_SUCCESS) return false;

    nvml_api.initialized = true;
    return true;
}

// Shuts NVML down and unloads the library.
void release_nvml(void)
{
    if (nvml_api.initialized != false) nvml_api.shutdown();
    if (nvml_api.library != NULL) unload_nvml_library(nvml_api.library);
}

// Reads the statistics of the first NVIDIA GPU. Returns false when NVML is
// unavailable or no device is present.
bool read_nvml_gpu_stats(GpuStats* stats)
{
    static nvmlDevice_t device = NULL;
    static bool has_device = false;
    nvmlUtilization_t utilization = { 0 };
    nvmlMemory_v2_t memory = { 0 };
    nvmlTemperature_t temperature = { 0 };
    unsigned int power_milliwatts = 0;

    *stats = (GpuStats){ 0 };

    if (nvml_api.initialized == false) return false;

    if (has_device == false)
    {
        if (nvml_api.device_get_handle_by_index(0, &device) != NVML_SUCCESS) return false;

        has_device = true;
    }

    if (nvml_api.device_get_utilization_rates(device, &utilization) == NVML_SUCCESS)
    {
        stats->has_utilization = true;
        stats->utilization_percent = utilization.gpu;
    }

    memory.version = nvmlMemory_v2;
    if (nvml_api.device_get_memory_info(device, &memory) == NVML_SUCCESS)
    {
        stats->has_memory = true;
        stats->memory_used_bytes = memory.used;
        stats->memory_total_bytes = memory.total;
    }

    if (nvml_api.device_get_power_usage(device, &power_milliwatts) == NVML_SUCCESS)
    {
        stats->has_power = true;
        stats->power_milliwatts = power_milliwatts;
    }

    temperature.version = nvmlTemperature_v1;
    temperature.sensorType = NVML_TEMPERATURE_GPU;
    if (nvml_api.device_get_temperature(device, &temperature) == NVML_SUCCESS)
    {
        stats->has_temperature = true;
        stats->temperature_celsius = temperature.temperature;
    }

    return true;
}