#ifndef GPU_MONITOR_H
#define GPU_MONITOR_H

#include "metrics_collector.h"
#include "platform.h"

#ifdef PLATFORM_WINDOWS
#include <windows.h>
#endif

#include <cstdint>
#include <string>
#include <vector>

// Structure holding metrics for a single GPU.
struct GpuMetrics
{
    std::string name;            // GPU model name
    // GPU usage percentage [0.0, 100.0]. -1.0 means the driver does not report
    // it: no engine activity handles from IGCL, no PMU counters (on Linux that
    // needs CAP_PERFMON), or a driver query that failed. Every viewer honours
    // it - the console omits the Load bar, the web dashboard shows N/A, the GUI
    // keeps an empty chart that reads "--", and the jsonl "type" field becomes
    // "unknown" - so an unmeasured card never looks like an idle one.
    double      loadPercent     = -1.0;
    // Current GPU core / VRAM clock in MHz. -1.0 means the driver reported
    // nothing: every viewer gates on >= 0 and shows N/A, and metrics_api
    // normalizes any non-positive value to -1 on the way out, so a lying
    // "0 MHz" can never reach the window, the dashboard or the jsonl log.
    double      gpuFreqMhz      = -1.0;
    // Maximum core / VRAM clock in MHz the driver reports for this card; the
    // Freq and Mem Freq charts take their fixed Y scale from it when known, so
    // an idle flatline sits near the bottom and a boost spike is read against
    // the full range of the silicon. NVIDIA: nvmlDeviceGetMaxClockInfo, present
    // since the first NVML versions. Intel on Linux: the DRM gt_max_freq_mhz
    // attribute (core only). ADL's ADLOD6CurrentStatus carries no max-clock
    // field and neither the NVAPI nor the IGCL path has a verified source, so
    // those stay -1 and the charts remain auto-scaled there.
    double      gpuFreqMaxMhz   = -1.0;
    double      vramFreqMaxMhz  = -1.0;
    uint64_t    vramTotalBytes  = 0;     // Total VRAM
    uint64_t    vramUsedBytes   = 0;     // Used VRAM
    double      vramLoadPercent = 0.0;   // VRAM usage percentage
    double      vramFreqMhz     = -1.0;  // Current VRAM frequency in MHz, -1 = N/A
    double      temperature     = -1.0;  // GPU temp in Celsius, -1.0 means N/A
    int         fanRpm          = -1;    // Fan speed in RPM, -1 means N/A (0 = stopped)
    double      fanPercent      = -1.0;  // Fan speed in percent [0,100], -1.0 = N/A
    // Upper tachometer bound of this card reported by the driver. Only AMD/ADL
    // exposes it (ADLFanSpeedInfo.iMaxRPM); NVIDIA has no RPM maximum in NVML
    // or NVAPI, so this stays -1 there and the charts use the shared 3000 RPM
    // scale. hwmon fanN_max is deliberately not used: it is an alarm threshold,
    // not a rated fan speed.
    int         fanMaxRpm       = -1;    // Maximum fan speed in RPM, -1 means N/A
    double      powerWatts      = -1.0;  // Current GPU power draw in watts, -1.0 = N/A
    double      powerLimitWatts = -1.0;  // Maximum GPU power limit in watts, -1.0 = N/A
    // CUDA device index as enumerated by the CUDA driver API - the numbering
    // LM Studio / llama.cpp (cudaGetDeviceCount) uses. -1 when the card is
    // not a CUDA device or the driver did not expose the mapping.
    int         cudaIndex       = -1;
};

class AmdMonitor; // Forward declaration, defined in amd_monitor.h
class IntelMonitor; // Forward declaration, defined in intel_monitor.h

// Collects GPU metrics for all GPUs (NVIDIA via NVML/NVAPI, AMD via ADL,
// Intel via IGCL/DXGI on Windows and via i915-xe sysfs on Linux).
// Primary source: NVML (nvml.dll on Windows, libnvidia-ml.so on Linux).
// Fallback: NVAPI (nvapi64.dll on Windows) - Windows only.
// AMD support: ADL (atiadlxx.dll on Windows).
// Dynamically loads libraries - falls back to empty list if unavailable.
class GpuMonitor : public MetricsCollector
{
public:
    GpuMonitor();
    ~GpuMonitor() override;

    // Get current GPU metrics (thread-safe copy).
    std::vector<GpuMetrics> GetMetrics();

