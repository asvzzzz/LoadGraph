#ifndef INTEL_MONITOR_H
#define INTEL_MONITOR_H

#include "gpu_monitor.h"
#include "platform.h"

#include <cstdint>
#include <string>
#include <vector>

#ifdef PLATFORM_WINDOWS
// Hand-written declarations of the IGCL calls this module uses (see
// igcl_min.h for why the layout is pinned by static asserts). Nothing
// third-party is added to the tree, and nothing Intel-specific is linked: the
// library itself is resolved at runtime.
#include "igcl_min.h"
struct IDXGIFactory1;
#endif

/// Intel GPU monitoring. Target hardware: discrete Arc (Alchemist/Battlemage);
/// an integrated Xe adapter is reported as far as its driver exposes values.
///
/// Windows - IGCL (Intel Graphics Control Library, ControlLib.dll). Intel
/// distributes it inside the graphics driver package, and its own wrapper
/// loads it the same way this class does: LoadLibrary + GetProcAddress. IGCL
/// supplies utilization (engine activity counters), temperature, fan, power
/// limit and the energy counter; the model name, the VRAM size and the VRAM
/// usage come from DXGI. Telemetry requires the Level Zero runtime, so ctlInit
/// is called with CTL_INIT_FLAG_USE_LEVEL_ZERO.
///
/// Linux - the i915/xe kernel drivers. hwmon sysfs gives the temperature, the
/// fan tachometer, the power limit and an energy counter (watts are the delta
/// of that counter, the Intel drivers have no instantaneous power file). The
/// utilization comes from the driver PMU through perf_event, which needs
/// CAP_PERFMON. Neither driver publishes VRAM counters in sysfs, so VRAM is
/// not shown on Linux.
///
/// Rejected sources, for the record: IGCL does not exist on Linux (Intel says
/// so in the IGCL tracker), and Level Zero sysman (zes*) is reported broken for
/// GPU telemetry on both systems - utilization requires root, memory counters
/// return 0 (level-zero issue 434). Known IGCL gaps on Windows: some cards
/// report no GPU temperature and Arc B580 returns 0 for the VRAM/card energy
/// counters (IGCL tracker issues 150 and 138) - those metrics stay N/A.
class IntelMonitor
{
public:
    /// sysRoot is the mount point of sysfs, "/sys" in a normal run. driRoot is
    /// the directory of the DRM device nodes, "/dev/dri" in a normal run. Both
    /// are parameters only because Intel GPU support is developed without Intel
    /// hardware available: a unit harness points them at a fabricated sysfs tree
    /// and a fake node directory to exercise the scanning, parsing and
    /// diagnostic code. Nothing reads them from the environment, and the Windows
    /// path ignores both.
    explicit IntelMonitor(const char* sysRoot = "/sys", const char* driRoot = "/dev/dri");
    ~IntelMonitor();

    /// Metrics of every Intel GPU found. Empty when there is no Intel GPU or
    /// no usable metrics source.
    std::vector<GpuMetrics> GetMetrics();

    /// True when the metrics source came up and at least one Intel GPU exists.
    bool IsAvailable() const;

private:
#ifdef PLATFORM_WINDOWS
    /// Engine activity counter plus the previous snapshot. Utilization is the
    /// delta of two snapshots, both fields are microseconds (see
    /// ctl_engine_stats_t in igcl_min.h).
    struct EngineCounter
    {
        ctl_engine_handle_t handle = nullptr;
        bool     hasPrev    = false;
        uint64_t prevActive = 0;   // actively running time, microseconds
        uint64_t prevStamp  = 0;   // sample timestamp, microseconds
    };

    /// Power domain plus the previous energy snapshot. IGCL has no
    /// instantaneous power, watts are the counter delta (see
    /// ctl_power_energy_counter_t: microjoules and microseconds).
    struct PowerCounter
    {
        ctl_pwr_handle_t handle = nullptr;
        bool     hasPrev    = false;
        uint64_t prevEnergy = 0;   // microjoules
        uint64_t prevStamp  = 0;   // microseconds
    };

    /// Temperature sensor plus what it measures (a value of
    /// ctl_temp_sensors_t: GPU / MEMORY / GLOBAL). Kept as int so that this
    /// header does not depend on the sensor enum.
    struct TempSensor
    {
        ctl_temp_handle_t handle = nullptr;
        int type = -1;
    };

