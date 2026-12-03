#ifndef DRM_MIN_H
#define DRM_MIN_H

// Minimal, hand-written declarations of the part of the Linux DRM user API that
// src/lib_sensors/intel_monitor.cpp uses to ask an Intel GPU about its memory:
// the i915 "query" ioctl (DRM_IOCTL_I915_QUERY with the MEMORY_REGIONS item) and
// the xe driver's device query ioctl (DRM_IOCTL_XE_DEVICE_QUERY with the
// MEM_REGIONS item). The kernel ships these in <drm/i915_drm.h> and
// <drm/xe_drm.h>; the second header does not exist at all on older
// distributions (Ubuntu 22.04 with the 5.15 GA kernel has no xe uapi), so the
// declarations are written here instead of being included.
//
// Why the layout must be exact: every structure below is filled in by the
// kernel, so a wrong field offset does not crash - it silently reports the
// wrong number of bytes. The sizes and offsets are therefore not guessed: they
// were measured from the kernel uapi headers of v5.15 (i915) and v6.13 (xe, the
// first release with the memory region query) and are pinned by the
// static_asserts at the end of this file. Where the distribution does provide
// the kernel header, the asserts additionally compare our layout against the
// real one, so an ABI change fails the build instead of corrupting a metric.
//
// The header names differ from the kernel's (LgI915... / LgXe...) on purpose:
// including <drm/i915_drm.h> for the cross-check must not collide with our own
// declarations. Only the fields the monitor reads are declared; the kernel's
// reserved fields are kept so the sizes stay right.
//
// This header is Linux only, the Windows Intel path goes through IGCL/DXGI.

#ifdef __linux__

#include <cstddef>
#include <cstdint>
#include <sys/ioctl.h>

// ---------------------------------------------------------------------------
// DRM ioctl numbering (include/uapi/drm/drm.h)
// ---------------------------------------------------------------------------

// All DRM driver ioctls are built on the 'd' ioctl base with the driver command
// number added to DRM_COMMAND_BASE (0x40).
#define LG_DRM_IOCTL_BASE    'd'
#define LG_DRM_COMMAND_BASE  0x40

// ---------------------------------------------------------------------------
// i915: DRM_IOCTL_I915_QUERY, query id DRM_I915_QUERY_MEMORY_REGIONS
// ---------------------------------------------------------------------------

// i915_drm.h: #define DRM_I915_QUERY 0x39
#define LG_DRM_I915_QUERY_CMD 0x39

// struct drm_i915_query_item: two pass protocol - first call with length 0 asks
// the kernel how big the answer is, the second call receives the data.
struct LgI915QueryItem
{
    uint64_t queryId;
    int32_t  length;    // negative on error, answer size otherwise
    uint32_t flags;
    uint64_t dataPtr;
};

struct LgI915Query
{
    uint32_t numItems;
    uint32_t flags;
    uint64_t itemsPtr;
};

// Query ids of drm_i915_query_item.query_id.
#define LG_DRM_I915_QUERY_MEMORY_REGIONS 4

// Memory classes of a region (enum drm_i915_gem_memory_class).
#define LG_I915_MEMORY_CLASS_SYSTEM 0
#define LG_I915_MEMORY_CLASS_DEVICE 1

// struct drm_i915_gem_memory_class_instance
struct LgI915MemClassInstance
{
    uint16_t memoryClass;
    uint16_t memoryInstance;
};

// struct drm_i915_memory_region_info. probedSize/unallocatedSize are reported as
// (uint64_t)-1 when the driver does not know them.
struct LgI915MemoryRegionInfo
{
    LgI915MemClassInstance region;
    uint32_t rsvd0;
    uint64_t probedSize;
    uint64_t unallocatedSize;
    uint64_t rsvd1[8];
};

// struct drm_i915_query_memory_regions. The kernel puts an array of
// LgI915MemoryRegionInfo behind this header; the flexible array member is left
// out on purpose (it is a C extension) and the caller walks the bytes.
struct LgI915QueryMemoryRegions
{
    uint32_t numRegions;
    uint32_t rsvd[3];
};

