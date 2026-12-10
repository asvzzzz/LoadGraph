#ifdef PLATFORM_WINDOWS
#include <winsock2.h>
#endif
#include "gpu_monitor.h"
#include "amd_monitor.h"
#include "intel_monitor.h"
#include "power_table.h"
#include "logger.h"
#include <cstdio>
#include <algorithm>

// NVAPI function IDs (publicly documented).
static const unsigned int NVAPI_INITIALIZE_ID                = 0x0150E828;
static const unsigned int NVAPI_ENUM_PHYSICAL_GPUS_ID        = 0xE5AC921F;
static const unsigned int NVAPI_GPU_GET_FULL_NAME_ID         = 0xCEEE8E9F;
// IDs from nvapi_interface.h (NVIDIA/nvapi repo, Sep 2 2026).
static const unsigned int NVAPI_GPU_GET_DYNAMIC_PSTATES_EX_ID = 0x60DED2ED;
// Note: NvAPI_GPU_GetUsages (0x189A1FDF) is not supported on modern drivers -
// GPU load is read via NvAPI_GPU_GetDynamicPstatesInfoEx instead.
static const unsigned int NVAPI_GPU_GET_MEMORY_INFO_ID       = 0x07F9B368;
static const unsigned int NVAPI_GPU_GET_THERMAL_SETTINGS_ID  = 0xE3640A56;
static const unsigned int NVAPI_GPU_GET_ALL_CLOCK_FREQS_ID   = 0xDCB616C3;
static const unsigned int NVAPI_GPU_GET_TACH_READING_ID      = 0x5F608315;
static const unsigned int NVAPI_UNLOAD_ID                    = 0xD22BDD7E;

// NVAPI struct definitions (minimal, for dynamic loading).
// Sizes and layouts taken from nvapi.h (R550+). Passing wrong sizes causes
// INVALID_ARGUMENT or stack corruption.
// NVAPI standard: version in the HIGH 16 bits is the structure SIZE and the
// LOW 16 bits are the version number (nvapi.h: MAKE_NVAPI_VERSION(type, ver)
// = sizeof(type) << 16 | ver).  The driver compares the whole field against
// its own, so a reversed encoding is rejected with
// NVAPI_INCOMPATIBLE_STRUCT_VERSION and the call silently fails.
#define MAKE_NVAPI_VERSION(sz, ver) \
    ((static_cast<unsigned int>(sz) << 16) | (static_cast<unsigned int>(ver)))

// Match nvapi.h: #pragma pack(push,8). All fields here are NvU32 / int, so
// default alignment already matches pack(1) for these structs - but we must
// not override the driver's expectation.
#pragma pack(push, 8)

static const unsigned int NVAPI_MAX_GPU_PUBLIC_CLOCKS = 32;

// NV_DISPLAY_DRIVER_MEMORY_INFO_V1 - sizeof = 20 bytes, VER = 1.
// Official layout from nvapi_lite_common.h (NVIDIA/nvapi, Sep 2026).
// No "reserved" field exists in any version. All size fields are in KB.
struct NvMemoryInfo
{
    unsigned int version;                          // offset 0x00
    unsigned int dedicatedVideoMemory;             // offset 0x04, VRAM size in KB
    unsigned int availableDedicatedVideoMemory;    // offset 0x08, free VRAM in KB
    unsigned int systemVideoMemory;                // offset 0x0C
    unsigned int sharedSystemMemory;               // offset 0x10
};

// NV_GPU_DYNAMIC_PSTATES_INFO_EX - sizeof = 72 bytes, VER = 1
// (nvapi.h: version + flags + 8 entries of { bIsPresent:1, reserved:31,
// percentage(u32) } - the percentage is a full 32-bit field, not a byte).
struct NvDynamicPstatesInfoEx
{
    unsigned int version;
    unsigned int flags;
    struct {
        unsigned int bIsPresent : 1;
        unsigned int reserved   : 31;
        unsigned int percentage;                   // percent busy in the last second
    } utilization[8];
};

// NV_GPU_THERMAL_SETTINGS_V2 - sizeof = 68 bytes, VER = 2.
// Field names differ from V1: defaultMinTemp/defaultMaxTemp/currentTemp (not
// defaultTarget/currentTemperature).
struct NvThermalSettings
{
    unsigned int version;
    unsigned int count;
    struct {
        unsigned int controller;
        int          defaultMinTemp;
        int          defaultMaxTemp;
        int          currentTemp;
        unsigned int target;
    } sensor[3];
};

// NV_GPU_CLOCK_FREQUENCIES_V2 - sizeof = 264 bytes, VER = 2 (nvapi.h).
// version + one word { ClockType:4 (0 = current freq), reserved:20,
// reserved1:8 } + 32 domains of { bIsPresent:1, reserved:31, frequency(u32,
// kHz) }.  A packed one-word-per-domain entry is NOT the SDK layout: the
// frequency is a separate 32-bit field, which makes every domain 8 bytes.
struct NvClockFrequencies
{
    unsigned int version;
    unsigned int clockTypeAndReserved;             // ClockType:4 = 0 (current), rest 0
    struct {
        unsigned int bIsPresent : 1;
        unsigned int reserved   : 31;
        unsigned int frequency;                    // kHz
    } domain[NVAPI_MAX_GPU_PUBLIC_CLOCKS];
};

