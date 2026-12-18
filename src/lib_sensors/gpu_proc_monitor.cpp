#include "gpu_proc_monitor.h"
#include "logger.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#ifdef PLATFORM_WINDOWS
#include <windows.h>
#include <pdh.h>
#pragma comment(lib, "pdh.lib")
// Some Windows SDK pdh.h revisions do not export these constants; the values
// are fixed by the PDH ABI.
#ifndef PDH_MORE_DATA
#define PDH_MORE_DATA ((DWORD)0x800007D2L)
#endif
#ifndef PDH_CSTATUS_VALID_DATA
#define PDH_CSTATUS_VALID_DATA ((DWORD)0x00000000L)
#endif
#ifndef PDH_CSTATUS_NEW_DATA
#define PDH_CSTATUS_NEW_DATA   ((DWORD)0x00000001L)
#endif
#else
#include <dlfcn.h>
#include <unistd.h>
#include <cstdio>
#endif

// ============================================================================
// Cross-platform instance-name parsing (Windows PDH). Instance names look
// like:  pid_<pid>_luid_0xHI_0xLO_phys_<n>[_eng_<i>_engtype_<TYPE>]
// Memory instances have no _engtype_ part, engine instances do.
// ============================================================================
static bool ParsePidInstance(const char* name, int& pid, bool& isEngine)
{
    pid = 0;
    isEngine = false;
    if (strncmp(name, "pid_", 4) != 0) return false;
    const char* p = name + 4;
    char* end = nullptr;
    const long v = strtol(p, &end, 10);
    if (end == p || v <= 0 || v > 0x7FFFFFFF) return false;
    pid = static_cast<int>(v);
    isEngine = (strstr(name, "_engtype_") != nullptr);
    return true;
}

// ============================================================================
// Windows implementation (PDH WDDM counters)
// ============================================================================
#ifdef PLATFORM_WINDOWS

GpuProcMonitor::GpuProcMonitor()
{
    if (PdhOpenQueryW(nullptr, 0, &m_query) != ERROR_SUCCESS) {
        m_query = nullptr;
        return;
    }
    // English counter paths: locale independent, resolved through the 009
    // registry table even when localized counter names are broken.
    if (PdhAddEnglishCounterW(m_query,
            L"\\GPU Engine(*)\\Utilization Percentage", 0, &m_engine) != ERROR_SUCCESS)
        m_engine = nullptr;
    if (PdhAddEnglishCounterW(m_query,
            L"\\GPU Process Memory(*)\\Local Usage", 0, &m_local) != ERROR_SUCCESS)
        m_local = nullptr;
    if (!m_engine && !m_local) {
        PdhCloseQuery(m_query);
        m_query = nullptr;
        return;
    }
    // Rate counters need a baseline sample before the first formatted read.
    if (PdhCollectQueryData(m_query) == ERROR_SUCCESS)
        m_haveSample = true;
    m_available = true;
}

GpuProcMonitor::~GpuProcMonitor()
{
    if (m_query) PdhCloseQuery(m_query);
}

bool GpuProcMonitor::IsAvailable() const { return m_available; }

std::vector<std::pair<std::string, double>> GpuProcMonitor::ReadCounter(HANDLE counter)
{
    std::vector<std::pair<std::string, double>> out;
    if (!counter) return out;
    DWORD bufSize = 0, itemCnt = 0;
    const DWORD fmt = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
    // Documented size query: a null buffer only reports the needed size.
    if (PdhGetFormattedCounterArrayW(counter, fmt, &bufSize, &itemCnt, nullptr)
        != PDH_MORE_DATA)
        return out;
    // The instance list can grow between the size query and the read (a new
    // process starts); PDH then answers PDH_MORE_DATA again with the new
    // size. Retry a bounded number of times instead of losing the tick.
    std::vector<char> buf;
    DWORD rc = PDH_MORE_DATA;
    for (int attempt = 0; attempt < 4 && rc == PDH_MORE_DATA; ++attempt)
    {
        if (bufSize == 0 || bufSize > 4 * 1024 * 1024) return out;
        buf.assign(bufSize, 0);
        rc = PdhGetFormattedCounterArrayW(counter, fmt, &bufSize, &itemCnt,
                reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data()));
    }
    if (rc != ERROR_SUCCESS) return out;  // missing counter or size never converged
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
    for (DWORD i = 0; i < itemCnt; ++i) {
        const PDH_FMT_COUNTERVALUE& v = items[i].FmtValue;
        if (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA)
            continue;
        if (!items[i].szName) continue;
        // Instance names are ASCII on every driver observed; a wide-to-UTF8
        // round trip would only mangle them, so cast each char down.
        std::string name;
        name.reserve(64);
        for (const wchar_t* wp = items[i].szName; *wp; ++wp)
            name += (*wp < 0x80) ? static_cast<char>(*wp) : '?';
        out.emplace_back(std::move(name), v.doubleValue);
    }
    return out;
}

