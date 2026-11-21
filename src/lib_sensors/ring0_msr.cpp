#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// TokenElevation needs Vista+ SDK declarations; force the minimum level
// before any Windows header pulls the version macros in.
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <shellapi.h>   // ShellExecuteExW (elevated helper launch)
#ifdef WIN32_LEAN_AND_MEAN
#undef WIN32_LEAN_AND_MEAN
#endif
#include <winsvc.h>
#include <winioctl.h>
#define WIN32_LEAN_AND_MEAN
#endif

#include "platform.h"
#include "ring0_msr.h"
#include "logger.h"
// windows.h already included above via platform.h, but restore full API for
// ShellExecuteExW / winsvc / winioctl which WIN32_LEAN_AND_MEAN hides.
#ifdef PLATFORM_WINDOWS
#undef WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <stdio.h>
#include <string>
#include <algorithm>

// WinRing0-compatible IOCTL codes (fallback path).
static constexpr uint32_t kOlsType = 40000;
static constexpr uint32_t kIoctlReadMsr     = CTL_CODE(kOlsType, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS);
static constexpr uint32_t kIoctlWriteMsr   = CTL_CODE(kOlsType, 0x822, METHOD_BUFFERED, FILE_ANY_ACCESS);
// I/O port access IOCTLs. Function codes and access masks follow the
// OpenLibSys/WinRing0 driver interface (OlsIoctl.h): the read requests are
// declared with FILE_READ_ACCESS and the write requests with FILE_WRITE_ACCESS,
// so the CTL_CODE value depends on the access bits as well. Using
// FILE_ANY_ACCESS or the wrong function code makes the driver reply with
// STATUS_INVALID_PARAMETER, which is why an earlier version of this file could
// read MSRs (0x821/0x822 are FILE_ANY_ACCESS) but never touched a port.
static constexpr uint32_t kIoctlReadPortByte   = CTL_CODE(kOlsType, 0x833, METHOD_BUFFERED, FILE_READ_ACCESS);
static constexpr uint32_t kIoctlReadPortDword  = CTL_CODE(kOlsType, 0x835, METHOD_BUFFERED, FILE_READ_ACCESS);
static constexpr uint32_t kIoctlWritePortByte  = CTL_CODE(kOlsType, 0x836, METHOD_BUFFERED, FILE_WRITE_ACCESS);

// Read input buffer: the driver takes the port number as a ULONG at offset 0
// and requires the input length to be at least sizeof(ULONG_PTR), so the
// trailing padding is part of the request.
struct OlsPortReadIn {
    uint32_t port;
    uint32_t padding;
};

// Write input buffer: OLS_WRITE_IO_PORT_INPUT is ULONG PortNumber followed by
// the value union (pack(4)), i.e. 8 bytes with the byte value in the low byte
// of the second DWORD.
struct OlsPortWriteIn {
    uint32_t port;
    uint32_t data;
};

// Reports the first failure of every port operation kind. A rejected request
// (function code not implemented by the loaded driver, or a port range claimed
// by a PnP device) is the most common reason a Super I/O read returns nothing,
// and it must not stay silent. Only the sensor polling thread calls the port
// helpers, so the plain static bit mask below is race-free.
static void LogPortIoFailure(unsigned int which, const char* what, DWORD err)
{
    static unsigned int s_seen = 0;   // one bit per 'which'
    if (s_seen & (1u << which)) return;
    s_seen |= (1u << which);
    LOGI("MSR: port %s failed err=%lu - Super I/O access unavailable", what, err);
}

namespace Ring0Msr
{
    // Backend selection: true = WinRing0x64.dll (RealTemp-style), false = direct driver.
    enum class Backend { None, Dll, Driver };