// Verify struct sizes match nvapi.h R550+ to prevent silent regressions.
static_assert(sizeof(NvMemoryInfo)              == 20,  "NvMemoryInfo V1 size");
static_assert(sizeof(NvDynamicPstatesInfoEx)    == 72,  "NvDynamicPstatesInfoEx size");
static_assert(sizeof(NvThermalSettings)         == 68,  "NvThermalSettings size");
static_assert(sizeof(NvClockFrequencies)        == 264, "NvClockFrequencies V2 size");

#pragma pack(pop)

static const unsigned int NVAPI_MAX_GPUS = 64;
static const unsigned int NVAPI_CLOCK_DOMAIN_GPU = 0;
static const unsigned int NVAPI_CLOCK_DOMAIN_MEM = 4;

// NVAPI status codes
static const int NVAPI_OK = 0;

// NVML status code.
static const int NVML_SUCCESS = 0;

// NVML constants.
static const unsigned int NVML_TEMPERATURE_GPU = 0;
static const unsigned int NVML_CLOCK_GRAPHICS  = 0;
static const unsigned int NVML_CLOCK_SM        = 1;
static const unsigned int NVML_CLOCK_MEM       = 2;

// NVML utilization structure (gpu + memory busy percentage).
struct NvmlUtilization
{
    unsigned int gpu;
    unsigned int memory;
};

// NVML memory info structure (bytes).
struct NvmlMemory
{
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

// NVML nvmlFanSpeedInfo_v1 (nvml.h): fan index in, RPM out. The version field
// is NVML_STRUCT_VERSION(FanSpeedInfo, 1) = size | (version << 24).
struct NvmlFanSpeedInfo
{
    unsigned int version;
    unsigned int fan;
    unsigned int speed;
};

static const unsigned int NVML_FANSPEED_INFO_V1 =
    static_cast<unsigned int>(sizeof(NvmlFanSpeedInfo)) | (1u << 24);

// Type of nvapi_QueryInterface.
using FnNvAPI_QueryInterface = void* (__cdecl*)(unsigned int interfaceId);

GpuMonitor::GpuMonitor()
    : m_amdMonitor(nullptr)
    , m_intelMonitor(nullptr)
{
    // Try NVML first - it is the primary metrics source.
    m_nvvmAvailable = LoadNvml();
    if (m_nvvmAvailable)
    {
        LOGI("NVML loaded OK, will be used as primary GPU source.");
    }
    else
    {
        LOGI("NVML not available, falling back to NVAPI.");
    }

    // Always try NVAPI too - used for GPU names as fallback and for GPUs
    // that NVML might miss (e.g. MUX-less laptops are not a concern here).
    m_available = LoadNvApi();
    if (m_available)
        LOGI("NVAPI loaded OK, GPUs will be enumerated.");
    else
        LOGI("NVAPI load FAILED.");

    // Initialize AMD monitor once - lifetime managed with GpuMonitor.
    m_amdMonitor = new AmdMonitor();
    if (m_amdMonitor && m_amdMonitor->IsAvailable())
        LOGI("AMD GPU monitor initialized.");

    // Intel monitor: IGCL (ControlLib.dll) + DXGI on Windows. No Intel GPU or
    // no Intel driver means the monitor reports itself unavailable.
    m_intelMonitor = new IntelMonitor();
    if (m_intelMonitor && m_intelMonitor->IsAvailable())
        LOGI("Intel GPU monitor initialized.");

    if (!m_nvvmAvailable && !m_available &&
        !(m_amdMonitor && m_amdMonitor->IsAvailable()) &&
        !(m_intelMonitor && m_intelMonitor->IsAvailable()))
        LOGI("No GPU metrics source available.");
}

GpuMonitor::~GpuMonitor()
{
    delete m_amdMonitor;
    m_amdMonitor = nullptr;
    delete m_intelMonitor;
    m_intelMonitor = nullptr;
    FreeNvml();
    FreeNvApi();
    if (m_hCuda)
    {
        FreeLibrary(static_cast<HMODULE>(m_hCuda));
        m_hCuda = nullptr;
    }
}

std::vector<GpuMetrics> GpuMonitor::GetMetrics()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_metrics;
}

bool GpuMonitor::IsAvailable() const
{
    // Availability = NVIDIA (NVML/NVAPI) OR AMD OR Intel. Otherwise, on a
    // machine with no NVIDIA GPU the whole GPU block is hidden even when ADL
    // or IGCL found a card.
    return m_nvvmAvailable || m_available ||
           (m_amdMonitor && m_amdMonitor->IsAvailable()) ||
           (m_intelMonitor && m_intelMonitor->IsAvailable());
}

