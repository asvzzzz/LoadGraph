#include "metrics_api.h"
#include "cpu_monitor.h"
#include "ram_monitor.h"
#include "gpu_monitor.h"
#include "storage_monitor.h"
#include "llm_monitor.h"
#include "app_config.h"
#include "logger.h"
#include <chrono>
#include <thread>
#include <cstring>

#ifdef PLATFORM_WINDOWS
#include <windows.h>
#endif

// Static singleton monitors - shared between GUI and HTTP server.
static CpuMonitor*      s_cpu       = nullptr;
static RamMonitor*      s_ram       = nullptr;
static GpuMonitor*      s_gpu       = nullptr;
static StorageMonitor*  s_storage   = nullptr;
static LlmMonitor*      s_llm       = nullptr;

bool MetricsInit()
{
    // Idempotent: a second call must not leak the first set of monitors or
    // start their collector threads twice.
    if (s_cpu) return true;

    s_cpu = new CpuMonitor();
    s_ram = new RamMonitor();
    s_gpu = new GpuMonitor();

#ifdef PLATFORM_WINDOWS
    // The Super I/O tachometer probe writes to the LPC config port of an
    // unknown chip, so it stays off unless loadgraph.cfg asks for it. The View
    // menu can raise the request later through MetricsSetSuperIoFanProbe();
    // applying it before CollectNow() makes the first sample use it as well.
    // superio_fan_channel pins the tachometer channel (0 = automatic) - on
    // AIO boards the automatic pick can land on the pump tach.
    {
        const AppConfig bootCfg = LoadAppConfig();
        s_cpu->SetSuperIoFanProbe(bootCfg.superio_fan);
        s_cpu->SetSuperIoFanChannel(bootCfg.superio_fan_channel);
    }
#endif

    s_cpu->QueryCpuName();
    s_cpu->CollectNow();
    s_ram->CollectNow();
    if (s_gpu->IsAvailable()) s_gpu->CollectNow();

    s_cpu->Start();
    s_ram->Start();
    if (s_gpu->IsAvailable()) s_gpu->Start();

    s_storage = CreateStorageMonitor();
    if (s_storage) s_storage->Start();

    // LLM monitor: loopback-only, created from the config; nullptr when
    // llm_enabled is false. No CollectNow() at startup: the first probe runs
    // on the polling thread so a slow listener cannot delay the window.
    s_llm = CreateLlmMonitor();
    if (s_llm) s_llm->Start();

    return true;
}

void MetricsShutdown()
{
    // Contract: the HTTP server and every consumer of MetricsGet* must already
    // be stopped when this runs - the raw pointers below are not synchronized
    // with concurrent readers. GUI: OnClose stops HTTP first; TTY and the
    // OnInit-failure path in main.cpp obey the same order.
    //
    // Stop() is bounded: a collector thread stuck inside a blocking driver or
    // WMI call (ADL on a hung GPU driver, SMART/COM I/O) is reported as not
    // joined.  Such a collector is leaked instead of deleted - the stuck
    // thread is still executing its member code, so freeing the object
    // underneath it would be use-after-free.  The OS reclaims the leak when
    // the process exits, which is exactly the moment this function runs for.
    if (s_cpu)
    {
        const bool joined = s_cpu->Stop();
        if (joined) delete s_cpu;
        else LOGE("shutdown: CPU collector thread stuck, leaked until process exit");
        s_cpu = nullptr;
    }
    if (s_ram)
    {
        const bool joined = s_ram->Stop();
        if (joined) delete s_ram;
        else LOGE("shutdown: RAM collector thread stuck, leaked until process exit");
        s_ram = nullptr;
    }
    if (s_gpu)
    {
        const bool joined = s_gpu->Stop();
        if (joined) delete s_gpu;
        else LOGE("shutdown: GPU collector thread stuck in a driver call, "
                  "leaked until process exit");
        s_gpu = nullptr;
    }
    if (s_storage)
    {
        const bool joined = s_storage->Stop();
        if (joined) delete s_storage;
        else LOGE("shutdown: storage collector thread stuck, leaked until process exit");
        s_storage = nullptr;
    }
    if (s_llm)
    {
        const bool joined = s_llm->Stop();
        if (joined) delete s_llm;
        else LOGE("shutdown: LLM collector thread stuck, leaked until process exit");
        s_llm = nullptr;
    }
}

void MetricsGetCpu(CpuData& out)
{
    // Reset through assignment, NOT std::memset: CpuData holds std::wstring/
    // std::string, zeroing their internals is undefined behaviour (it only
    // "works" by accident because deleting a null pointer is a no-op).
    out = CpuData{};
    if (!s_cpu) return;
    CpuMetrics m{};
    s_cpu->GetMetrics(m);
    out.loadPercent   = m.loadPercent;
    out.temperature   = m.temperature;
    out.fanRpm        = m.fanRpm;
    out.uptimeMs      = m.uptimeMs;
    out.cpuName = m.cpuName;
    out.powerWatts    = m.powerWatts;
    out.tdpWatts      = m.tdpWatts;
    out.freqMhz       = m.freqMhz;
}