std::map<int, GpuProcInfo> GpuProcMonitor::Sample(const std::vector<int>& pids)
{
    std::map<int, GpuProcInfo> res;
    if (!m_available || pids.empty()) return res;

    if (PdhCollectQueryData(m_query) != ERROR_SUCCESS) return res;
    if (!m_haveSample) { m_haveSample = true; return res; } // baseline pass

    for (const auto& item : ReadCounter(m_engine)) {
        int pid = 0; bool isEngine = false;
        if (!ParsePidInstance(item.first.c_str(), pid, isEngine) || !isEngine)
            continue;
        const auto it = std::find(pids.begin(), pids.end(), pid);
        if (it == pids.end()) continue;
        GpuProcInfo& info = res[pid];
        // NOCAP100 lets a busy engine read slightly over 100 (rate-counter
        // deltas over uneven sampling windows); the honest ceiling of one
        // adapter is 100.
        double v = item.second;
        if (v > 100.0) v = 100.0;
        // Task Manager semantics: busiest engine wins, engines are parallel.
        if (info.gpuPct < 0.0 || v > info.gpuPct)
            info.gpuPct = v;
        // Keep the same value per adapter: the instance name carries
        // "luid_<hi>_<lo>_phys_<n>" between the pid and the "_eng_" suffix,
        // so engine objects of one adapter group under one key. Consumers
        // aggregate process trees per key (never flat) to stay on 0..100.
        const size_t ls = item.first.find("luid_");
        if (ls == std::string::npos) continue;
        size_t le = item.first.find("_eng_", ls);
        if (le == std::string::npos) le = item.first.find("_engtype_", ls);
        if (le == std::string::npos) continue;
        const std::string key = item.first.substr(ls, le - ls);
        double& cur = info.byAdapter[key];
        if (v > cur) cur = v;
    }
    for (const auto& item : ReadCounter(m_local)) {
        int pid = 0; bool isEngine = false;
        if (!ParsePidInstance(item.first.c_str(), pid, isEngine) || isEngine)
            continue;
        const auto it = std::find(pids.begin(), pids.end(), pid);
        if (it == pids.end()) continue;
        GpuProcInfo& info = res[pid];
        // A process can hold memory on several adapters: sum is its total.
        if (info.vramBytes < 0) info.vramBytes = 0;
        info.vramBytes += static_cast<int64_t>(item.second);
    }
    // A pid may appear only in one of the two categories: keep the valid half.
    for (auto& kv : res) {
        if (kv.second.gpuPct < 0.0 && kv.second.vramBytes < 0)
            kv.second.vramBytes = -1;
    }
    return res;
}

std::string GpuProcMonitor::ProcessName(int pid)
{
    std::string out;
    if (pid <= 0) return out;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                           static_cast<DWORD>(pid));
    if (!h) return out;
    wchar_t path[512];
    DWORD len = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
    if (QueryFullProcessImageNameW(h, 0, path, &len) && len > 0) {
        // UTF-16 -> UTF-8; model paths are user data and may be non-ASCII.
        const int need = WideCharToMultiByte(CP_UTF8, 0, path, static_cast<int>(len),
                                             nullptr, 0, nullptr, nullptr);
        if (need > 0) {
            out.resize(static_cast<size_t>(need));
            WideCharToMultiByte(CP_UTF8, 0, path, static_cast<int>(len),
                                &out[0], need, nullptr, nullptr);
        }
    }
    CloseHandle(h);
    return out;
}

#else  // PLATFORM_LINUX: NVML process lists

// nvmlProcessInfo_v2_t - the layout the _v3 process-list symbols fill (the
// official nvml.h typedefs nvmlProcessInfo_t to it; there is no separate v3
// struct). The driver writes by offset, so the two instance ids after the
// memory field must be part of the allocation even though we never read
// them: a smaller struct would be overrun on MIG-capable drivers.
namespace {
struct NvmlProcInfo {
    unsigned int   pid;
    unsigned long long usedGpuMemory;
    unsigned int   gpuInstanceId;
    unsigned int   computeInstanceId;
};
static_assert(sizeof(NvmlProcInfo) == 24, "nvmlProcessInfo_v2_t layout");
const int NVML_SUCCESS             = 0;
const int NVML_ERROR_INSUFFICIENT  = 7; // NVML_ERROR_INSUFFICIENT_SIZE
}

GpuProcMonitor::GpuProcMonitor()
{
    m_available = InitNvml();
}

GpuProcMonitor::~GpuProcMonitor()
{
    // No nvmlShutdown: GpuMonitor owns the library lifecycle, and NVML's
    // init/shutdown is refcounted per process. Leaving one extra handle is
    // cheaper than a shutdown ordering bug.
    if (m_hNvml) dlclose(m_hNvml);
}

