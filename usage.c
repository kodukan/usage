// -----------------------------------------------------------------------------
//
// usage - 0.1.0
// Copyright (C) 2026
//
// A tiny CLI tool that prints GPU and system statistics, similar to
// nvidia-smi: once by default, or repeatedly with --loop until Ctrl+C.
//
// This file holds the main entry point, the GPU vendor dispatcher, the output
// formatting, and the signal and sleep glue. The command-line parsing lives
// in cli.c, the system statistics in system.c, the sysfs helpers in sysfs.c,
// and the per-vendor GPU collectors in gpu_nvml.c, gpu_amd.c, and
// gpu_intel.c.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
// POSIX feature test macro: strict -std=c99 hides the POSIX declarations
// (nanosleep and struct timespec, the sigaction API) that glibc would
// otherwise expose by default.
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <time.h>
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "cli.h"
#include "gpu.h"
#include "system.h"

// Window in milliseconds used to prime the CPU delta sampler at startup: the
// first CPU sample only establishes a baseline, so the tool waits briefly
// before printing to let the first line compute a real percentage.
#define CPU_PRIME_WINDOW_MS 200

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

// Reads the statistics of the first supported GPU. NVIDIA GPUs are handled
// through NVML on every platform; AMD GPUs through the AMD Display Library
// on Windows and through the kernel driver's sysfs interface on Linux;
// Intel GPUs through sysfs on Linux. Each vendor collector degrades to false
// when its data source is unavailable. Returns false when no supported GPU
// is present.
static bool read_gpu_stats(GpuStats* stats)
{
    if (read_nvml_gpu_stats(stats) != false) return true;
    if (read_amd_gpu_stats(stats) != false) return true;
    return read_intel_gpu_stats(stats);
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
        print_version();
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
    // GPU fields stay N/A and the tool keeps running. The AMD collector
    // initializes the AMD Display Library lazily on Windows the same way.
    (void)init_nvml();

    // Prime the CPU delta sampler so the first printed line (and one-shot
    // mode) shows a real percentage instead of N/A: the first CPU sample only
    // establishes a baseline, so take it, wait briefly, and let the next
    // sample compute a delta. The GPU and RAM fields need no priming.
    {
        uint32_t prime_cpu_percent = 0;
        (void)read_cpu_percent(&prime_cpu_percent);
        platform_sleep_ms(CPU_PRIME_WINDOW_MS);
    }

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