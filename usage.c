// -----------------------------------------------------------------------------
//
// usage - 0.1.0
// Copyright (C) 2026
//
// A tiny, single-file CLI tool that prints GPU and system statistics, similar
// to nvidia-smi: once by default, or repeatedly with --loop until Ctrl+C.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>

// LoadLibraryExA search-directory flag used by the AMD loader. The Windows
// 8+ SDK headers define it; guard for older ones.
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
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
// (nanosleep and struct timespec, the sigaction API, readlink) that glibc
// would otherwise expose by default.
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

// NVML declarations for the dynamically loaded NVIDIA management library
// (vendored in deps/). The declared functions are never called directly, so
// including the header creates no link-time dependency on the library.
#include <nvml.h>

// ADL declarations for the dynamically loaded AMD display library on
// Windows (transcribed into deps/). Same rule as nvml.h: the declared
// functions are never called directly.
#include <adl.h>

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Version string shared by --help and --version.
#define USAGE_VERSION "0.1.0"

// Default refresh interval in loop mode, and the accepted --interval range
// in seconds. The upper bound keeps the millisecond conversion inside 32 bits.
#define DEFAULT_INTERVAL_SECONDS 2
#define MIN_INTERVAL_SECONDS     1
#define MAX_INTERVAL_SECONDS     86400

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

static void print_help(void)
{
    printf("usage %s\n", USAGE_VERSION);
    printf("\n");
    printf("Prints GPU (NVIDIA, AMD, Intel) and system statistics, similar to\n");
    printf("nvidia-smi. Without --loop the statistics are printed once; with\n");
    printf("--loop they are printed repeatedly until interrupted (Ctrl+C).\n");
    printf("\n");
    printf("Output fields: GPU usage, power and temperature, VRAM, CPU usage,\n");
    printf("system RAM, and the process using the most RAM. When no supported\n");
    printf("GPU is found, the GPU fields show N/A.\n");
    printf("\n");
    printf("Options:\n");
    printf("  -l, --loop            print the statistics repeatedly until interrupted\n");
    printf("  -i, --interval SEC    seconds between prints in loop mode (default: %d)\n", DEFAULT_INTERVAL_SECONDS);
    printf("      --help            show this help text and exit\n");
    printf("      --version         show the version and exit\n");
    printf("\n");
    printf("Platforms: Windows, Linux, macOS.\n");
    printf("\n");
    printf("Note: NVIDIA GPUs are supported through the NVML library, AMD\n");
    printf("GPUs through the kernel driver's sysfs interface on Linux and\n");
    printf("through the AMD Display Library on Windows, and Intel GPUs\n");
    printf("through the i915 sysfs interface on Linux. Vendor libraries are\n");
    printf("loaded dynamically at runtime.\n");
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
    // Sleep in one-second slices so that Ctrl+C stays responsive even with
    // long refresh intervals: the control handler only sets a flag, and a
    // single long Sleep would not notice it until it expires.
    while ((milliseconds > 0) && (running != false))
    {
        DWORD slice = (milliseconds > 1000) ? 1000 : milliseconds;

        Sleep(slice);
        milliseconds -= slice;
    }
#else
    struct timespec request = { 0 };

    request.tv_sec = (time_t)(milliseconds / 1000);
    request.tv_nsec = (long)(milliseconds % 1000) * 1000000L;

    // A pending signal interrupts nanosleep, which wakes the loop early so
    // that Ctrl+C stays responsive.
    (void)nanosleep(&request, NULL);
#endif
}

// -----------------------------------------------------------------------------
// Command-line argument parsing. The tool takes no positional arguments; the
// supported options are -l/--loop, -i/--interval, --help, and --version.
// Parsing is hand-rolled because getopt_long is missing on Windows and the
// BSD getopt on macOS differs from the glibc one.
// -----------------------------------------------------------------------------

// The parsed command line. interval_seconds only matters in loop mode.
typedef struct CliOptions {
    bool loop;
    uint32_t interval_seconds;
    bool show_help;
    bool show_version;
} CliOptions;