    // Returns true if NVML/NVAPI was successfully loaded and at least one GPU found.
    bool IsAvailable() const;

protected:
    void Collect() override;

#ifdef PLATFORM_WINDOWS
private:
    // NVML function pointer types (C ABI, exported directly from nvml.dll).
    using FnNvmlInit                    = int (__cdecl*)();
    using FnNvmlShutdown                = int (__cdecl*)();
    using FnNvmlDeviceGetCount          = int (__cdecl*)(unsigned int*);
    using FnNvmlDeviceGetHandleByIndex  = int (__cdecl*)(unsigned int, void**);
    using FnNvmlDeviceGetName           = int (__cdecl*)(void*, char*, unsigned int);
    using FnNvmlDeviceGetUtilizationRates = int (__cdecl*)(void*, void*);
    using FnNvmlDeviceGetMemoryInfo     = int (__cdecl*)(void*, void*);
    using FnNvmlDeviceGetTemperature    = int (__cdecl*)(void*, unsigned int, unsigned int*);
    using FnNvmlDeviceGetClockInfo      = int (__cdecl*)(void*, unsigned int, unsigned int*);
    // nvmlDeviceGetMaxClockInfo: same signature as the call above, the maximum
    // clock of the given domain. Drives the fixed Freq chart scale.
    using FnNvmlDeviceGetMaxClockInfo   = int (__cdecl*)(void*, unsigned int, unsigned int*);
    using FnNvmlDeviceGetFanSpeed       = int (__cdecl*)(void*, unsigned int*);
    // nvmlDeviceGetFanSpeedRPM, added in NVML 12.4 (driver branch R550 and
    // newer): the argument is nvmlFanSpeedInfo_v1 (fan index in, RPM out).
    // Missing on older drivers, so the pointer is optional.
    using FnNvmlDeviceGetFanSpeedRPM    = int (__cdecl*)(void*, void*);
    using FnNvmlDeviceGetPowerUsage     = int (__cdecl*)(void*, unsigned int*);
    using FnNvmlDeviceGetPowerLimit     = int (__cdecl*)(void*, unsigned int*);

    // NVAPI function pointer types.
    using FnNvAPI_Initialize           = int (__cdecl*)();
    using FnNvAPI_EnumPhysicalGpus     = int (__cdecl*)(void**, unsigned int*);
    // NvAPI_GPU_GetFullName(handle, char name[NVAPI_MAX_GPU_FULL_NAME_LEN=100]).
    using FnNvAPI_GPU_GetFullName      = int (__cdecl*)(void*, char*);
    using FnNvAPI_GPU_GetDynamicPstatesInfoEx = int (__cdecl*)(void*, void*);
    using FnNvAPI_GPU_GetMemoryInfo    = int (__cdecl*)(void*, void*);
    using FnNvAPI_GPU_GetThermalSettings = int (__cdecl*)(void*, unsigned int, void*);
    using FnNvAPI_GPU_GetAllClockFrequencies = int (__cdecl*)(void*, void*);
    // NvAPI_GPU_GetTachReading: current fan tachometer in RPM. Only source of
    // NVIDIA RPM on drivers whose NVML is too old for nvmlDeviceGetFanSpeedRPM.
    using FnNvAPI_GPU_GetTachReading   = int (__cdecl*)(void*, unsigned int*);
    using FnNvAPI_Unload               = int (__cdecl*)();

    HMODULE                            m_hNvApi  = nullptr;
    HMODULE                            m_hNvml   = nullptr;
    FnNvmlInit                         m_fnNvmlInit          = nullptr;
    FnNvmlShutdown                     m_fnNvmlShutdown      = nullptr;
    FnNvmlDeviceGetCount               m_fnNvmlGetCount      = nullptr;
    FnNvmlDeviceGetHandleByIndex       m_fnNvmlGetHandle     = nullptr;
    FnNvmlDeviceGetName                m_fnNvmlGetName       = nullptr;
    FnNvmlDeviceGetUtilizationRates    m_fnNvmlGetUsage      = nullptr;
    FnNvmlDeviceGetMemoryInfo          m_fnNvmlGetMemory     = nullptr;
    FnNvmlDeviceGetTemperature         m_fnNvmlGetTemp       = nullptr;
    FnNvmlDeviceGetClockInfo           m_fnNvmlGetClock      = nullptr;
    FnNvmlDeviceGetMaxClockInfo        m_fnNvmlGetMaxClock   = nullptr;
    FnNvmlDeviceGetFanSpeed            m_fnNvmlGetFan        = nullptr;
    FnNvmlDeviceGetFanSpeedRPM         m_fnNvmlGetFanRpm     = nullptr;
    FnNvmlDeviceGetPowerUsage          m_fnNvmlGetPower      = nullptr;
    FnNvmlDeviceGetPowerLimit          m_fnNvmlGetPowerLimit = nullptr;
    FnNvAPI_Initialize                 m_fnInitialize       = nullptr;
    FnNvAPI_EnumPhysicalGpus           m_fnEnumPhysicalGpus = nullptr;
    FnNvAPI_GPU_GetFullName            m_fnGetFullName      = nullptr;
    FnNvAPI_GPU_GetDynamicPstatesInfoEx m_fnGetDynamicPstatesInfoEx = nullptr;
    FnNvAPI_GPU_GetMemoryInfo          m_fnGetMemoryInfo    = nullptr;
    FnNvAPI_GPU_GetThermalSettings     m_fnGetThermalSettings = nullptr;
    FnNvAPI_GPU_GetAllClockFrequencies m_fnGetAllClockFrequencies = nullptr;
    FnNvAPI_GPU_GetTachReading         m_fnGetTachReading    = nullptr;
    FnNvAPI_Unload                     m_fnUnload           = nullptr;
    bool                               m_initialized       = false;  // true only after successful NVAPI_Initialize.
    // One-shot NVAPI diagnostics: return codes of individual calls are printed
    // only in the first collection cycle. The flag is written and read only by
    // the collector thread (Collect calls CollectNvApi in sequence), no mutex needed.
    bool                               m_nvapiDiagLogged   = false;

