// -----------------------------------------------------------------------------
//
// system - CPU and RAM statistics for Windows, Linux, macOS.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_SYSTEM_H
#define USAGE_SYSTEM_H

#include <stdbool.h>
#include <stdint.h>

// System RAM statistics in bytes, plus the used percentage of total.
typedef struct SystemRamStats {
    uint64_t total_bytes;
    uint64_t used_bytes;
    uint64_t percent;
} SystemRamStats;

// Reads total processor utilization in percent. The first call only takes a
// baseline sample and returns false; each later call compares against the
// previous sample.
bool read_cpu_percent(uint32_t* percent);

// Reads the system RAM statistics.
bool read_system_ram_stats(SystemRamStats* stats);

#endif // USAGE_SYSTEM_H