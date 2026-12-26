// -----------------------------------------------------------------------------
//
// Minimal AMD Display Library (ADL) declarations for usage.
//
// Transcribed from the AMD ADL SDK 18.0 headers (adl_structures.h and
// adl_defines.h of GPUOpen-LibrariesAndSDKs/display-library) and from the
// ADL2 entry point signatures used by AMD's own samples. Only the pieces
// this tool needs are declared: the PMLog sensor query path for AMD GPUs
// on Windows. The functions are never called directly; usage loads
// atiadlxx.dll at runtime and resolves them with GetProcAddress, so
// including this header creates no link-time dependency on the library.
//
// The target is x86-64 Windows, where the SDK's __stdcall annotations are
// moot (a single calling convention), so they are omitted.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_ADL_H_
#define USAGE_ADL_H_

// ADL success status, shared by every entry point.
#define ADL_OK 0

// The most adapters the SDK ever enumerates.
#define ADL_MAX_ADAPTERS 250

// The number of sensor slots in a PMLog table.
#define ADL_PMLOG_MAX_SENSORS 256

// Opaque ADL context handle.
typedef void* ADL_CONTEXT_HANDLE;

// Memory allocator handed to ADL2_Main_Control_Create.
typedef void* (*ADL_MAIN_MALLOC_CALLBACK)(int size);

// One entry of the PMLog sensor table. supported is a boolean flag; value
// is the reading, whose unit depends on the sensor index.
typedef struct ADLSingleSensorData {
    int supported;
    int value;
} ADLSingleSensorData;

// The PMLog sensor table: a fixed-size array indexed by ADLSensorType, so
// entry n is the sensor whose enum value is n. size is the size of the
// returned structure; drivers in the field have been observed leaving it
// zero.
typedef struct ADLPMLogDataOutput {
    int size;
    ADLSingleSensorData sensors[ADL_PMLOG_MAX_SENSORS];
} ADLPMLogDataOutput;

// The sensor indices this tool reads. Values are transcribed verbatim from
// the ADLSensorType enum in AMD's adl_defines.h; the full enum has many
// more entries. AMD appends new sensors rather than renumbering existing
// ones, so these indices are stable across driver generations.
typedef enum ADLSensorType {
    PMLOG_TEMPERATURE_EDGE = 8,     // Die edge temperature, in C
    PMLOG_INFO_ACTIVITY_GFX = 19,   // Graphics activity level, in percent
    PMLOG_ASIC_POWER = 23,          // ASIC power draw, in W
    PMLOG_TEMPERATURE_HOTSPOT = 27, // Die center temperature, in C
    PMLOG_TEMPERATURE_GFX = 28,     // Graphics die temperature, in C
    PMLOG_GFX_POWER = 30,           // Graphics block power, in W
    PMLOG_BOARD_POWER = 73          // Whole-board power, in W
} ADLSensorType;

// ADL2 entry points, declared for completeness. usage resolves them at
// runtime and never calls them through these declarations.

int ADL2_Main_Control_Create(ADL_MAIN_MALLOC_CALLBACK malloc_callback, int enum_connected_adapters,
                             ADL_CONTEXT_HANDLE* context);

// Never called by usage: tearing the context down races with the display
// driver unloading, and the tool's lifetime is the process lifetime.
int ADL2_Main_Control_Destroy(ADL_CONTEXT_HANDLE context);

int ADL2_Adapter_NumberOfAdapters_Get(ADL_CONTEXT_HANDLE context, int* adapter_count);

int ADL2_Overdrive_Caps(ADL_CONTEXT_HANDLE context, int adapter_index, int* supported, int* enabled, int* version);

int ADL2_New_QueryPMLogData_Get(ADL_CONTEXT_HANDLE context, int adapter_index, ADLPMLogDataOutput* output);

#endif // USAGE_ADL_H_
