#include "intel_monitor.h"
#include "amd_monitor.h"   // Linux: shared pci.ids model-name helper
#include "logger.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef PLATFORM_WINDOWS

// ============================================================================
// Windows: IGCL (ControlLib.dll) for the metrics, DXGI for the model name and
// the VRAM. IGCL is installed by the Intel graphics driver package and is
// loaded dynamically - a machine without an Intel driver pays nothing, and a
// build without the Intel driver headers still links (declarations live in
// igcl_min.h).
// ============================================================================

#include <initguid.h>
#include <dxgi.h>
#include <dxgi1_6.h>

namespace {

// PCI vendor ID of Intel, used for both IGCL and DXGI records.
const uint32_t INTEL_PCI_VENDOR_ID = 0x8086;

/// UTF-16 text (the DXGI adapter description) to UTF-8. The character count is
/// bounded by the fixed size of the Description array, so a driver that leaves
/// the buffer unterminated cannot cause a read past it.
std::string WideToUtf8(const wchar_t* text, size_t maxChars)
{
    if (!text || maxChars == 0)
        return "";
    size_t len = 0;
    while (len < maxChars && text[len] != L'\0')
        ++len;
    if (len == 0)
        return "";

    const int need = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(len),
                                         nullptr, 0, nullptr, nullptr);
    if (need <= 0)
        return "";
    std::string out(static_cast<size_t>(need), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(len),
                                            &out[0], need, nullptr, nullptr);
    if (written <= 0)
        return "";
    out.resize(static_cast<size_t>(written));
    return out;
}

/// IGCL device name: a fixed ASCII buffer that may be space padded. Control
/// characters are replaced so the value cannot break the log or the UI text.
std::string NameFromBuffer(const char* text, size_t maxBytes)
{
    if (!text)
        return "";
    size_t len = 0;
    while (len < maxBytes && text[len] != '\0')
        ++len;
    while (len > 0 && static_cast<unsigned char>(text[len - 1]) <= ' ')
        --len;

    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        out.push_back((ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?');
    }
    return out;
}

/// Two-pass IGCL enumeration (count first, then the handles) into a vector of
/// opaque handles. Returns the number of objects found; 0 means the entry
/// point is missing, the group is unsupported or the driver failed.
template <typename Handle, typename Fn>
size_t EnumIgclHandles(Fn fn, ctl_device_adapter_handle_t adapter,
                       std::vector<Handle>& out)
{
    out.clear();
    if (!fn || !adapter)
        return 0;

    uint32_t count = 0;
    if (fn(adapter, &count, nullptr) != CTL_RESULT_SUCCESS)
        return 0;
    // 32 sensors per adapter is far above any real card; it bounds the damage
    // of a driver that returns a bogus count.
    if (count == 0 || count > 32)
        return 0;

    std::vector<Handle> handles(count, nullptr);
    if (fn(adapter, &count, handles.data()) != CTL_RESULT_SUCCESS)
        return 0;
    handles.resize(count);
    out.swap(handles);
    return out.size();
}

/// An Intel adapter as seen by DXGI: label, VRAM size and current local usage.
struct DxgiIntelAdapter
{
    std::string name;
    uint64_t totalBytes  = 0;
    uint64_t usedBytes   = 0;
    bool     usedValid   = false;
    unsigned pciDeviceId = 0;
};

/// Hardware Intel adapters of DXGI (the software WARP adapter is dropped).
/// DXGI is the only source of the VRAM usage on this vendor: IGCL reports the
/// memory temperature and bandwidth, but never how much of it is in use.
bool EnumerateDxgiIntel(IDXGIFactory1* factory, std::vector<DxgiIntelAdapter>& out)
{
    out.clear();
    if (!factory)
        return false;

    // 16 is a safety limit: EnumAdapters1 returns DXGI_ERROR_NOT_FOUND after
    // the last adapter, but the loop is guarded in case of driver failure.
    for (UINT i = 0; i < 16; ++i)
    {
        IDXGIAdapter1* adapter = nullptr;
        HRESULT hr = factory->EnumAdapters1(i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND)
            break;
        if (FAILED(hr))
        {
            // On an enumeration failure an adapter may still have been handed
            // out - release the reference so the COM refcount is not leaked.
            if (adapter)
                adapter->Release();
            continue;
        }
        if (!adapter)
            continue;

        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
            desc.VendorId == INTEL_PCI_VENDOR_ID &&
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0)
        {
            DxgiIntelAdapter item;
            item.name        = WideToUtf8(desc.Description,
                                          sizeof(desc.Description) / sizeof(wchar_t));
            item.totalBytes  = static_cast<uint64_t>(desc.DedicatedVideoMemory);
            item.pciDeviceId = static_cast<unsigned>(desc.DeviceId);

            // IDXGIAdapter3::QueryVideoMemoryInfo (Windows 10 and newer), the
            // same query the AMD path uses.
            IDXGIAdapter3* adapter3 = nullptr;
            if (SUCCEEDED(adapter->QueryInterface(IID_IDXGIAdapter3,
                                                  reinterpret_cast<void**>(&adapter3))))
            {
                DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(
                        0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi)))
                {
                    item.usedBytes = vmi.CurrentUsage;
                    item.usedValid = true;
                }
                adapter3->Release();
            }
            out.push_back(item);
        }
        adapter->Release();
    }
    return !out.empty();
}

/// Short ASCII name of an IGCL return code, used in the log. nullptr means the
/// code is outside the table - the caller always prints the number as well.
const char* DecodeIgclResult(ctl_result_t res)
{
    switch (res)
    {
        case CTL_RESULT_SUCCESS:                        return "SUCCESS";
        case CTL_RESULT_ERROR_DEVICE_LOST:              return "DEVICE_LOST";
        case CTL_RESULT_ERROR_OUT_OF_HOST_MEMORY:       return "OUT_OF_HOST_MEMORY";
        case CTL_RESULT_ERROR_OUT_OF_DEVICE_MEMORY:     return "OUT_OF_DEVICE_MEMORY";
        case CTL_RESULT_ERROR_INSUFFICIENT_PERMISSIONS: return "INSUFFICIENT_PERMISSIONS";
        case CTL_RESULT_ERROR_NOT_AVAILABLE:            return "NOT_AVAILABLE";
        case CTL_RESULT_ERROR_UNINITIALIZED:            return "UNINITIALIZED";
        case CTL_RESULT_ERROR_UNSUPPORTED_VERSION:      return "UNSUPPORTED_VERSION";
        case CTL_RESULT_ERROR_UNSUPPORTED_FEATURE:      return "UNSUPPORTED_FEATURE";
        case CTL_RESULT_ERROR_INVALID_ARGUMENT:         return "INVALID_ARGUMENT";
        case CTL_RESULT_ERROR_INVALID_API_HANDLE:       return "INVALID_API_HANDLE";
        case CTL_RESULT_ERROR_INVALID_NULL_HANDLE:      return "INVALID_NULL_HANDLE";
        case CTL_RESULT_ERROR_INVALID_NULL_POINTER:     return "INVALID_NULL_POINTER";
        case CTL_RESULT_ERROR_INVALID_SIZE:             return "INVALID_SIZE";
        case CTL_RESULT_ERROR_UNSUPPORTED_SIZE:         return "UNSUPPORTED_SIZE";
        case CTL_RESULT_ERROR_LOAD:                     return "LOAD";
        case CTL_RESULT_ERROR_DEVICE_UNAVAILABLE:       return "DEVICE_UNAVAILABLE";
        default:                                        return nullptr;
    }
}

/// Reports one ABI probe (the probe buffers themselves come from igcl_min.h).
/// Nothing is logged when the driver accepted our Size and stayed inside the
/// structure - the check only speaks up on a mismatch.
void ReportAbiProbe(const char* callName, ctl_result_t res, bool wrotePast,
                    size_t structSize)
{
    if (res == CTL_RESULT_SUCCESS && !wrotePast)
        return;
    if (wrotePast)
    {
        LOGE("Intel ABI: %s wrote past our %zu byte structure - the driver uses "
             "a newer layout, igcl_min.h must be updated.", callName, structSize);
    }
    if (res != CTL_RESULT_SUCCESS)
    {
        const char* name = DecodeIgclResult(res);
        LOGE("Intel ABI: %s rejected Size=%zu, returned %s (0x%08X).",
             callName, structSize, name ? name : "unknown code",
             static_cast<unsigned>(res));
    }
}

} // namespace

