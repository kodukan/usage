// -----------------------------------------------------------------------------
//
// Minimal Performance Data Helper (PDH) declarations for usage.
//
// Transcribed from the Windows SDK's pdh.h and from the signatures and status
// codes windows_exporter ships. Only the pieces this tool needs are declared:
// opening a query, adding one wildcard counter, collecting it, and reading
// the formatted per-instance array. The query is deliberately never closed;
// see the PdhApi comment in gpu_amd.c. The functions live in
// pdh.dll and are resolved at runtime with GetProcAddress, so including this
// header creates no link-time dependency.
//
// The target is x86-64 Windows, where the SDK's __stdcall annotations are
// moot (a single calling convention), so they are omitted.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_PDH_H_
#define USAGE_PDH_H_

#include <stdint.h>
#include <wchar.h>

// Opaque PDH handles. The SDK declares these with DECLARE_HANDLE; a plain
// pointer is equivalent for the runtime-resolved calls made here.
typedef void* PDH_HQUERY;
typedef void* PDH_HCOUNTER;

// Format flag for PdhGetFormattedCounterArrayW selecting double values.
#define PDH_FMT_DOUBLE 0x00000200u

// Status codes. A PDH call returns ERROR_SUCCESS (0) when it succeeded;
// PDH_MORE_DATA is returned by the array readers on the size-discovery pass.
// The per-item CStatus is PDH_CSTATUS_VALID_DATA when that item's value is
// usable.
#define PDH_ERROR_SUCCESS      0u
#define PDH_MORE_DATA          0x800007D2u
#define PDH_CSTATUS_VALID_DATA 0u

// One formatted counter value. The SDK lays this out as a status DWORD
// followed by an anonymous union of the value in the requested format; the
// union is 8-byte aligned, so the double lands at offset 8. This
// double-specialized struct has exactly that layout.
typedef struct PdhFmtCounterValue {
    uint32_t CStatus;
    double doubleValue;
} PdhFmtCounterValue;

// One instance of a formatted counter array. szName points at the null
// terminated UTF-16 instance name, which the array reader appends after the
// item structures and which stays valid until the next read.
typedef struct PdhFmtCounterValueItemW {
    const wchar_t* szName;
    PdhFmtCounterValue FmtValue;
} PdhFmtCounterValueItemW;

// PDH entry points, declared for completeness. usage resolves them at
// runtime from pdh.dll and never calls them through these declarations. They
// return a UINT status: ERROR_SUCCESS is success.

uint32_t PdhOpenQueryW(const wchar_t* data_source, uintptr_t user_data, PDH_HQUERY* query);

uint32_t PdhAddEnglishCounterW(PDH_HQUERY query, const wchar_t* counter_path, uintptr_t user_data, PDH_HCOUNTER* counter);

uint32_t PdhCollectQueryData(PDH_HQUERY query);

uint32_t PdhGetFormattedCounterArrayW(PDH_HCOUNTER counter, uint32_t format, uint32_t* buffer_size, uint32_t* item_count,
                                      PdhFmtCounterValueItemW* item_buffer);

#endif // USAGE_PDH_H_