    // DLL function pointers.
    typedef bool(__stdcall* FnInitializeOls)();
    typedef void(__stdcall* FnDeinitOls)();
    typedef bool(__stdcall* FnRdmsr)(uint32_t, uint32_t*, uint32_t*);
    typedef bool(__stdcall* FnIsMsr)();
    typedef int(__stdcall* FnGetDllStatus)();
    typedef int(__stdcall* FnGetDriverType)();
    // WinRing0 I/O port access (optional - not present in all builds). The
    // export names are the OlsApi.h ones: ReadIoPortByte / ReadIoPortDword /
    // WriteIoPortByte, undecorated in the x64 build.
    typedef uint32_t(__stdcall* FnReadPortDword)(uint16_t);
    typedef uint8_t(__stdcall* FnReadPortByte)(uint16_t);
    typedef bool(__stdcall* FnWritePortByte)(uint16_t, uint8_t);

    static HMODULE            s_hDll       = nullptr;
    static FnInitializeOls    s_fnInit     = nullptr;
    static FnDeinitOls        s_fnDeinit   = nullptr;
    static FnRdmsr            s_fnRdmsr    = nullptr;
    static FnIsMsr            s_fnIsMsr    = nullptr;
    static FnGetDllStatus     s_fnDllStatus = nullptr;
    static FnGetDriverType    s_fnDrvType  = nullptr;
    static FnReadPortDword    s_fnReadPort = nullptr;
    static FnReadPortByte     s_fnReadPortB = nullptr;
    static FnWritePortByte    s_fnWrPortB  = nullptr;

    // Driver-state fields (used when backend == Driver).
    static HANDLE   s_hDevice  = INVALID_HANDLE_VALUE;
    static SC_HANDLE s_hScm    = nullptr;
    static SC_HANDLE s_hSvc    = nullptr;
    static bool     s_drvOpened = false;
    static bool     s_svcCreated = false; // true only if WE created the service

    static Backend s_backend = Backend::None;

    // --- DLL backend (WinRing0x64.dll from RealTemp) --------------------------

    static std::wstring FindDll(const wchar_t* exeDir)
    {
        static const wchar_t* kCandidates[] = {
            L"WinRing0x64.dll",
            L"WinRing0.dll",
        };
        wchar_t dir[MAX_PATH] = {};
        // _TRUNCATE: an over-long explicit exeDir truncates instead of tripping
        // the invalid-parameter handler, which would abort the process.
        if (exeDir) wcscpy_s(dir, _TRUNCATE, exeDir);
        else
        {
            DWORD sz = GetModuleFileNameW(nullptr, dir, MAX_PATH);
            if (sz > 0)
            {
                wchar_t* back = wcsrchr(dir, L'\\');
                if (back) *(back + 1) = L'\0';
            }
        }
        for (const auto* name : kCandidates)
        {
            std::wstring path(dir);
            if (!path.empty() && path.back() != L'\\') path += L'\\';
            path += name;
            if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
                return path;
        }
        return L"";
    }

