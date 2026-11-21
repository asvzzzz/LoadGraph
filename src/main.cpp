#include <wx/wx.h>
#include "platform.h"
#include "logger.h"
#include "main_frame.h"
#include "metrics_api.h"
#include "http_server.h"
#include "app_config.h"
#include "jsonl_log.h"
#include "app_signals.h"
#include <cstdio>
#include <cstdlib>

#ifdef PLATFORM_WINDOWS
#include "msr_sensor.h"
#include <cstring>
#endif

#ifdef PLATFORM_LINUX
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// Async-signal-safe crash reporter: fprintf/fflush take the stderr lock and
// may malloc - if the fatal signal arrived inside malloc/printf (typical heap
// corruption), that would deadlock the process instead of letting it die.
// write() to an unbuffered fd is the only safe call here, so the message is
// formatted by hand into a fixed buffer.
static void CrashHandler(int sig)
{
    char buf[64] = "Caught signal ";
    size_t pos = sizeof("Caught signal ") - 1;
    unsigned u = (unsigned)sig;
    char digits[12];
    size_t dn = 0;
    do { digits[dn++] = (char)('0' + (u % 10u)); u /= 10u; } while (u && dn < sizeof(digits));
    while (dn > 0 && pos < sizeof(buf)) buf[pos++] = digits[--dn];
    if (pos < sizeof(buf)) buf[pos++] = '\n';
    ssize_t r = write(STDERR_FILENO, buf, pos);
    (void)r;
    _exit(128 + sig);
}

// Alternate signal stack: a stack-overflow SIGSEGV cannot be handled on the
// exhausted stack itself, so give the handler its own arena.
static void InstallCrashSignals(void)
{
    static stack_t altStack;
    static char altStackMem[64 * 1024];
    altStack.ss_sp = altStackMem;
    altStack.ss_size = sizeof(altStackMem);
    altStack.ss_flags = 0;
    if (sigaltstack(&altStack, nullptr) != 0)
        return;

    struct sigaction sa{};
    sa.sa_handler = CrashHandler;
    sigemptyset(&sa.sa_mask);
    // SA_ONSTACK: run on the alternate arena; SA_NODEFER: the handler only
    // does write()+_exit(), a second fault must re-raise, not recurse.
    sa.sa_flags = SA_ONSTACK | SA_NODEFER;
    const int fatal[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (int s : fatal)
        sigaction(s, &sa, nullptr);
}
#endif

#ifdef PLATFORM_WINDOWS
#include <windows.h>

static void WriteCrashLog(const char* msg)
{
    wchar_t exePath[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;
    std::wstring path(exePath);
    auto slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) path.resize(slash + 1);
    path += L"crash.log";

    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        DWORD dw;
        WriteFile(h, msg, (DWORD)strlen(msg), &dw, nullptr);
        CloseHandle(h);
    }
}

LONG WINAPI TopLevelFilter(EXCEPTION_POINTERS* ep)
{
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "=== CRASH ===\n"
             "Code: 0x%08X\n"
             "Addr: 0x%p\n",
             ep->ExceptionRecord->ExceptionCode,
             ep->ExceptionRecord->ExceptionAddress);
    WriteCrashLog(buf);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

// ----------------------------------------------------------------------------
// Create an NVIDIA-green icon programmatically (no external file needed).
// Draws a 16x16 rounded rectangle with the NVIDIA green (#76B900) fill and
// a white "LG" label in the center.
// ----------------------------------------------------------------------------
#ifdef PLATFORM_WINDOWS
static wxIcon MakeEmbeddedGreenIcon()
{
    // Load the embedded Windows icon resource directly.
    // The .rc file compiles loadgraph.ico as ordinal 1 into the executable,
    // so Windows Explorer shows it immediately - no runtime temp files needed.
    return wxIcon(wxT("#1"), wxBITMAP_TYPE_ICO_RESOURCE);
}
#endif

