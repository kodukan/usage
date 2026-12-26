// -----------------------------------------------------------------------------
//
// sysfs - helpers for reading the Linux kernel's sysfs interface, shared by
// the AMD and Intel GPU collectors. Linux-only in practice; the other
// platforms never call these.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_SYSFS_H
#define USAGE_SYSFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reads a single unsigned integer from a one-line sysfs file.
bool read_sysfs_uint64(const char* path, uint64_t* value);

// Finds the hwmon directory of a device. The amdgpu and i915 drivers expose
// exactly one hwmon device per GPU, but its name (hwmon0, hwmon1, ...) is
// not fixed.
bool find_hwmon_path(const char* device_path, char* hwmon_path, size_t path_size);

#endif // USAGE_SYSFS_H