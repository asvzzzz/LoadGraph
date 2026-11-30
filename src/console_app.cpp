// Console-only monitoring tool (htop-like text UI).
// Zero wxWidgets dependency - uses Windows API + NVML directly.
// Usage: LoadGraphTTY [-port N]
//   -port N : start HTTP server on given port, serve web dashboard

// platform.h must be included before the first #ifdef PLATFORM_* guard:
// it defines PLATFORM_WINDOWS / PLATFORM_LINUX from __linux__ / _WIN32, and
// CMake does not pass those macros as compile definitions. It also pulls in
// windows.h with NOMINMAX and WIN32_LEAN_AND_MEAN set (or unistd.h on Linux).
#include "platform.h"

#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <cstdint>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <string>
#include <sstream>
#include <vector>
#include <map>

#ifdef PLATFORM_WINDOWS
#include <signal.h>   // sig_atomic_t, SetConsoleCtrlHandler support
#include <io.h>
#include <fcntl.h>
#endif
#ifdef PLATFORM_LINUX
#include <unistd.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/time.h>
#endif

#include "app_config.h"
#include "power_table.h"
#include "cpu_monitor.h"
#include "ram_monitor.h"
#include "gpu_monitor.h"
#include "metrics_api.h"
#include "jsonl_log.h"
#include "http_server.h"
#include "console_colors.h"
#ifdef PLATFORM_WINDOWS
#include "msr_sensor.h"
#endif

// Set once if StartHttpServer() failed (bind error), for the status line.
static bool g_ttyHttpStartFailed = false;

// ============================================================================
// Helpers
// ============================================================================
static std::string FormatUptime(uint64_t ms)
{
    uint64_t s = ms / 1000;
    uint64_t d = s / 86400;  s %= 86400;
    uint64_t h = s / 3600;   s %= 3600;
    uint64_t m = s / 60;     s %= 60;
    char buf[64];
    if (d > 0) snprintf(buf, sizeof(buf), "%llu u %llu h %llu m",
                        (unsigned long long)d, (unsigned long long)h, (unsigned long long)m);
    else if (h > 0) snprintf(buf, sizeof(buf), "%llu h %llu m %llu s",
                             (unsigned long long)h, (unsigned long long)m, (unsigned long long)s);
    else snprintf(buf, sizeof(buf), "%llu m %llu s",
                  (unsigned long long)m, (unsigned long long)s);
    return std::string(buf);
}

// ============================================================================
// Progress bar - plain text, no colors. Label is right-padded to 12 chars
// so all bars start at the same column. Value appended after the bar.
// ============================================================================
static const char* const kBarFull = "\xe2\x96\x88";

// Build a progress bar string. Empty cells are spaces (invisible on dark bg).
// Label right-padded to 14 chars so all bars align at the same column.
static std::string BuildProgress(const char* label, double percent, int cols)
{
    percent = std::max(0.0, std::min(100.0, percent));
    const int filled = static_cast<int>(std::round(percent / 100.0 * cols));
    std::string out;
    out += label;
    for (int i = static_cast<int>(strlen(label)); i < 14; ++i) out += ' ';
    out += '[';
    for (int i = 0; i < filled;   ++i) out += kBarFull;
    // Empty cells: plain spaces (background is already dark, no shading glyph).
    for (int i = filled; i < cols; ++i) out += ' ';
    out += ']';
    return out;
}

// Maps a tachometer value to the 0..100 scale BuildProgress expects. The upper
// bound is the fan maximum the card reports; where the driver gives none
// (NVIDIA on both platforms, CPU tachometers) the shared 0..3000 RPM range of
// the GUI and the web dashboard is used, so bar and charts agree. Passing RPM
// straight to BuildProgress would always fill the bar.
static double RpmToPercent(int rpm, int maxRpm = -1)
{
    if (rpm <= 0)
        return 0.0;
    // Rounded up to 500 RPM exactly like the GUI and the web dashboard, so the
    // bar and the charts of one card have the same scale.
    const double maxR = (maxRpm > 0)
        ? std::ceil(static_cast<double>(maxRpm) / 500.0) * 500.0
        : 3000.0;
    const double pct  = static_cast<double>(rpm) * 100.0 / maxR;
    return (pct > 100.0) ? 100.0 : pct;
}

// ============================================================================
// Console width
// ============================================================================
#ifdef PLATFORM_WINDOWS
static int GetConsoleWidth()
{
    HANDLE hOut = GetConsoleOutputHandle();
    if (hOut == INVALID_HANDLE_VALUE) return 80;
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(hOut, &info)) return 80;
    return static_cast<int>(info.srWindow.Right - info.srWindow.Left + 1);
}
#else
static int GetConsoleWidth()
{
    const char* env = getenv("COLUMNS");
    if (env && env[0])
    {
        int w = atoi(env);
        if (w > 0) return w;
    }
    return 80;
}
#endif