void MetricsGetRam(RamData& out)
{
    // RamData is trivially copyable but assigned the same way as CpuData to
    // keep one safe pattern for all metrics structs.
    out = RamData{};
    if (!s_ram) return;
    const auto& m = s_ram->GetMetrics();
    out.totalBytes   = m.totalBytes;
    out.freeBytes    = m.freeBytes;
    out.loadPercent  = m.loadPercent;
    out.powerWatts   = m.powerWatts;
}

std::vector<GpuData> MetricsGetGpus()
{
    std::vector<GpuData> out;
    if (!s_gpu || !s_gpu->IsAvailable()) return out;
    auto metrics = s_gpu->GetMetrics();
    out.reserve(metrics.size());
    for (const auto& m : metrics)
    {
        GpuData d{};
        d.name           = m.name;
        d.loadPercent    = m.loadPercent;
        d.temperature    = m.temperature;
        d.vramTotalBytes = m.vramTotalBytes;
        d.vramUsedBytes  = m.vramUsedBytes;
        d.fanRpm         = m.fanRpm;
        d.fanPercent     = m.fanPercent;
        d.fanMaxRpm      = m.fanMaxRpm;
        d.powerWatts     = m.powerWatts;
        // The limit was never copied: the web power chart and the TTY power bar
        // always fell back to their hard coded maximum.
        d.powerLimitWatts = m.powerLimitWatts;
        // GpuMetrics leaves the frequencies at 0.0 when no source answered;
        // -1 is this project's N/A, so the gap is normalized here once instead
        // of every reader having to know the difference between 0 and "none".
        d.gpuFreqMhz   = (m.gpuFreqMhz   > 0.0) ? m.gpuFreqMhz   : -1.0;
        d.vramFreqMhz  = (m.vramFreqMhz > 0.0) ? m.vramFreqMhz  : -1.0;
        d.gpuFreqMaxMhz   = (m.gpuFreqMaxMhz   > 0.0) ? m.gpuFreqMaxMhz   : -1.0;
        d.vramFreqMaxMhz  = (m.vramFreqMaxMhz > 0.0) ? m.vramFreqMaxMhz  : -1.0;
        d.cudaIndex      = m.cudaIndex;
        out.push_back(d);
    }
    return out;
}

bool MetricsGpuAvailable()
{
    return s_gpu && s_gpu->IsAvailable();
}

void MetricsSetSuperIoFanProbe(bool enable)
{
#ifdef PLATFORM_WINDOWS
    if (s_cpu) s_cpu->SetSuperIoFanProbe(enable);
#else
    // Linux reads the CPU tachometers from /sys/class/hwmon, which involves no
    // port access and needs no switch.
    (void)enable;
#endif
}

bool MetricsSuperIoFanProbeEnabled()
{
#ifdef PLATFORM_WINDOWS
    return s_cpu ? s_cpu->IsSuperIoFanProbeEnabled() : false;
#else
    return false;
#endif
}

void MetricsSetSuperIoFanChannel(int channel)
{
#ifdef PLATFORM_WINDOWS
    if (s_cpu) s_cpu->SetSuperIoFanChannel(channel);
#else
    (void)channel;
#endif
}

std::vector<StorageData> MetricsGetStorage()
{
    std::vector<StorageData> out;
    if (!s_storage) return out;
    return s_storage->GetMetrics();
}

std::vector<LlmData> MetricsGetLlm()
{
    std::vector<LlmData> out;
    if (!s_llm) return out;
    const std::vector<LlmServerMetrics> servers = s_llm->GetMetrics();
    out.reserve(servers.size());
    for (const auto& m : servers)
    {
        LlmData d{};
        d.kind           = m.kind;
        d.port           = m.port;
        d.model          = m.model;
        d.modelCount     = m.modelCount;
        d.genTokPerSec   = m.genTokPerSec;
        d.avgTokPerSec   = m.avgTokPerSec;
        d.avgSamples     = m.avgSamples;
        d.promptTokPerSec = m.promptTokPerSec;
        d.nCtx           = m.nCtx;
        d.ctxUsed        = m.ctxUsed;
        d.slotsBusy      = m.slotsBusy;
        d.generating     = m.generating;
        d.slotsTotal     = m.slotsTotal;
        d.pid            = m.pid;
        d.procName       = m.procName;
        d.gpuPct         = m.gpuPct;
        d.gpuByAdapter   = m.gpuByAdapter;
        d.vramBytes      = m.vramBytes;
        out.push_back(std::move(d));
    }
    return out;
}

bool MetricsLlmEnabled()
{
    return s_llm != nullptr;
}
