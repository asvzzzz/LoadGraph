#include "storage_monitor.h"
#include "logger.h"

#ifdef PLATFORM_WINDOWS
#include <windows.h>
#include <wbemidl.h>
#include <comdef.h>
#pragma comment(lib, "wbemuuid.lib")

#include <thread>
#include <mutex>
#include <atomic>

// ----------------------------------------------------------------------------
// Windows implementation - reads disk info via WMI.
// ----------------------------------------------------------------------------

namespace {

// Estimate power consumption based on device type and interface.
static double EstimatePowerWatts(const std::string& name, const std::string& iface)
{
    // HDD (spinning disk): ~5-10W depending on size/speed.
    if (iface.find("SATA") != std::string::npos ||
        iface.find("IDE")  != std::string::npos)
    {
        bool isSSD = (name.find("SSD") != std::string::npos ||
                      name.find("Solid") != std::string::npos);
        if (!isSSD) return 8.0;  // 3.5" HDD ~8W, 2.5" ~5W
        return 3.0;              // SATA SSD ~3W
    }
    // NVMe SSD: ~3-7W depending on generation/load.
    if (iface.find("NVMe") != std::string::npos ||
        iface.find("PCIe") != std::string::npos)
    {
        return 5.0;
    }
    // USB/external: ~2-5W.
    if (iface.find("USB") != std::string::npos)
    {
        return 3.0;
    }
    // Unknown - conservative estimate.
    return 5.0;
}

class WindowsStorageMonitor : public StorageMonitor
{
public:
    void Start() override
    {
        // Guard against a second Start(): two threads would poll the same
        // inventory and race on m_metrics.
        bool expected = false;
        if (!m_started.compare_exchange_strong(expected, true))
            return;
        {
            // m_stop is read by the polling thread under the mutex - write it
            // under the same lock to keep the happens-before edge explicit.
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = false;
            m_done = false;
        }
        // Detached: Stop() reaps the thread through the m_done handshake
        // instead of join(), so a WMI call stuck inside COM never blocks the
        // caller.  MetricsShutdown() leaks the object when Stop() reports it
        // stuck, so the thread always finds its object alive.
        std::thread([this] {
            while (true)
            {
                Collect();
                // The inventory of physical disks changes on hot-plug only, so
                // re-reading it every minute is enough. Keeping the interval
                // long also keeps the storage stack quiet: a spun-down disk
                // must never be poked just to redraw the Total Power figure.
                // Wait up to 60 s for Stop() to signal the condition variable.
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait_for(lock, std::chrono::milliseconds(60000), [this] {
                    return m_stop;
                });
                if (m_stop) break;
            }
            // Completion handshake for Stop(), under the same mutex the
            // waiter holds, then a notify so it wakes without waiting the
            // timeout out.
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_done = true;
            }
            m_cv.notify_all();
        }).detach();
    }

protected:
    void Collect() override
    {
        std::vector<StorageData> result;
        IWbemLocator* pLoc = nullptr;
        IWbemServices* pSvc = nullptr;

        HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool comInit = SUCCEEDED(hrInit);

        // CoInitializeSecurity: best-effort. It can be called only once per process;
        // if cpu_monitor already initialized it (RPC_E_TOO_LATE), proceed anyway -
        // local WMI queries work without explicit security setup on the same machine.
        HRESULT hrSec = RPC_E_TOO_LATE;
        if (comInit)
        {
            hrSec = CoInitializeSecurity(NULL, -1, NULL, NULL,
                RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE,
                NULL, EOAC_NONE, NULL);
            if (FAILED(hrSec) && hrSec != RPC_E_TOO_LATE)
            {
                // Real failure - not "already initialized". Clean up and return empty.
                CoUninitialize();
                std::lock_guard<std::mutex> lock(m_mutex);
                m_metrics = std::move(result);
                return;
            }
        }

        if (SUCCEEDED(CoCreateInstance(CLSID_WbemLocator, nullptr,
                CLSCTX_INPROC_SERVER, IID_IWbemLocator, (LPVOID*)&pLoc)))
        {
            if (SUCCEEDED(pLoc->ConnectServer(
                    BSTR(L"ROOT\\cimv2"), NULL, NULL, NULL,
                    0, NULL, NULL, &pSvc)))
            {
                CoSetProxyBlanket(pSvc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
                    NULL, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                    NULL, EOAC_NONE);

                // Property-only read of the disk inventory. Win32_DiskDrive is
                // answered by the CIMW32 provider from the PnP / registry
                // configuration data: no volume or \\.\PHYSICALDRIVE handle is
                // opened and no IOCTL is sent, so this query cannot wake a
                // disk that the power plan has already spun down. Size is not
                // requested at all - the only value the app needs from a disk
                // is its class, to estimate the draw for Total Power.
                BSTR query = SysAllocString(
                    L"SELECT Name, InterfaceType FROM Win32_DiskDrive");
                if (query)
                {
                    IEnumWbemClassObject* pEnumerator = nullptr;
                    const HRESULT hrQuery = pSvc->ExecQuery(
                            BSTR(L"WQL"), query,
                            WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                            NULL, &pEnumerator);
                    if (FAILED(hrQuery))
                        LOGE("Storage: inventory query failed hr=0x%08X", (unsigned)hrQuery);
                    if (SUCCEEDED(hrQuery))
                    {
                        IWbemClassObject* pObj = nullptr;
                        ULONG uCount = 0;
                        while (pEnumerator)
                        {
                            // Bounded wait: WBEM_INFINITE would keep this
                            // thread in Next() forever on a wedged provider,
                            // and Stop()/join() could never complete.
                            HRESULT hr = pEnumerator->Next(
                                15000, 1, &pObj, &uCount);
                            if (!SUCCEEDED(hr) || uCount == 0) break;

                            StorageData d{};
                            VARIANT vt;
                            VariantInit(&vt);

                            if (SUCCEEDED(pObj->Get(L"Name", 0, &vt, NULL, NULL))
                                && vt.bstrVal != NULL)
                                d.name = _bstr_t(vt.bstrVal);
                            VariantClear(&vt);

                            if (SUCCEEDED(pObj->Get(L"InterfaceType", 0, &vt, NULL, NULL))
                                && vt.bstrVal != NULL)
                                d.iface = _bstr_t(vt.bstrVal);
                            VariantClear(&vt);

                            d.powerWatts = EstimatePowerWatts(d.name, d.iface);
                            result.push_back(d);
                            pObj->Release();
                        }
                        if (pEnumerator) pEnumerator->Release();
                    }
                    SysFreeString(query);
                }
                // Release the WMI service interface: ConnectServer acquired it
                // and the enumerator's release does not drop this reference,
                // so without it every poll leaked one COM reference.
                pSvc->Release();
                pSvc = nullptr;
            }
            pLoc->Release();
        }

        if (comInit) CoUninitialize();

        // Deliberately silent on a successful poll: the inventory of physical
        // disks only changes on hot-plug, and a line every minute (or even one
        // per change) has no consumer in the log.

        std::lock_guard<std::mutex> lock(m_mutex);
        m_metrics = std::move(result);
    }
};

} // namespace

// Create platform-specific instance.
StorageMonitor* CreateStorageMonitor()
{
    return new WindowsStorageMonitor();
}

#else
// Linux/other platforms - placeholder.
StorageMonitor* CreateStorageMonitor()
{
    return nullptr;
}
#endif