// ============================================================================
// OutputFrame - unified ANSI output on both platforms.
// Windows: VT enabled, write frame atomically without full clear to avoid flicker.
// Linux:   clear screen then write.
// ============================================================================
static void OutputFrame(const std::string& frame)
{
#ifdef PLATFORM_WINDOWS
    // Move cursor home and overwrite. No 2J clear = no flicker/growth.
    // Append EL (erase to EOL) after every line break: without it, cells
    // beyond a shorter new line keep stale glyphs from previous frames
    // (e.g. when a numeric field shrinks after a header change).
    std::string expanded;
    expanded.reserve(frame.size() + frame.size() / 40 + 16);
    for (size_t i = 0; i < frame.size(); ++i)
    {
        char c = frame[i];
        expanded.push_back(c);
        if (c == '\n')
            expanded += "\x1b[K";
    }
    fputs("\x1b[H", stdout);
    fputs(expanded.c_str(), stdout);
#else
    fputs("\x1b[H\x1b[2J", stdout);
    fputs(frame.c_str(), stdout);
#endif
    fflush(stdout);
}

// Keep adapter names from breaking the text UI: control bytes - above all
// ESC (0x1B), which would let a corrupted driver string inject arbitrary ANSI
// sequences - are replaced with spaces. Real names are printable, so this
// only filters hostile or damaged data.
static std::string SanitizeName(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
    {
        if (c < 0x20 || c == 0x7F) out += ' ';
        else out += static_cast<char>(c);
    }
    return out;
}

// Build a 24-bit ANSI foreground sequence from a hex color string (no '#').
static std::string AnsiColor(const char* hex)
{
    unsigned r = 0, g = 0, b = 0;
    if (hex && strlen(hex) >= 6)
        sscanf(hex, "%2x%2x%2x", &r, &g, &b);
    return std::string("\x1b[38;2;") + std::to_string(r) + ";" +
           std::to_string(g) + ";" + std::to_string(b) + "m";
}

// ============================================================================
// BuildFrame - unified ANSI output for both Windows (VT enabled) and Linux.
// ============================================================================
// Token count in the vendor's notation (1k = 1024 tokens), the same shape the
// GUI and the web dashboard print: "212k / 512k  41%".
static std::string TokensK(int v)
{
    if (v < 0)      return "?";
    if (v < 1024)   return std::to_string(v);
    return std::to_string((v + 512) / 1024) + "k";
}

