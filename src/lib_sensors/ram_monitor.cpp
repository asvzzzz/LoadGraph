#include "ram_monitor.h"
#include <windows.h>
#include <wbemidl.h>
#include <comdef.h>

#pragma comment(lib, "wbemuuid.lib")

RamMonitor::RamMonitor()
{
}

RamMetrics RamMonitor::GetMetrics()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_metrics;
}

void RamMonitor::Collect()
{
    RamMetrics fresh{};
    QueryMemoryStatus(fresh);
    // RAM speed query via WMI is disabled on this system
    // due to a crash in fastprox.dll. Value remains at default (-1).
    fresh.speedMhz = -1;

    // Estimate RAM power: ~4W per DIMM slot (DDR4) or ~5W (DDR5).
    // Approximate number of modules from total capacity (common sizes: 4, 8, 16 GB).
    if (fresh.totalBytes > 0)
    {
        int dimms = static_cast<int>(fresh.totalBytes / (8ULL * 1024 * 1024 * 1024));
        if (dimms < 1) dimms = 1;
        else if (dimms > 8) dimms = 8;
        fresh.powerWatts = static_cast<double>(dimms) * 4.0;
    }

    // Publish atomically: GetMetrics() reads m_metrics from the GUI thread.
    std::lock_guard<std::mutex> lock(m_mutex);
    m_metrics = fresh;
}

// QUERY MEMORY STATUS USING GLOBALMEMORYSTATUSEX
bool RamMonitor::QueryMemoryStatus(RamMetrics& metrics)
{
    MEMORYSTATUSEX statex{};
    statex.dwLength = sizeof(statex);

    if (!GlobalMemoryStatusEx(&statex))
        return false;

    metrics.totalBytes = static_cast<ULONGLONG>(statex.ullTotalPhys);
    metrics.freeBytes  = static_cast<ULONGLONG>(statex.ullAvailPhys);
    metrics.loadPercent = static_cast<double>(statex.dwMemoryLoad);
    return true;
}

// NOTE: a former QueryRamSpeed() WMI helper was deleted here. Nothing called
// it, and its COM lifetime was broken: CoUninitialize() ran before the
// enumerator was iterated (use-after-apartment-exit, the documented cause of
// the fastprox.dll crash) and RPC_E_CHANGED_MODE was treated as "we own the
// apartment", unbalancing the per-thread COM init count. Re-add it only with
// a correct teardown order: release enumerator/services first, then
// CoUninitialize, and only when CoInitializeEx actually succeeded.