#define LG_IOCTL_I915_QUERY \
    _IOWR(LG_DRM_IOCTL_BASE, LG_DRM_COMMAND_BASE + LG_DRM_I915_QUERY_CMD, LgI915Query)

// ---------------------------------------------------------------------------
// xe: DRM_IOCTL_XE_DEVICE_QUERY, query id DRM_XE_DEVICE_QUERY_MEM_REGIONS
// ---------------------------------------------------------------------------

// xe_drm.h: #define DRM_XE_DEVICE_QUERY 0x00
#define LG_DRM_XE_DEVICE_QUERY_CMD 0x00

struct LgXeDeviceQuery
{
    uint64_t extensions;
    uint32_t query;
    uint32_t size;     // in: size of the buffer at data, out: size needed
    uint64_t data;
    uint64_t reserved[2];
};

#define LG_XE_QUERY_MEM_REGIONS 1

// Memory classes (enum drm_xe_memory_class).
#define LG_XE_MEM_REGION_CLASS_SYSMEM 0
#define LG_XE_MEM_REGION_CLASS_VRAM   1

// struct drm_xe_query_mem_regions, followed by numMemRegions records.
struct LgXeQueryMemRegions
{
    uint32_t numMemRegions;
    uint32_t pad;
};

// struct drm_xe_mem_region. The kernel documents "used" as only reliable for a
// client with CAP_PERFMON or CAP_SYS_ADMIN - without the capability it reads as
// zero, which the monitor reports as "usage unknown" rather than as 0 bytes.
struct LgXeMemRegion
{
    uint16_t memClass;
    uint16_t instance;
    uint32_t minPageSize;
    uint64_t totalSize;
    uint64_t used;
    uint64_t cpuVisibleSize;
    uint64_t cpuVisibleUsed;
    uint64_t reserved[6];
};

#define LG_IOCTL_XE_DEVICE_QUERY \
    _IOWR(LG_DRM_IOCTL_BASE, LG_DRM_COMMAND_BASE + LG_DRM_XE_DEVICE_QUERY_CMD, LgXeDeviceQuery)

// ---------------------------------------------------------------------------
// ABI self-check
// ---------------------------------------------------------------------------

static_assert(sizeof(LgI915QueryItem) == 24 && offsetof(LgI915QueryItem, length) == 8 &&
              offsetof(LgI915QueryItem, flags) == 12 &&
              offsetof(LgI915QueryItem, dataPtr) == 16,
              "LgI915QueryItem does not match struct drm_i915_query_item");
static_assert(sizeof(LgI915Query) == 16 && offsetof(LgI915Query, itemsPtr) == 8,
              "LgI915Query does not match struct drm_i915_query");
static_assert(sizeof(LgI915MemClassInstance) == 4,
              "LgI915MemClassInstance does not match the kernel layout");
static_assert(sizeof(LgI915MemoryRegionInfo) == 88 &&
              offsetof(LgI915MemoryRegionInfo, probedSize) == 8 &&
              offsetof(LgI915MemoryRegionInfo, unallocatedSize) == 16,
              "LgI915MemoryRegionInfo does not match struct drm_i915_memory_region_info");
static_assert(sizeof(LgI915QueryMemoryRegions) == 16,
              "LgI915QueryMemoryRegions does not match the kernel header size");

static_assert(sizeof(LgXeDeviceQuery) == 40 && offsetof(LgXeDeviceQuery, query) == 8 &&
              offsetof(LgXeDeviceQuery, size) == 12 && offsetof(LgXeDeviceQuery, data) == 16,
              "LgXeDeviceQuery does not match struct drm_xe_device_query");
static_assert(sizeof(LgXeQueryMemRegions) == 8,
              "LgXeQueryMemRegions does not match struct drm_xe_query_mem_regions");
