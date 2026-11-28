#ifndef METRICS_API_H
#define METRICS_API_H

// Public API for reading current system metrics.
// Used by the HTTP server to build JSON responses without depending on wxWidgets.

#include "platform.h"   // defines PLATFORM_WINDOWS / PLATFORM_LINUX and includes windows.h

#include <cstdint>
#include <string>
#include <vector>

// Storage device metrics (power estimated from interface type).
struct StorageData {
    std::string name;
    std::string iface;        // Interface type: "SATA", "NVMe", "USB"
    uint64_t    totalBytes   = 0;
    double      powerWatts   = -1.0;
};

struct CpuData {
    double  loadPercent  = 0.0;
    double  temperature  = -1.0;
    int     fanRpm       = -1;
    uint64_t uptimeMs    = 0;
#ifdef PLATFORM_WINDOWS
    std::wstring cpuName;   // UTF-16 from registry (ProcessorNameString)
#else
    std::string  cpuName;   // UTF-8 from /proc/cpuinfo
#endif
    double  powerWatts   = -1.0;
    double  tdpWatts     = -1.0;
};

struct RamData {
    uint64_t totalBytes  = 0;
    uint64_t freeBytes   = 0;
    double   loadPercent = 0.0;
    double   powerWatts  = -1.0;  // estimated RAM power consumption
};

struct GpuData {
    std::string name;
    double      loadPercent     = 0.0;
    double      temperature     = -1.0;
    uint64_t    vramTotalBytes  = 0;
    uint64_t    vramUsedBytes   = 0;
    int         fanRpm          = -1;
    double      fanPercent      = -1.0;
    int         fanMaxRpm       = -1;    // Reported fan maximum, -1 = unknown
    double      powerWatts      = -1.0;
    double      powerLimitWatts = -1.0;
    // CUDA device index (LM Studio / llama.cpp numbering), -1 when unknown
    // or the card is not a CUDA device.
    int         cudaIndex       = -1;
};

// Initialize the metrics system (called once at app startup).
// Returns true if at least one data source is available.
bool MetricsInit();

// Shutdown and free resources.
void MetricsShutdown();

// Fetch current CPU metrics. Thread-safe.
// Uses output parameter to avoid return-by-value copy of structs
// containing std::string (prevents NRVO-related crashes on some
// compiler/libstdc++ combinations under Valgrind).
void MetricsGetCpu(CpuData& out);

// Fetch current RAM metrics. Thread-safe.
void MetricsGetRam(RamData& out);

// Fetch current GPU metrics. Thread-safe. Returns empty vector if no GPU.
std::vector<GpuData> MetricsGetGpus();

// Returns true if NVML/NVAPI is available.
bool MetricsGpuAvailable();

// Requests the Super I/O tachometer probe on Windows: the motherboard monitor
// chip is read through direct I/O port access, so the probe stays off until
// loadgraph.cfg or the View menu asks for it (the GUI confirms with the user
// first). Enabling it makes the collector identify the chip again on its next
// poll; disabling it reports the fan as N/A unless another sensor owns it.
// On Linux the CPU fan comes from /sys/class/hwmon and needs no switch, so the
// call does nothing and the getter reports false.
void MetricsSetSuperIoFanProbe(bool enable);

// Current request state of that probe.
bool MetricsSuperIoFanProbeEnabled();

// Pins the tachometer channel used for the CPU fan row: 0 = automatic (the
// first channel that reports a running fan), 1..7 = FAN1..FAN7 of the monitor
// chip. With an AIO / water cooling the automatic pick can land on a pump or
// chassis tach because the radiator fans are not wired to the board at all;
// loadgraph.cfg ("superio_fan_channel") and the change log next to it help
// identify the right channel. Windows only.
void MetricsSetSuperIoFanChannel(int channel);

// Fetch current storage metrics. Thread-safe. Returns empty vector if none.
std::vector<StorageData> MetricsGetStorage();

#endif // METRICS_API_H