static std::string BuildFrame(const CpuMetrics& cpu, const RamMetrics& ram,
                              const std::vector<GpuMetrics>& gpus, int barCols)
{
    char tmp[64];
    std::string out;

#ifdef PLATFORM_WINDOWS
    // On Windows we use ANSI sequences via VT, so colors are strings.
    // Read colors from config to match Linux behavior.
    static AppConfig cfg = LoadAppConfig();
    const std::string cReset   = "\x1b[0m";
    const std::string cBold    = "\x1b[1m";
    const std::string cDim     = "\x1b[90m";
    const std::string cTitle   = AnsiColor(cfg.cpu_name_color.c_str());
    const std::string cCpuLoad = AnsiColor(cfg.cpu_load_color.c_str());
    const std::string cCpuTemp = AnsiColor(cfg.cpu_temp_color.c_str());
    const std::string cRam     = AnsiColor(cfg.ram_color.c_str());
    const std::string cGpuLoad = AnsiColor(cfg.gpu_load_color.c_str());
    const std::string cGpuVram = AnsiColor(cfg.gpu_vram_color.c_str());
    const std::string cGpuFan  = AnsiColor(cfg.gpu_fan_color.c_str());
    const std::string cGpuPwr  = AnsiColor(cfg.gpu_power_color.c_str());
    const std::string cLlm     = AnsiColor(cfg.llm_color.c_str());
#else
    const ConsoleColors& cc = GetConsoleColors();
    const std::string cReset   = cc.reset;
    const std::string cBold    = cc.bold;
    const std::string cDim     = cc.dim;
    const std::string cTitle   = cc.title.empty()  ? AnsiColor("e91e63") : cc.title;
    const std::string cCpuLoad = cc.cpu_load.empty()? AnsiColor("76b900") : cc.cpu_load;
    const std::string cCpuTemp = cc.cpu_temp.empty()? AnsiColor("00bcd4") : cc.cpu_temp;
    const std::string cRam     = cc.ram.empty()     ? AnsiColor("aeb4e1") : cc.ram;
    const std::string cGpuLoad = cc.gpu_load.empty()? AnsiColor("e91e63") : cc.gpu_load;
    const std::string cGpuVram = cc.gpu_vram.empty()? AnsiColor("aeb4e1") : cc.gpu_vram;
    const std::string cGpuFan  = cc.gpu_fan.empty() ? AnsiColor("3154e1") : cc.gpu_fan;
    const std::string cGpuPwr  = cc.gpu_power.empty()? AnsiColor("ffc107"): cc.gpu_power;
    const std::string cLlm     = AnsiColor("03a9f4");
#endif

#ifdef PLATFORM_WINDOWS
    // Convert wchar_t CPU name to UTF-8 string.
    std::string cpuNameUtf8;
    if (cpu.cpuName[0] != '\0')
    {
        int len = WideCharToMultiByte(CP_UTF8, 0, cpu.cpuName, -1, nullptr, 0, nullptr, nullptr);
        if (len > 1)
        {
            cpuNameUtf8.resize(len - 1);
            WideCharToMultiByte(CP_UTF8, 0, cpu.cpuName, -1, &cpuNameUtf8[0], len, nullptr, nullptr);
        }
    }
#endif

    // Header - same style as GPU header.
    std::string cpuNameStr;
#ifdef PLATFORM_WINDOWS
    cpuNameStr = cpuNameUtf8.empty() ? "CPU (N/A)" : cpuNameUtf8;
#else
    cpuNameStr = (cpu.cpuName[0] != '\0') ? std::string(cpu.cpuName) : "CPU (N/A)";
#endif
#ifdef PLATFORM_WINDOWS
    out += cBold + AnsiColor(cfg.cpu_name_color.c_str()) + " --- CPU0: " + cpuNameStr + " ---" + cReset;
#else
    out += cBold + cTitle + " LoadGraph Console" + cReset;
    if (cpu.cpuName[0] != '\0')
        out += " \x1b[36m" + std::string(cpu.cpuName) + cReset;
    else
        out += " " + cDim + " CPU (N/A)" + cReset;
#endif
#ifdef PLATFORM_WINDOWS
    // HTTP status
    {
        bool httpStarted = IsHttpServerRunning();
        bool httpFailed  = g_ttyHttpStartFailed && !httpStarted;
        std::string httpTag;
        if (cfg.http_enabled)
            httpTag = httpFailed ? "HTTP failed" : (httpStarted ? "HTTP Server" : "HTTP starting");
        else
            httpTag = "HTTP offline";
        out += " " + cDim + "Uptime: " + cReset + FormatUptime(cpu.uptimeMs);
        out += " " + cDim + "| " + cReset + (httpFailed ? "\x1b[31m" : "\x1b[32m") + httpTag + cReset;
    }
    out += "\n";
#else
    out += " " + cDim + "| Uptime: " + cReset + FormatUptime(cpu.uptimeMs) + "\n";
#endif

    // CPU Load - bar + value
    {
        const std::string bar = BuildProgress("CPU Load", cpu.loadPercent, barCols);
        out += "\n" + cCpuLoad + bar + " " + cReset;
        snprintf(tmp, sizeof(tmp), "%5.1f%%", cpu.loadPercent);
        out += cCpuLoad + std::string(tmp) + cReset;
    }

    // CPU Temperature - bar + value (only when driver provides data)
    if (cpu.temperature >= 0.0)
    {
        double tempPct = std::min(100.0, cpu.temperature);
        const char* tc = (cpu.temperature > 80.0) ? "\x1b[31m" :
                         (cpu.temperature > 65.0) ? "\x1b[33m" : cCpuTemp.c_str();
        const std::string bar = BuildProgress("CPU Temp", tempPct, barCols);
        out += "\n" + std::string(tc) + bar + " " + cReset;
        snprintf(tmp, sizeof(tmp), "%4.0f C", cpu.temperature);
        out += std::string(tc) + std::string(tmp) + cReset;
    }

    // RAM Usage - bar + value. The CPU rows mirror the GPU section order
    // (Load, Temp, then RAM in the VRAM slot, Fan, Power), matching the GUI
    // and the web dashboard.
    {
        const std::string bar = BuildProgress("RAM Usage", ram.loadPercent, barCols);
        out += "\n" + cRam + bar + " " + cReset;
        snprintf(tmp, sizeof(tmp), "%5.1f%%", ram.loadPercent);
        out += cRam + std::string(tmp) + cReset;
        // free > total (inconsistent counters) would wrap the unsigned
        // difference into a huge number: clamp instead of printing garbage.
        const uint64_t ramUsedBytes = (ram.freeBytes < ram.totalBytes)
                                    ? (ram.totalBytes - ram.freeBytes) : 0ULL;
        double ramUsedGb = static_cast<double>(ramUsedBytes) / (1024.0*1024*1024);
        double ramTotGb  = static_cast<double>(ram.totalBytes) / (1024.0*1024*1024);
        snprintf(tmp, sizeof(tmp), "%4.1f GB / %4.1f GB", ramUsedGb, ramTotGb);
        out += cDim + std::string(tmp) + cReset;
    }

    // CPU Fan - bar + value (only when sensor provides data)
    if (cpu.fanRpm > 0)
    {
        const std::string bar = BuildProgress("CPU Fan", RpmToPercent(cpu.fanRpm), barCols);
        out += "\n" + cGpuFan + bar + " " + cReset;
        snprintf(tmp, sizeof(tmp), "%5d RPM", cpu.fanRpm);
        out += cGpuFan + std::string(tmp) + cReset;
    }

    // CPU Power - bar (percent of TDP) + value
    if (cpu.powerWatts > 0.0)
    {
        double pwrPct = (cpu.tdpWatts > 0.0) ? (cpu.powerWatts / cpu.tdpWatts * 100.0) : 0.0;
        const std::string bar = BuildProgress("CPU Power", pwrPct, barCols);
#ifdef PLATFORM_WINDOWS
        out += "\n" + AnsiColor(cfg.cpu_power_color.c_str()) + bar + " " + cReset;
#else
        out += "\n" + cCpuLoad + bar + " " + cReset;
#endif
        snprintf(tmp, sizeof(tmp), "%5.1f W / %5.0f W TDP", cpu.powerWatts, cpu.tdpWatts);
        out += cDim + std::string(tmp) + cReset;
    }

    // GPU section
    if (!gpus.empty())
    {
        for (size_t i = 0; i < gpus.size(); ++i)
        {
            const GpuMetrics& g = gpus[i];
            // "GPU N: <model> (CUDA<k>)" - k is the cudaGetDeviceCount order
            // (LM Studio numbering); omitted for non-CUDA adapters.
            std::string gpuLabel = SanitizeName(g.name);
            if (g.cudaIndex >= 0)
                gpuLabel += " (CUDA" + std::to_string(g.cudaIndex) + ")";
#ifdef PLATFORM_WINDOWS
            out += "\n\n" + cBold + AnsiColor(cfg.gpu_name_color.c_str()) + " --- GPU " + std::to_string(i) + ": " + gpuLabel + " ---" + cReset;
#else
            // Same layout as Windows: index + adapter name from NVML/ADL.
            out += "\n\n" + cBold + cTitle + " --- GPU " + std::to_string(i) + ": " + gpuLabel + " ---" + cReset;
#endif

            if (g.loadPercent >= 0.0)
            {
                const std::string bar = BuildProgress("Load", g.loadPercent, barCols);
                out += "\n" + cGpuLoad + bar + " " + cReset;
                snprintf(tmp, sizeof(tmp), "%5.1f%%", g.loadPercent);
                out += cGpuLoad + std::string(tmp) + cReset;
            }
            if (g.temperature >= 0.0)
            {
                double tempPct = std::min(100.0, g.temperature);
                const char* tc = (g.temperature > 80.0) ? "\x1b[31m" :
                                 (g.temperature > 65.0) ? "\x1b[33m" : cCpuTemp.c_str();
                const std::string bar = BuildProgress("Temp", tempPct, barCols);
                out += "\n" + std::string(tc) + bar + " " + cReset;
                snprintf(tmp, sizeof(tmp), "%4.0f C", g.temperature);
                out += std::string(tc) + std::string(tmp) + cReset;
            }
            if (g.vramTotalBytes > 0)
            {
                double vpct = g.vramUsedBytes * 100.0 / g.vramTotalBytes;
                const std::string bar = BuildProgress("VRAM", vpct, barCols);
                out += "\n" + cGpuVram + bar + " " + cReset;
                snprintf(tmp, sizeof(tmp), "%5.1f%%", vpct);
                out += cGpuVram + std::string(tmp) + cReset;
                double usedGb = static_cast<double>(g.vramUsedBytes) / (1024.0*1024*1024);
                double totGb  = static_cast<double>(g.vramTotalBytes) / (1024.0*1024*1024);
                snprintf(tmp, sizeof(tmp), "%4.1f GB / %4.1f GB", usedGb, totGb);
                out += cDim + std::string(tmp) + cReset;
            }
            if (g.fanRpm >= 0)
            {
                const std::string bar = BuildProgress("Fan", RpmToPercent(g.fanRpm, g.fanMaxRpm), barCols);
                out += "\n" + cGpuFan + bar + " " + cReset;
                snprintf(tmp, sizeof(tmp), "%5d RPM", g.fanRpm);
                out += cGpuFan + std::string(tmp) + cReset;
            }
            else if (g.fanPercent >= 0.0)
            {
                const std::string bar = BuildProgress("Fan", g.fanPercent, barCols);
                out += "\n" + cGpuFan + bar + " " + cReset;
                snprintf(tmp, sizeof(tmp), "%5.0f%%", g.fanPercent);
                out += cGpuFan + std::string(tmp) + cReset;
            }
            if (g.powerWatts > 0.0)
            {
                double pwrMax = (g.powerLimitWatts > 0.0) ? g.powerLimitWatts : 400.0;
                double pwrPct = (pwrMax > 0.0) ? (g.powerWatts / pwrMax * 100.0) : 0.0;
                const std::string bar = BuildProgress("Power", pwrPct, barCols);
                out += "\n" + cGpuPwr + bar + " " + cReset;
                snprintf(tmp, sizeof(tmp), "%5.1f W", g.powerWatts);
                out += cGpuPwr + std::string(tmp) + cReset;
            }
        }
    }

    // LLM section - local inference servers found on loopback. Tokens/s are
    // exact only when the server exposes them (llama.cpp --metrics); for
    // Ollama / LM Studio only the loaded model is shown, never an estimate.
    {
        // Session averages of the generated rate: one pair of accumulators per
        // server, keyed by kind@port, so a row can never show another server's
        // average (a static inside this loop would be ONE object for the whole
        // process, not one per row).
        struct LlmAvg { double sum = 0.0; long long n = 0; };
        static std::map<std::string, LlmAvg> s_llmAvg;
        const std::vector<LlmData> llms = MetricsGetLlm();
        for (const auto& l : llms)
        {
            std::string hdr = l.kind + " @" + std::to_string(l.port);
            if (l.modelCount > 1)
                hdr += " x" + std::to_string(l.modelCount);
            out += "\n\n" + cBold + cLlm + " --- LLM: " + hdr + " ---" + cReset;

            if (l.genTokPerSec >= 0.0)
            {
                // Bar scales against the fastest rate seen in this run so a
                // 5 tok/s model and a 200 tok/s model both read sensibly.
                static double s_llmPeak = 10.0;
                if (l.genTokPerSec > s_llmPeak) s_llmPeak = l.genTokPerSec;
                double gPct = l.genTokPerSec / s_llmPeak * 100.0;
                const std::string bar = BuildProgress("Gen", gPct, barCols);
                out += "\n" + cLlm + bar + " " + cReset;
                // One window per server: this row's own readings, plus the
                // shared count for the "enough readings" decision. Printed from
                // the second reading on, so one sample is not shown as a trend.
                // One accumulator pair per server, keyed by the monitor's row
                // identity (kind@port). The header string cannot be the key: it
                // grows an " x<N>" suffix when the loaded model count changes,
                // which would silently restart that row's average.
                LlmAvg& a = s_llmAvg[l.kind + "@" + std::to_string(l.port)];
                // Only the readings in which this server generated are averaged:
                // a mean over idle zeros is a duty cycle, and it decayed by
                // 1/seconds while nothing ran (measured: 46.9 -> 28.0 over 29 s
                // of idle with no new completion at all).
                if (l.genTokPerSec > 0.0)
                {
                    a.sum += l.genTokPerSec;
                    ++a.n;
                }
                // "gen <current>, avg <mean while generating> t/s" - same shape
                // as the GUI line and the web card; printed from the second
                // active reading on so one sample is not shown as a trend.
                const bool measuring = (l.genTokPerSec == 0.0 && l.generating);
                const bool hasAvg    = (a.n >= 2);
                if (measuring)
                {
                    // A rate of 0 while a request is running means the server
                    // has not measured a completion yet, not that the model is
                    // idle (llama.cpp and Strata publish throughput when the
                    // completion closes).
                    out += cDim + "  measuring" + cReset;
                }
                else
                {
                    snprintf(tmp, sizeof(tmp), "%7.1f", l.genTokPerSec);
                    out += cLlm + std::string(tmp) + cReset;
                }
                if (hasAvg)
                {
                    char ab[48];
                    snprintf(ab, sizeof(ab), ", avg %.1f", a.sum / a.n);
                    out += cDim + std::string(ab) + cReset;
                }
                if (!measuring || hasAvg)
                    out += cLlm + " t/s" + cReset;
            }
            else
            {
                // The hint differs: llama.cpp needs a startup flag the user
                // controls; other products simply have no rate endpoint. A
                // server that publishes loaded-model counts and says "none"
                // has its engine stopped (Unsloth Studio unloads the model and
                // keeps its UI port answering), which is the real reason no
                // rate exists right now - so that is what gets printed.
                if (l.kind == "llama-server")
                    out += "\n" + cDim + "    Gen      N/A (start llama-server with --metrics)";
                else if (l.kind == "unsloth" && l.modelCount == 0)
                    out += "\n" + cDim + "    Gen      N/A (no model loaded)";
                else
                    out += "\n" + cDim + "    Gen      N/A (server exposes no rate API)";
                if (l.kind != "llama-server" &&
                    !(l.kind == "unsloth" && l.modelCount == 0))
                    out += "\n" + cDim + "    prompt   N/A (no metrics endpoint)";
            }

            if (l.promptTokPerSec > 0.0)
            {
                snprintf(tmp, sizeof(tmp), "%7.1f t/s", l.promptTokPerSec);
                out += "\n" + cGpuVram + "    Prompt " + cReset + std::string(tmp);
            }
            else if (l.promptTokPerSec >= 0.0)
            {
                // Confirmed idle (the endpoint says "no prompt being read
                // right now") - a word reads better than a bare zero.
                out += "\n" + cGpuVram + "    Prompt " + cDim + "    idle" + cReset;
            }
            if (l.nCtx >= 0)
            {
                // "used/total" when the server says how full the window is, the
                // bare limit otherwise. Same compact shape as the GUI line.
                std::string ctxTxt;
                if (l.ctxUsed >= 0)
                    ctxTxt = TokensK(l.ctxUsed) + "/" + TokensK(l.nCtx);
                else ctxTxt = TokensK(l.nCtx);
                out += "\n" + cGpuVram + "    Ctx    " + cReset + ctxTxt;
            }
            if (l.slotsTotal >= 0)
            {
                // A server can name the slot count without reporting how many
                // are busy (LM Studio): show "?" instead of a made-up 0.
                if (l.slotsBusy >= 0)
                    snprintf(tmp, sizeof(tmp), "%d/%d", l.slotsBusy, l.slotsTotal);
                else
                    snprintf(tmp, sizeof(tmp), "?/%d", l.slotsTotal);
                out += "\n" + cGpuVram + "    Slots  " + cReset + std::string(tmp);
            }
            if (!l.model.empty())
            {
                // Trim a long model id to keep the frame narrow.
                std::string m = (l.model.size() > 40) ? l.model.substr(0, 40) + "..." : l.model;
                out += "\n" + cDim + "    Model  " + m + cReset;
            }
            else if ((l.kind == "unsloth" || l.kind == "lmstudio") &&
                     l.modelCount == 0)
            {
                // The vendor is there, its engine is not: the model list says
                // nothing is loaded (both products publish loaded counts).
                out += "\n" + cDim + "    Model  (none loaded)" + cReset;
            }

            // Owning process and its GPU attribution (WDDM counters on
            // Windows; NVML charged memory on Linux). The GPU bar is the
            // activity signal for servers that expose no tokens/s: it plots
            // the Task Manager style engine utilization of the server's
            // process tree, so Strata/Ollama/LM Studio get a live pulse.
            if (l.gpuPct >= 0.0)
            {
                const std::string gpuBar = BuildProgress("GPU", l.gpuPct, barCols);
                out += "\n" + cGpuLoad + gpuBar + " " + cReset;
                snprintf(tmp, sizeof(tmp), "%6.1f%%", l.gpuPct);
                out += cGpuLoad + std::string(tmp) + cReset;
                if (l.vramBytes >= 0)
                {
                    out += "\n" + cDim;
                    snprintf(tmp, sizeof(tmp), "    VRAM %5.1f GB",
                             static_cast<double>(l.vramBytes) / (1024.0*1024*1024));
                    out += std::string(tmp);
                    out += cReset;
                }
            }
            else if (l.vramBytes >= 0)
            {
                // No utilization from this OS/source: keep the compact text
                // line so VRAM is still visible.
                out += "\n" + cGpuLoad + "    GPU    " + cDim + "   N/A" + cReset;
                snprintf(tmp, sizeof(tmp), "  VRAM %5.1f GB",
                         static_cast<double>(l.vramBytes) / (1024.0*1024*1024));
                out += cDim + std::string(tmp) + cReset;
            }
        }
    }

    out += "\n\n" + cDim + "  [Q] quit" + cReset;
    return out;
}