void GpuMonitor::Collect()
{
    // Metrics are collected into a local vector and published with a single
    // swap under the mutex. Earlier the list was cleared first and only then
    // filled by the slow NVML/NVAPI/ADL polling: a reader (UI at startup or
    // the HTTP endpoint) landed in that window and saw an empty list, so the
    // GUI might not create the GPU panels at all. A local vector also rules
    // out accumulating duplicates on the AMD append (fresh list every cycle).
    std::vector<GpuMetrics> collected;

    // Primary source: NVML.
    if (m_nvvmAvailable)
    {
        CollectNvml(collected);
    }
    else if (m_available)
    {
        // Fallback: NVAPI.
        CollectNvApi(collected);
    }

    // Merge AMD GPU metrics (if any).
    if (m_amdMonitor && m_amdMonitor->IsAvailable())
    {
        std::vector<GpuMetrics> amdMetrics = m_amdMonitor->GetMetrics();
        collected.insert(collected.end(),
                         std::make_move_iterator(amdMetrics.begin()),
                         std::make_move_iterator(amdMetrics.end()));
    }

    // Merge Intel GPU metrics (if any).
    if (m_intelMonitor && m_intelMonitor->IsAvailable())
    {
        std::vector<GpuMetrics> intelMetrics = m_intelMonitor->GetMetrics();
        collected.insert(collected.end(),
                         std::make_move_iterator(intelMetrics.begin()),
                         std::make_move_iterator(intelMetrics.end()));
    }

    // CUDA index labels: enumerate once through the CUDA driver API, then map
    // the result onto the rows collected above. Done here, before the publish,
    // so every reader (GUI/TTY/web/jsonl) sees the same labels.
    if (!m_cudaProbed && !collected.empty())
        ProbeCudaDevices();
    ApplyCudaIndices(collected);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_metrics.swap(collected);
}

// ============================================================================
// CUDA driver enumeration. nvcuda.dll ships with the graphics driver, so no
// CUDA toolkit is required; the device order it exposes is exactly the order
// cudaGetDeviceCount (and therefore LM Studio / llama.cpp) uses. Machines
// without the NVIDIA driver simply keep cudaIndex = -1 and the UI omits the
// label.
// ============================================================================
void GpuMonitor::ProbeCudaDevices()
{
    m_cudaProbed = true;

    if (!m_hCuda)
    {
        // System directory only (search-order hijack defense), plain fallback
        // for OS builds that reject the flags (see LoadNvml).
        m_hCuda = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m_hCuda && GetLastError() == ERROR_INVALID_PARAMETER)
            m_hCuda = LoadLibraryW(L"nvcuda.dll");
    }
    if (!m_hCuda)
    {
        LOGI("nvcuda.dll not found - CUDA index labels disabled.");
        return;
    }

    // CUDA driver API, C ABI: CUcontext/CUdevice are plain ints in the
    // 64-bit ABI, CUresult 0 means success.
    typedef int (__cdecl* FnCuInit)(unsigned int);
    typedef int (__cdecl* FnCuDeviceGetCount)(int*);
    typedef int (__cdecl* FnCuDeviceGet)(int*, int);
    typedef int (__cdecl* FnCuDeviceGetName)(char*, int, int);

    const HMODULE h = static_cast<HMODULE>(m_hCuda);
    const FnCuInit           cuInit           = reinterpret_cast<FnCuInit>(GetProcAddress(h, "cuInit"));
    const FnCuDeviceGetCount cuDeviceGetCount = reinterpret_cast<FnCuDeviceGetCount>(GetProcAddress(h, "cuDeviceGetCount"));
    const FnCuDeviceGet      cuDeviceGet      = reinterpret_cast<FnCuDeviceGet>(GetProcAddress(h, "cuDeviceGet"));
    const FnCuDeviceGetName  cuDeviceGetName  = reinterpret_cast<FnCuDeviceGetName>(GetProcAddress(h, "cuDeviceGetName"));

    if (!cuInit || !cuDeviceGetCount || !cuDeviceGet || !cuDeviceGetName)
    {
        LOGI("nvcuda.dll lacks cuInit/cuDevice* - CUDA index labels disabled.");
        return;
    }
    if (cuInit(0) != 0)
    {
        LOGI("cuInit failed (CUDA driver not ready) - CUDA index labels disabled.");
        return;
    }

    int count = 0;
    if (cuDeviceGetCount(&count) != 0 || count <= 0)
        return;
    if (count > 64)
        count = 64;                    // sanity cap, no real system has more

    m_cudaDevs.reserve(static_cast<size_t>(count));
    for (int j = 0; j < count; ++j)
    {
        int dev = -1;
        if (cuDeviceGet(&dev, j) != 0)
            continue;
        char nm[128] = {};
        if (cuDeviceGetName(nm, static_cast<int>(sizeof(nm)), dev) != 0)
            continue;
        m_cudaDevs.push_back(CudaDev{ nm, j });
    }
    LOGI("CUDA driver enumeration: %d device(s) in cudaGetDeviceCount order.",
         static_cast<int>(m_cudaDevs.size()));
}