    /// One Intel adapter as seen by IGCL, paired with the DXGI adapter that
    /// has the same PCI address (IGCL reports no VRAM usage).
    struct Adapter
    {
        ctl_device_adapter_handle_t handle = nullptr;
        std::string name;
        bool     integrated = false;
        // Driver version reported by IGCL (encoded by the driver, printed as
        // is in the ABI diagnostics).
        uint64_t driverVersion = 0;
        // PCI device ID from IGCL, used to pair the adapter with the DXGI one
        // (DXGI does not report a PCI address).
        unsigned pciDeviceId = 0;
        // PCI address from ctl_device_adapter_properties_t::adapter_bdf, all
        // zero when the driver did not fill it. Diagnostic only.
        unsigned bus  = 0;
        unsigned dev  = 0;
        unsigned func = 0;
        double   powerLimitWatts = -1.0;   // static card property, read once
        int      fanMaxRpm       = -1;     // from ctl_fan_properties_t::maxRPM
        std::vector<EngineCounter>     engines;
        std::vector<TempSensor>        temps;
        std::vector<ctl_fan_handle_t>  fans;
        std::vector<PowerCounter>      powers;
        ctl_freq_handle_t freqGpu = nullptr;   // CTL_FREQ_DOMAIN_GPU
        ctl_freq_handle_t freqMem = nullptr;   // CTL_FREQ_DOMAIN_MEMORY
    };

    // IGCL entry points. nullptr means the export is missing in this
    // ControlLib.dll version and the metric stays N/A.
    ctl_pfnInit_t                     m_fnInit          = nullptr;
    ctl_pfnClose_t                    m_fnClose         = nullptr;
    ctl_pfnEnumerateDevices_t         m_fnEnumDevices   = nullptr;
    ctl_pfnGetDeviceProperties_t      m_fnGetDevProps   = nullptr;
    ctl_pfnEnumEngineGroups_t         m_fnEnumEngines   = nullptr;
    ctl_pfnEngineGetActivity_t        m_fnEngineActivity = nullptr;
    ctl_pfnEnumTemperatureSensors_t   m_fnEnumTemps     = nullptr;
    ctl_pfnTemperatureGetProperties_t m_fnTempProps     = nullptr;
    ctl_pfnTemperatureGetState_t      m_fnTempState     = nullptr;
    ctl_pfnEnumFans_t                 m_fnEnumFans      = nullptr;
    ctl_pfnFanGetProperties_t         m_fnFanProps      = nullptr;
    ctl_pfnFanGetState_t              m_fnFanState      = nullptr;
    ctl_pfnEnumPowerDomains_t         m_fnEnumPower     = nullptr;
    ctl_pfnPowerGetProperties_t       m_fnPowerProps    = nullptr;
    ctl_pfnPowerGetEnergyCounter_t    m_fnPowerEnergy   = nullptr;
    ctl_pfnEnumFrequencyDomains_t     m_fnEnumFreq      = nullptr;
    ctl_pfnFrequencyGetProperties_t   m_fnFreqProps     = nullptr;
    ctl_pfnFrequencyGetState_t        m_fnFreqState     = nullptr;

    /// Loads ControlLib.dll, resolves the entry points and calls ctlInit.
    bool LoadIgcl();
    void FreeIgcl();
    /// dxgi.dll + IDXGIFactory1 (model name and VRAM). Failure is not fatal:
    /// without it only the VRAM block is missing.
    void OpenDxgi();
    void CloseDxgi();
    /// Enumerates IGCL adapters and their sensor objects once, at startup.
    bool InitAdapters();
    /// Metrics of the IGCL adapters, appended to out.
    void CollectIgcl(std::vector<GpuMetrics>& out);
    /// One-shot ABI self-check, part of the startup diagnostics: probes the
    /// sized getters with the structures of igcl_min.h and reports whether the
    /// driver wrote past them or rejected our Size - the two symptoms of an IGCL
    /// revision whose layout no longer matches the local declarations.
    void AbiSelfCheck();
    /// Name/VRAM of one adapter from DXGI. DXGI reports no PCI address, so the
    /// pairing goes the way the AMD path does it: by ordinal among the Intel
    /// adapters when both vendor lists have the same size, otherwise by the PCI
    /// device ID when it is unique. false when DXGI has no match.
    bool QueryVramDxgi(const Adapter& a, size_t adapterOrdinal, size_t adapterCount,
                       std::string& name, uint64_t& totalBytes,
                       uint64_t& usedBytes, bool& usedValid);

