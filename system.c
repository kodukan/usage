// -----------------------------------------------------------------------------
//
// system - CPU and RAM statistics for Windows, Linux, macOS.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#include "system.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/host_info.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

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

#ifdef _WIN32
static uint64_t filetime_to_uint64(FILETIME time)
{
    return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
}

// Reads total processor utilization in percent.
bool read_cpu_percent(uint32_t* percent)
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

bool read_system_ram_stats(SystemRamStats* stats)
{
    MEMORYSTATUSEX memory_status = { 0 };

    memory_status.dwLength = sizeof(memory_status);
    if (GlobalMemoryStatusEx(&memory_status) == FALSE) return false;

    stats->total_bytes = memory_status.ullTotalPhys;
    stats->used_bytes = memory_status.ullTotalPhys - memory_status.ullAvailPhys;
    stats->percent = (stats->total_bytes == 0) ? 0 : stats->used_bytes * 100 / stats->total_bytes;

    return true;
}

#elif defined(__APPLE__)

// Reads total processor utilization in percent from the Mach host CPU load
// info.
bool read_cpu_percent(uint32_t* percent)
{
    host_cpu_load_info_data_t load_info = { 0 };
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;

    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&load_info, &count) != KERN_SUCCESS) return false;

    uint64_t busy_time =
        load_info.cpu_ticks[CPU_STATE_USER] + load_info.cpu_ticks[CPU_STATE_NICE] + load_info.cpu_ticks[CPU_STATE_SYSTEM];
    uint64_t total_time = busy_time + load_info.cpu_ticks[CPU_STATE_IDLE];

    return percent_from_sample(busy_time, total_time, percent);
}

bool read_system_ram_stats(SystemRamStats* stats)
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

#else

// Scan format for the aggregate "cpu" line of /proc/stat: user, nice, kernel,
// idle, iowait, irq, softirq, and steal time.
#define CPU_STAT_SCAN_FORMAT "cpu %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64

// Reads total processor utilization in percent from /proc/stat.
bool read_cpu_percent(uint32_t* percent)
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

bool read_system_ram_stats(SystemRamStats* stats)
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

#endif