// Parses a refresh interval given as a whole number of seconds. Returns false
// when the text is not a number inside the accepted range; the strtol
// clamping on overflow is caught by the range check, so errno is not read.
static bool parse_interval_seconds(const char* text, uint32_t* seconds)
{
    char* end_pointer = NULL;
    long value = 0;

    if ((text == NULL) || (text[0] == '\0')) return false;

    value = strtol(text, &end_pointer, 10);

    if ((end_pointer == text) || (*end_pointer != '\0')) return false;
    if ((value < MIN_INTERVAL_SECONDS) || (value > MAX_INTERVAL_SECONDS)) return false;

    *seconds = (uint32_t)value;
    return true;
}

// Prints the reason an interval was rejected, the accepted range, and the
// help hint on stderr.
static void report_bad_interval(const char* value_text, const char* option_name)
{
    fprintf(stderr, "usage: invalid interval '%s' for option '%s'\n", value_text, option_name);
    fprintf(stderr, "expected a whole number of seconds between %d and %d\n", MIN_INTERVAL_SECONDS, MAX_INTERVAL_SECONDS);
    fprintf(stderr, "Try 'usage --help' for more information.\n");
}

// Parses the command line into options. Returns false on invalid input after
// printing the reason on stderr; the caller then exits without printing.
// --help and --version are reported through the options and never printed
// here, so that a later invalid argument can still fail the whole line.
static bool parse_cli_args(int argc, char** argv, CliOptions* options)
{
    int index = 1;

    options->loop = false;
    options->interval_seconds = DEFAULT_INTERVAL_SECONDS;
    options->show_help = false;
    options->show_version = false;

    while (index < argc)
    {
        const char* argument = argv[index];

        if (strcmp(argument, "--help") == 0)
        {
            options->show_help = true;
        }
        else if (strcmp(argument, "--version") == 0)
        {
            options->show_version = true;
        }
        else if ((strcmp(argument, "--loop") == 0) || (strcmp(argument, "-l") == 0))
        {
            options->loop = true;
        }
        else if ((strcmp(argument, "--interval") == 0) || (strcmp(argument, "-i") == 0))
        {
            // The value sits in the next argument.
            if ((index + 1) >= argc)
            {
                fprintf(stderr, "usage: option '%s' requires a value\n", argument);
                fprintf(stderr, "Try 'usage --help' for more information.\n");
                return false;
            }

            if (parse_interval_seconds(argv[index + 1], &options->interval_seconds) == false)
            {
                report_bad_interval(argv[index + 1], argument);
                return false;
            }

            index += 1; // The bump below moves past the value argument as well.
        }
        else if (strncmp(argument, "--interval=", 11) == 0)
        {
            if (parse_interval_seconds(argument + 11, &options->interval_seconds) == false)
            {
                report_bad_interval(argument + 11, "--interval");
                return false;
            }
        }
        else if ((strncmp(argument, "-i", 2) == 0) && (argument[2] != '\0'))
        {
            // Attached value, as in -i5.
            if (parse_interval_seconds(argument + 2, &options->interval_seconds) == false)
            {
                report_bad_interval(argument + 2, argument);
                return false;
            }
        }
        else if (argument[0] == '-')
        {
            fprintf(stderr, "usage: unrecognized option '%s'\n", argument);
            fprintf(stderr, "Try 'usage --help' for more information.\n");
            return false;
        }
        else
        {
            fprintf(stderr, "usage: unexpected argument '%s'\n", argument);
            fprintf(stderr, "Try 'usage --help' for more information.\n");
            return false;
        }

        ++index;
    }

    return true;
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

// PCI vendor ID of AMD GPUs, as stored in the device vendor file.
#define AMD_PCI_VENDOR_ID    "0x1002"

// Reads a single unsigned integer from a one-line sysfs file.
static bool read_sysfs_uint64(const char* path, uint64_t* value)
{
    FILE* file = fopen(path, "r");
    char line[64] = { 0 };
    bool read_ok = false;

    if (file == NULL) return false;

    if (fgets(line, sizeof(line), file) != NULL) read_ok = (sscanf(line, "%" SCNu64, value) == 1);

    fclose(file);
    return read_ok;
}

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

// Finds the hwmon directory of a device. The amdgpu driver exposes exactly
// one hwmon device per GPU, but its name (hwmon0, hwmon1, ...) is not fixed.
static bool find_hwmon_path(const char* device_path, char* hwmon_path, size_t path_size)
{
    char hwmon_directory[128] = { 0 };
    DIR* directory = NULL;
    struct dirent* entry = NULL;

    snprintf(hwmon_directory, sizeof(hwmon_directory), "%s/hwmon", device_path);
    directory = opendir(hwmon_directory);

    if (directory == NULL) return false;

    while ((entry = readdir(directory)) != NULL)
    {
        if (strncmp(entry->d_name, "hwmon", 5) != 0) continue;

        snprintf(hwmon_path, path_size, "%s/hwmon/%s", device_path, entry->d_name);
        closedir(directory);
        return true;
    }

    closedir(directory);
    return false;
}

// Reads the statistics of the first AMD GPU from the kernel driver's sysfs
// interface. Returns false when no AMD GPU is present; individual metrics
// the driver does not expose stay unset and are shown as N/A.
static bool read_amd_gpu_stats(GpuStats* stats)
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

// PCI vendor ID of Intel GPUs, as stored in the device vendor file.
#define INTEL_PCI_VENDOR_ID  "0x8086"

// The Intel GPU kernel driver whose sysfs interface this tool reads. The
// newer xe driver uses a different layout and is not supported yet.
#define INTEL_DRIVER_NAME    "i915"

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
static bool read_intel_gpu_stats(GpuStats* stats)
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

// -----------------------------------------------------------------------------
// AMD GPU statistics on Windows through the AMD Display Library (ADL).
// atiadlxx.dll ships with every AMD display driver and is loaded dynamically
// at runtime, so the tool builds and runs without the ADL SDK. When no AMD
// driver is installed the load fails and the GPU fields stay N/A. The
// statistics come from the PMLog sensor table
// (ADL2_New_QueryPMLogData_Get), which carries no memory-usage sensor, so
// VRAM stays N/A on AMD Windows.
// -----------------------------------------------------------------------------

#ifdef _WIN32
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
static bool read_nvml_gpu_stats(GpuStats* stats)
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

// Reads the statistics of the first supported GPU. NVIDIA GPUs are handled
// through NVML on every platform; AMD GPUs through the AMD Display Library
// on Windows and through the kernel driver's sysfs interface on Linux;
// Intel GPUs through sysfs on Linux. Returns false when no supported GPU is
// present.
static bool read_gpu_stats(GpuStats* stats)
{
    if (read_nvml_gpu_stats(stats) != false) return true;

#if defined(_WIN32)
    return read_amd_adl_gpu_stats(stats);
#elif defined(__APPLE__)
    // The sysfs GPU collectors are Linux-only for now.
    return false;
#else
    if (read_amd_gpu_stats(stats) != false) return true;
    return read_intel_gpu_stats(stats);
#endif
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
    CliOptions options = { 0 };

    if (parse_cli_args(argc, argv, &options) == false) return 1;

    if (options.show_help != false)
    {
        print_help();
        return 0;
    }

    if (options.show_version != false)
    {
        printf("usage %s\n", USAGE_VERSION);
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

#ifdef _WIN32
    // ADL is optional the same way: without an AMD driver or an AMD GPU
    // the load or the adapter scan fails and the GPU fields stay N/A.
    (void)init_adl();
#endif

    // Without --loop the statistics print once and the tool exits, like plain
    // nvidia-smi. With --loop the line repeats every interval seconds until
    // Ctrl+C (or Ctrl+Break) stops it.
    print_stats_line();

    if (options.loop != false)
    {
        while (running != false)
        {
            platform_sleep_ms(options.interval_seconds * 1000);
            print_stats_line();
        }
    }

    release_nvml();

    return 0;
}