// ============================================================================
// Quit-key polling
// ============================================================================
#ifdef PLATFORM_WINDOWS
#include <conio.h>
static bool PollQuitKey()
{
    if (!_kbhit()) return false;
    wchar_t ch = _getwch();
    return (ch == L'Q' || ch == L'q');
}
#endif

// ============================================================================
// Ctrl+C / SIGTERM handling.
// Without a handler the CRT tears the process down while the HTTP worker
// thread is still joinable, and ~std::thread of a joinable thread calls
// std::terminate() - no "Goodbye" path, no MetricsShutdown, log left open.
// The handler only raises a flag that the main loop checks, so the normal
// shutdown sequence (StopHttpServer + MetricsShutdown) runs instead.
// sig_atomic_t is the async-signal-safe type for exactly this pattern.
// ============================================================================
static volatile sig_atomic_t g_ttyStopReq = 0;

#ifdef PLATFORM_WINDOWS
static BOOL WINAPI TtyCtrlHandler(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_CLOSE_EVENT)
    {
        g_ttyStopReq = 1;
        return TRUE;   // handled: the main loop exits and cleans up
    }
    return FALSE;      // logoff/shutdown: keep the default behavior
}

static void InstallQuitHandler()
{
    if (!SetConsoleCtrlHandler(TtyCtrlHandler, TRUE))
        fprintf(stderr, "WARN: SetConsoleCtrlHandler failed err=%lu\n", GetLastError());
}
#else
static void TtySignalHandler(int)
{
    g_ttyStopReq = 1;
}

