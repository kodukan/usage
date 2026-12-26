// -----------------------------------------------------------------------------
//
// usage - 0.1.0
// Copyright (C) 2026
//
// A tiny, single-file CLI tool that prints GPU and system statistics in an
// endless loop, similar to nvidia-smi.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <dlfcn.h>
#include <libproc.h>
#include <mach/host_info.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#else
// POSIX feature test macro: strict -std=c99 hides the POSIX declarations
// (nanosleep and struct timespec, the sigaction API) that glibc would
// otherwise expose by default.
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <time.h>
#endif

// NVML declarations for the dynamically loaded NVIDIA management library
// (vendored in deps/). The declared functions are never called directly, so
// including the header creates no link-time dependency on the library.
#include <nvml.h>

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UPDATE_INTERVAL_MS 2000

// Set to false by the console control handler (Windows) or the SIGINT handler
// (Linux/macOS) to stop the monitor loop.
static volatile uint8_t running = true;

#if !defined(_WIN32)
// Stops the monitor loop when Ctrl+C sends SIGINT on Linux/macOS.
static void interrupt_signal_handler(int signal_number)
{
    (void)signal_number;
    running = false;
}
#endif

// System RAM statistics in bytes, plus the used percentage of total.
typedef struct SystemRamStats {
    uint64_t total_bytes;
    uint64_t used_bytes;
    uint64_t percent;
} SystemRamStats;

// The process currently using the most RAM, with its working set size.
typedef struct TopProcess {
    char name[40];
    uint64_t working_set_bytes;
} TopProcess;

// Statistics of the first NVIDIA GPU. Each metric carries its own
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

static void print_help(void)
{
    printf("usage 0.1.0\n");
    printf("\n");
    printf("Prints GPU (NVIDIA, AMD, Intel) and system statistics in an endless\n");
    printf("loop, similar to nvidia-smi. Press Ctrl+C to stop.\n");
    printf("\n");
    printf("Output fields: GPU usage, power and temperature, VRAM, CPU usage,\n");
    printf("system RAM, and the process using the most RAM. When no supported\n");
    printf("GPU is found, the GPU fields show N/A.\n");
    printf("\n");
    printf("Platforms: Windows, Linux, macOS.\n");
    printf("\n");
    printf("Note: NVIDIA GPUs are supported through the NVML library,\n");
    printf("loaded dynamically at runtime. AMD and Intel support is not\n");
    printf("implemented yet.\n");
}

#ifdef _WIN32
static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type)
{
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT)
    {
        running = false;
        return TRUE;
    }
    return FALSE;
}
#endif

static void platform_sleep_ms(uint32_t milliseconds)
{
#ifdef _WIN32
    Sleep(milliseconds);
#else
    struct timespec request = { 0 };

    request.tv_sec = (time_t)(milliseconds / 1000);
    request.tv_nsec = (long)(milliseconds % 1000) * 1000000L;

    // A pending signal interrupts nanosleep, which wakes the loop early so
    // that Ctrl+C stays responsive.
    (void)nanosleep(&request, NULL);
#endif
}

// Computes the busy percentage from cumulative busy and total time samples.
// The first call only takes a baseline sample and returns false; each later
// call compares against the previous sample.
static bool percent_from_sample(uint64_t busy_time, uint64_t total_time, uint32_t* percent)
{
    static uint64_t previous_busy_time = 0;
    static uint64_t previous_total_time = 0;
    static bool has_sample = false;

    if (has_sample == false)
    {
        previous_busy_time = busy_time;
        previous_total_time = total_time;
        has_sample = true;
        return false;
    }

    uint64_t busy_delta = busy_time - previous_busy_time;
    uint64_t total_delta = total_time - previous_total_time;
    previous_busy_time = busy_time;
    previous_total_time = total_time;

    if (total_delta == 0) return false;

    *percent = (uint32_t)(busy_delta * 100 / total_delta);
    return true;
}

// Copies source into destination, truncating to destination_size - 1 characters
// and ending with an ellipsis when the source does not fit.
static void copy_truncated_string(char* destination, uint32_t destination_size, const char* source)
{
    uint32_t length = 0;

    while ((source[length] != '\0') && (length < (destination_size - 1)))
    {
        destination[length] = source[length];
        ++length;
    }
    destination[length] = '\0';

    if (source[length] != '\0')
    {
        destination[length - 3] = '.';
        destination[length - 2] = '.';
        destination[length - 1] = '.';
    }
}

#ifdef _WIN32
static uint64_t filetime_to_uint64(FILETIME time)
{
    return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
}