class LoadGraphApp : public wxApp
{
public:
    bool OnInit() override
    {
#ifdef PLATFORM_WINDOWS
        SetUnhandledExceptionFilter(TopLevelFilter);
#endif

#ifdef PLATFORM_LINUX
        InstallCrashSignals();
        // Ctrl+C / pkill / terminal close must not kill the process directly:
        // the handler only records the signal, the GUI timer turns it into a
        // normal window close so OnClose() saves config and stops the sensors.
        InstallShutdownSignals();
#endif

        // Parse command-line arguments before logging.
        for (int i = 1; i < argc; ++i)
        {
            if (wxStrcmp(argv[i], L"-h") == 0 || wxStrcmp(argv[i], L"--help") == 0)
            {
                printf("LoadGraph - system monitoring dashboard\n"
                       "Usage: LoadGraph [-h]\n"
                       "  -h        Show this help\n");
                return false;
            }
        }

        // Every per-user file (loadgraph.cfg, loadgraph.log, loadgraph.jsonl)
        // lives in the same XDG-style directory on both platforms; the current
        // directory is only a fallback when no user directory is available.
        std::string logDir = GetAppConfigDir();
        if (logDir.empty())
            logDir = wxGetCwd().ToStdString();
        Logger::Init((logDir + "/loadgraph.log").c_str());

        AppConfig appCfg = LoadAppConfig();

        // JSONL snapshot log for the GUI as well: enabled by "log_file",
        // MainFrame::OnTimer feeds JsonlLogSnapshot() every second and the
        // writer keeps the 5 s cadence itself.
        if (appCfg.log_file)
        {
            const std::string jsonlPath = logDir + "/loadgraph.jsonl";
            JsonlLogSetPath(jsonlPath);
            LOGI("JSONL log enabled: %s", jsonlPath.c_str());
        }

        LOGI("Starting...");
        LOGI("wxWidgets %ls", wxVERSION_STRING);

#ifdef PLATFORM_WINDOWS
        // Elevated helper mode: invoked via UAC "runas" with --install-driver
        for (int i = 1; i < argc; ++i)
        {
            if (wxStrcmp(argv[i], L"--install-driver") == 0)
            {
                LOGI("Elevated helper mode (--install-driver).");
                const int rc = MsrSensor::RunInstallHelper(nullptr);
                Logger::Close();
                // The exit code must reach the parent process that started this
                // elevated instance via ShellExecute("runas") and waits on it.
                // This build of wxWidgets has no wxApp::SetExitCode and a false
                // return from OnInit always exits with 0, so terminate here
                // directly: no window was created, no worker thread started,
                // the log is already closed, so the OS reclaims everything.
                exit(rc);
                return false;
            }
        }
#endif

        // Start HTTP server if enabled in config.
        if (appCfg.http_enabled)
        {
            if (!StartHttpServer(appCfg))
                LOGI("HTTP server failed to start on port %d.", appCfg.http_port);
        }

        try
        {
            LOGI("Init images...");
            wxInitAllImageHandlers();
            LOGI("Images OK.");

            LOGI("Creating frame...");
            MainFrame* frame = nullptr;
            try { frame = new MainFrame(L"LoadGraph", appCfg); }
            catch (const std::exception& e) { LOGE("MainFrame ctor exception: %s", e.what()); throw; }
            catch (...) { LOGE("MainFrame ctor: unknown exception"); throw; }
            if (!frame) return false;
            LOGI("Frame created 0x%p", static_cast<void*>(frame));

#ifdef PLATFORM_WINDOWS
            {
                wxIcon icon = MakeEmbeddedGreenIcon();
                LOGI("MakeEmbeddedGreenIcon: isOk=%d", icon.IsOk());
                if (icon.IsOk()) frame->SetIcon(icon);
            }
#endif

            LOGI("Showing frame...");
            frame->Show(true);
            frame->Raise();
            LOGI("Done.");
            return true;
        }
        catch (const std::exception& e)
        {
            LOGE("Exception: %s", e.what());
#ifdef PLATFORM_WINDOWS
            WriteCrashLog(e.what());
            WriteCrashLog("\n");
#endif
            return false;
        }
        catch (...)
        {
#ifdef PLATFORM_WINDOWS
            WriteCrashLog("Unknown exception!\n");
#endif
            return false;
        }
    }

    int OnExit() override
    {
        // Runs on EVERY exit path, including OnInit() returning false after the
        // HTTP server or the sensor singletons were already started (the frame
        // that normally stops them was never created). Without this, the
        // static g_httpThread would die joinable -> std::terminate(), and the
        // collector threads would leak. Both calls are idempotent, so the
        // normal close path (MainFrame::OnClose) is unaffected.
        // Order matters: the HTTP readers go first, then MetricsShutdown.
        StopHttpServer();
        MetricsShutdown();
        Logger::Close();
        return wxApp::OnExit();
    }
};

wxIMPLEMENT_APP(LoadGraphApp);