static void InstallQuitHandler()
{
    struct sigaction sa{};
    sa.sa_handler = TtySignalHandler;
    sigemptyset(&sa.sa_mask);
    // No SA_RESTART: select()/read() return EINTR and the loop re-checks the
    // flag right away, which makes Ctrl+C react within one iteration.
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}
#endif

// ============================================================================
// Main
// ============================================================================
int main(int argc, char* argv[])
{
    AppConfig cfg = LoadAppConfig();

    int cliPort = -1;
    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "-port") == 0)
        {
            if (i + 1 >= argc)
            { fprintf(stderr, "Missing value for -port\n"); return 1; }
            // strtol + endptr: atoi() would accept "80x" (silently 80) and any
            // leading whitespace or "+"/"-" sign, so a typo went unnoticed.
            const char* arg = argv[i + 1];
            char* end = nullptr;
            errno = 0;
            const long v = strtol(arg, &end, 10);
            if (errno != 0 || end == arg || *end != '\0' ||
                v < 1 || v > 65535)
            { fprintf(stderr, "Invalid port: %s\n", arg); return 1; }
            cliPort = static_cast<int>(v);
            ++i;
        }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            printf("LoadGraph Console - system monitoring (htop-like)\n"
                   "Usage: LoadGraphTTY [-port N]\n"
                   "  -port N   Start HTTP server on port N\n"
                   "  -h        Show this help\n");
            return 0;
        }
    }

    // -port overrides cfg.http_port for everything that uses it (server bind,
    // console title). Without this the server silently listened on the port
    // from loadgraph.cfg instead of the command line one.
    if (cliPort >= 0)
        cfg.http_port = cliPort;

