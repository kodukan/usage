// -----------------------------------------------------------------------------
//
// sysfs - helpers for reading the Linux kernel's sysfs interface, shared by
// the AMD and Intel GPU collectors.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#include "sysfs.h"

#if !defined(_WIN32) && !defined(__APPLE__)
// POSIX feature test macro: strict -std=c99 hides the POSIX declarations
// (opendir and struct dirent) that glibc would otherwise expose by default.
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32) || defined(__APPLE__)
// sysfs is the Linux kernel's device interface and does not exist here; the
// collectors never call these helpers on these platforms, but the stub
// definitions keep the translation unit valid and the link whole.
bool read_sysfs_uint64(const char* path, uint64_t* value)
{
    (void)path;
    (void)value;
    return false;
}

bool find_hwmon_path(const char* device_path, char* hwmon_path, size_t path_size)
{
    (void)device_path;
    (void)hwmon_path;
    (void)path_size;
    return false;
}
#else

bool read_sysfs_uint64(const char* path, uint64_t* value)
{
    FILE* file = fopen(path, "r");
    char line[64] = { 0 };
    bool read_ok = false;

    if (file == NULL) return false;

    if (fgets(line, sizeof(line), file) != NULL) read_ok = (sscanf(line, "%" SCNu64, value) == 1);

    fclose(file);
    return read_ok;
}

bool find_hwmon_path(const char* device_path, char* hwmon_path, size_t path_size)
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
#endif