// Reads total processor utilization in percent.
static bool read_cpu_percent(uint32_t* percent)
{
    FILETIME idle_time = { 0 };
    FILETIME kernel_time = { 0 };
    FILETIME user_time = { 0 };

    if (GetSystemTimes(&idle_time, &kernel_time, &user_time) == FALSE) return false;

    uint64_t idle = filetime_to_uint64(idle_time);
    uint64_t kernel = filetime_to_uint64(kernel_time);
    uint64_t user = filetime_to_uint64(user_time);

    // GetSystemTimes reports the kernel time including the idle time, so the
    // busy time is the user time plus the kernel time without idle, and the
    // total time is the kernel time plus the user time.
    uint64_t kernel_without_idle = (kernel > idle) ? (kernel - idle) : 0;
    uint64_t busy_time = user + kernel_without_idle;
    uint64_t total_time = kernel + user;

    return percent_from_sample(busy_time, total_time, percent);
}

static bool read_system_ram_stats(SystemRamStats* stats)
{
    MEMORYSTATUSEX memory_status = { 0 };

    memory_status.dwLength = sizeof(memory_status);
    if (GlobalMemoryStatusEx(&memory_status) == FALSE) return false;

    stats->total_bytes = memory_status.ullTotalPhys;
    stats->used_bytes = memory_status.ullTotalPhys - memory_status.ullAvailPhys;
    stats->percent = (stats->total_bytes == 0) ? 0 : stats->used_bytes * 100 / stats->total_bytes;

    return true;
}

static bool read_top_process(TopProcess* top)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32 entry = { 0 };

    top->name[0] = '\0';
    top->working_set_bytes = 0;

    if (snapshot == INVALID_HANDLE_VALUE) return false;

    entry.dwSize = sizeof(entry);
    if (Process32First(snapshot, &entry) == FALSE)
    {
        CloseHandle(snapshot);
        return false;
    }

    for (;;)
    {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);

        if (process != NULL)
        {
            PROCESS_MEMORY_COUNTERS counters = { 0 };

            if (GetProcessMemoryInfo(process, &counters, sizeof(counters)) != FALSE)
            {
                if (counters.WorkingSetSize > top->working_set_bytes)
                {
                    top->working_set_bytes = counters.WorkingSetSize;
                    copy_truncated_string(top->name, sizeof(top->name), entry.szExeFile);
                }
            }

            CloseHandle(process);
        }

        if (Process32Next(snapshot, &entry) == FALSE) break;
    }

    CloseHandle(snapshot);
    return true;
}
#elif defined(__APPLE__)

// Reads total processor utilization in percent from the Mach host CPU load
// info.
static bool read_cpu_percent(uint32_t* percent)
{
    host_cpu_load_info_data_t load_info = { 0 };
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;

    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&load_info, &count) != KERN_SUCCESS) return false;

    uint64_t busy_time =
        load_info.cpu_ticks[CPU_STATE_USER] + load_info.cpu_ticks[CPU_STATE_NICE] + load_info.cpu_ticks[CPU_STATE_SYSTEM];
    uint64_t total_time = busy_time + load_info.cpu_ticks[CPU_STATE_IDLE];

    return percent_from_sample(busy_time, total_time, percent);
}

static bool read_system_ram_stats(SystemRamStats* stats)
{
    uint64_t total_bytes = 0;
    size_t total_bytes_size = sizeof(total_bytes);
    vm_statistics64_data_t vm_stats = { 0 };
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    long page_size = 0;

    if (sysctlbyname("hw.memsize", &total_bytes, &total_bytes_size, NULL, 0) != 0) return false;

    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm_stats, &count) != KERN_SUCCESS) return false;

    page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return false;

    // Free and inactive pages are treated as available, so used memory is
    // everything else, including compressed memory.
    uint64_t available_bytes = ((uint64_t)vm_stats.free_count + (uint64_t)vm_stats.inactive_count) * (uint64_t)page_size;
    uint64_t used_bytes = (total_bytes > available_bytes) ? (total_bytes - available_bytes) : 0;

    stats->total_bytes = total_bytes;
    stats->used_bytes = used_bytes;
    stats->percent = (total_bytes == 0) ? 0 : used_bytes * 100 / total_bytes;

    return true;
}

static bool read_top_process(TopProcess* top)
{
    int pid_count = proc_listallpids(NULL, 0);
    int* process_ids = NULL;

    top->name[0] = '\0';
    top->working_set_bytes = 0;

    if (pid_count <= 0) return false;

    process_ids = malloc((size_t)pid_count * sizeof(*process_ids));
    if (process_ids == NULL) return false;

    pid_count = proc_listallpids(process_ids, pid_count * sizeof(*process_ids));
    if (pid_count <= 0)
    {
        free(process_ids);
        return false;
    }

    for (int index = 0; index < pid_count; ++index)
    {
        char name[64] = { 0 };
        struct proc_taskinfo task_info = { 0 };

        if (proc_name(process_ids[index], name, sizeof(name)) <= 0) continue;

        if (proc_pidinfo(process_ids[index], PROC_PIDTASKINFO, 0, &task_info, sizeof(task_info)) != (int)sizeof(task_info))
            continue;

        if (task_info.pti_resident_size > top->working_set_bytes)
        {
            top->working_set_bytes = task_info.pti_resident_size;
            copy_truncated_string(top->name, sizeof(top->name), name);
        }
    }

    free(process_ids);
    return true;
}