#ifdef PLATFORM_WINDOWS
    InitConsoleHandle();
    if (!SetConsoleOutputCP(CP_UTF8))
        fprintf(stderr, "WARN: SetConsoleOutputCP failed err=%lu\n", GetLastError());
    if (!SetConsoleCP(CP_UTF8))
        fprintf(stderr, "WARN: SetConsoleCP failed err=%lu\n", GetLastError());

    // Enable VT processing so ANSI escape sequences work with printf/fputs.
    {
        HANDLE hOut = GetConsoleOutputHandle();
        if (hOut != INVALID_HANDLE_VALUE)
        {
            DWORD mode = 0;
            if (GetConsoleMode(hOut, &mode))
            {
                mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
                SetConsoleMode(hOut, mode);
            }
        }
    }

    ApplyColors(cfg);

    // Set console window title with HTTP server info.
    {
        int portToUse = (cliPort >= 0) ? cliPort : cfg.http_port;
        bool httpActive = cfg.http_enabled || cliPort >= 0;
        char title[256];
        if (httpActive)
            snprintf(title, sizeof(title), "LoadGraphTTY - HTTP server listening on port %d", portToUse);
        else
            snprintf(title, sizeof(title), "LoadGraphTTY");
        SetConsoleTitleA(title);
    }