// Case-insensitive exact compare: the driver hands the same model string to
// NVML, NVAPI and CUDA, so a name match is reliable.
static bool NameEqualsNoCase(const std::string& a, const std::string& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const char la = (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca + 32) : a[i];
        const char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb + 32) : b[i];
        if (la != lb) return false;
    }
    return true;
}

void GpuMonitor::ApplyCudaIndices(std::vector<GpuMetrics>& gpus)
{
    if (m_cudaDevs.empty())
        return;

    // Match by name; duplicates (two identical models) consume the CUDA
    // entries in enumeration order - indistinguishable cards, best effort.
    std::vector<bool> used(m_cudaDevs.size(), false);
    for (GpuMetrics& g : gpus)
    {
        for (size_t k = 0; k < m_cudaDevs.size(); ++k)
        {
            if (!used[k] && NameEqualsNoCase(g.name, m_cudaDevs[k].name))
            {
                g.cudaIndex = m_cudaDevs[k].index;
                used[k]      = true;
                break;
            }
        }
    }
}

void GpuMonitor::CollectNvApi(std::vector<GpuMetrics>& out)
{
    // Enumerate GPUs.
    void* hGpus[NVAPI_MAX_GPUS] = {};
    unsigned int count = NVAPI_MAX_GPUS;
    int ret = m_fnEnumPhysicalGpus(hGpus, &count);
    if (ret != NVAPI_OK || count == 0)
        return;

    out.reserve(out.size() + count);

    // One-shot diagnostics flag: the first cycle logs the NVAPI return codes,
    // later cycles stay silent, otherwise the log grows by 2+ lines every second.
    const bool diag = !m_nvapiDiagLogged;

    for (unsigned int i = 0; i < count; ++i)
    {
        GpuMetrics meta{};

        // GPU name. nvapi_QueryInterface may legally return NULL for optional
        // interfaces, so check the pointer like for every other NVAPI call.
        char szName[256] = {};
        if (m_fnGetFullName && m_fnGetFullName(hGpus[i], szName) == NVAPI_OK)
            meta.name = szName;
        else
            meta.name = "GPU " + std::to_string(i);

        // GPU load via dynamic pstates. The percentage is a plain 32-bit field
        // (percent of the last second); values above 100 would mean a driver
        // glitch, so they are dropped instead of published.
        if (m_fnGetDynamicPstatesInfoEx)
        {
            NvDynamicPstatesInfoEx pstates{};
            pstates.version = MAKE_NVAPI_VERSION(sizeof(pstates), 1);
            if (m_fnGetDynamicPstatesInfoEx(hGpus[i], &pstates) == NVAPI_OK &&
                pstates.utilization[0].bIsPresent &&
                pstates.utilization[0].percentage <= 100u)
                meta.loadPercent =
                    static_cast<double>(pstates.utilization[0].percentage);
        }

        // Memory info. NV_DISPLAY_DRIVER_MEMORY_INFO_V1 (20 bytes, VER=1).
        // All size fields are in KB - convert to bytes. For cards > 4 GB the
        // U32 wraps; NVML is the accurate source - this path is a fallback only.
        // Return codes are printed only in the first cycle: at one poll per
        // second such lines turn the log into an endless stream.
        if (m_fnGetMemoryInfo)
        {
            NvMemoryInfo memInfo{};
            memInfo.version = MAKE_NVAPI_VERSION(sizeof(memInfo), 1);
            int rcMi = m_fnGetMemoryInfo(hGpus[i], &memInfo);
            if (diag)
            {
                LOGI("NvAPI_GPU_GetMemoryInfo gpu%u rc=%d vramKB=%u availKB=%u",
                     i, rcMi, memInfo.dedicatedVideoMemory,
                     memInfo.availableDedicatedVideoMemory);
            }
            if (rcMi == NVAPI_OK)
            {
                // dedicatedVideoMemory and availableDedicatedVideoMemory are in KB.
                meta.vramTotalBytes  = static_cast<uint64_t>(
                    memInfo.dedicatedVideoMemory) * 1024ULL;
                const uint64_t availBytes =
                    static_cast<uint64_t>(memInfo.availableDedicatedVideoMemory) * 1024ULL;
                meta.vramUsedBytes   = (meta.vramTotalBytes >= availBytes)
                    ? (meta.vramTotalBytes - availBytes) : 0;
                meta.vramLoadPercent = (meta.vramTotalBytes > 0)
                    ? (static_cast<double>(meta.vramUsedBytes) /
                       static_cast<double>(meta.vramTotalBytes) * 100.0) : 0.0;
            }
        }

        // Thermal settings. currentTemp is int (not float).
        if (m_fnGetThermalSettings)
        {
            NvThermalSettings thermal{};
            thermal.version = MAKE_NVAPI_VERSION(sizeof(thermal), 2);
            if (m_fnGetThermalSettings(hGpus[i], 0 /* GPU */, &thermal) == NVAPI_OK &&
                thermal.count > 0)
                meta.temperature = static_cast<double>(thermal.sensor[0].currentTemp);
        }

        // Fan tachometer in RPM. NVAPI has no cooler/fan-percentage interface,
        // so this fallback path can only report RPM (and no RPM maximum); many
        // GeForce models answer NOT_SUPPORTED, which is why NVML is primary.
        if (m_fnGetTachReading)
        {
            unsigned int rpm = 0;
            int rcTach = m_fnGetTachReading(hGpus[i], &rpm);
            if (diag)
                LOGI("NvAPI_GPU_GetTachReading gpu%u rc=%d rpm=%u", i, rcTach, rpm);
            if (rcTach == NVAPI_OK && rpm < 30000u)
                meta.fanRpm = static_cast<int>(rpm);
        }

        // Clock frequencies (V2 layout). bIsPresent is a bit-field, frequency
        // is the 31-bit kHz value right in it. unit = 0 requests current clocks.
        // The NVAPI path has no verified max-clock call, so gpuFreqMaxMhz /
        // vramFreqMaxMhz stay -1 here and the Freq charts auto-scale.
        if (m_fnGetAllClockFrequencies)
        {
            NvClockFrequencies clocks{};
            clocks.version = MAKE_NVAPI_VERSION(sizeof(clocks), 2);
            clocks.clockTypeAndReserved = 0;  // ClockType 0 = current frequency
            int rcClk = m_fnGetAllClockFrequencies(hGpus[i], &clocks);
            if (diag)
                LOGI("NvAPI_GPU_GetAllClockFrequencies gpu%u rc=%d", i, rcClk);
            if (rcClk == NVAPI_OK)
            {
                if (clocks.domain[NVAPI_CLOCK_DOMAIN_GPU].bIsPresent &&
                    clocks.domain[NVAPI_CLOCK_DOMAIN_GPU].frequency > 0u)
                    meta.gpuFreqMhz =
                        clocks.domain[NVAPI_CLOCK_DOMAIN_GPU].frequency / 1000.0;
                if (clocks.domain[NVAPI_CLOCK_DOMAIN_MEM].bIsPresent &&
                    clocks.domain[NVAPI_CLOCK_DOMAIN_MEM].frequency > 0u)
                    meta.vramFreqMhz =
                        clocks.domain[NVAPI_CLOCK_DOMAIN_MEM].frequency / 1000.0;
            }
        }

        out.push_back(meta);
    }

    // NVAPI diagnostics are done: the collection cycle prints nothing further so
    // the log does not grow by 2+ lines per second (idle mode next to an LLM).
    m_nvapiDiagLogged = true;
}