#else

// Scan format for the aggregate "cpu" line of /proc/stat: user, nice, kernel,
// idle, iowait, irq, softirq, and steal time.
#define CPU_STAT_SCAN_FORMAT "cpu %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64

// Reads total processor utilization in percent from /proc/stat.
static bool read_cpu_percent(uint32_t* percent)
{
    FILE* stat_file = fopen("/proc/stat", "r");
    char line[256] = { 0 };
    uint64_t user = 0;
    uint64_t nice = 0;
    uint64_t kernel = 0;
    uint64_t idle = 0;
    uint64_t iowait = 0;
    uint64_t irq = 0;
    uint64_t softirq = 0;
    uint64_t steal = 0;
    int fields = 0;

    if (stat_file == NULL) return false;

    if (fgets(line, sizeof(line), stat_file) == NULL)
    {
        fclose(stat_file);
        return false;
    }
    fclose(stat_file);

    fields = sscanf(line, CPU_STAT_SCAN_FORMAT, &user, &nice, &kernel, &idle, &iowait, &irq, &softirq, &steal);

    if (fields < 4) return false;

    uint64_t busy_time = user + nice + kernel + irq + softirq + steal;
    uint64_t total_time = busy_time + idle + iowait;

    return percent_from_sample(busy_time, total_time, percent);
}

static bool read_system_ram_stats(SystemRamStats* stats)
{
    FILE* meminfo_file = fopen("/proc/meminfo", "r");
    char line[128] = { 0 };
    uint64_t total_kb = 0;
    uint64_t available_kb = 0;
    uint64_t free_kb = 0;
    bool has_total = false;
    bool has_available = false;
    bool has_free = false;

    if (meminfo_file == NULL) return false;

    while (fgets(line, sizeof(line), meminfo_file) != NULL)
    {
        if (sscanf(line, "MemTotal: %" SCNu64 " kB", &total_kb) == 1)
            has_total = true;
        else if (sscanf(line, "MemAvailable: %" SCNu64 " kB", &available_kb) == 1)
            has_available = true;
        else if (sscanf(line, "MemFree: %" SCNu64 " kB", &free_kb) == 1)
            has_free = true;
    }
    fclose(meminfo_file);

    if (has_total == false) return false;

    // MemAvailable exists since Linux 3.14; fall back to MemFree on older
    // kernels.
    uint64_t available = total_kb;

    if (has_available != false)
        available = available_kb;
    else if (has_free != false)
        available = free_kb;

    stats->total_bytes = total_kb * 1024;
    stats->used_bytes = (total_kb > available) ? (total_kb - available) * 1024 : 0;
    stats->percent = (stats->total_bytes == 0) ? 0 : stats->used_bytes * 100 / stats->total_bytes;

    return true;
}

static bool read_top_process(TopProcess* top)
{
    DIR* proc_directory = opendir("/proc");
    struct dirent* entry = NULL;

    top->name[0] = '\0';
    top->working_set_bytes = 0;

    if (proc_directory == NULL) return false;

    while ((entry = readdir(proc_directory)) != NULL)
    {
        uint32_t index = 0;
        bool is_process_directory = true;
        bool has_rss = false;
        char status_path[64] = { 0 };
        char comm_path[64] = { 0 };
        char line[256] = { 0 };
        char name[64] = { 0 };
        uint64_t rss_kb = 0;
        FILE* status_file = NULL;
        FILE* comm_file = NULL;

        // Only fully numeric entries are process directories.
        while (entry->d_name[index] != '\0')
        {
            if ((entry->d_name[index] < '0') || (entry->d_name[index] > '9'))
            {
                is_process_directory = false;
                break;
            }
            ++index;
        }

        if (is_process_directory == false) continue;

        snprintf(status_path, sizeof(status_path), "/proc/%s/status", entry->d_name);
        status_file = fopen(status_path, "r");

        // The process may have exited between readdir and fopen.
        if (status_file == NULL) continue;

        while (fgets(line, sizeof(line), status_file) != NULL)
        {
            if (sscanf(line, "VmRSS: %" SCNu64, &rss_kb) == 1)
            {
                has_rss = true;
                break;
            }
        }
        fclose(status_file);

        if ((has_rss == false) || (rss_kb * 1024 <= top->working_set_bytes)) continue;

        snprintf(comm_path, sizeof(comm_path), "/proc/%s/comm", entry->d_name);
        comm_file = fopen(comm_path, "r");

        if (comm_file == NULL) continue;

        if (fgets(name, sizeof(name), comm_file) == NULL)
        {
            fclose(comm_file);
            continue;
        }
        fclose(comm_file);

        // Strip the trailing newline left by fgets.
        name[strcspn(name, "\r\n")] = '\0';

        top->working_set_bytes = rss_kb * 1024;
        copy_truncated_string(top->name, sizeof(top->name), name);
    }

    closedir(proc_directory);
    return true;
}
#endif