#else
    ApplyColors(cfg);
#endif

    const int consW = GetConsoleWidth();
    // Bar width: ~60% of available columns, min 20, max 60.
    const int barCols = std::min(60, std::max(20, (consW - 18) * 60 / 100));

    // JSONL snapshot log: same per-user directory as loadgraph.cfg on both
    // platforms; the current directory is the fallback when none could be
    // resolved. The writer throttles itself to one snapshot per 5 s.
    if (cfg.log_file)
    {
        const std::string dir = GetAppConfigDir();
        const std::string logPath = dir.empty() ? std::string("loadgraph.jsonl")
                                                : dir + "/loadgraph.jsonl";
        JsonlLogSetPath(logPath);
        fprintf(stdout, "console: logging enabled file=%s\n", logPath.c_str());
        fflush(stdout);
    }

    bool httpActive = cfg.http_enabled || cliPort >= 0;

#ifdef PLATFORM_WINDOWS
    // Initialize MSR driver for CPU temperature (same as GUI).
    MsrSensor::InitDriver(nullptr);
    MsrSensor::EnsureDriver(nullptr);
#endif

    // Installed before the workers start so a Ctrl+C during initialization
    // still runs the normal cleanup path.
    InstallQuitHandler();
    MetricsInit();
    if (httpActive)
    {
        // bind() runs synchronously inside StartHttpServer: a port conflict
        // is known right here (shown as "HTTP failed" in the status line).
        if (!StartHttpServer(cfg))
            g_ttyHttpStartFailed = true;
    }

    auto lastRender = std::chrono::steady_clock::now();