    bool LoadNvml();
    void FreeNvml();
    /// NVML metrics for all GPUs: the result is appended to out. The list is
    /// published (replaced as a whole) only in Collect().
    void CollectNvml(std::vector<GpuMetrics>& out);

    bool LoadNvApi();
    void FreeNvApi();
    /// NVAPI metrics for all GPUs: the result is appended to out.
    void CollectNvApi(std::vector<GpuMetrics>& out);
#else
private:
    // Linux: only NVML via dlopen (no NVAPI).
    using FnInit            = int (*)();
    using FnShutdown        = int (*)();
    using FnGetCount        = int (*)(unsigned int*);
    using FnGetHandle       = int (*)(unsigned int, void**);
    using FnGetName         = int (*)(void*, char*, unsigned int);
    using FnGetUsage        = int (*)(void*, void*);
    using FnGetMemory       = int (*)(void*, void*);
    using FnGetTemp         = int (*)(void*, unsigned int, unsigned int*);
    using FnGetClock        = int (*)(void*, unsigned int, unsigned int*);
    // nvmlDeviceGetMaxClockInfo, same signature; the fixed Freq chart scale.
    using FnGetMaxClock     = int (*)(void*, unsigned int, unsigned int*);
    using FnGetFan          = int (*)(void*, unsigned int*);
    // nvmlDeviceGetFanSpeedRPM (NVML 12.4+, optional symbol), see the Windows
    // declaration: the argument is nvmlFanSpeedInfo_v1.
    using FnGetFanRpm       = int (*)(void*, void*);
    using FnGetPower        = int (*)(void*, unsigned int*);
    using FnGetPowerLimit   = int (*)(void*, unsigned int*);

    void*  m_hNvml   = nullptr;
    FnInit       m_fnInit          = nullptr;
    FnShutdown   m_fnShutdown      = nullptr;
    FnGetCount   m_fnGetCount      = nullptr;
    FnGetHandle  m_fnGetHandle     = nullptr;
    FnGetName    m_fnGetName       = nullptr;
    FnGetUsage   m_fnGetUsage      = nullptr;
    FnGetMemory  m_fnGetMemory     = nullptr;
    FnGetTemp    m_fnGetTemp       = nullptr;
    FnGetClock   m_fnGetClock      = nullptr;
    FnGetMaxClock m_fnGetMaxClock  = nullptr;
    FnGetFan     m_fnGetFan        = nullptr;
    FnGetFanRpm  m_fnGetFanRpm     = nullptr;
    FnGetPower   m_fnGetPower      = nullptr;
    FnGetPowerLimit m_fnGetPowerLimit = nullptr;

    bool LoadNvml();
    void FreeNvml();
    /// NVML metrics for all GPUs: the result is appended to out. The list is
    /// published (replaced as a whole) only in Collect().
    void CollectNvml(std::vector<GpuMetrics>& out);
#endif

    // CUDA index labels. LM Studio / llama.cpp number NVIDIA GPUs by the
    // cudaGetDeviceCount order of the CUDA runtime, which is the CUDA driver's
    // own device enumeration - exposed directly by the driver through
    // nvcuda.dll / libcuda.so.1 (CUDA driver API), no toolkit needed. That
    // order is NOT the PCI/NVML order (the driver sorts by its own
    // performance heuristic), so the indices must be read from the CUDA
    // driver and matched to the NVML/NVAPI rows by device name.
    struct CudaDev { std::string name; int index; };
    std::vector<CudaDev> m_cudaDevs;
    bool  m_cudaProbed = false;
    void* m_hCuda      = nullptr;   // HMODULE (Windows) or dlopen handle (Linux)
    void ProbeCudaDevices();
    void ApplyCudaIndices(std::vector<GpuMetrics>& gpus);

    std::vector<GpuMetrics> m_metrics;
    bool                    m_available     = false; // NVAPI available (Win) or last probe result
    bool                    m_nvvmAvailable = false; // NVML available

    // AMD GPU monitor - lifetime managed with GpuMonitor to avoid repeated
    // ADL/driver handle init on every poll.
    AmdMonitor* m_amdMonitor = nullptr;

    // Intel GPU monitor - same reasoning: IGCL init (ctlInit with Level Zero)
    // and the sensor handle enumeration are done once, not on every poll.
    IntelMonitor* m_intelMonitor = nullptr;
};

#endif // GPU_MONITOR_H