// -----------------------------------------------------------------------------
// NVIDIA GPU statistics through NVML, the NVIDIA management library. The
// library is loaded dynamically at runtime (nvml.dll on Windows,
// libnvidia-ml.so on Linux), so the tool builds and runs without the NVIDIA
// SDK. When the library or an NVIDIA GPU is missing, init_nvml fails and the
// GPU fields stay N/A. macOS has no NVIDIA driver support, so the GPU fields
// are always N/A there.
// -----------------------------------------------------------------------------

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
static bool init_nvml(void)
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
static void release_nvml(void)
{
    if (nvml_api.initialized != false) nvml_api.shutdown();
    if (nvml_api.library != NULL) unload_nvml_library(nvml_api.library);
}

// Reads the statistics of the first NVIDIA GPU. Returns false when NVML is
// unavailable or no device is present.
static bool read_gpu_stats(GpuStats* stats)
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

static void print_stats_line(void)
{
    uint32_t cpu_percent = 0;
    uint64_t process_percent = 0;
    SystemRamStats ram = { 0 };
    TopProcess top = { 0 };
    GpuStats gpu = { 0 };

    if (read_gpu_stats(&gpu) != false)
    {
        printf("GPU ");

        if (gpu.has_utilization != false)
        {
            printf("%" PRIu32 "%% ", gpu.utilization_percent);
        }
        else
        {
            printf("N/A ");
        }

        if (gpu.has_power != false)
        {
            printf("%" PRIu32 " W ", (gpu.power_milliwatts + 500) / 1000);
        }
        else
        {
            printf("N/A ");
        }

        if (gpu.has_temperature != false)
        {
            printf("%" PRIi32 " C | ", gpu.temperature_celsius);
        }
        else
        {
            printf("N/A | ");
        }

        if (gpu.has_memory != false)
        {
            uint64_t memory_percent = 0;

            if (gpu.memory_total_bytes != 0) memory_percent = gpu.memory_used_bytes * 100 / gpu.memory_total_bytes;
            printf("VRAM %" PRIu64 " MiB (%" PRIu64 "%%) | ", gpu.memory_used_bytes >> 20, memory_percent);
        }
        else
        {
            printf("VRAM N/A | ");
        }
    }
    else
    {
        printf("GPU N/A | VRAM N/A | ");
    }

    if (read_cpu_percent(&cpu_percent) != false)
    {
        printf("CPU %" PRIu32 "%% | ", cpu_percent);
    }
    else
    {
        printf("CPU N/A | ");
    }

    if (read_system_ram_stats(&ram) != false)
    {
        printf("RAM %" PRIu64 " MiB (%" PRIu64 "%%) | ", ram.used_bytes >> 20, ram.percent);
    }
    else
    {
        printf("RAM N/A | ");
    }

    if ((read_top_process(&top) != false) && (top.name[0] != '\0'))
    {
        if (ram.total_bytes != 0) process_percent = top.working_set_bytes * 100 / ram.total_bytes;
        printf("%s %" PRIu64 " MiB (%" PRIu64 "%%)", top.name, top.working_set_bytes >> 20, process_percent);
    }
    else
    {
        printf("N/A");
    }

    printf("\n");
    fflush(stdout);
}

int main(int argc, char** argv)
{
    (void)argv; // TODO: use argv when real command-line flags are designed.

    if (argc > 1)
    {
        print_help();
        return 0;
    }

#ifdef _WIN32
    if (SetConsoleCtrlHandler(console_ctrl_handler, TRUE) == FALSE)
    {
        printf("Failed to install the console control handler.\n");
        return 1;
    }
#else
    {
        struct sigaction action = { 0 };

        action.sa_handler = interrupt_signal_handler;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0; // Without SA_RESTART, SIGINT interrupts nanosleep.

        if (sigaction(SIGINT, &action, NULL) != 0)
        {
            printf("Failed to install the SIGINT handler.\n");
            return 1;
        }
    }
#endif

    // NVML is optional: when the library or an NVIDIA GPU is missing, the
    // GPU fields stay N/A and the tool keeps running.
    (void)init_nvml();

    while (running != false)
    {
        print_stats_line();
        platform_sleep_ms(UPDATE_INTERVAL_MS);
    }

    release_nvml();

    return 0;
}