#ifdef PLATFORM_WINDOWS
    while (!PollQuitKey() && !g_ttyStopReq)
    {
        CpuData  cpuData{};
        MetricsGetCpu(cpuData);
        RamData  ramData{};
        MetricsGetRam(ramData);
        const auto& gpuDatas = MetricsGetGpus();

        CpuMetrics cpu{};
        wcsncpy(cpu.cpuName, cpuData.cpuName.c_str(), sizeof(cpu.cpuName) / sizeof(wchar_t) - 1);
        cpu.loadPercent  = cpuData.loadPercent;
        cpu.temperature  = cpuData.temperature;
        cpu.fanRpm       = cpuData.fanRpm;
        cpu.uptimeMs     = cpuData.uptimeMs;
        cpu.powerWatts   = cpuData.powerWatts;
        cpu.tdpWatts     = cpuData.tdpWatts;

        RamMetrics ram{};
        ram.totalBytes   = ramData.totalBytes;
        ram.freeBytes    = ramData.freeBytes;
        ram.loadPercent  = ramData.loadPercent;

        std::vector<GpuMetrics> gpus;
        for (const auto& gd : gpuDatas)
        {
            GpuMetrics gm{};
            gm.name            = gd.name;
            gm.cudaIndex       = gd.cudaIndex;
            gm.loadPercent     = gd.loadPercent;
            gm.temperature     = gd.temperature;
            gm.vramTotalBytes  = gd.vramTotalBytes;
            gm.vramUsedBytes   = gd.vramUsedBytes;
            gm.fanPercent      = gd.fanPercent;
            gm.fanRpm          = gd.fanRpm;
            gm.fanMaxRpm       = gd.fanMaxRpm;
            gm.powerWatts      = gd.powerWatts;
            gm.powerLimitWatts = gd.powerLimitWatts;
            gpus.push_back(gm);
        }

        auto now = std::chrono::steady_clock::now();
        if (now - lastRender >= std::chrono::seconds(1))
        {
            std::string frame = BuildFrame(cpu, ram, gpus, barCols);
            OutputFrame(frame);
            lastRender = now;
        }

        // JSONL snapshot (self-throttled to 5 s, no-op when disabled).
        // Raw MetricsGet* data is logged, no UI-struct conversion needed.
        JsonlLogSnapshot(cpuData, ramData, gpuDatas);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
#else // PLATFORM_LINUX
    bool running = true;
    while (running && !g_ttyStopReq)
    {
        CpuData  cpuData{};
        MetricsGetCpu(cpuData);
        RamData  ramData{};
        MetricsGetRam(ramData);
        const auto& gpuDatas = MetricsGetGpus();

        CpuMetrics cpu{};
        strncpy(cpu.cpuName, cpuData.cpuName.c_str(), sizeof(cpu.cpuName) - 1);
        cpu.loadPercent  = cpuData.loadPercent;
        cpu.temperature  = cpuData.temperature;
        cpu.fanRpm       = cpuData.fanRpm;
        cpu.uptimeMs     = cpuData.uptimeMs;
        cpu.powerWatts   = cpuData.powerWatts;
        cpu.tdpWatts     = cpuData.tdpWatts;

        RamMetrics ram{};
        ram.totalBytes   = ramData.totalBytes;
        ram.freeBytes    = ramData.freeBytes;
        ram.loadPercent  = ramData.loadPercent;

        std::vector<GpuMetrics> gpus;
        for (const auto& gd : gpuDatas)
        {
            GpuMetrics gm{};
            gm.name            = gd.name;
            gm.cudaIndex       = gd.cudaIndex;
            gm.loadPercent     = gd.loadPercent;
            gm.temperature     = gd.temperature;
            gm.vramTotalBytes  = gd.vramTotalBytes;
            gm.vramUsedBytes   = gd.vramUsedBytes;
            gm.fanPercent      = gd.fanPercent;
            gm.fanRpm          = gd.fanRpm;
            gm.fanMaxRpm       = gd.fanMaxRpm;
            gm.powerWatts      = gd.powerWatts;
            gm.powerLimitWatts = gd.powerLimitWatts;
            gpus.push_back(gm);
        }

        // Non-blocking stdin check for 'q' or 'Q'.
        {
            fd_set rf; FD_ZERO(&rf); FD_SET(STDIN_FILENO, &rf);
            timeval tv{}; tv.tv_sec = 0; tv.tv_usec = 80000;
            if (select(STDIN_FILENO + 1, &rf, nullptr, nullptr, &tv) > 0)
            {
                char ch = 0;
                if (read(STDIN_FILENO, &ch, 1) == 1 && (ch == 'q' || ch == 'Q'))
                    running = false;
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (now - lastRender >= std::chrono::seconds(1))
        {
            std::string frame = BuildFrame(cpu, ram, gpus, barCols);
            OutputFrame(frame);
            lastRender = now;
        }

        // JSONL snapshot (self-throttled to 5 s, no-op when disabled).
        // Raw MetricsGet* data is logged, no UI-struct conversion needed.
        JsonlLogSnapshot(cpuData, ramData, gpuDatas);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
#endif

    // Join the HTTP thread first: the global std::thread in lib_http must
    // not be destroyed while joinable (would call std::terminate).
    StopHttpServer();
    MetricsShutdown();

#ifdef PLATFORM_WINDOWS
    printf("\x1b[90m\n  Goodbye.\x1b[0m\n");
#else
    const ConsoleColors& ccc = GetConsoleColors();
    printf("\n%s  Goodbye.%s\n", ccc.dim.c_str(), ccc.reset.c_str());
#endif

    return 0;
}