    static bool OpenDll(const wchar_t* exeDir)
    {
        std::wstring dllPath = FindDll(exeDir);
        if (dllPath.empty())
        {
            LOGI("MSR: WinRing0x64.dll not found.");
            return false;
        }

        s_hDll = LoadLibraryW(dllPath.c_str());
        if (!s_hDll)
        {
            LOGI("MSR: LoadLibraryW failed err=%lu", GetLastError());
            return false;
        }

        s_fnInit    = reinterpret_cast<FnInitializeOls>(
                        GetProcAddress(s_hDll, "InitializeOls"));
        s_fnDeinit  = reinterpret_cast<FnDeinitOls>(
                        GetProcAddress(s_hDll, "DeinitializeOls"));
        s_fnRdmsr   = reinterpret_cast<FnRdmsr>(
                        GetProcAddress(s_hDll, "Rdmsr"));
        s_fnIsMsr   = reinterpret_cast<FnIsMsr>(
                        GetProcAddress(s_hDll, "IsMsr"));
        s_fnDllStatus = reinterpret_cast<FnGetDllStatus>(
                        GetProcAddress(s_hDll, "GetDllStatus"));
        s_fnDrvType   = reinterpret_cast<FnGetDriverType>(
                        GetProcAddress(s_hDll, "GetDriverType"));
        s_fnReadPort  = reinterpret_cast<FnReadPortDword>(
                        GetProcAddress(s_hDll, "ReadIoPortDword"));
        s_fnReadPortB = reinterpret_cast<FnReadPortByte>(
                        GetProcAddress(s_hDll, "ReadIoPortByte"));
        s_fnWrPortB   = reinterpret_cast<FnWritePortByte>(
                        GetProcAddress(s_hDll, "WriteIoPortByte"));

        // One teardown for every failure path: the DLL is unloaded, so leaving
        // any s_fn* set would keep a dangling pointer that a later code change
        // could call.
        auto detach = [](bool callDeinit)
        {
            if (callDeinit && s_fnDeinit) s_fnDeinit();
            FreeLibrary(s_hDll);
            s_hDll      = nullptr;
            s_fnInit    = nullptr;
            s_fnDeinit  = nullptr;
            s_fnRdmsr   = nullptr;
            s_fnIsMsr   = nullptr;
            s_fnDllStatus = nullptr;
            s_fnDrvType   = nullptr;
            s_fnReadPort  = nullptr;
            s_fnReadPortB = nullptr;
            s_fnWrPortB   = nullptr;
        };

        if (!s_fnInit || !s_fnDeinit || !s_fnRdmsr)
        {
            LOGI("MSR: WinRing0x64.dll missing required exports.");
            detach(false);
            return false;
        }

        if (!s_fnInit())
        {
            LOGI("MSR: InitializeOls failed.");
            detach(true);
            return false;
        }

        if (s_fnIsMsr && !s_fnIsMsr())
        {
            int dsts = s_fnDllStatus ? s_fnDllStatus() : -1;
            int drvt = s_fnDrvType ? s_fnDrvType() : -1;
            LOGI("MSR: IsMsr=false DllStatus=%d DriverType=%d", dsts, drvt);
            detach(true);
            return false;
        }

        LOGI("MSR: loaded WinRing0x64.dll from %ls", dllPath.c_str());
        s_backend = Backend::Dll;
        return true;
    }

    // --- Driver backend (direct IOCTL) ----------------------------------------

    static const wchar_t* kKnownSvcNames[] = {
        L"WinRing0_1_2_0",
        L"hwinterfacex64",
        L"inpoutx64",
    };

    static const wchar_t* kDeviceNames[] = {
        L"\\\\.\\WinRing0_1_2_0",
        L"\\\\.\\hwinterfacex64",
        L"\\\\.\\inpoutx64",
    };

