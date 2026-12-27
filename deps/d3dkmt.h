// -----------------------------------------------------------------------------
//
// Minimal DirectX graphics kernel (D3DKMT) declarations for usage.
//
// Transcribed from the Windows SDK's d3dkmt.h and from the struct layouts
// windows_exporter ships in its gdi32 header package, which are exercised in
// production. Only the pieces this tool needs are declared: adapter
// enumeration, the segment-size query for total video memory, and the device
// id query used to spot the AMD vendor. The functions live in gdi32.dll and
// are resolved at runtime with GetProcAddress, so including this header
// creates no link-time dependency.
//
// The target is x86-64 Windows, where the SDK's __stdcall annotations are
// moot (a single calling convention), so they are omitted. D3DKMT_HANDLE is
// a 32-bit value in the structures below; that is the layout the structures
// have in practice on x86-64 and the one windows_exporter relies on.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_D3DKMT_H_
#define USAGE_D3DKMT_H_

#include <stdint.h>

// KMTQUERYADAPTERINFOTYPE values passed to D3DKMTQueryAdapterInfo. The full
// enum has many more entries; only these are read here.
#define KMTQAITYPE_GETSEGMENTSIZE           3  // D3DKMT_SEGMENTSIZEINFO
#define KMTQAITYPE_PHYSICALADAPTERDEVICEIDS 31 // D3DKMT_QUERY_DEVICE_IDS (WDDM 2.0+)

// A windowing-system local unique identifier. LowPart comes first, matching
// the SDK's LUID; the PDH counter instance names quote HighPart before
// LowPart, which is the order the match below keys on.
typedef struct D3DKMT_LUID {
    uint32_t LowPart;
    int32_t HighPart;
} D3DKMT_LUID;

// One adapter returned by D3DKMTEnumAdapters2. Present is non-zero when the
// adapter is currently present; NumOfSources counts its video present
// sources and is not read here.
typedef struct D3DKMT_ADAPTERINFO {
    uint32_t HAdapter;
    D3DKMT_LUID AdapterLUID;
    uint32_t NumOfSources;
    int32_t Present;
} D3DKMT_ADAPTERINFO;

// The enumeration request: on input NumAdapters is the capacity of the
// PAdapters array (zero to ask for the count); on output it is the number of
// adapters written.
typedef struct D3DKMT_ENUMADAPTERS2 {
    uint32_t NumAdapters;
    D3DKMT_ADAPTERINFO* PAdapters;
} D3DKMT_ENUMADAPTERS2;

// The close request handed to D3DKMTCloseAdapter.
typedef struct D3DKMT_CLOSEADAPTER {
    uint32_t HAdapter;
} D3DKMT_CLOSEADAPTER;

// The generic query request. pPrivateDriverData points at the structure the
// queryType selects and cbPrivateDriverData is its size in bytes.
typedef struct D3DKMT_QUERYADAPTERINFO {
    uint32_t hAdapter;
    int32_t queryType;
    void* pPrivateDriverData;
    uint32_t cbPrivateDriverData;
} D3DKMT_QUERYADAPTERINFO;

// The output of KMTQAITYPE_GETSEGMENTSIZE. DedicatedVideoMemorySize is the
// card's total dedicated video memory in bytes; it is zero on adapters that
// carve video memory out of system memory (APUs), which this tool then shows
// as N/A.
typedef struct D3DKMT_SEGMENTSIZEINFO {
    uint64_t DedicatedVideoMemorySize;
    uint64_t DedicatedSystemMemorySize;
    uint64_t SharedSystemMemorySize;
} D3DKMT_SEGMENTSIZEINFO;

// The output of KMTQAITYPE_PHYSICALADAPTERDEVICEIDS. VendorID and DeviceID
// identify the physical adapter's PCI identity.
typedef struct D3DKMT_QUERY_DEVICE_IDS {
    uint32_t PhysicalAdapterIndex;
    struct {
        uint32_t VendorID;
        uint32_t DeviceID;
        uint32_t SubVendorID;
        uint32_t SubSystemID;
        uint32_t RevisionID;
        uint32_t BusType;
    } DeviceIds;
} D3DKMT_QUERY_DEVICE_IDS;

// D3DKMT entry points, declared for completeness. usage resolves them at
// runtime from gdi32.dll and never calls them through these declarations.
// They return an NTSTATUS: zero is success.

int32_t D3DKMTEnumAdapters2(D3DKMT_ENUMADAPTERS2* enum_info);

int32_t D3DKMTQueryAdapterInfo(D3DKMT_QUERYADAPTERINFO* query);

int32_t D3DKMTCloseAdapter(D3DKMT_CLOSEADAPTER* close);

#endif // USAGE_D3DKMT_H_
