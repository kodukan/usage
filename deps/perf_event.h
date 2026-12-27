// -----------------------------------------------------------------------------
//
// Minimal perf_event_attr declaration for usage.
//
// Transcribed from the Linux kernel's uapi linux/perf_event.h (v6.12). Only
// the first 64 bytes are declared: that is the published ABI size
// (PERF_ATTR_SIZE_VER0), the smallest attribute the perf_event_open syscall
// accepts, and the only layout a counting event needs. The fields past byte
// 64 (branch sampling, the AUX area, and the reserved padding) are left to
// the kernel, which zero-fills them via copy_struct_from_user, so a 64-byte
// struct is a valid attribute.
//
// The flags field is a bitfield in the kernel header; it is declared here as
// a plain 64-bit word because usage keeps it zero (the event is enabled by
// default and carries no filters). The syscall wrapper that submits this
// struct lives in gpu_intel.c rather than here, so this header stays a pure
// ABI declaration with no platform dependencies.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_PERF_EVENT_H_
#define USAGE_PERF_EVENT_H_

#include <stdint.h>

// The attribute struct passed to perf_event_open. Field order and offsets
// match the kernel's struct perf_event_attr for its first 64 bytes; the
// sizeof of this struct is exactly PERF_ATTR_SIZE_VER0 (64).
typedef struct perf_event_attr {
    uint32_t type;          // PMU type, read from the PMU's type file
    uint32_t size;          // Must be 64 (PERF_ATTR_SIZE_VER0)
    uint64_t config;        // PMU-specific event config, from the events/ file
    uint64_t sample_period; // 0 for a counting event; sampling is rejected
    uint64_t sample_type;   // 0: no sampled records, counting only
    uint64_t read_format;   // 0: a raw count read
    uint64_t flags;         // Bitfield, kept zero: enabled, no filters
    uint32_t wakeup_events; // Unused for counting
    uint32_t bp_type;       // Unused (no breakpoint)
    uint64_t bp_addr;       // Unused (no breakpoint); the kernel unions this
                            // word with config1, which i915 also leaves zero.
} perf_event_attr;

#endif // USAGE_PERF_EVENT_H_