    static std::wstring FindDriver(const wchar_t* exeDir)
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                          L"SOFTWARE\\LoadGraph", 0, KEY_READ, &hKey) == ERROR_SUCCESS)
        {
            wchar_t path[MAX_PATH] = {};
            DWORD size = sizeof(path);
            if (RegQueryValueExW(hKey, L"MsrDriver", nullptr, nullptr,
                                 reinterpret_cast<LPBYTE>(path), &size) == ERROR_SUCCESS
                && path[0])
            {
                LOGI("MSR driver from registry: %ls", path);
                RegCloseKey(hKey);
                return std::wstring(path);
            }
            RegCloseKey(hKey);
        }

        wchar_t exeDirBuf[MAX_PATH] = {};
        if (exeDir) wcscpy_s(exeDirBuf, _TRUNCATE, exeDir);
        else
        {
            DWORD sz = GetModuleFileNameW(nullptr, exeDirBuf, MAX_PATH);
            if (sz > 0)
            {
                wchar_t* back = wcsrchr(exeDirBuf, L'\\');
                if (back) *(back + 1) = L'\0';
            }
        }

        static const wchar_t* kCandidates[] = {
            L"hwinterfacex64.sys",
            L"inpoutx64.sys",
            L"WinRing0x64.sys",
        };
        for (const auto* name : kCandidates)
        {
            std::wstring path(exeDirBuf);
            if (!path.empty() && path.back() != L'\\') path += L'\\';
            path += name;
            if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                LOGI("MSR driver found: %ls", path.c_str());
                return path;
            }
        }
        return L"";
    }

    // Try to open the kernel device directly. Works without administrator
    // rights when the driver is already loaded (WinRing0's device DACL allows
    // plain users to open it) - e.g. after our elevated helper or RealTemp
    // started the service.
    static bool TryOpenDevice()
    {
        for (const auto* devName : kDeviceNames)
        {
            HANDLE h = CreateFileW(devName,
                                   GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE)
            {
                s_hDevice = h;
                LOGI("MSR: driver open OK via %ls", devName);
                s_drvOpened = true;
                return true;
            }
        }
        return false;
    }

    // Start an already-registered well-known service (RealTemp etc.).
    // Returns true when the service handle is kept in s_hSvc and running.
    static bool StartKnownService()
    {
        for (const auto* knownName : kKnownSvcNames)
        {
            s_hSvc = OpenServiceW(s_hScm, knownName, SERVICE_ALL_ACCESS);
            if (!s_hSvc)
                continue;
            if (!StartServiceW(s_hSvc, 0, nullptr))
            {
                DWORD err = GetLastError();
                if (err != ERROR_SERVICE_ALREADY_RUNNING)
                {
                    CloseServiceHandle(s_hSvc);
                    s_hSvc = nullptr;
                    continue;
                }
            }
            LOGI("MSR: using existing service %ls", knownName);
            return true;
        }
        return false;
    }

    // Roll back only what this process created: a foreign service (RealTemp)
    // must never be stopped or deleted by us.
    static void RollbackCreatedService()
    {
        if (s_hSvc && s_svcCreated)
        {
            ControlService(s_hSvc, SERVICE_CONTROL_STOP, nullptr);
            ::DeleteService(s_hSvc);
        }
        if (s_hSvc)   { CloseServiceHandle(s_hSvc); s_hSvc = nullptr; }
        if (s_hScm)   { CloseServiceHandle(s_hScm); s_hScm = nullptr; }
        if (s_hDevice != INVALID_HANDLE_VALUE)
        {
            CloseHandle(s_hDevice);
            s_hDevice = INVALID_HANDLE_VALUE;
        }
        s_svcCreated = false;
        s_drvOpened  = false;
    }

    static bool OpenDriver(const wchar_t* exeDir)
    {
        // 1) Driver may already be loaded (RealTemp or our elevated helper
        //    ran before). Opening the device needs no privileges at all.
        if (TryOpenDevice())
            return true;

        // 2) Not loaded: starting/registering a service needs admin rights.
        s_hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
        if (!s_hScm)
        {
            LOGI("MSR: OpenSCManager failed err=%lu (administrator rights required "
                 "to start the driver)", GetLastError());
            return false;
        }

        // 3) Prefer an already-registered well-known service (RealTemp etc.):
        //    it carries its own .sys path, so no local file is needed.
        if (StartKnownService())
        {
            if (TryOpenDevice())
                return true;
            // Service runs but exposes a different device name - release the
            // handle and fall through to the local .sys registration path.
            CloseServiceHandle(s_hSvc);
            s_hSvc = nullptr;
        }

        // 4) Register the service from a .sys file next to the exe (or an
        //    explicit registry path).
        std::wstring drvPath = FindDriver(exeDir);
        if (drvPath.empty())
        {
            LOGI("MSR: no .sys driver found and no known service usable, "
                 "falling back to WMI.");
            CloseServiceHandle(s_hScm);
            s_hScm = nullptr;
            return false;
        }

        {
            std::wstring fileName = drvPath.substr(drvPath.find_last_of(L'\\') + 1);
            auto dot = fileName.find(L'.');
            std::wstring svcName = (dot != std::wstring::npos)
                ? fileName.substr(0, dot) : fileName;
            for (auto& c : svcName)
                if (!isalnum(static_cast<unsigned char>(c)) && c != L'_')
                    c = L'_';
            if (svcName.empty()) svcName = L"MsrDriver";

            s_hSvc = CreateServiceW(s_hScm, svcName.c_str(), svcName.c_str(),
                                    SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                                    SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                                    drvPath.c_str(), nullptr, nullptr, nullptr,
                                    nullptr, nullptr);
            DWORD err = GetLastError();
            if (s_hSvc)
            {
                s_svcCreated = true;
                if (!StartServiceW(s_hSvc, 0, nullptr))
                {
                    err = GetLastError();
                    if (err != ERROR_SERVICE_ALREADY_RUNNING)
                    {
                        LOGI("MSR: StartService failed err=%lu", err);
                        RollbackCreatedService();
                        return false;
                    }
                }
            }
            else
            {
                if (err == ERROR_SERVICE_EXISTS || err == ERROR_SERVICE_MARKED_FOR_DELETE)
                {
                    s_hSvc = OpenServiceW(s_hScm, svcName.c_str(), SERVICE_ALL_ACCESS);
                    if (!s_hSvc)
                    {
                        LOGI("MSR: OpenService failed err=%lu", GetLastError());
                        CloseServiceHandle(s_hScm);
                        s_hScm = nullptr;
                        return false;
                    }
                    if (!StartServiceW(s_hSvc, 0, nullptr))
                    {
                        err = GetLastError();
                        if (err != ERROR_SERVICE_ALREADY_RUNNING)
                        {
                            LOGI("MSR: StartService(existing) failed err=%lu", err);
                            CloseServiceHandle(s_hSvc);
                            CloseServiceHandle(s_hScm);
                            s_hSvc = nullptr;
                            s_hScm = nullptr;
                            return false;
                        }
                    }
                }
                else
                {
                    LOGI("MSR: CreateService failed err=%lu", err);
                    CloseServiceHandle(s_hScm);
                    s_hScm = nullptr;
                    return false;
                }
            }
        }

        if (TryOpenDevice())
            return true;

        LOGI("MSR: CreateFile failed all device names err=%lu", GetLastError());
        RollbackCreatedService();
        return false;
    }

    // --- Elevation support ----------------------------------------------------

    bool IsElevated()
    {
        HANDLE hToken = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
            return false;
        TOKEN_ELEVATION elev{};
        DWORD sz = 0;
        bool elevated = false;
        if (GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &sz))
            elevated = (elev.TokenIsElevated != 0);
        CloseHandle(hToken);
        return elevated;
    }

    bool HasDriverAssets(const wchar_t* exeDir)
    {
        // A .sys next to the exe (or an explicit registry path) means we can
        // register the service once with elevation.
        if (!FindDriver(exeDir).empty())
            return true;

        // A service registered by RealTemp (possibly pointing outside our
        // directory) can be started by the elevated helper as well.
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (!scm)
            return false;
        bool found = false;
        for (const auto* knownName : kKnownSvcNames)
        {
            SC_HANDLE svc = OpenServiceW(scm, knownName, SERVICE_QUERY_STATUS);
            if (svc)
            {
                found = true;
                CloseServiceHandle(svc);
                break;
            }
        }
        CloseServiceHandle(scm);
        return found;
    }

    bool InstallElevated()
    {
        wchar_t exePath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (len == 0 || len >= MAX_PATH)
        {
            LOGI("MSR: GetModuleFileNameW failed err=%lu", GetLastError());
            return false;
        }

        SHELLEXECUTEINFOW sei{};
        sei.cbSize   = sizeof(sei);
        sei.fMask    = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb   = L"runas";   // triggers the UAC consent prompt
        sei.lpFile   = exePath;
        sei.lpParameters = L"--install-driver";
        sei.nShow    = SW_HIDE;

        if (!ShellExecuteExW(&sei))
        {
            LOGI("MSR: elevation failed/cancelled err=%lu", GetLastError());
            return false;
        }

        bool ok = false;
        if (sei.hProcess)
        {
            if (WaitForSingleObject(sei.hProcess, 60000) == WAIT_OBJECT_0)
            {
                DWORD code = 1;
                if (GetExitCodeProcess(sei.hProcess, &code))
                    ok = (code == 0);
            }
            else
            {
                LOGI("MSR: elevated helper timed out.");
            }
            CloseHandle(sei.hProcess);
        }
        return ok;
    }

    // Elevated helper body (--install-driver): install/start the driver
    // service and exit. The service is deliberately left running so the next
    // normal (non-elevated) launch can just open the device.
    int RunInstallHelper(const wchar_t* exeDir)
    {
        LOGI("MSR: elevated helper starting.");
        if (OpenDriver(exeDir))
        {
            // Drop handles WITHOUT stopping/deleting the service.
            if (s_hDevice != INVALID_HANDLE_VALUE)
            {
                CloseHandle(s_hDevice);
                s_hDevice = INVALID_HANDLE_VALUE;
            }
            if (s_hSvc) { CloseServiceHandle(s_hSvc); s_hSvc = nullptr; }
            if (s_hScm) { CloseServiceHandle(s_hScm); s_hScm = nullptr; }
            s_drvOpened  = false;
            s_svcCreated = false;
            s_backend    = Backend::None;
            LOGI("MSR: driver service installed and running.");
            return 0;
        }
        LOGI("MSR: elevated helper failed.");
        return 1;
    }

    // --- Public API -----------------------------------------------------------

    bool Open(const wchar_t* exeDir)
    {
        if (s_backend != Backend::None) return true;

        // Try DLL backend first (RealTemp's WinRing0x64.dll).
        if (OpenDll(exeDir))
            return true;

        // Fallback to direct driver.
        if (OpenDriver(exeDir))
        {
            s_backend = Backend::Driver;
            return true;
        }

        LOGI("MSR: all backends failed, using WMI fallback.");
        return false;
    }

    bool ReadMsr(uint32_t msr, uint32_t& outLo, uint32_t& outHi)
    {
        if (s_backend == Backend::Dll && s_fnRdmsr)
        {
            uint32_t eax = 0, edx = 0;
            if (s_fnRdmsr(msr, &eax, &edx))
            {
                outLo = eax;
                outHi = edx;
                return true;
            }
            return false;
        }

        if (s_backend != Backend::Driver || !s_drvOpened ||
            s_hDevice == INVALID_HANDLE_VALUE)
            return false;

        uint32_t  inp   = msr;
        uint64_t  out64 = 0;
        DWORD     bytesReturned = 0;

        if (!DeviceIoControl(s_hDevice, kIoctlReadMsr,
                             &inp, sizeof(inp),
                             &out64, sizeof(out64),
                             &bytesReturned, nullptr))
        {
            LOGI("MSR: DeviceIoControl failed err=%lu", GetLastError());
            return false;
        }
        // A buggy driver may report success without filling the output buffer.
        if (bytesReturned < sizeof(out64))
        {
            LOGI("MSR: driver returned %lu of %lu bytes.",
                 bytesReturned, static_cast<DWORD>(sizeof(out64)));
            return false;
        }

        outLo = static_cast<uint32_t>(out64 & 0xFFFFFFFF);
        outHi = static_cast<uint32_t>((out64 >> 32) & 0xFFFFFFFF);
        return true;
    }

    void Close()
    {
        if (s_backend == Backend::Dll && s_fnDeinit)
            s_fnDeinit();

        if (s_hDevice != INVALID_HANDLE_VALUE)
        {
            CloseHandle(s_hDevice);
            s_hDevice = INVALID_HANDLE_VALUE;
        }
        // The service is intentionally left installed and running: a
        // demand-start WinRing0 service costs nothing while idle and lets the
        // next launch open the device without administrator rights (no UAC).
        // Stopping/deleting it here would force an elevation prompt every run.
        if (s_hSvc)
        {
            CloseServiceHandle(s_hSvc);
            s_hSvc = nullptr;
        }
        if (s_hScm)
        {
            CloseServiceHandle(s_hScm);
            s_hScm = nullptr;
        }
        if (s_hDll)
        {
            FreeLibrary(s_hDll);
            s_hDll = nullptr;
        }
        s_fnInit    = nullptr;
        s_fnDeinit  = nullptr;
        s_fnRdmsr   = nullptr;
        s_fnIsMsr   = nullptr;
        s_fnReadPort = nullptr;
        s_fnReadPortB = nullptr;
        s_fnWrPortB  = nullptr;
        s_drvOpened  = false;
        s_svcCreated = false;
        s_backend = Backend::None;
    }

    bool IsOpen() { return s_backend != Backend::None; }

    // Read one byte from an I/O port. Super I/O config and data ports are 8
    // bit wide, so this is the only safe read width for the LPC interface.
    // Returns true when the value came from the hardware.
    bool ReadIoPortByte(uint16_t port, uint8_t& outValue)
    {
        outValue = 0;

        // DLL backend: WinRing0x64.dll export ReadIoPortByte.
        if (s_backend == Backend::Dll)
        {
            if (!s_fnReadPortB)
            {
                LogPortIoFailure(2, "byte read export missing", 0);
                return false;
            }
            outValue = s_fnReadPortB(port);
            return true;
        }

        if (s_backend != Backend::Driver || !s_drvOpened ||
            s_hDevice == INVALID_HANDLE_VALUE)
            return false;

        OlsPortReadIn inp{};
        inp.port     = port;
        inp.padding  = 0;

        uint8_t data = 0;
        DWORD bytesReturned = 0;
        if (!DeviceIoControl(s_hDevice, kIoctlReadPortByte,
                             &inp, sizeof(inp),
                             &data, sizeof(data),
                             &bytesReturned, nullptr))
        {
            LogPortIoFailure(0, "byte read", GetLastError());
            return false;
        }
        if (bytesReturned < sizeof(data))
        {
            LogPortIoFailure(0, "byte read returned no data", 0);
            return false;
        }
        outValue = data;
        return true;
    }

    // Read a 32-bit I/O port. Returns the value read, or 0 on failure.
    // Works via DLL (ReadIoPortDword export) or driver IOCTL path. A dword read
    // decodes four consecutive ports, so it must never be used on the Super
    // I/O register pair - ReadIoPortByte is used there instead.
    uint32_t ReadIoPortDword(uint16_t port)
    {
        if (s_backend == Backend::Dll && s_fnReadPort)
            return s_fnReadPort(port);

        if (s_backend != Backend::Driver || !s_drvOpened ||
            s_hDevice == INVALID_HANDLE_VALUE)
            return 0;

        OlsPortReadIn inp{};
        inp.port     = port;
        inp.padding  = 0;

        uint32_t outData = 0;
        DWORD bytesReturned = 0;
        if (!DeviceIoControl(s_hDevice, kIoctlReadPortDword,
                             &inp, sizeof(inp),
                             &outData, sizeof(outData),
                             &bytesReturned, nullptr))
        {
            LogPortIoFailure(3, "dword read", GetLastError());
            return 0;
        }
        if (bytesReturned < sizeof(outData))
        {
            LogPortIoFailure(3, "dword read returned no data", 0);
            return 0;
        }
        return outData;
    }

    // Write a byte to an I/O port. Returns true on success.
    bool WriteIoPortByte(uint16_t port, uint8_t value)
    {
        if (s_backend == Backend::Dll)
        {
            if (s_fnWrPortB)
                return s_fnWrPortB(port, value);
            // DLL backend loaded but WriteIoPortByte not exported.
            LogPortIoFailure(4, "byte write export missing", 0);
            return false;
        }

        if (s_backend != Backend::Driver || !s_drvOpened ||
            s_hDevice == INVALID_HANDLE_VALUE)
            return false;

        OlsPortWriteIn inp{};
        inp.port = port;
        inp.data = value;

        DWORD bytesReturned = 0;
        if (!DeviceIoControl(s_hDevice, kIoctlWritePortByte,
                             &inp, sizeof(inp),
                             nullptr, 0,
                             &bytesReturned, nullptr))
        {
            LogPortIoFailure(1, "byte write", GetLastError());
            return false;
        }
        return true;
    }
}

#endif // PLATFORM_WINDOWS