// Collect metrics from NVML for all devices.
// Runs only on the collector thread; NVML was initialized in constructor
// on the main thread - nvmlInit/nvmlShutdown are never called concurrently.
void GpuMonitor::CollectNvml(std::vector<GpuMetrics>& out)
{
    if (!m_fnNvmlGetCount || !m_fnNvmlGetHandle)
        return;

    unsigned int count = 0;
    int ret = m_fnNvmlGetCount(&count);
    if (ret != NVML_SUCCESS || count == 0)
        return;

    out.reserve(out.size() + count);

    for (unsigned int i = 0; i < count; ++i)
    {
        void* hDevice = nullptr;
        if (m_fnNvmlGetHandle(i, &hDevice) != NVML_SUCCESS || !hDevice)
            continue;

        GpuMetrics meta{};

        // GPU name.
        char szName[256] = {};
        if (m_fnNvmlGetName && m_fnNvmlGetName(hDevice, szName, sizeof(szName)) == NVML_SUCCESS)
            meta.name = szName;
        else
            meta.name = "GPU " + std::to_string(i);

        // GPU + memory controller utilization (percent busy).
        if (m_fnNvmlGetUsage)
        {
            NvmlUtilization util{};
            if (m_fnNvmlGetUsage(hDevice, &util) == NVML_SUCCESS)
                meta.loadPercent = static_cast<double>(util.gpu);
        }

        // VRAM: total / used / load percent.
        if (m_fnNvmlGetMemory)
        {
            NvmlMemory mem{};
            if (m_fnNvmlGetMemory(hDevice, &mem) == NVML_SUCCESS)
            {
                meta.vramTotalBytes = mem.used + mem.free;
                meta.vramUsedBytes  = mem.used;
                if (meta.vramTotalBytes > 0)
                {
                    meta.vramLoadPercent = static_cast<double>(mem.used) /
                                            static_cast<double>(meta.vramTotalBytes) * 100.0;
                }
            }
        }

        // GPU temperature.
        if (m_fnNvmlGetTemp)
        {
            unsigned int tempC = 0;
            if (m_fnNvmlGetTemp(hDevice, NVML_TEMPERATURE_GPU, &tempC) == NVML_SUCCESS)
                meta.temperature = static_cast<double>(tempC);
        }

        // Core clock. nvmlDeviceGetClockInfo returns MHz (not kHz).
        if (m_fnNvmlGetClock)
        {
            unsigned int mhz = 0;
            if (m_fnNvmlGetClock(hDevice, NVML_CLOCK_GRAPHICS, &mhz) == NVML_SUCCESS)
                meta.gpuFreqMhz = static_cast<double>(mhz);

            mhz = 0;
            if (m_fnNvmlGetClock(hDevice, NVML_CLOCK_MEM, &mhz) == NVML_SUCCESS)
                meta.vramFreqMhz = static_cast<double>(mhz);
        }

        // Maximum clocks for the fixed Freq / Mem Freq chart scale. The symbol
        // has the same signature as the current-clock call and exists since the
        // first NVML versions, but stays optional like every other entry here.
        if (m_fnNvmlGetMaxClock)
        {
            unsigned int mhz = 0;
            if (m_fnNvmlGetMaxClock(hDevice, NVML_CLOCK_GRAPHICS, &mhz) == NVML_SUCCESS &&
                mhz > 0)
                meta.gpuFreqMaxMhz = static_cast<double>(mhz);

            mhz = 0;
            if (m_fnNvmlGetMaxClock(hDevice, NVML_CLOCK_MEM, &mhz) == NVML_SUCCESS &&
                mhz > 0)
                meta.vramFreqMaxMhz = static_cast<double>(mhz);
        }

        // Fan speed. The UI prefers RPM, which comes from
        // nvmlDeviceGetFanSpeedRPM (NVML 12.4 / driver R550 and newer); the
        // percent value of the older call stays as the fallback for drivers
        // that do not export the RPM symbol. NVML reports no RPM maximum
        // (nvmlDeviceGetMinMaxFanSpeed is a percentage limit), so fanMaxRpm
        // is left at -1 for NVIDIA cards.
        if (m_fnNvmlGetFanRpm)
        {
            NvmlFanSpeedInfo fanInfo{};
            fanInfo.version = NVML_FANSPEED_INFO_V1;
            fanInfo.fan     = 0;
            if (m_fnNvmlGetFanRpm(hDevice, &fanInfo) == NVML_SUCCESS &&
                fanInfo.speed < 30000u)
                meta.fanRpm = static_cast<int>(fanInfo.speed);
        }
        if (m_fnNvmlGetFan)
        {
            unsigned int fanPct = 0;
            if (m_fnNvmlGetFan(hDevice, &fanPct) == NVML_SUCCESS)
                meta.fanPercent = static_cast<double>(fanPct);
        }

        // Power draw in milliwatts -> convert to watts.
        if (m_fnNvmlGetPower)
        {
            unsigned int powerMw = 0;
            if (m_fnNvmlGetPower(hDevice, &powerMw) == NVML_SUCCESS)
                meta.powerWatts = static_cast<double>(powerMw) / 1000.0;
        }

        // Power management limit in milliwatts -> convert to watts.
        if (m_fnNvmlGetPowerLimit)
        {
            unsigned int limitMw = 0;
            if (m_fnNvmlGetPowerLimit(hDevice, &limitMw) == NVML_SUCCESS)
                meta.powerLimitWatts = static_cast<double>(limitMw) / 1000.0;
        }

        // Fallback: static TDP table when NVML does not expose the limit.
        if (meta.powerLimitWatts <= 0.0)
        {
            const uint32_t tdp = PowerTable::GetGpuTdp(meta.name);
            if (tdp > 0)
                meta.powerLimitWatts = static_cast<double>(tdp);
        }

        out.push_back(meta);
    }
}

