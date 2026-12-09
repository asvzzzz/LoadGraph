#ifndef METRICS_API_H
#define METRICS_API_H

// Public API for reading current system metrics.
// Used by the HTTP server to build JSON responses without depending on wxWidgets.

#include "platform.h"   // defines PLATFORM_WINDOWS / PLATFORM_LINUX and includes windows.h

#include <cstdint>
#include <map>
#include <string>
#include <vector>

// Storage device metrics (power estimated from interface type).
struct StorageData {
    std::string name;
    std::string iface;        // Interface type: "SATA", "NVMe", "USB"
    // Not a measurement: the estimated draw of this device class. It feeds the
    // Total Power sum of the GUI and is published in /api/metrics; the web
    // dashboard does not read the storage array. Capacity is deliberately not
    // collected - see storage_monitor.cpp for why the inventory query stays a
    // property-only read of the PnP/registry data.
    double      powerWatts   = -1.0;
};

// Local LLM inference server detected on loopback (llama.cpp / Ollama /
// LM Studio). genTokPerSec / promptTokPerSec are real rates when the server
// exposes them (llama.cpp started with --metrics); -1.0 means N/A. The other
// fields describe what is loaded: model name, context, busy/total slots.
struct LlmData {
    std::string kind;                 // "llama-server" | "ollama" | "lmstudio"
    int         port            = 0;
    std::string model;                // first loaded model name
    int         modelCount      = 0;
    double      genTokPerSec    = -1.0;
    // Mean of this server's generating samples over the five most recent
    // minutes it spent generating (the window is counted in generating samples,
    // so it survives an idle period and keeps its last value), and how many
    // samples that window holds. Computed in the sensor layer so every surface
    // prints the same number; -1 / 0 = not enough samples yet.
    double      avgTokPerSec    = -1.0;
    long long   avgSamples      = 0;
    double      promptTokPerSec = -1.0;
    int         nCtx            = -1;
    int         ctxUsed         = -1;   // tokens filling that window
    int         slotsBusy       = -1;
    bool        generating      = false;  // a request is being served now
    int         slotsTotal      = -1;
    // Process attribution of the server (who owns the port and how hard it
    // hits the GPU): pid, image path, per-adapter GPU % (key: PDH adapter
    // id; empty when the OS has no per-process utilization source), the
    // busiest adapter as a 0..100 percent, VRAM charged summed over
    // adapters. -1/empty where the OS does not expose the value.
    int         pid             = 0;
    std::string procName;
    std::map<std::string, double> gpuByAdapter;
    double      gpuPct          = -1.0;
    int64_t     vramBytes       = -1;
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
    // Effective CPU frequency in MHz, -1.0 = N/A. See CpuMetrics::freqMhz.
    double  freqMhz      = -1.0;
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
    // Current core (graphics/SM) and VRAM clock in MHz, -1 when the driver does
    // not report them. They are what separates a card that is capped from one
    // that is stalled: 70 % "utilization" at 1.0 GHz of a 3.1 GHz maximum means
    // the card spends that time waiting, not computing.
    double      gpuFreqMhz      = -1.0;
    double      vramFreqMhz     = -1.0;
    // Maximum core / VRAM clock in MHz the driver reports, -1 when unknown.
    // The Freq / Mem Freq charts scale to it when present, so an idle flatline
    // sits near the bottom instead of defining the whole axis.
    double      gpuFreqMaxMhz   = -1.0;
    double      vramFreqMaxMhz  = -1.0;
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

// Fetch currently detected local LLM servers (llama.cpp / Ollama / LM Studio
// on loopback). Thread-safe. Empty when nothing answers or the monitor is off.
std::vector<LlmData> MetricsGetLlm();

// True when the LLM monitor is active (enabled in loadgraph.cfg). Used by the
// GUI to decide whether to build the LLM section at all.
bool MetricsLlmEnabled();

#endif // METRICS_API_H