    HMODULE          m_hCtl        = nullptr;
    HMODULE          m_hDxgi       = nullptr;
    IDXGIFactory1*   m_dxgiFactory = nullptr;
    ctl_api_handle_t m_api         = nullptr;
    // IGCL implementation version the DLL reported during ctlInit.
    unsigned         m_implMajor   = 0;
    unsigned         m_implMinor   = 0;
    std::vector<Adapter> m_adapters;
    // One-shot diagnostics: what the driver actually gave us. Written and read
    // only by the poll thread (GpuMonitor::Collect), no mutex needed.
    bool m_diagLogged = false;
#else
    /// One engine activity counter of the driver PMU.
    ///
    /// i915: a single counter, its value is the engine busy time in
    /// nanoseconds and time_enabled of the same read is the running window in
    /// nanoseconds, so the ratio of the two deltas is the utilization.
    ///
    /// xe: the driver counts engine activity in reference-clock ticks, not in
    /// time (drivers/gpu/drm/xe/xe_pmu.c), and one counter alone cannot be
    /// converted without knowing that clock. The driver exposes the matching
    /// pair "engine-active-ticks" and "engine-total-ticks", counted over the
    /// same clock of the same engine, so the utilization is the ratio of their
    /// deltas and the clock cancels out. fdTotal stays -1 for i915.
    struct PmuCounter
    {
        int      fd          = -1;   // busy time (i915) / active ticks (xe)
        int      fdTotal     = -1;   // total ticks, xe only
        bool     hasPrev     = false;
        uint64_t prevValue   = 0;
        uint64_t prevEnabled = 0;
        uint64_t prevTotal   = 0;
    };

    /// Intel DRM card found in /sys/class/drm.
    struct Card
    {
        std::string name;
        std::string cardPath;   // /sys/class/drm/cardN
        std::string devPath;    // /sys/class/drm/cardN/device
        std::string bdf;        // PCI address, 0000:03:00.0
        std::string driver;     // i915 / xe
        std::string vendorId;   // "0x8086"
        std::string deviceId;   // "0x56a0" (DG2 / Arc A series)
        std::vector<std::string> hwmonDirs;
        // Energy counter bookkeeping: the Intel hwmon interface has no
        // instantaneous power file, watts are d(energy)/d(time).
        bool     hasPrevEnergy = false;
        uint64_t prevEnergyUJ  = 0;   // microjoules
        uint64_t prevEnergyUs  = 0;   // monotonic clock, microseconds
        // The PMU probe is done once; a permission denial is not retried.
        bool     pmuTried = false;
        // The PMU directory that was actually found for this card (empty when
        // there is none). The name is not predictable: see ResolvePmuDir.
        std::string pmuDir;
        // One-shot "Intel diag:" dump of what this kernel actually exposes.
        bool     diagDumped = false;
        std::vector<PmuCounter> pmu;
        // DRM render node of this card and its descriptor, kept open because the
        // VRAM query runs every second. -1 while the node is not open; a failed
        // query closes it so the next poll reopens it (driver reload, resume).
        std::string renderNode;
        int      drmFd     = -1;
        bool     vramTried = false;
        bool     vramQueryOk = false;   // last memory-region query result
    };

    bool LoadSysfs();
    void CollectSysfs(std::vector<GpuMetrics>& out);
    /// Opens the engine activity counters of the driver PMU. Needs CAP_PERFMON;
    /// when it is denied the utilization stays unreported and the log says why.
    void OpenPmuCounters(Card& card);
    /// Finds the PMU directory of a card. The name is not predictable: i915
    /// registers the PMU of an integrated GPU under the plain name "i915" and
    /// only a discrete one as "i915_<bdf>" (i915_pmu.c: "IGP is 0000:00:02.0",
    /// `if (!is_igp(i915)) pmu->name = kasprintf("i915_%s", ...)`; from v6.16 the
    /// condition is IS_DGFX), while xe always uses "xe_<bdf>". Both spellings are
    /// tried and the one with a readable "type" file wins.
    bool ResolvePmuDir(const Card& card, std::string& dir, long long& pmuType) const;
    void ClosePmuCounters(Card& card);
    /// VRAM total and usage from the driver memory-region query (i915
    /// DRM_I915_QUERY_MEMORY_REGIONS, xe DRM_XE_DEVICE_QUERY_MEM_REGIONS).
    /// Neither driver publishes memory information in sysfs, this is the only
    /// interface that has it. Cards without device-local memory (iGPU) keep the
    /// total at 0, which hides the VRAM panels instead of showing system RAM.
    void QueryVram(Card& card, GpuMetrics& gm);
    /// Opens (once) the DRM render node of the card. Returns false when the node
    /// is missing or cannot be opened, which is logged once per card.
    bool OpenDrm(Card& card);
    /// DRM render node belonging to a card: /dev/dri/by-path/pci-<bdf>-render
    /// when udev created it, otherwise the renderD node whose sysfs device is
    /// the same PCI function as the card.
    std::string FindRenderNode(const Card& card) const;
    /// One-shot dump of what this kernel really offers for one card: driver
    /// name and PCI ids, every hwmon attribute with its value, the DRM card
    /// attributes, and the PMU event names with their encoding. Intel GPU
    /// support is written without Intel hardware, so the first run on the real
    /// card has to report everything the code then parses.
    void DumpEnvironment(const Card& card);

    /// sysfs mount point and DRM device node directory (see the constructor).
    std::string m_sysRoot;
    std::string m_driRoot;
    std::vector<Card> m_cards;
#endif

    bool m_available = false;
};

#endif // INTEL_MONITOR_H