bool GpuProcMonitor::InitNvml()
{
    m_hNvml = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!m_hNvml) return false;
    auto fnInit = reinterpret_cast<FnInit>(dlsym(m_hNvml, "nvmlInit_v2"));
    m_fnGetCount   = reinterpret_cast<FnGetCount>(dlsym(m_hNvml, "nvmlDeviceGetCount_v2"));
    m_fnGetHandle  = reinterpret_cast<FnGetHandle>(dlsym(m_hNvml, "nvmlDeviceGetHandleByIndex_v2"));
    // The versioned _v3 symbols are the ones libnvidia-ml.so actually
    // exports (the unversioned names in nvml.h are only #define aliases);
    // the old "RunningDrivers" spelling never existed and left this path
    // permanently unavailable.
    m_fnGetCompute = reinterpret_cast<FnGetCompute>(dlsym(m_hNvml, "nvmlDeviceGetComputeRunningProcesses_v3"));
    m_fnGetGraphics = reinterpret_cast<FnGetGraphics>(dlsym(m_hNvml, "nvmlDeviceGetGraphicsRunningProcesses_v3"));
    if (!fnInit || !m_fnGetCount || !m_fnGetHandle || !m_fnGetCompute) {
        dlclose(m_hNvml); m_hNvml = nullptr;
        m_fnGetCount = nullptr;
        m_fnGetHandle = nullptr;
        m_fnGetCompute = nullptr;
        m_fnGetGraphics = nullptr;
        return false;
    }
    if (fnInit() != NVML_SUCCESS) {
        dlclose(m_hNvml); m_hNvml = nullptr;
        m_fnGetCount = nullptr;
        m_fnGetHandle = nullptr;
        m_fnGetCompute = nullptr;
        m_fnGetGraphics = nullptr;
        return false;
    }
    m_nvmlReady = true;
    return true;
}

bool GpuProcMonitor::IsAvailable() const { return m_available; }

std::map<int, GpuProcInfo> GpuProcMonitor::Sample(const std::vector<int>& pids)
{
    std::map<int, GpuProcInfo> res;
    if (!m_nvmlReady || pids.empty()) return res;

    unsigned int devCount = 0;
    if (m_fnGetCount(&devCount) != NVML_SUCCESS) return res;
    if (devCount > 16) devCount = 16;

    for (unsigned int d = 0; d < devCount; ++d) {
        void* dev = nullptr;
        if (m_fnGetHandle(d, &dev) != NVML_SUCCESS || !dev) continue;
        // One pass per source list; a process may appear in both (graphics +
        // compute): keep the larger charge for this device, then add devices.
        std::map<int, unsigned long long> devBest;
        void* lists[2] = { reinterpret_cast<void*>(m_fnGetCompute),
                           reinterpret_cast<void*>(m_fnGetGraphics) };
        for (int li = 0; li < 2; ++li) {
            if (!lists[li]) continue;
            auto fn = reinterpret_cast<FnGetCompute>(lists[li]);
            unsigned int cnt = 0;
            const int rc0 = fn(dev, &cnt, nullptr);
            if (rc0 != NVML_SUCCESS && rc0 != NVML_ERROR_INSUFFICIENT) continue;
            if (cnt == 0 || cnt > 1024) continue;
            std::vector<NvmlProcInfo> infos(cnt);
            if (fn(dev, &cnt, infos.data()) != NVML_SUCCESS) continue;
            for (unsigned int i = 0; i < cnt; ++i) {
                const int pid = static_cast<int>(infos[i].pid);
                if (std::find(pids.begin(), pids.end(), pid) == pids.end())
                    continue;
                unsigned long long& best = devBest[pid];
                if (infos[i].usedGpuMemory > best) best = infos[i].usedGpuMemory;
            }
        }
        for (const auto& kv : devBest) {
            GpuProcInfo& info = res[kv.first];
            if (info.vramBytes < 0) info.vramBytes = 0;
            info.vramBytes += static_cast<int64_t>(kv.second);
        }
    }
    return res;
}

std::string GpuProcMonitor::ProcessName(int pid)
{
    std::string out;
    if (pid <= 0) return out;
    char link[32], path[512];
    snprintf(link, sizeof(link), "/proc/%d/exe", pid);
    const ssize_t n = readlink(link, path, sizeof(path) - 1);
    if (n > 0) {
        path[n] = '\0';
        out = path;
        return out;
    }
    // Permission-denied fallback: the comm name is world readable.
    snprintf(link, sizeof(link), "/proc/%d/comm", pid);
    FILE* f = fopen(link, "r");
    if (f) {
        if (fgets(path, sizeof(path), f)) {
            size_t len = strlen(path);
            while (len > 0 && (path[len - 1] == '\n' || path[len - 1] == '\r'))
                path[--len] = '\0';
            out = path;
        }
        fclose(f);
    }
    return out;
}

#endif // PLATFORM_WINDOWS
