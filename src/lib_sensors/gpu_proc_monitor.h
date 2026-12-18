#ifndef GPU_PROC_MONITOR_H
#define GPU_PROC_MONITOR_H

#include "platform.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#ifdef PLATFORM_WINDOWS
#include <pdh.h>
#endif

// Per-process GPU attribution: how busy one process makes the GPU and how
// much VRAM is charged to it. The data source differs per OS:
//
//   Windows - the WDDM performance counters Task Manager itself uses (PDH
//     categories "GPU Engine" and "GPU Process Memory"). Instance names carry
//     the owning pid ("pid_<pid>_luid_..._engtype_3D"), so attribution works
//     for every API routed through the graphics kernel - D3D, Vulkan and CUDA
//     on GeForce/WDDM included - even where NVML shows per-process memory as
//     N/A. Utilization is kept per adapter: one adapter splits its work over
//     several engine objects (eng_0, eng_1, ...), and summing them (or across
//     several adapters) would exceed 100%, so the BUSIEST engine of the
//     BUSIEST adapter describes one process, on the same 0..100 scale as the
//     per-GPU Load charts.
//
//   Linux - NVML process lists (nvmlDeviceGet{Compute,Graphics}Running-
//     Processes_v3) give pid + charged VRAM. The driver exposes no
//     per-process utilization there, so gpuPct stays -1 (N/A) rather than an
//     estimate.
struct GpuProcInfo
{
    double   gpuPct    = -1.0; // busiest engine on the busiest adapter, -1 = N/A
    int64_t  vramBytes = -1;   // VRAM charged to the process, -1 = N/A
    // Per-adapter utilization (Windows only, empty on Linux): key = the
    // "luid_<hi>_<lo>_phys_<n>" part of the PDH instance name, value = the
    // process' busiest engine on that adapter. Tree/ server aggregation must
    // sum per key and then read the busiest key, never the flat total.
    std::map<std::string, double> byAdapter;
};

class GpuProcMonitor
{
public:
    GpuProcMonitor();
    ~GpuProcMonitor();

    // Sample the requested pids. Call once per polling tick; the PDH query is
    // kept open and rate counters self-delta between calls, so a call is a
    // handful of array reads. Pids with no GPU presence are omitted from the
    // result map.
    std::map<int, GpuProcInfo> Sample(const std::vector<int>& pids);

    // True when the underlying source loaded (PDH / NVML present).
    bool IsAvailable() const;

    // Full image path of a process, empty when unavailable.
    static std::string ProcessName(int pid);

private:
#ifdef PLATFORM_WINDOWS
    // Reads one PDH counter's formatted instance array into (name, value)
    // pairs; empty when the counter is missing or data is not valid yet.
    std::vector<std::pair<std::string, double>> ReadCounter(HANDLE counter);

    PDH_HQUERY m_query   = nullptr;
    PDH_HCOUNTER m_engine = nullptr;   // \GPU Engine(*)\Utilization Percentage
    PDH_HCOUNTER m_local  = nullptr;   // \GPU Process Memory(*)\Local Usage
    bool m_haveSample = false;         // first Collect() ran (baseline)
#else
    void* m_hNvml = nullptr;           // dlopen handle for libnvidia-ml
    bool InitNvml();

    using FnInit          = int (*)();
    using FnGetCount      = int (*)(unsigned int*);
    using FnGetHandle     = int (*)(unsigned int, void**);
    using FnGetCompute    = int (*)(void*, unsigned int*, void*);
    using FnGetGraphics   = int (*)(void*, unsigned int*, void*);

    FnGetCount    m_fnGetCount   = nullptr;
    FnGetHandle   m_fnGetHandle  = nullptr;
    FnGetCompute  m_fnGetCompute = nullptr;
    FnGetGraphics m_fnGetGraphics = nullptr;
    bool m_nvmlReady = false;
#endif
    bool m_available = false;
};

#endif // GPU_PROC_MONITOR_H