static_assert(sizeof(LgXeMemRegion) == 88 && offsetof(LgXeMemRegion, memClass) == 0 &&
              offsetof(LgXeMemRegion, instance) == 2 &&
              offsetof(LgXeMemRegion, minPageSize) == 4 &&
              offsetof(LgXeMemRegion, totalSize) == 8 &&
              offsetof(LgXeMemRegion, used) == 16,
              "LgXeMemRegion does not match struct drm_xe_mem_region");

// When the distribution does ship the kernel uapi headers, compare against them
// directly instead of trusting the numbers above. <drm/xe_drm.h> exists from
// kernel 6.8 onwards, <drm/i915_drm.h> from much earlier.
#if defined(__has_include)
#  if __has_include(<drm/i915_drm.h>)
#    include <drm/drm.h>
#    include <drm/i915_drm.h>
static_assert(sizeof(drm_i915_query_item) == sizeof(LgI915QueryItem) &&
              sizeof(drm_i915_query) == sizeof(LgI915Query) &&
              sizeof(drm_i915_memory_region_info) == sizeof(LgI915MemoryRegionInfo) &&
              sizeof(drm_i915_gem_memory_class_instance) == sizeof(LgI915MemClassInstance) &&
              sizeof(drm_i915_query_memory_regions) == sizeof(LgI915QueryMemoryRegions),
              "i915 query structures differ from the installed kernel header");
static_assert(offsetof(drm_i915_memory_region_info, probed_size) ==
                  offsetof(LgI915MemoryRegionInfo, probedSize) &&
              offsetof(drm_i915_memory_region_info, unallocated_size) ==
                  offsetof(LgI915MemoryRegionInfo, unallocatedSize) &&
              offsetof(drm_i915_query_item, length) == offsetof(LgI915QueryItem, length) &&
              offsetof(drm_i915_query_item, data_ptr) == offsetof(LgI915QueryItem, dataPtr),
              "i915 query field offsets differ from the installed kernel header");
static_assert(DRM_I915_QUERY_MEMORY_REGIONS == LG_DRM_I915_QUERY_MEMORY_REGIONS &&
              I915_MEMORY_CLASS_DEVICE == LG_I915_MEMORY_CLASS_DEVICE &&
              I915_MEMORY_CLASS_SYSTEM == LG_I915_MEMORY_CLASS_SYSTEM,
              "i915 query constants differ from the installed kernel header");
static_assert(DRM_IOCTL_I915_QUERY == LG_IOCTL_I915_QUERY,
              "the i915 query ioctl number differs from the installed kernel header");
#  endif
#  if __has_include(<drm/xe_drm.h>)
#    include <drm/drm.h>
#    include <drm/xe_drm.h>
static_assert(sizeof(drm_xe_device_query) == sizeof(LgXeDeviceQuery) &&
              sizeof(drm_xe_query_mem_regions) == sizeof(LgXeQueryMemRegions) &&
              sizeof(drm_xe_mem_region) == sizeof(LgXeMemRegion),
              "xe query structures differ from the installed kernel header");
static_assert(offsetof(drm_xe_mem_region, total_size) == offsetof(LgXeMemRegion, totalSize) &&
              offsetof(drm_xe_mem_region, used) == offsetof(LgXeMemRegion, used) &&
              offsetof(drm_xe_device_query, data) == offsetof(LgXeDeviceQuery, data),
              "xe query field offsets differ from the installed kernel header");
static_assert(DRM_XE_DEVICE_QUERY_MEM_REGIONS == LG_XE_QUERY_MEM_REGIONS &&
              DRM_XE_MEM_REGION_CLASS_VRAM == LG_XE_MEM_REGION_CLASS_VRAM &&
              DRM_XE_MEM_REGION_CLASS_SYSMEM == LG_XE_MEM_REGION_CLASS_SYSMEM,
              "xe query constants differ from the installed kernel header");
static_assert(DRM_IOCTL_XE_DEVICE_QUERY == LG_IOCTL_XE_DEVICE_QUERY,
              "the xe device query ioctl number differs from the installed kernel header");
#  endif
#endif

#endif // __linux__

#endif // DRM_MIN_H
