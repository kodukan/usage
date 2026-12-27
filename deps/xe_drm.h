// -----------------------------------------------------------------------------
//
// Minimal xe DRM query declarations for usage.
//
// Transcribed from the Linux kernel's uapi drm/xe_drm.h (v6.19). Only the
// engine query path is declared: the two-step DRM_IOCTL_XE_DEVICE_QUERY
// protocol that lists the hardware engines of an xe GPU, needed to build the
// per-engine PMU config words. The struct layouts are byte-for-byte the ones
// the kernel ABI promises; in particular the ioctl number encodes
// sizeof(struct drm_xe_device_query), which has been 40 bytes with the
// extensions field since before the xe PMU first appeared in v6.15.
//
// The kernel header uses __u32/__u64 from linux/types.h; they are declared
// here as the stdint equivalents. The ioctl number itself needs sys/ioctl.h,
// so it is built in gpu_intel.c rather than here, keeping this header a pure
// ABI declaration with no platform dependencies (like deps/perf_event.h).
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_XE_DRM_H_
#define USAGE_XE_DRM_H_

#include <stdint.h>

// The type of data to request with the DRM device query ioctl; only the
// engine query is used.
#define DRM_XE_DEVICE_QUERY_ENGINES 0

// The engine classes of struct drm_xe_engine_class_instance. VM_BIND is a
// kernel-only class (ordered VM bind queues, not a hardware engine); its
// events fail to open and are skipped.
#define DRM_XE_ENGINE_CLASS_RENDER        0
#define DRM_XE_ENGINE_CLASS_COPY          1
#define DRM_XE_ENGINE_CLASS_VIDEO_DECODE  2
#define DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE 3
#define DRM_XE_ENGINE_CLASS_COMPUTE       4
#define DRM_XE_ENGINE_CLASS_VM_BIND       5

// The input of the DRM device query ioctl. Set query to one of the
// DRM_XE_DEVICE_QUERY_* values; with size 0 the driver reports the required
// buffer size, and with size equal to the required size the queried data is
// copied to the pointer in data.
typedef struct drm_xe_device_query {
    uint64_t extensions; // Pointer to the first extension struct; 0 = none
    uint32_t query;      // The DRM_XE_DEVICE_QUERY_* type to query
    uint32_t size;       // Size of the queried data, or 0 to ask for it
    uint64_t data;       // The queried data is placed here
    uint64_t reserved[2];
} drm_xe_device_query;

// The identity of one hardware engine: its class, its instance within the
// class, and the GT it belongs to.
typedef struct drm_xe_engine_class_instance {
    uint16_t engine_class;    // A DRM_XE_ENGINE_CLASS_* id
    uint16_t engine_instance; // The instance id within the class
    uint16_t gt_id;           // The GT's unique id within the PCI device
    uint16_t pad;             // MBZ
} drm_xe_engine_class_instance;

// One hardware engine of the device.
typedef struct drm_xe_engine {
    drm_xe_engine_class_instance instance;
    uint64_t reserved[3];
} drm_xe_engine;

// The reply of the DRM_XE_DEVICE_QUERY_ENGINES query: num_engines engines
// follow in the flexible array.
typedef struct drm_xe_query_engines {
    uint32_t num_engines;    // The number of engines in the array below
    uint32_t pad;            // MBZ
    drm_xe_engine engines[]; // The engines of this device
} drm_xe_query_engines;

#endif // USAGE_XE_DRM_H_