// Dynamically load nvml.dll and resolve required entry points.
bool GpuMonitor::LoadNvml()
{
    // Search the system directory only: the application directory sits earlier
    // in the default search order, so a planted "nvml.dll" next to the exe
    // would inject arbitrary code. ERROR_INVALID_PARAMETER (87) means the OS
    // predates LOAD_LIBRARY_SEARCH_SYSTEM32 (unpatched Win7) - fall back then.
    m_hNvml = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m_hNvml && GetLastError() == ERROR_INVALID_PARAMETER)
        m_hNvml = LoadLibraryW(L"nvml.dll");
    if (!m_hNvml)
    {
        LOGI("nvml.dll not found ( GetLastError=%lu ).", GetLastError());
        return false;
    }
    LOGI("nvml.dll loaded: 0x%p", static_cast<void*>(m_hNvml));

    m_fnNvmlInit     = reinterpret_cast<FnNvmlInit>(GetProcAddress(m_hNvml, "nvmlInit_v2"));
    m_fnNvmlShutdown = reinterpret_cast<FnNvmlShutdown>(GetProcAddress(m_hNvml, "nvmlShutdown"));
    m_fnNvmlGetCount = reinterpret_cast<FnNvmlDeviceGetCount>(GetProcAddress(m_hNvml, "nvmlDeviceGetCount_v2"));
    m_fnNvmlGetHandle = reinterpret_cast<FnNvmlDeviceGetHandleByIndex>(GetProcAddress(m_hNvml, "nvmlDeviceGetHandleByIndex_v2"));
    m_fnNvmlGetName  = reinterpret_cast<FnNvmlDeviceGetName>(GetProcAddress(m_hNvml, "nvmlDeviceGetName"));
    m_fnNvmlGetUsage = reinterpret_cast<FnNvmlDeviceGetUtilizationRates>(GetProcAddress(m_hNvml, "nvmlDeviceGetUtilizationRates"));
    m_fnNvmlGetMemory = reinterpret_cast<FnNvmlDeviceGetMemoryInfo>(GetProcAddress(m_hNvml, "nvmlDeviceGetMemoryInfo"));
    m_fnNvmlGetTemp  = reinterpret_cast<FnNvmlDeviceGetTemperature>(GetProcAddress(m_hNvml, "nvmlDeviceGetTemperature"));
    m_fnNvmlGetClock = reinterpret_cast<FnNvmlDeviceGetClockInfo>(GetProcAddress(m_hNvml, "nvmlDeviceGetClockInfo"));
    m_fnNvmlGetMaxClock = reinterpret_cast<FnNvmlDeviceGetMaxClockInfo>(GetProcAddress(m_hNvml, "nvmlDeviceGetMaxClockInfo"));
    m_fnNvmlGetFan   = reinterpret_cast<FnNvmlDeviceGetFanSpeed>(GetProcAddress(m_hNvml, "nvmlDeviceGetFanSpeed"));
    // Optional: absent before NVML 12.4, the RPM chart then falls back to percent.
    m_fnNvmlGetFanRpm = reinterpret_cast<FnNvmlDeviceGetFanSpeedRPM>(GetProcAddress(m_hNvml, "nvmlDeviceGetFanSpeedRPM"));
    m_fnNvmlGetPower = reinterpret_cast<FnNvmlDeviceGetPowerUsage>(GetProcAddress(m_hNvml, "nvmlDeviceGetPowerUsage"));
    m_fnNvmlGetPowerLimit = reinterpret_cast<FnNvmlDeviceGetPowerLimit>(GetProcAddress(m_hNvml, "nvmlDeviceGetPowerManagementLimit"));

    LOGI("nvmlInit_v2=%p nvmlDeviceGetCount_v2=%p nvmlDeviceGetHandleByIndex_v2=%p",
         reinterpret_cast<void*>(m_fnNvmlInit),
         reinterpret_cast<void*>(m_fnNvmlGetCount),
         reinterpret_cast<void*>(m_fnNvmlGetHandle));
    LOGI("nvmlDeviceGetName=%p nvmlDeviceGetUtilizationRates=%p nvmlDeviceGetMemoryInfo=%p",
         reinterpret_cast<void*>(m_fnNvmlGetName),
         reinterpret_cast<void*>(m_fnNvmlGetUsage),
         reinterpret_cast<void*>(m_fnNvmlGetMemory));
    LOGI("nvmlDeviceGetTemperature=%p nvmlDeviceGetClockInfo=%p nvmlDeviceGetFanSpeed=%p",
         reinterpret_cast<void*>(m_fnNvmlGetTemp),
         reinterpret_cast<void*>(m_fnNvmlGetClock),
         reinterpret_cast<void*>(m_fnNvmlGetFan));
    LOGI("nvmlDeviceGetFanSpeedRPM=%p (0 means the driver is older than NVML 12.4, fan shown in percent).",
         reinterpret_cast<void*>(m_fnNvmlGetFanRpm));
    LOGI("nvmlDeviceGetPowerUsage=%p nvmlDeviceGetPowerManagementLimit=%p",
         reinterpret_cast<void*>(m_fnNvmlGetPower),
         reinterpret_cast<void*>(m_fnNvmlGetPowerLimit));

    if (!m_fnNvmlInit || !m_fnNvmlGetCount || !m_fnNvmlGetHandle)
    {
        LOGI("Critical NVML functions not found.");
        FreeNvml();
        return false;
    }

    int ret = m_fnNvmlInit();
    LOGI("nvmlInit_v2 returned %d", ret);
    if (ret != NVML_SUCCESS)
    {
        FreeNvml();
        return false;
    }

    unsigned int count = 0;
    if (m_fnNvmlGetCount(&count) == NVML_SUCCESS)
        LOGI("NVML reports %u GPU(s).", count);

    return true;
}