bool IntelMonitor::LoadIgcl()
{
    // System32 only, the same restriction Intel's own wrapper applies
    // (LOAD_LIBRARY_SEARCH_SYSTEM32 in cApiWrapper.cpp).
    m_hCtl = LoadLibraryExW(L"ControlLib.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m_hCtl && GetLastError() == ERROR_INVALID_PARAMETER)
        m_hCtl = LoadLibraryW(L"ControlLib.dll");   // pre-8.1 search flags
    if (!m_hCtl)
    {
        LOGI("Intel: ControlLib.dll (IGCL) was not found, Intel GPU telemetry is "
             "unavailable. The library ships inside the Intel graphics driver package.");
        return false;
    }

    m_fnInit        = reinterpret_cast<decltype(m_fnInit)>(GetProcAddress(m_hCtl, "ctlInit"));
    m_fnClose       = reinterpret_cast<decltype(m_fnClose)>(GetProcAddress(m_hCtl, "ctlClose"));
    m_fnEnumDevices = reinterpret_cast<decltype(m_fnEnumDevices)>(GetProcAddress(m_hCtl, "ctlEnumerateDevices"));
    m_fnGetDevProps = reinterpret_cast<decltype(m_fnGetDevProps)>(GetProcAddress(m_hCtl, "ctlGetDeviceProperties"));
    if (!m_fnInit || !m_fnEnumDevices || !m_fnGetDevProps)
    {
        LOGE("Intel: ControlLib.dll does not export ctlInit/ctlEnumerateDevices/"
             "ctlGetDeviceProperties, its version is too old.");
        FreeIgcl();
        return false;
    }

    // The telemetry groups are optional: an older ControlLib.dll may not have
    // one, and the metrics of that group then stay N/A instead of failing the
    // whole vendor.
    std::vector<std::string> missing;
#define IGCL_OPTIONAL(field, exportName)                                        \
    do {                                                                        \
        field = reinterpret_cast<decltype(field)>(                              \
            GetProcAddress(m_hCtl, exportName));                                \
        if (!field)                                                             \
            missing.push_back(exportName);                                      \
    } while (false)

    IGCL_OPTIONAL(m_fnEnumEngines,  "ctlEnumEngineGroups");
    IGCL_OPTIONAL(m_fnEngineActivity, "ctlEngineGetActivity");
    IGCL_OPTIONAL(m_fnEnumTemps,    "ctlEnumTemperatureSensors");
    IGCL_OPTIONAL(m_fnTempProps,    "ctlTemperatureGetProperties");
    IGCL_OPTIONAL(m_fnTempState,    "ctlTemperatureGetState");
    IGCL_OPTIONAL(m_fnEnumFans,     "ctlEnumFans");
    IGCL_OPTIONAL(m_fnFanProps,     "ctlFanGetProperties");
    IGCL_OPTIONAL(m_fnFanState,     "ctlFanGetState");
    IGCL_OPTIONAL(m_fnEnumPower,    "ctlEnumPowerDomains");
    IGCL_OPTIONAL(m_fnPowerProps,   "ctlPowerGetProperties");
    IGCL_OPTIONAL(m_fnPowerEnergy,  "ctlPowerGetEnergyCounter");
    IGCL_OPTIONAL(m_fnEnumFreq,     "ctlEnumFrequencyDomains");
    IGCL_OPTIONAL(m_fnFreqProps,    "ctlFrequencyGetProperties");
    IGCL_OPTIONAL(m_fnFreqState,    "ctlFrequencyGetState");
#undef IGCL_OPTIONAL

    if (!missing.empty())
    {
        std::string joined;
        for (size_t i = 0; i < missing.size(); ++i)
            joined += (i ? ", " : "") + missing[i];
        LOGI("Intel: ControlLib.dll does not export %s - those metrics stay N/A.",
             joined.c_str());
    }

    // Initialization sequence as in Intel's own Telemetry_Samples.
    ctl_init_args_t args{};
    args.Size       = sizeof(args);
    args.Version    = 0;
    args.AppVersion = IGCL_MAKE_VERSION(IGCL_IMPL_MAJOR_VERSION, IGCL_IMPL_MINOR_VERSION);
    // Level Zero is what actually delivers the telemetry: Intel marks the flag
    // "usually required for telemetry, performance, frequency related APIs".
    // Without the Level Zero runtime of the driver ctlInit fails.
    args.flags      = CTL_INIT_FLAG_USE_LEVEL_ZERO;
    memset(&args.ApplicationUID, 0, sizeof(args.ApplicationUID));

    const ctl_result_t res = m_fnInit(&args, &m_api);
    if (res != CTL_RESULT_SUCCESS || !m_api)
    {
        const char* name = DecodeIgclResult(res);
        LOGE("Intel: ctlInit failed (%s 0x%08X). The Level Zero runtime of the "
             "Intel graphics driver is normally missing in that case.",
             name ? name : "unknown code", static_cast<unsigned>(res));
        m_api = nullptr;
        FreeIgcl();
        return false;
    }

    m_implMajor = static_cast<unsigned>(IGCL_MAJOR_OF(args.SupportedVersion));
    m_implMinor = static_cast<unsigned>(IGCL_MINOR_OF(args.SupportedVersion));
    LOGI("Intel: IGCL initialized, implementation version %u.%u.",
         m_implMajor, m_implMinor);

    OpenDxgi();
    return true;
}

void IntelMonitor::FreeIgcl()
{
    if (m_api && m_fnClose)
        m_fnClose(m_api);
    m_api = nullptr;
    if (m_hCtl)
    {
        FreeLibrary(m_hCtl);
        m_hCtl = nullptr;
    }
    CloseDxgi();
}

void IntelMonitor::OpenDxgi()
{
    m_hDxgi = LoadLibraryExA("dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m_hDxgi && GetLastError() == ERROR_INVALID_PARAMETER)
        m_hDxgi = LoadLibraryA("dxgi.dll");
    if (!m_hDxgi)
    {
        LOGI("Intel: dxgi.dll not loaded, the model name and VRAM stay N/A.");
        return;
    }
    using FnCreateDXGIFactory1 = HRESULT (*)(REFIID riid, void** ppFactory);
    FnCreateDXGIFactory1 createFactory = reinterpret_cast<FnCreateDXGIFactory1>(
        GetProcAddress(m_hDxgi, "CreateDXGIFactory1"));
    if (!createFactory)
    {
        LOGI("Intel: CreateDXGIFactory1 export missing, VRAM stays N/A.");
        return;
    }
    if (FAILED(createFactory(IID_IDXGIFactory1,
                             reinterpret_cast<void**>(&m_dxgiFactory))))
    {
        m_dxgiFactory = nullptr;
        LOGI("Intel: CreateDXGIFactory1 failed, VRAM stays N/A.");
    }
}

void IntelMonitor::CloseDxgi()
{
    if (m_dxgiFactory)
    {
        m_dxgiFactory->Release();
        m_dxgiFactory = nullptr;
    }
    if (m_hDxgi)
    {
        FreeLibrary(m_hDxgi);
        m_hDxgi = nullptr;
    }
}

bool IntelMonitor::InitAdapters()
{
    uint32_t count = 0;
    const ctl_result_t enumRes = m_fnEnumDevices(m_api, &count, nullptr);
    if (enumRes != CTL_RESULT_SUCCESS)
    {
        const char* name = DecodeIgclResult(enumRes);
        LOGE("Intel: ctlEnumerateDevices failed (%s 0x%08X).",
             name ? name : "unknown code", static_cast<unsigned>(enumRes));
        return false;
    }
    if (count == 0)
    {
        LOGI("Intel: IGCL reports no devices (driver unloaded or no Intel GPU).");
        return false;
    }
    if (count > 16)
        count = 16;

    std::vector<ctl_device_adapter_handle_t> handles(count, nullptr);
    if (m_fnEnumDevices(m_api, &count, handles.data()) != CTL_RESULT_SUCCESS)
    {
        LOGE("Intel: ctlEnumerateDevices failed on the second pass.");
        return false;
    }

    for (uint32_t i = 0; i < count && i < handles.size(); ++i)
    {
        if (!handles[i])
            continue;

        ctl_device_adapter_properties_t props{};
        props.Size    = sizeof(props);
        props.Version = 0;
        if (m_fnGetDevProps(handles[i], &props) != CTL_RESULT_SUCCESS)
            continue;
        if (props.device_type != CTL_DEVICE_TYPE_GRAPHICS)
            continue;
        // IGCL enumerates Intel adapters only; the vendor check is a guard
        // against a driver that reports something else. A zero field (an old
        // ControlLib.dll) is accepted rather than dropping the card.
        if (props.pci_vendor_id != 0 && props.pci_vendor_id != INTEL_PCI_VENDOR_ID)
            continue;

        Adapter a;
        a.handle       = handles[i];
        a.integrated   = (props.graphics_adapter_properties &
                          CTL_ADAPTER_PROPERTIES_FLAG_INTEGRATED) != 0;
        a.name         = NameFromBuffer(props.name, sizeof(props.name));
        a.pciDeviceId  = static_cast<unsigned>(props.pci_device_id);
        a.driverVersion = props.driver_version;
        a.bus          = props.adapter_bdf.bus;
        a.dev          = props.adapter_bdf.device;
        a.func         = props.adapter_bdf.function;
        if (a.name.empty())
        {
            char fallback[64];
            snprintf(fallback, sizeof(fallback), "Intel Graphics %04X:%04X",
                     INTEL_PCI_VENDOR_ID, static_cast<unsigned>(props.pci_device_id));
            a.name = fallback;
        }

        std::vector<ctl_engine_handle_t> engineHandles;
        EnumIgclHandles(m_fnEnumEngines, a.handle, engineHandles);
        for (ctl_engine_handle_t h : engineHandles)
        {
            EngineCounter e;
            e.handle = h;
            a.engines.push_back(e);
        }

        std::vector<ctl_temp_handle_t> tempHandles;
        EnumIgclHandles(m_fnEnumTemps, a.handle, tempHandles);
        for (ctl_temp_handle_t h : tempHandles)
        {
            TempSensor t;
            t.handle = h;
            ctl_temp_properties_t tp{};
            tp.Size    = sizeof(tp);
            tp.Version = 0;
            if (m_fnTempProps && m_fnTempProps(h, &tp) == CTL_RESULT_SUCCESS)
                t.type = static_cast<int>(tp.type);
            a.temps.push_back(t);
        }

        EnumIgclHandles(m_fnEnumFans, a.handle, a.fans);
        for (ctl_fan_handle_t h : a.fans)
        {
            ctl_fan_properties_t fp{};
            fp.Size    = sizeof(fp);
            fp.Version = 0;
            if (m_fnFanProps && m_fnFanProps(h, &fp) == CTL_RESULT_SUCCESS &&
                fp.maxRPM > a.fanMaxRpm)
            {
                a.fanMaxRpm = fp.maxRPM;   // -1 = the card does not report it
            }
        }

        std::vector<ctl_pwr_handle_t> powerHandles;
        EnumIgclHandles(m_fnEnumPower, a.handle, powerHandles);
        for (ctl_pwr_handle_t h : powerHandles)
        {
            PowerCounter p;
            p.handle = h;
            // The limit is a static property of the card: reading it once keeps
            // the once-per-second driver traffic down.
            ctl_power_properties_t pp{};
            pp.Size    = sizeof(pp);
            pp.Version = 0;
            if (m_fnPowerProps && m_fnPowerProps(h, &pp) == CTL_RESULT_SUCCESS)
            {
                const int32_t limitMw = (pp.maxLimit > 0) ? pp.maxLimit : pp.defaultLimit;
                if (limitMw > 0)
                    a.powerLimitWatts = static_cast<double>(limitMw) / 1000.0;   // mW -> W
            }
            a.powers.push_back(p);
        }

        std::vector<ctl_freq_handle_t> freqHandles;
        EnumIgclHandles(m_fnEnumFreq, a.handle, freqHandles);
        for (ctl_freq_handle_t h : freqHandles)
        {
            ctl_freq_properties_t fp{};
            fp.Size    = sizeof(fp);
            fp.Version = 0;
            if (!m_fnFreqProps || m_fnFreqProps(h, &fp) != CTL_RESULT_SUCCESS)
                continue;
            if (fp.type == CTL_FREQ_DOMAIN_GPU && !a.freqGpu)
                a.freqGpu = h;
            else if (fp.type == CTL_FREQ_DOMAIN_MEMORY && !a.freqMem)
                a.freqMem = h;
        }

        m_adapters.push_back(a);
    }

    if (m_adapters.empty())
    {
        LOGI("Intel: IGCL reported devices, but none of them is an Intel "
             "graphics adapter.");
        return false;
    }
    return true;
}

bool IntelMonitor::QueryVramDxgi(const Adapter& a, size_t adapterOrdinal,
                                size_t adapterCount, std::string& name,
                                uint64_t& totalBytes, uint64_t& usedBytes,
                                bool& usedValid)
{
    name.clear();
    totalBytes = 0;
    usedBytes  = 0;
    usedValid  = false;

    std::vector<DxgiIntelAdapter> list;
    if (!EnumerateDxgiIntel(m_dxgiFactory, list))
        return false;

    // DXGI reports no PCI address, so the pairing follows the AMD path: by
    // ordinal among the Intel adapters while both vendor lists agree on the
    // count, otherwise by the PCI device ID when exactly one candidate has it.
    const DxgiIntelAdapter* pick = nullptr;
    if (list.size() == adapterCount && adapterOrdinal < list.size())
        pick = &list[adapterOrdinal];

    if (!pick)
    {
        const DxgiIntelAdapter* candidate = nullptr;
        size_t matches = 0;
        for (const DxgiIntelAdapter& d : list)
        {
            if (a.pciDeviceId != 0 && d.pciDeviceId == a.pciDeviceId)
            {
                ++matches;
                candidate = &d;
            }
        }
        if (matches == 1)
            pick = candidate;
    }

    if (!pick)
        return false;

    name       = pick->name;
    totalBytes = pick->totalBytes;
    usedBytes  = pick->usedBytes;
    usedValid  = pick->usedValid;
    return true;
}

void IntelMonitor::CollectIgcl(std::vector<GpuMetrics>& out)
{
    for (size_t i = 0; i < m_adapters.size(); ++i)
    {
        Adapter& a = m_adapters[i];

        GpuMetrics gm{};
        gm.name = a.name + (a.integrated ? " (iGPU)" : "");

        // Utilization: the busiest engine group. ctl_engine_stats_t reports
        // activeTime and timestamp in microseconds, so the delta ratio is the
        // percentage directly. GT/RENDER/MEDIA cover overlapping hardware, so
        // the maximum is taken - the sum could exceed 100%. -1 (N/A) when no
        // engine gave two usable samples, so the viewers do not show an
        // unmeasured 0%.
        double load = -1.0;
        for (EngineCounter& e : a.engines)
        {
            ctl_engine_stats_t st{};
            st.Size    = sizeof(st);
            st.Version = 0;
            if (!m_fnEngineActivity ||
                m_fnEngineActivity(e.handle, &st) != CTL_RESULT_SUCCESS)
            {
                continue;
            }
            if (e.hasPrev && st.timestamp > e.prevStamp && st.activeTime >= e.prevActive)
            {
                const double pct =
                    static_cast<double>(st.activeTime - e.prevActive) * 100.0 /
                    static_cast<double>(st.timestamp - e.prevStamp);
                if (pct > load)
                    load = (pct > 100.0) ? 100.0 : pct;
            }
            e.prevActive = st.activeTime;
            e.prevStamp  = st.timestamp;
            e.hasPrev    = true;
        }
        gm.loadPercent = load;

        // Temperature: the GPU sensor, with the global maximum as a fallback.
        // A driver that does not support the sensor answers 0 (known gap of
        // some Arc models), which is reported as N/A and not as 0 degrees.
        double gpuTemp = -1.0;
        double anyTemp = -1.0;
        for (const TempSensor& t : a.temps)
        {
            double value = 0.0;
            if (!m_fnTempState || m_fnTempState(t.handle, &value) != CTL_RESULT_SUCCESS)
                continue;
            if (!(value > 0.0))
                continue;
            if (anyTemp < 0.0)
                anyTemp = value;
            if (t.type == CTL_TEMP_SENSORS_GPU)
                gpuTemp = value;
        }
        gm.temperature = (gpuTemp > 0.0) ? gpuTemp : ((anyTemp > 0.0) ? anyTemp : -1.0);

        // Fan: RPM and percent are separate requests, a card without a
        // tachometer answers only the percent one.
        if (!a.fans.empty() && m_fnFanState)
        {
            int32_t rpm = -1;
            if (m_fnFanState(a.fans[0], CTL_FAN_SPEED_UNITS_RPM, &rpm) == CTL_RESULT_SUCCESS &&
                rpm >= 0)
            {
                gm.fanRpm = rpm;
            }
            int32_t percent = -1;
            if (m_fnFanState(a.fans[0], CTL_FAN_SPEED_UNITS_PERCENT, &percent) == CTL_RESULT_SUCCESS &&
                percent >= 0)
            {
                gm.fanPercent = (percent > 100) ? 100.0 : static_cast<double>(percent);
            }
        }
        gm.fanMaxRpm = a.fanMaxRpm;

        // Power: IGCL has no instantaneous value, the watts are the delta of
        // the energy counter - microjoules over microseconds are watts exactly
        // (see ctl_power_energy_counter_t in igcl_min.h).
        for (PowerCounter& p : a.powers)
        {
            ctl_power_energy_counter_t en{};
            en.Size    = sizeof(en);
            en.Version = 0;
            if (!m_fnPowerEnergy ||
                m_fnPowerEnergy(p.handle, &en) != CTL_RESULT_SUCCESS)
            {
                continue;
            }
            if (p.hasPrev && en.timestamp > p.prevStamp && en.energy >= p.prevEnergy)
            {
                const double watts =
                    static_cast<double>(en.energy - p.prevEnergy) /
                    static_cast<double>(en.timestamp - p.prevStamp);
                if (watts >= 0.0 && watts < 1000.0)
                    gm.powerWatts = watts;
            }
            p.prevEnergy = en.energy;
            p.prevStamp  = en.timestamp;
            p.hasPrev    = true;
            if (gm.powerWatts >= 0.0)
                break;
        }
        gm.powerLimitWatts = a.powerLimitWatts;

        // Frequencies. The memory domain of IGCL reports the effective memory
        // rate multiplied by 8 (LibreHardwareMonitor divides it by the same
        // factor), so it is normalized before being stored.
        if (a.freqGpu && m_fnFreqState)
        {
            ctl_freq_state_t fs{};
            fs.Size    = sizeof(fs);
            fs.Version = 0;
            if (m_fnFreqState(a.freqGpu, &fs) == CTL_RESULT_SUCCESS && fs.actual > 0.0)
                gm.gpuFreqMhz = fs.actual;
        }
        if (a.freqMem && m_fnFreqState)
        {
            ctl_freq_state_t fs{};
            fs.Size    = sizeof(fs);
            fs.Version = 0;
            if (m_fnFreqState(a.freqMem, &fs) == CTL_RESULT_SUCCESS && fs.actual > 0.0)
                gm.vramFreqMhz = fs.actual / 8.0;
        }

        // Model name and VRAM from DXGI. The DXGI description is the label the
        // system uses everywhere else, so it wins over the IGCL name.
        std::string dxgiName;
        uint64_t total = 0, used = 0;
        bool     usedValid = false;
        if (QueryVramDxgi(a, i, m_adapters.size(), dxgiName, total, used, usedValid))
        {
            if (!dxgiName.empty())
                gm.name = dxgiName + (a.integrated ? " (iGPU)" : "");
            gm.vramTotalBytes = total;
            if (usedValid)
            {
                gm.vramUsedBytes = used;
                if (total > 0)
                    gm.vramLoadPercent = static_cast<double>(used) * 100.0 /
                                         static_cast<double>(total);
            }
        }

        out.push_back(gm);
    }

    if (!m_diagLogged)
    {
        m_diagLogged = true;
        for (const Adapter& a : m_adapters)
        {
            LOGI("DIAG Intel: adapter '%s' integrated=%d deviceId=0x%04X "
                 "bdf=%u:%u.%u engines=%zu temps=%zu fans=%zu powerDomains=%zu "
                 "limit=%.1fW fanMax=%d",
                 a.name.c_str(), a.integrated ? 1 : 0, a.pciDeviceId,
                 a.bus, a.dev, a.func,
                 a.engines.size(), a.temps.size(), a.fans.size(), a.powers.size(),
                 a.powerLimitWatts, a.fanMaxRpm);
        }
        AbiSelfCheck();
    }
}

void IntelMonitor::AbiSelfCheck()
{
    if (m_adapters.empty())
        return;

    const Adapter& a = m_adapters[0];

    // What the monitor assumes about the interface, so a report from the field
    // can be compared with Intel's header without rebuilding anything.
    LOGI("Intel ABI: IGCL %u.%u, adapter '%s' driverVersion=0x%016llX; local "
         "sizes props=%zu engineStats=%zu tempProps=%zu fanProps=%zu "
         "powerProps=%zu energy=%zu freqState=%zu",
         m_implMajor, m_implMinor, a.name.c_str(),
         static_cast<unsigned long long>(a.driverVersion),
         sizeof(ctl_device_adapter_properties_t),
         sizeof(ctl_engine_stats_t),
         sizeof(ctl_temp_properties_t),
         sizeof(ctl_fan_properties_t),
         sizeof(ctl_power_properties_t),
         sizeof(ctl_power_energy_counter_t),
         sizeof(ctl_freq_state_t));

    // Every probe is a call the monitor really makes, only into a buffer with
    // sentinel-filled space behind the structure.
    {
        IgclProbe<ctl_device_adapter_properties_t> p{};
        PrepareIgclProbe(p);
        ReportAbiProbe("ctlGetDeviceProperties",
                       m_fnGetDevProps(a.handle, &p.value),
                       IgclProbeWrittenPast(p), sizeof(ctl_device_adapter_properties_t));
    }
    if (!a.engines.empty() && m_fnEngineActivity)
    {
        IgclProbe<ctl_engine_stats_t> p{};
        PrepareIgclProbe(p);
        ReportAbiProbe("ctlEngineGetActivity",
                       m_fnEngineActivity(a.engines[0].handle, &p.value),
                       IgclProbeWrittenPast(p), sizeof(ctl_engine_stats_t));
    }
    if (!a.temps.empty() && m_fnTempProps)
    {
        IgclProbe<ctl_temp_properties_t> p{};
        PrepareIgclProbe(p);
        ReportAbiProbe("ctlTemperatureGetProperties",
                       m_fnTempProps(a.temps[0].handle, &p.value),
                       IgclProbeWrittenPast(p), sizeof(ctl_temp_properties_t));
    }
    if (!a.fans.empty() && m_fnFanProps)
    {
        IgclProbe<ctl_fan_properties_t> p{};
        PrepareIgclProbe(p);
        ReportAbiProbe("ctlFanGetProperties",
                       m_fnFanProps(a.fans[0], &p.value),
                       IgclProbeWrittenPast(p), sizeof(ctl_fan_properties_t));
    }
    if (!a.powers.empty())
    {
        if (m_fnPowerProps)
        {
            IgclProbe<ctl_power_properties_t> p{};
            PrepareIgclProbe(p);
            ReportAbiProbe("ctlPowerGetProperties",
                           m_fnPowerProps(a.powers[0].handle, &p.value),
                           IgclProbeWrittenPast(p), sizeof(ctl_power_properties_t));
        }
        if (m_fnPowerEnergy)
        {
            IgclProbe<ctl_power_energy_counter_t> p{};
            PrepareIgclProbe(p);
            ReportAbiProbe("ctlPowerGetEnergyCounter",
                           m_fnPowerEnergy(a.powers[0].handle, &p.value),
                           IgclProbeWrittenPast(p), sizeof(ctl_power_energy_counter_t));
        }
    }
    if (a.freqGpu && m_fnFreqState)
    {
        IgclProbe<ctl_freq_state_t> p{};
        PrepareIgclProbe(p);
        ReportAbiProbe("ctlFrequencyGetState",
                       m_fnFreqState(a.freqGpu, &p.value),
                       IgclProbeWrittenPast(p), sizeof(ctl_freq_state_t));
    }
}

#else

// ============================================================================
// Linux: the i915/xe kernel drivers. Temperature, fan and power limit come
// from hwmon, watts from the energy counter delta, utilization from the
// driver PMU (perf_event). Nothing here needs a vendor library.
// ============================================================================

#include "drm_min.h"    // hand-written DRM uapi for the VRAM query

#include <dirent.h>
#include <unistd.h>
#include <climits>
#include <cerrno>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>

namespace {

/// Trim whitespace characters from both ends.
std::string Trim(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

/// Read a text sysfs file. False if the file is missing or unreadable.
bool ReadSysfsStr(const std::string& path, std::string& out)
{
    FILE* f = fopen(path.c_str(), "r");
    if (!f)
        return false;
    char buf[512];
    bool ok = (fgets(buf, sizeof(buf), f) != nullptr);
    fclose(f);
    if (!ok)
        return false;
    out = Trim(buf);
    return !out.empty();
}

/// Read a numeric sysfs file. False on absence/error/garbage input.
bool ReadSysfsLL(const std::string& path, long long& out)
{
    std::string s;
    if (!ReadSysfsStr(path, s))
        return false;
    errno = 0;
    char* end = nullptr;
    long long v = strtoll(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str())
        return false;
    out = v;
    return true;
}

/// Target name of a sysfs symlink (basename of readlink). Empty if not a link.
std::string LinkBaseName(const std::string& path)
{
    char buf[PATH_MAX];
    ssize_t n = readlink(path.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0)
        return "";
    buf[n] = '\0';
    const std::string target(buf);
    size_t pos = target.find_last_of('/');
    return (pos == std::string::npos) ? target : target.substr(pos + 1);
}

/// Canonical path (symlinks resolved). Empty on error.
std::string RealPath(const std::string& path)
{
    char buf[PATH_MAX];
    if (!realpath(path.c_str(), buf))
        return "";
    return buf;
}

/// Names of the entries of a directory (files and subdirectories).
std::vector<std::string> ListDirEntries(const std::string& base)
{
    std::vector<std::string> names;
    DIR* dir = opendir(base.c_str());
    if (!dir)
        return names;
    dirent* ent;
    while ((ent = readdir(dir)) != nullptr)
    {
        if (ent->d_name[0] == '.')
            continue;
        names.push_back(ent->d_name);
    }
    closedir(dir);
    return names;
}

/// Monotonic clock in microseconds, the base of the energy counter delta.
uint64_t MonotonicUs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// hwmon directories of this DRM card. Primary route:
/// /sys/class/drm/cardN/device/hwmon/hwmonX. Fallback route: walk the hwmon
/// class directory and keep the sensors whose canonical path lies inside the
/// card directory (the same two-step search the AMD path uses).
std::vector<std::string> FindHwmonDirs(const std::string& devPath,
                                       const std::string& hwmonClassRoot)
{
    std::vector<std::string> dirs;

    const std::string localHwmon = devPath + "/hwmon";
    for (const std::string& entry : ListDirEntries(localHwmon))
    {
        if (entry.compare(0, 5, "hwmon") == 0)
            dirs.push_back(localHwmon + "/" + entry);
    }
    if (!dirs.empty())
        return dirs;

    const std::string devReal = RealPath(devPath);
    if (devReal.empty())
        return dirs;

    const std::string hwmonRoot = hwmonClassRoot;
    for (const std::string& entry : ListDirEntries(hwmonRoot))
    {
        const std::string hdir = hwmonRoot + "/" + entry;
        std::string name;
        if (!ReadSysfsStr(hdir + "/name", name))
            continue;
        // hwmon device names registered by the Intel DRM drivers.
        if (name != "i915" && name != "xe")
            continue;
        const std::string hReal = RealPath(hdir);
        if (hReal.size() > devReal.size() &&
            hReal.compare(0, devReal.size(), devReal) == 0 &&
            hReal[devReal.size()] == '/')
        {
            dirs.push_back(hReal);
        }
    }
    return dirs;
}

/// Value of one hwmon file, tried in every sensor directory of the card.
bool ReadHwmonLL(const std::vector<std::string>& dirs, const char* fileName,
                 long long& value)
{
    for (const std::string& dir : dirs)
    {
        if (ReadSysfsLL(dir + "/" + fileName, value))
            return true;
    }
    return false;
}

/// GPU temperature from hwmon. i915 registers the package sensor as temp1_*,
/// the xe driver numbers its sensors from temp2_* (documented in
/// sysfs-driver-intel-xe-hwmon), so the scan takes the sensor whose label
/// names the GPU and otherwise the lowest numbered one. Sensors labelled as
/// memory are never used for the GPU row.
bool ReadGpuTemperature(const std::vector<std::string>& dirs, double& celsius)
{
    long long bestMilli = 0;
    int       bestScore = -1;
    int       bestIdx   = 0;

    for (const std::string& dir : dirs)
    {
        for (int n = 1; n <= 24; ++n)
        {
            char inFile[32];
            char labelFile[32];
            snprintf(inFile, sizeof(inFile), "temp%d_input", n);
            snprintf(labelFile, sizeof(labelFile), "temp%d_label", n);

            long long milli = 0;
            if (!ReadSysfsLL(dir + "/" + inFile, milli))
                continue;

            std::string label;
            ReadSysfsStr(dir + "/" + labelFile, label);
            std::string lower = label;
            for (char& ch : lower)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));

            int score = 1;
            if (lower.find("mem") != std::string::npos ||
                lower.find("dimm") != std::string::npos)
            {
                score = -1;                      // memory sensor: not the GPU
            }
            else if (lower.find("gpu") != std::string::npos ||
                     lower.find("package") != std::string::npos)
            {
                score = 2;
            }
            if (score < 0)
                continue;
            // Better label wins, then the lower sensor number.
            if (bestIdx == 0 || score > bestScore ||
                (score == bestScore && n < bestIdx))
            {
                bestScore = score;
                bestIdx   = n;
                bestMilli = milli;
            }
        }
    }

    if (bestIdx == 0)
        return false;
    celsius = static_cast<double>(bestMilli) / 1000.0;
    return true;
}

/// Highest fan tachometer of the card (fan1..fan3 in the xe driver). hwmon
/// reports RPM only: there is no fan percentage and fanN_max is an alarm
/// threshold, not a rated speed, so neither is used.
bool ReadMaxFan(const std::vector<std::string>& dirs, int& rpm)
{
    bool found = false;
    rpm = 0;
    for (int n = 1; n <= 4; ++n)
    {
        char fileName[24];
        snprintf(fileName, sizeof(fileName), "fan%d_input", n);
        long long value = 0;
        if (!ReadHwmonLL(dirs, fileName, value))
            continue;
        if (value < 0)
            continue;
        if (!found || value > rpm)
        {
            rpm  = static_cast<int>(value);
            found = true;
        }
    }
    return found;
}

/// config=0x... (i915) or event=0x... (xe) from a PMU event description file.
bool ReadEventConfig(const std::string& path, uint64_t& config)
{
    std::string s;
    if (!ReadSysfsStr(path, s))
        return false;
    const size_t eq = s.find('=');
    if (eq == std::string::npos || eq == 0)
        return false;
    const std::string key = s.substr(0, eq);
    if (key != "config" && key != "event")
        return false;

    errno = 0;
    char* end = nullptr;
    const unsigned long long v = strtoull(s.c_str() + eq + 1, &end, 16);
    if (errno != 0 || end == s.c_str() + eq + 1)
        return false;
    config = static_cast<uint64_t>(v);
    return true;
}

/// Reads the entries of a sysfs directory into "name=value" strings ("=?" for
/// entries that are not readable text, e.g. subdirectories). Optionally only
/// names starting with a prefix, and always bounded: a diagnostic dump must
/// not flood the log on a driver with a long attribute list.
std::vector<std::string> DumpSysfsAttrs(const std::string& dir, size_t maxAttrs,
                                        const char* prefix = nullptr,
                                        bool (*keep)(const std::string&) = nullptr)
{
    std::vector<std::string> out;
    for (const std::string& name : ListDirEntries(dir))
    {
        if (prefix && name.compare(0, std::strlen(prefix), prefix) != 0)
            continue;
        if (keep && !keep(name))
            continue;
        if (out.size() >= maxAttrs)
        {
            out.push_back("...");
            break;
        }
        std::string value;
        if (ReadSysfsStr(dir + "/" + name, value))
            out.push_back(name + "=" + value);
        else
        {
            // Not readable as text: most often a subdirectory (port connectors
            // under the card, hwmon under the device, driver under the device).
            struct stat st;
            const std::string full = dir + "/" + name;
            if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
                out.push_back(name + "=<dir>");
            else
                out.push_back(name + "=?");
        }
    }
    return out;
}

/// PCI device attributes worth logging: the identity files, the power state and
/// anything whose name mentions memory - that is the only place a driver could
/// expose a VRAM size without a query. The rest of the directory on a real card
/// is SR-IOV knobs, i2c adapters and BAR plumbing: dozens of lines of noise.
bool IsInterestingDeviceAttr(const std::string& name)
{
    static const char* kExact[] = { "vendor", "device", "class", "revision",
                                    "subsystem_vendor", "subsystem_device",
                                    "power_state", "driver", "label", "enable" };
    for (const char* want : kExact)
    {
        if (name == want)
            return true;
    }
    return name.find("mem") != std::string::npos ||
           name.find("bar") != std::string::npos ||
           name.find("resource0") != std::string::npos;
}

/// Writes a labelled list of attributes, six per log line.
void LogSysfsAttrs(const char* label, const std::string& where,
                   const std::vector<std::string>& attrs){
    if (attrs.empty())
    {
        LOGI("%s: %s: (none)", label, where.c_str());
        return;
    }
    std::string line;
    for (size_t i = 0; i < attrs.size(); ++i)
    {
        if (!line.empty())
            line += ' ';
        line += attrs[i];
        if ((i % 6) == 5 || i + 1 == attrs.size())
        {
            LOGI("%s: %s: %s", label, where.c_str(), line.c_str());
            line.clear();
        }
    }
}

/// Bit range of one PMU format attribute: the file format/<name> contains
/// "config:60-63" (a single bit is written as "config:5"). The encoding of the
/// engine events is read from these files instead of being hardcoded, so a
/// kernel that moves the bit fields is still parsed correctly.
bool ReadPmuFormatRange(const std::string& formatDir, const std::string& name,
                        uint32_t& lsb, uint32_t& msb)
{
    std::string s;
    if (!ReadSysfsStr(formatDir + "/" + name, s))
        return false;

    const size_t colon = s.find(':');
    if (colon == std::string::npos || colon + 1 >= s.size())
        return false;

    errno = 0;
    char* end = nullptr;
    unsigned long lo = strtoul(s.c_str() + colon + 1, &end, 10);
    if (errno != 0 || end == s.c_str() + colon + 1 || lo > 63)
        return false;

    unsigned long hi = lo;
    if (end && *end == '-')
    {
        char* end2 = nullptr;
        errno = 0;
        hi = strtoul(end + 1, &end2, 10);
        if (errno != 0 || end2 == end + 1 || hi < lo || hi > 63)
            return false;
    }

    lsb = static_cast<uint32_t>(lo);
    msb = static_cast<uint32_t>(hi);
    return true;
}

/// Opens one counter of a PMU type. pid -1 with the given CPU means
/// system-wide counting, the only mode a GPU PMU offers; it needs CAP_PERFMON
/// (or perf_event_paranoid set to 0), which a normal desktop session lacks.
/// Returns the counter descriptor, or -(errno) when the kernel refused the
/// event: the caller has to tell a permission denial (retrying the other events
/// is pointless) from a rejected event encoding (try the next one).
int OpenPmuCounter(uint32_t pmuType, uint64_t config, int cpu)
{
    struct perf_event_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.type   = pmuType;
    attr.size   = sizeof(attr);
    attr.config = config;
    // Time enabled is read along with the value: the i915 counters are
    // nanoseconds and the window they cover has to come from the same read.
    attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED;
    attr.disabled    = 1;

    const long fd = syscall(__NR_perf_event_open, &attr, -1, cpu, -1, 0);
    if (fd < 0)
        return -errno;

    ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
    return static_cast<int>(fd);
}

/// Reads the "cpumask" attribute of a PMU directory: the list of CPUs the
/// kernel accepts counters on ("0", "0,2,4", "0-11"). A GPU PMU is registered
/// on one CPU only - i915_pmu_event_init answers -EINVAL for anything else
/// ("only allow running on one cpu at a time: if (!cpumask_test_cpu(event->cpu,
/// &i915_pmu_cpumask))") - so the counter has to be created on that CPU and not
/// on whichever CPU the poll thread happens to run on.
bool ReadPmuCpuMaskFirst(const std::string& pmuDir, int& cpu)
{
    std::string s;
    if (!ReadSysfsStr(pmuDir + "/cpumask", s))
        return false;

    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
        ++i;
    if (i >= s.size() || s[i] < '0' || s[i] > '9')
        return false;

    long long value = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9')
    {
        value = value * 10 + (s[i] - '0');
        ++i;
        if (value > 4096)           // absurd: refuse to use a garbage mask
            return false;
    }
    cpu = static_cast<int>(value);
    return true;
}

/// Utilization as the ratio of two counter deltas, clamped to [0, 100]. Returns
/// -1 when the window is empty or a counter went backwards: the drivers restart
/// their counters on a GPU reset or a driver reload, and a nonsense delta must
/// not become a 0% or a 4000% reading.
double PercentFromDeltas(uint64_t prevActive, uint64_t active,
                         uint64_t prevWindow, uint64_t window)
{
    if (window <= prevWindow || active < prevActive)
        return -1.0;

    const double pct = static_cast<double>(active - prevActive) * 100.0 /
                       static_cast<double>(window - prevWindow);
    if (!(pct >= 0.0))
        return -1.0;
    return (pct > 100.0) ? 100.0 : pct;
}

/// Reads a value out of a kernel reply buffer with a bounds check. The reply is
/// produced by a driver, so neither its item count nor its size is trusted.
template <typename T>
bool ReadFromBlob(const std::vector<uint8_t>& blob, size_t offset, T& out)
{
    if (offset + sizeof(T) > blob.size())
        return false;
    memcpy(&out, blob.data() + offset, sizeof(T));
    return true;
}

/// Sums the device-local memory regions of an i915 MEMORY_REGIONS reply.
/// probed_size/unallocated_size are (uint64_t)-1 when the driver does not know
/// them, which is reported as "unknown" and not as zero.
void ParseI915Regions(const std::vector<uint8_t>& blob, uint64_t& total,
                      uint64_t& used, bool& usedValid, unsigned& regions)
{
    total = 0;
    used  = 0;
    usedValid = false;
    regions   = 0;

    if (blob.size() < sizeof(LgI915QueryMemoryRegions))
        return;

    uint32_t numRegions = 0;
    if (!ReadFromBlob(blob, 0, numRegions))
        return;

    const size_t header = sizeof(LgI915QueryMemoryRegions);
    const size_t stride = sizeof(LgI915MemoryRegionInfo);
    if (numRegions > static_cast<uint32_t>((blob.size() - header) / stride))
        return;

    for (uint32_t i = 0; i < numRegions; ++i)
    {
        LgI915MemoryRegionInfo info{};
        if (!ReadFromBlob(blob, header + static_cast<size_t>(i) * stride, info))
            break;

        ++regions;
        if (info.region.memoryClass != LG_I915_MEMORY_CLASS_DEVICE)
            continue;

        if (info.probedSize == UINT64_MAX)
            continue;
        total += info.probedSize;

        if (info.unallocatedSize != UINT64_MAX && info.unallocatedSize <= info.probedSize)
        {
            used += info.probedSize - info.unallocatedSize;
            usedValid = true;
        }
    }
}

/// Sums the VRAM regions of an xe MEM_REGIONS reply. The kernel documents the
/// "used" field as only reliable for a client with CAP_PERFMON or
/// CAP_SYS_ADMIN - without the capability it reads as zero - so a zero is
/// treated as "usage unknown" instead of as an empty card.
void ParseXeRegions(const std::vector<uint8_t>& blob, uint64_t& total,
                    uint64_t& used, bool& usedValid, unsigned& regions)
{
    total = 0;
    used  = 0;
    usedValid = false;
    regions   = 0;

    if (blob.size() < sizeof(LgXeQueryMemRegions))
        return;

    uint32_t numRegions = 0;
    if (!ReadFromBlob(blob, 0, numRegions))
        return;

    const size_t header = sizeof(LgXeQueryMemRegions);
    const size_t stride = sizeof(LgXeMemRegion);
    if (numRegions > static_cast<uint32_t>((blob.size() - header) / stride))
        return;

    for (uint32_t i = 0; i < numRegions; ++i)
    {
        LgXeMemRegion region{};
        if (!ReadFromBlob(blob, header + static_cast<size_t>(i) * stride, region))
            break;

        ++regions;
        if (region.memClass != LG_XE_MEM_REGION_CLASS_VRAM)
            continue;

        total += region.totalSize;
        if (region.used > 0)
        {
            used += region.used;
            usedValid = true;
        }
    }
}

/// PMU directory names to try for a driver: the plain driver name first (an
/// integrated GPU registers its i915 PMU as just "i915", only a discrete one
/// gets "i915_<pci>") and the per-device spelling, in which the kernel replaces
/// the colons of the PCI address by underscores because tools/perf reserves
/// them. Both spellings are probed instead of guessed.
std::vector<std::string> PmuNameCandidates(const std::string& driver, const std::string& bdf)
{
    std::vector<std::string> names;
    if (driver.empty())
        return names;

    names.push_back(driver);
    if (!bdf.empty())
    {
        std::string per = driver + "_" + bdf;
        for (char& ch : per)
        {
            if (ch == ':')
                ch = '_';
        }
        names.push_back(per);
    }
    return names;
}

} // namespace

bool IntelMonitor::ResolvePmuDir(const Card& card, std::string& dir, long long& pmuType) const
{
    const std::string root = m_sysRoot + "/bus/event_source/devices/";
    for (const std::string& name : PmuNameCandidates(card.driver, card.bdf))
    {
        long long value = 0;
        if (ReadSysfsLL(root + name + "/type", value) && value > 0)
        {
            dir     = root + name;
            pmuType = value;
            return true;
        }
    }
    dir.clear();
    pmuType = 0;
    return false;
}

bool IntelMonitor::LoadSysfs()
{
    const std::string drmRoot = m_sysRoot + "/class/drm";
    for (const std::string& entry : ListDirEntries(drmRoot))
    {
        // Only cardN entries are cards; cardN-OutputN connectors are skipped.
        if (entry.compare(0, 4, "card") != 0 || entry.size() <= 4)
            continue;
        bool digitsOnly = true;
        for (size_t i = 4; i < entry.size(); ++i)
        {
            if (entry[i] < '0' || entry[i] > '9')
            {
                digitsOnly = false;
                break;
            }
        }
        if (!digitsOnly)
            continue;

        const std::string cardPath = drmRoot + "/" + entry;
        const std::string devPath  = cardPath + "/device";

        std::string vendor;
        if (!ReadSysfsStr(devPath + "/vendor", vendor) || vendor != "0x8086")
            continue;

        // The chipset itself has many Intel PCI devices; only display
        // controllers (class 0x03xxxx) are GPUs.
        std::string cls;
        if (ReadSysfsStr(devPath + "/class", cls))
        {
            if (cls.size() < 4 || cls.compare(0, 2, "0x") != 0 ||
                cls.compare(2, 2, "03") != 0)
            {
                continue;
            }
        }

        Card c;
        c.cardPath = cardPath;
        c.devPath  = devPath;
        c.driver   = LinkBaseName(devPath + "/driver");

        const std::string devReal = RealPath(devPath);
        if (!devReal.empty())
        {
            const size_t pos = devReal.find_last_of('/');
            if (pos != std::string::npos)
                c.bdf = devReal.substr(pos + 1);
        }

        std::string devId;
        ReadSysfsStr(devPath + "/device", devId);
        c.vendorId = vendor;
        c.deviceId = devId;
        const std::string friendly = AmdMonitor::ResolvePciName("0x8086", devId);
        if (!friendly.empty())
            c.name = friendly;
        else if (!c.driver.empty())
            c.name = std::string("Intel Graphics (") + c.driver + ")";
        else
            c.name = "Intel Graphics";

        c.hwmonDirs = FindHwmonDirs(devPath, m_sysRoot + "/class/hwmon");
        m_cards.push_back(c);
    }

    if (m_cards.empty())
    {
        LOGI("Intel: no Intel display device (PCI vendor 0x8086) in /sys/class/drm. "
             "No i915/xe driver, or the GPU is not visible here: WSL2 exposes only "
             "a synthetic paravirtual adapter and has no Intel hwmon/PMU at all.");
        return false;
    }

    for (const Card& c : m_cards)
    {
        LOGI("Intel: %s at %s (driver=%s, hwmon devices=%zu)",
             c.name.c_str(),
             c.bdf.empty() ? c.cardPath.c_str() : c.bdf.c_str(),
             c.driver.empty() ? "unknown" : c.driver.c_str(),
             c.hwmonDirs.size());
    }
    return true;
}

void IntelMonitor::OpenPmuCounters(Card& card)
{
    card.pmuTried = true;

    // The i915 PMU publishes "<engine>-busy" counters whose unit is nanoseconds
    // (drivers/gpu/drm/i915/i915_pmu.c), the xe PMU publishes engine activity in
    // reference-clock ticks (drivers/gpu/drm/xe/xe_pmu.c). Both end up as a
    // ratio of two counters of the same clock, so neither needs a vendor
    // library; any other driver has no PMU to read and stays unreported.
    if (card.driver != "i915" && card.driver != "xe")
    {
        LOGI("Intel: GPU utilization needs the i915 or the xe PMU (driver=%s) - "
             "the utilization of this card is not reported.",
             card.driver.empty() ? "none" : card.driver.c_str());
        return;
    }
    std::string pmuDir;
    long long   pmuTypeValue = 0;
    if (!ResolvePmuDir(card, pmuDir, pmuTypeValue))
    {
        // Say what was tried and what the kernel really offers for this driver,
        // so the log answers "unknown spelling" versus "no PMU at all".
        std::string tried;
        for (const std::string& n : PmuNameCandidates(card.driver, card.bdf))
        {
            if (!tried.empty())
                tried += ", ";
            tried += n;
        }
        std::string seen;
        for (const std::string& e : ListDirEntries(m_sysRoot + "/bus/event_source/devices"))
        {
            if (card.driver.empty() || e.compare(0, card.driver.size(), card.driver) != 0)
                continue;
            if (!seen.empty())
                seen += ' ';
            seen += e;
        }
        LOGI("Intel: no %s PMU in %s/bus/event_source/devices (tried: %s; sources "
             "starting with '%s': %s) - GPU utilization is not reported.",
             card.driver.c_str(), m_sysRoot.c_str(), tried.c_str(),
             card.driver.c_str(), seen.empty() ? "none" : seen.c_str());
        return;
    }
    card.pmuDir  = pmuDir;
    const uint32_t pmuType = static_cast<uint32_t>(pmuTypeValue);
    LOGI("Intel: %s PMU found at %s (type=%lld).",
         card.driver.c_str(), pmuDir.c_str(), pmuTypeValue);

    // CPU the counters have to be created on. The PMU's own cpumask is the
    // answer when the kernel publishes it; the thread's current CPU and CPU 0
    // are the fallbacks for a driver without that attribute. Getting this wrong
    // is silent: the kernel simply refuses every counter with EINVAL.
    std::vector<int> cpuCandidates;
    int pmuCpu = -1;
    if (ReadPmuCpuMaskFirst(pmuDir, pmuCpu))
        cpuCandidates.push_back(pmuCpu);
    const int selfCpu = sched_getcpu();
    if (selfCpu >= 0 &&
        std::find(cpuCandidates.begin(), cpuCandidates.end(), selfCpu) == cpuCandidates.end())
        cpuCandidates.push_back(selfCpu);
    if (std::find(cpuCandidates.begin(), cpuCandidates.end(), 0) == cpuCandidates.end())
        cpuCandidates.push_back(0);

    // Once a counter opened on one CPU, every later counter of the same card is
    // created there: the kernel is consistent about it, and probing every CPU
    // for every event would be pointless work.
    int workingCpu = -1;
    auto openCounter = [&](uint64_t config) -> int
    {
        std::vector<int> order;
        if (workingCpu >= 0)
            order.push_back(workingCpu);
        for (int c : cpuCandidates)
        {
            if (c != workingCpu)
                order.push_back(c);
        }

        for (int cpu : order)
        {
            const int fd = OpenPmuCounter(pmuType, config, cpu);
            if (fd >= 0)
            {
                workingCpu = cpu;
                return fd;
            }
            // Only a rejected CPU is worth retrying; a permission denial or an
            // unsupported event gives the same answer on every CPU.
            if (fd != -EINVAL)
                return fd;
        }
        return -EINVAL;
    };

    // A kernel that refuses the counters does so for every event, so the first
    // permission error ends the probe and is the one error reported. Any other
    // rejection (an event this driver instance does not accept) is recorded as
    // well: without the errno and the paranoid setting a field log cannot tell
    // "not allowed to ask" from "the answer does not exist".
    bool permissionDenied = false;
    int  permissionErrno  = 0;
    bool otherDenied      = false;
    int  otherErrno       = 0;
    std::string otherEvent;
    size_t probedEvents   = 0;

    if (card.driver == "i915")
    {
        for (const std::string& event : ListDirEntries(pmuDir + "/events"))
        {
            // Engine busy events only, the ".unit" descriptors are skipped.
            if (event.size() < 5 || event.compare(event.size() - 5, 5, "-busy") != 0)
                continue;
            if (card.pmu.size() >= 16)
                break;

            // Unit check, best effort: kernels without the .unit descriptor still
            // count nanoseconds, so only an explicit other unit rejects the event.
            std::string unit;
            if (ReadSysfsStr(pmuDir + "/events/" + event + ".unit", unit) && unit != "ns")
                continue;

            uint64_t config = 0;
            if (!ReadEventConfig(pmuDir + "/events/" + event, config))
                continue;

            ++probedEvents;
            const int fd = openCounter(config);
            if (fd < 0)
            {
                if (fd == -EACCES || fd == -EPERM)
                {
                    permissionDenied = true;
                    permissionErrno  = -fd;
                    break;
                }
                if (!otherDenied)
                {
                    otherDenied = true;
                    otherErrno  = -fd;
                    otherEvent  = event + " config=0x" + [&] {
                        char buf[24];
                        snprintf(buf, sizeof(buf), "%llx",
                                 static_cast<unsigned long long>(config));
                        return std::string(buf);
                    }();
                }
                continue;
            }

            PmuCounter counter;
            counter.fd = fd;
            card.pmu.push_back(counter);
        }
    }
    else
    {
        // xe: active ticks and total ticks of one engine are counted against the
        // same GT reference clock, so their delta ratio is the utilization of
        // that engine and the clock frequency never enters the calculation.
        //
        // The sysfs event files carry only the event id ("event=0x02"): the gt,
        // engine_class and engine_instance bits of the perf config have to be
        // filled in by the client. Their positions are read from the format/
        // directory of the PMU, and which engines exist is probed - the driver
        // rejects an unknown engine in its event_init callback, so a successful
        // perf_event_open is the available evidence that the engine is real.
        uint32_t classLsb = 0, classMsb = 0;
        uint32_t instLsb  = 0, instMsb  = 0;
        if (!ReadPmuFormatRange(pmuDir + "/format", "engine_class", classLsb, classMsb) ||
            !ReadPmuFormatRange(pmuDir + "/format", "engine_instance", instLsb, instMsb))
        {
            LOGI("Intel: the xe PMU %s has no engine_class/engine_instance format "
                 "description - GPU utilization is not reported.", pmuDir.c_str());
            return;
        }

        uint64_t activeId = 0;
        uint64_t totalId  = 0;
        if (!ReadEventConfig(pmuDir + "/events/engine-active-ticks", activeId) ||
            !ReadEventConfig(pmuDir + "/events/engine-total-ticks", totalId))
        {
            LOGI("Intel: the xe PMU %s has no engine-active-ticks and "
                 "engine-total-ticks events (the kernel exposes them only from "
                 "v6.15 and only when the GuC reports engine activity) - GPU "
                 "utilization is not reported.", pmuDir.c_str());
            return;
        }

        // Engine classes of the driver (other, copy, video decode, video
        // enhance, compute, 3D) and up to 8 instances each, always on GT 0: a
        // discrete Arc has a single GT, and a client that guesses a GT that does
        // not exist simply gets its event rejected.
        for (uint32_t engineClass = 0;
             engineClass <= 5 && card.pmu.size() < 16 && !permissionDenied;
             ++engineClass)
        {
            for (uint32_t instance = 0;
                 instance < 8 && card.pmu.size() < 16 && !permissionDenied;
                 ++instance)
            {
                const uint64_t bits =
                    (static_cast<uint64_t>(engineClass) << classLsb) |
                    (static_cast<uint64_t>(instance) << instLsb);

                ++probedEvents;
                const int activeFd = openCounter(activeId | bits);
                if (activeFd < 0)
                {
                    if (activeFd == -EACCES || activeFd == -EPERM)
                    {
                        permissionDenied = true;
                        permissionErrno  = -activeFd;
                        break;
                    }
                    // ENOENT/EINVAL are the normal answer for an engine this
                    // card does not have, so they are not worth reporting; any
                    // other code is recorded once.
                    if (!otherDenied && -activeFd != ENOENT && -activeFd != EINVAL)
                    {
                        otherDenied = true;
                        otherErrno  = -activeFd;
                        otherEvent  = "engine-active-ticks class=" +
                                      std::to_string(engineClass) +
                                      " instance=" + std::to_string(instance);
                    }
                    continue;
                }

                const int totalFd = openCounter(totalId | bits);
                if (totalFd < 0)
                {
                    close(activeFd);
                    if (totalFd == -EACCES || totalFd == -EPERM)
                    {
                        permissionDenied = true;
                        permissionErrno  = -totalFd;
                        break;
                    }
                    continue;
                }

                PmuCounter counter;
                counter.fd      = activeFd;
                counter.fdTotal = totalFd;
                card.pmu.push_back(counter);
            }
        }
    }

    if (card.pmu.empty())
    {
        // /proc/sys/kernel/perf_event_paranoid decides who may count at all: 2
        // is the usual desktop default, 4 (Ubuntu 24.04) additionally denies PMU
        // counters to unprivileged callers even for their own process.
        long long paranoid = -1;
        ReadSysfsLL("/proc/sys/kernel/perf_event_paranoid", paranoid);

        if (permissionDenied)
        {
            LOGI("Intel: perf_event_open for the %s PMU failed (errno=%d, "
                 "perf_event_paranoid=%lld). The engine counters of the driver "
                 "PMU are restricted by the kernel, and this application never "
                 "requests elevated rights - the utilization of this card stays "
                 "unreported.", card.driver.c_str(), permissionErrno, paranoid);
        }
        else if (otherDenied)
        {
            // The counters are reachable but this driver instance refuses the
            // event: usually the platform does not support it, or the event is
            // reserved to root (perf_event_paranoid 4 on the kernel that
            // introduced the PMU access check).
            LOGI("Intel: the %s PMU (%s) refused %s: errno=%d, "
                 "perf_event_paranoid=%lld, probed events=%zu - GPU utilization "
                 "is not reported.", card.driver.c_str(), pmuDir.c_str(),
                 otherEvent.c_str(), otherErrno, paranoid, probedEvents);
        }
        else
        {
            LOGI("Intel: the %s PMU (%s) exposes no engine counter events "
                 "(found %zu) - GPU utilization is not reported.",
                 card.driver.c_str(), pmuDir.c_str(), probedEvents);
        }
        return;
    }
    LOGI("Intel: %s PMU opened, %zu engine counters for %s (counters created on "
         "cpu %d).", card.driver.c_str(), card.pmu.size(), card.bdf.c_str(), workingCpu);
}

void IntelMonitor::ClosePmuCounters(Card& card)
{
    for (PmuCounter& p : card.pmu)
    {
        if (p.fd >= 0)
            close(p.fd);
        if (p.fdTotal >= 0)
            close(p.fdTotal);
        p.fd      = -1;
        p.fdTotal = -1;
    }
    card.pmu.clear();
}

std::string IntelMonitor::FindRenderNode(const Card& card) const
{
    // udev keeps a stable name per PCI function: /dev/dri/by-path/
    // pci-0000:03:00.0-render. Checked first because it needs no matching.
    if (!card.bdf.empty())
    {
        const std::string byPath = m_driRoot + "/by-path/pci-" + card.bdf + "-render";
        if (access(byPath.c_str(), R_OK) == 0)
            return byPath;
    }

    // Otherwise the renderD node of this card is the one whose sysfs device is
    // the same PCI function as the card's: /sys/class/drm/renderDN/device
    // resolves to the same directory as /sys/class/drm/cardN/device.
    const std::string devReal = RealPath(card.devPath);
    if (devReal.empty())
        return "";

    for (const std::string& entry : ListDirEntries(m_sysRoot + "/class/drm"))
    {
        if (entry.compare(0, 7, "renderD") != 0)
            continue;
        if (RealPath(m_sysRoot + "/class/drm/" + entry + "/device") == devReal)
            return m_driRoot + "/" + entry;
    }
    return "";
}

bool IntelMonitor::OpenDrm(Card& card)
{
    if (card.drmFd >= 0)
        return true;

    if (card.renderNode.empty())
        card.renderNode = FindRenderNode(card);
    if (card.renderNode.empty())
        return false;

    // The memory query is a read-only operation, but some drivers reject the
    // ioctl for a read-only client, so O_RDWR is tried first and the plain read
    // mode is the fallback.
    int fd = open(card.renderNode.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0 && errno == EACCES)
        fd = open(card.renderNode.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        LOGI("Intel: cannot open %s (errno=%d). The VRAM of this card is not "
             "reported; the node belongs to the \"render\" group or to the "
             "session that owns the GPU.", card.renderNode.c_str(), errno);
        return false;
    }

    card.drmFd = fd;
    return true;
}

void IntelMonitor::QueryVram(Card& card, GpuMetrics& gm)
{
    // Neither i915 nor xe publishes memory sizes in sysfs; the driver query is
    // the only interface that has them. Cards without device-local memory
    // (integrated GPUs) report no device region, which leaves the total at 0
    // and the VRAM panels hidden - system RAM is not VRAM and would be a wrong
    // number to show there.
    if (card.driver != "i915" && card.driver != "xe")
        return;

    if (!OpenDrm(card))
    {
        if (!card.vramTried)
        {
            card.vramTried = true;
            LOGI("Intel: no DRM render node found for %s - the VRAM of this card "
                 "is not reported.", card.cardPath.c_str());
        }
        return;
    }

    uint64_t total     = 0;
    uint64_t used      = 0;
    bool     usedValid = false;
    unsigned regions   = 0;
    bool     queryOk   = false;
    int      failErrno = 0;
    const char* failWhat = "query";

    if (card.driver == "i915")
    {
        // Two passes: the first call with length 0 asks how big the answer is,
        // the second one receives it (documented in i915_drm.h).
        LgI915QueryItem item{};
        item.queryId = LG_DRM_I915_QUERY_MEMORY_REGIONS;
        item.length  = 0;
        item.flags   = 0;
        item.dataPtr = 0;

        LgI915Query query{};
        query.numItems = 1;
        query.flags    = 0;
        query.itemsPtr = reinterpret_cast<uintptr_t>(&item);

        if (ioctl(card.drmFd, LG_IOCTL_I915_QUERY, &query) != 0)
        {
            failErrno = errno;
        }
        else if (item.length <= 0)
        {
            // A negative length is the kernel's per-item error, zero would mean
            // a driver that knows the query but has no regions at all.
            failErrno = EOPNOTSUPP;
        }
        else
        {
            std::vector<uint8_t> blob(static_cast<size_t>(item.length));
            item.dataPtr = reinterpret_cast<uintptr_t>(blob.data());
            if (ioctl(card.drmFd, LG_IOCTL_I915_QUERY, &query) != 0)
                failErrno = errno;
            else if (item.length < 0 || static_cast<size_t>(item.length) > blob.size())
                failErrno = EIO;
            else
            {
                ParseI915Regions(blob, total, used, usedValid, regions);
                queryOk = true;
            }
        }
    }
    else
    {
        // The xe device query answers the same way: size 0 on the first call
        // returns the buffer size, the second call fills it.
        LgXeDeviceQuery query{};
        query.extensions = 0;
        query.query      = LG_XE_QUERY_MEM_REGIONS;
        query.size       = 0;
        query.data       = 0;

        if (ioctl(card.drmFd, LG_IOCTL_XE_DEVICE_QUERY, &query) != 0)
        {
            failErrno = errno;
        }
        else if (query.size < sizeof(LgXeQueryMemRegions) || query.size > 4096)
        {
            failWhat  = "reply size";
            failErrno = EIO;
        }
        else
        {
            std::vector<uint8_t> blob(static_cast<size_t>(query.size));
            query.data = reinterpret_cast<uintptr_t>(blob.data());
            if (ioctl(card.drmFd, LG_IOCTL_XE_DEVICE_QUERY, &query) != 0)
                failErrno = errno;
            else if (query.size < sizeof(LgXeQueryMemRegions) ||
                     query.size > blob.size())
                failErrno = EIO;
            else
            {
                ParseXeRegions(blob, total, used, usedValid, regions);
                queryOk = true;
            }
        }
    }

    if (!queryOk)
    {
        // The node is closed so a driver reload or a device reset is picked up
        // on the next poll; the reason is logged once per card, a permanent
        // failure must not add a line every second.
        close(card.drmFd);
        card.drmFd = -1;
        card.vramQueryOk = false;
        if (!card.vramTried)
        {
            card.vramTried = true;
            LOGI("Intel: the %s memory region query failed on %s (%s, errno=%d) - "
                 "the VRAM of this card is not reported.",
                 card.driver.c_str(), card.renderNode.c_str(), failWhat, failErrno);
        }
        return;
    }

    card.vramTried      = true;
    gm.vramTotalBytes   = total;
    if (usedValid)
    {
        gm.vramUsedBytes = used;
        if (total > 0 && used <= total)
            gm.vramLoadPercent = static_cast<double>(used) * 100.0 /
                                 static_cast<double>(total);
    }

    if (!card.vramQueryOk)
    {
        // The first answer of the query is worth one line: what the driver
        // reported, and whether the usage number is a real one or zero because
        // the kernel only accounts VRAM usage for a CAP_PERFMON client.
        card.vramQueryOk = true;
        LOGI("DIAG Intel: %s memory regions=%u vramTotal=%llu vramUsed=%llu "
             "usedReported=%d",
             card.driver.c_str(), regions,
             static_cast<unsigned long long>(total),
             static_cast<unsigned long long>(used), usedValid ? 1 : 0);
    }
}

void IntelMonitor::DumpEnvironment(const Card& card)
{
    LOGI("Intel diag: card=%s driver=%s pci=%s:%s bdf=%s hwmonDirs=%zu model='%s'",
         card.cardPath.c_str(),
         card.driver.empty() ? "none" : card.driver.c_str(),
         card.vendorId.empty() ? "?" : card.vendorId.c_str(),
         card.deviceId.empty() ? "?" : card.deviceId.c_str(),
         card.bdf.empty() ? "?" : card.bdf.c_str(),
         card.hwmonDirs.size(),
         card.name.c_str());

    // The PCI device directory: filtered to identity and memory related files
    // (see IsInterestingDeviceAttr), because that is where a driver could
    // publish memory information without a query.
    LogSysfsAttrs("Intel diag device", card.devPath,
                  DumpSysfsAttrs(card.devPath, 24, nullptr, IsInterestingDeviceAttr));

    // Every hwmon attribute with its value: this is the list the sensor parsing
    // has to match, so a field report says exactly what the driver registers.
    for (const std::string& dir : card.hwmonDirs)
        LogSysfsAttrs("Intel diag hwmon", dir, DumpSysfsAttrs(dir, 64));

    // DRM card attributes (gt_cur_freq_mhz and the rest of the gt_* set).
    LogSysfsAttrs("Intel diag card", card.cardPath, DumpSysfsAttrs(card.cardPath, 48, "gt_"));

    // The DRM node the memory query talks to and how the query ended: the query
    // needs a device node, so a missing or unreadable one is the reason the
    // VRAM stays hidden.
    const char* queryState = !card.vramTried ? "not attempted"
                           : (card.vramQueryOk ? "ok" : "failed");
    LOGI("Intel diag vram: node=%s driver=%s query=%s",
         card.renderNode.empty() ? "not found" : card.renderNode.c_str(),
         card.driver.empty() ? "none" : card.driver.c_str(),
         queryState);

    // The PMU directory the utilization path needs: its type number, how many
    // counters we managed to open, and the event names with their encoding.
    if (card.driver.empty())
    {
        LOGI("Intel diag pmu: no driver bound to %s", card.cardPath.c_str());
        return;
    }

    std::string pmuDir;
    long long   pmuType = 0;
    if (!ResolvePmuDir(card, pmuDir, pmuType))
    {
        std::string tried;
        for (const std::string& n : PmuNameCandidates(card.driver, card.bdf))
        {
            if (!tried.empty())
                tried += ", ";
            tried += n;
        }
        std::string seen;
        for (const std::string& e : ListDirEntries(m_sysRoot + "/bus/event_source/devices"))
        {
            if (e.compare(0, card.driver.size(), card.driver) != 0)
                continue;
            if (!seen.empty())
                seen += ' ';
            seen += e;
        }
        LOGI("Intel diag pmu: none found (tried: %s; sources starting with '%s': %s)",
             tried.c_str(), card.driver.c_str(), seen.empty() ? "none" : seen.c_str());
        return;
    }

    std::string cpuMask;
    ReadSysfsStr(pmuDir + "/cpumask", cpuMask);
    LOGI("Intel diag pmu: dir=%s type=%lld cpumask=%s openedCounters=%zu",
         pmuDir.c_str(), pmuType, cpuMask.empty() ? "none" : cpuMask.c_str(),
         card.pmu.size());
    LogSysfsAttrs("Intel diag pmu events", pmuDir + "/events",
                  DumpSysfsAttrs(pmuDir + "/events", 32));

    // The bit fields of the PMU events. The xe engine events only carry the
    // event id in their description file, the gt, engine_class and
    // engine_instance bits are filled in by the client from these files, so a
    // report has to show them.
    LogSysfsAttrs("Intel diag pmu format", pmuDir + "/format",
                  DumpSysfsAttrs(pmuDir + "/format", 16));
}

void IntelMonitor::CollectSysfs(std::vector<GpuMetrics>& out)
{
    for (Card& c : m_cards)
    {
        if (!c.pmuTried)
            OpenPmuCounters(c);

        GpuMetrics gm{};
        gm.name = c.name;

        // Utilization: the busiest engine. The i915 counter pair is busy time
        // over the enabled window, both in nanoseconds; the xe pair is active
        // ticks over total ticks of one engine, both on the same reference
        // clock. Either way a ratio of two counters of the same clock is a real
        // percentage. The maximum is taken because the engines work in
        // parallel and a sum could exceed 100%. -1 when nothing was measured:
        // the viewers then show N/A instead of an invented 0%.
        double load = -1.0;
        for (PmuCounter& p : c.pmu)
        {
            struct Sample
            {
                uint64_t value;
                uint64_t timeEnabled;
            } sample{};
            const ssize_t got = read(p.fd, &sample, sizeof(sample));
            if (got != static_cast<ssize_t>(sizeof(sample)))
                continue;

            // Window of the measurement: the running time of the counter for
            // i915, the total-ticks counter of the same engine for xe.
            uint64_t window      = sample.timeEnabled;
            uint64_t prevWindow  = p.prevEnabled;
            if (p.fdTotal >= 0)
            {
                struct Sample totalSample{};
                if (read(p.fdTotal, &totalSample, sizeof(totalSample)) !=
                    static_cast<ssize_t>(sizeof(totalSample)))
                    continue;
                window     = totalSample.value;
                prevWindow = p.prevTotal;
            }

            if (p.hasPrev)
            {
                const double pct = PercentFromDeltas(p.prevValue, sample.value,
                                                     prevWindow, window);
                if (pct > load)
                    load = pct;
            }
            p.prevValue   = sample.value;
            p.prevEnabled = sample.timeEnabled;
            p.prevTotal   = window;
            p.hasPrev     = true;
        }
        gm.loadPercent = load;

        double temp = -1.0;
        if (ReadGpuTemperature(c.hwmonDirs, temp))
            gm.temperature = temp;

        int rpm = -1;
        if (ReadMaxFan(c.hwmonDirs, rpm))
            gm.fanRpm = rpm;
        gm.fanPercent = -1.0;
        gm.fanMaxRpm  = -1;

        // Power limit: PL1 (power1_max) when the driver reports it, otherwise
        // the factory limit (power1_rated_max). Both are microwatts.
        long long microWatts = 0;
        if (ReadHwmonLL(c.hwmonDirs, "power1_max", microWatts) && microWatts > 0)
            gm.powerLimitWatts = static_cast<double>(microWatts) / 1000000.0;
        else if (ReadHwmonLL(c.hwmonDirs, "power1_rated_max", microWatts) && microWatts > 0)
            gm.powerLimitWatts = static_cast<double>(microWatts) / 1000000.0;

        // Watts from the energy counter: the Intel drivers have no
        // power*_input file, only the monotonic energy counter in microjoules
        // (microjoules over microseconds are watts).
        long long energyUJ = 0;
        const uint64_t nowUs = MonotonicUs();
        if (ReadHwmonLL(c.hwmonDirs, "energy1_input", energyUJ) && energyUJ >= 0)
        {
            const uint64_t energy = static_cast<uint64_t>(energyUJ);
            if (c.hasPrevEnergy && nowUs > c.prevEnergyUs && energy >= c.prevEnergyUJ)
            {
                const double watts =
                    static_cast<double>(energy - c.prevEnergyUJ) /
                    static_cast<double>(nowUs - c.prevEnergyUs);
                if (watts >= 0.0 && watts < 1000.0)
                    gm.powerWatts = watts;
            }
            c.prevEnergyUJ = energy;
            c.prevEnergyUs = nowUs;
            c.hasPrevEnergy = true;
        }

        // Frequency: the DRM driver reports the current GPU clock per card.
        // Absence (older kernels, other driver) simply keeps the value 0.
        long long mhz = 0;
        if (ReadSysfsLL(c.cardPath + "/gt_cur_freq_mhz", mhz) && mhz > 0)
            gm.gpuFreqMhz = static_cast<double>(mhz);

        // Maximum core clock for the fixed Freq chart scale; the DRM card node
        // publishes it next to the current one. VRAM has no maximum source on
        // this path (an iGPU has no dedicated memory at all), so vramFreqMaxMhz
        // stays -1 and the Mem Freq chart auto-scales.
        long long maxMhz = 0;
        if (ReadSysfsLL(c.cardPath + "/gt_max_freq_mhz", maxMhz) && maxMhz > 0)
            gm.gpuFreqMaxMhz = static_cast<double>(maxMhz);

        // VRAM total and usage from the driver query ioctl, see QueryVram.
        QueryVram(c, gm);

        // One-time report of what this kernel really offers, written at the end
        // of the first cycle so that it also shows the counters that were opened,
        // the render node the memory query used and the values it parsed.
        if (!c.diagDumped)
        {
            c.diagDumped = true;
            DumpEnvironment(c);
        }

        out.push_back(gm);
    }
}

#endif // PLATFORM_WINDOWS

IntelMonitor::IntelMonitor(const char* sysRoot, const char* driRoot)
{
#ifdef PLATFORM_WINDOWS
    // The Windows source is IGCL plus DXGI; neither sysfs nor the DRM nodes are
    // used there.
    (void)sysRoot;
    (void)driRoot;
    if (LoadIgcl())
        m_available = InitAdapters();
    if (!m_available)
    {
        FreeIgcl();
        m_adapters.clear();
    }
#else
    m_sysRoot = (sysRoot && *sysRoot) ? sysRoot : "/sys";
    m_driRoot = (driRoot && *driRoot) ? driRoot : "/dev/dri";
    m_available = LoadSysfs();
#endif
}

IntelMonitor::~IntelMonitor()
{
#ifdef PLATFORM_WINDOWS
    FreeIgcl();
    m_adapters.clear();
#else
    for (Card& c : m_cards)
    {
        ClosePmuCounters(c);
        if (c.drmFd >= 0)
        {
            close(c.drmFd);
            c.drmFd = -1;
        }
    }
    m_cards.clear();
#endif
}

std::vector<GpuMetrics> IntelMonitor::GetMetrics()
{
    std::vector<GpuMetrics> out;
    if (!m_available)
        return out;

#ifdef PLATFORM_WINDOWS
    CollectIgcl(out);
#else
    CollectSysfs(out);
#endif
    return out;
}

bool IntelMonitor::IsAvailable() const
{
    return m_available;
}