// Shut down and unload nvml.dll. Safe to call multiple times.
void GpuMonitor::FreeNvml()
{
    if (m_fnNvmlShutdown)
    {
        m_fnNvmlShutdown();
        m_fnNvmlShutdown = nullptr;
    }

    if (m_hNvml)
    {
        FreeLibrary(m_hNvml);
        m_hNvml = nullptr;
    }

    m_nvvmAvailable = false;
    m_fnNvmlInit      = nullptr;
    m_fnNvmlGetCount  = nullptr;
    m_fnNvmlGetHandle = nullptr;
    m_fnNvmlGetName   = nullptr;
    m_fnNvmlGetUsage  = nullptr;
    m_fnNvmlGetMemory = nullptr;
    m_fnNvmlGetTemp   = nullptr;
    m_fnNvmlGetClock  = nullptr;
    m_fnNvmlGetFan    = nullptr;
    m_fnNvmlGetFanRpm = nullptr;
    m_fnNvmlGetPower  = nullptr;
    m_fnNvmlGetPowerLimit = nullptr;
}

bool GpuMonitor::LoadNvApi()
{
    const wchar_t* dllNames[] = { L"nvapi64.dll", L"nvapi.dll" };

    // System-directory-only search (see LoadNvml): blocks nvapi64.dll hijacking
    // through the application directory.
    for (const wchar_t* name : dllNames)
    {
        m_hNvApi = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m_hNvApi && GetLastError() == ERROR_INVALID_PARAMETER)
            m_hNvApi = LoadLibraryW(name);
        if (m_hNvApi)
            break;
    }

    if (!m_hNvApi)
    {
        LOGI("nvapi64.dll not found.");
        return false;
    }
    LOGI("nvapi64.dll loaded: 0x%p", static_cast<void*>(m_hNvApi));

    // Get the single exported QueryInterface function.
    auto queryInterface = reinterpret_cast<FnNvAPI_QueryInterface>(
        GetProcAddress(m_hNvApi, "nvapi_QueryInterface"));

    if (!queryInterface)
    {
        LOGI("nvapi_QueryInterface not found.");
        return false;
    }
    LOGI("nvapi_QueryInterface = 0x%p", reinterpret_cast<void*>(queryInterface));

    // Resolve all required functions via QueryInterface.
    m_fnInitialize           = reinterpret_cast<FnNvAPI_Initialize>(
        queryInterface(NVAPI_INITIALIZE_ID));
    m_fnEnumPhysicalGpus     = reinterpret_cast<FnNvAPI_EnumPhysicalGpus>(
        queryInterface(NVAPI_ENUM_PHYSICAL_GPUS_ID));
    m_fnGetFullName          = reinterpret_cast<FnNvAPI_GPU_GetFullName>(
        queryInterface(NVAPI_GPU_GET_FULL_NAME_ID));
    m_fnGetDynamicPstatesInfoEx = reinterpret_cast<FnNvAPI_GPU_GetDynamicPstatesInfoEx>(
        queryInterface(NVAPI_GPU_GET_DYNAMIC_PSTATES_EX_ID));
    m_fnGetMemoryInfo        = reinterpret_cast<FnNvAPI_GPU_GetMemoryInfo>(
        queryInterface(NVAPI_GPU_GET_MEMORY_INFO_ID));
    m_fnGetThermalSettings   = reinterpret_cast<FnNvAPI_GPU_GetThermalSettings>(
        queryInterface(NVAPI_GPU_GET_THERMAL_SETTINGS_ID));
    m_fnGetAllClockFrequencies = reinterpret_cast<FnNvAPI_GPU_GetAllClockFrequencies>(
        queryInterface(NVAPI_GPU_GET_ALL_CLOCK_FREQS_ID));
    m_fnGetTachReading         = reinterpret_cast<FnNvAPI_GPU_GetTachReading>(
        queryInterface(NVAPI_GPU_GET_TACH_READING_ID));
    m_fnUnload               = reinterpret_cast<FnNvAPI_Unload>(
        queryInterface(NVAPI_UNLOAD_ID));

    // No fallback for GetDynamicPstatesInfoEx: NVAPI_GPU_GetUsages returns a
    // completely different struct (NvGPUUsageInfo), so casting its function
    // pointer to FnNvAPI_GPU_GetDynamicPstatesInfoEx is an ABI mismatch that
    // would read garbage or crash. If the primary interface is unavailable,
    // we simply skip load reporting for this GPU.

    LOGI("NvAPI_Initialize       = 0x%p", reinterpret_cast<void*>(m_fnInitialize));
    LOGI("NvAPI_EnumPhysicalGpus = 0x%p", reinterpret_cast<void*>(m_fnEnumPhysicalGpus));
    LOGI("NvAPI_GPU_GetFullName  = 0x%p", reinterpret_cast<void*>(m_fnGetFullName));
    LOGI("NvAPI_GPU_GetDynamicPstatesInfoEx = 0x%p", reinterpret_cast<void*>(m_fnGetDynamicPstatesInfoEx));

    if (!m_fnInitialize || !m_fnEnumPhysicalGpus)
    {
        LOGI("Critical NVAPI functions not found.");
        return false;
    }

    // Initialize NVAPI.
    int ret = m_fnInitialize();
    LOGI("NvAPI_Initialize returned %d", ret);
    m_initialized = (ret == NVAPI_OK);
    return m_initialized;
}

void GpuMonitor::FreeNvApi()
{
    // Only call NvAPI_Unload if Initialize succeeded - calling Unload on an
    // uninitialised handle is undefined and may crash in newer driver versions.
    if (m_fnUnload && m_initialized)
        m_fnUnload();

    if (m_hNvApi)
    {
        FreeLibrary(m_hNvApi);
        m_hNvApi = nullptr;
    }
    m_initialized = false;
}
