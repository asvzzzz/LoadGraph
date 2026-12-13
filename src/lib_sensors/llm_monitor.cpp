#include "llm_monitor.h"
#include "app_config.h"
#include "logger.h"
#include "platform.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>

#ifdef PLATFORM_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#else
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#endif

// Response body cap for one probe request. The largest legitimate answer is a
// /metrics dump of a busy server; anything past the cap is truncated and the
// gauges are near the top of the text anyway.
static const size_t kHttpMaxBody   = 256 * 1024;
static const int    kConnectMs     = 300;   // TCP connect timeout (loopback)
static const int    kIoMs          = 400;   // send/recv inactivity timeout
static const long long kTtlLiveMs  = 3000;  // refresh interval for a found server
static const long long kTtlDeadMs  = 30000; // retry interval for a silent port
// Throughput-only refresh of an already identified server. A busy engine
// changes its rate several times a second and the vendor's own monitor screen
// reads it about every second, so the classification chain (3 s) is too slow
// for the numbers: they would arrive as a staircase. One extra loopback GET per
// second per server is what this costs.
static const long long kRateTtlMs  = 1000;
// Owner-pid re-check cadence: one tcp-table snapshot on Windows is cheap,
// the /proc/<pid>/fd scan on Linux is not.
#ifdef PLATFORM_WINDOWS
static const long long kPidTtlMs   = 5000;
#else
static const long long kPidTtlMs   = 60000;
#endif
// A finished Strata monitor request entry still represents "the current
// exchange" for this long; after that its rate is dropped (idle).
static const long long kReqFreshMs   = 10000;
// Horizon of the "avg" the rows show, measured in GENERATING samples. One
// metrics tick is 1 s, so 300 entries are five minutes of generation, and since
// only generating ticks enter the window, its length is exactly the generation
// time it averages. The window slides one sample at a time (never restarts on a
// five minute boundary), and an idle server neither adds nor drops samples, so
// its last working average simply stays on screen for as long as it stays idle.
static const size_t      kAvgWindowSamples = 300;
// monitor.mjs initializes context.maxTokens to this built-in default and
// only updates it when the host itself loaded the model; with an
// externally started engine it stays a placeholder (see the ctx
// precedence in ProbePort).
static const int       kMonitorDefaultCtx = 32768;
// A context size a server can plausibly serve: 1K..4M tokens. Both sources that
// are read for it - Strata's launch record and the vendor's own model list - go
// through this one check, so a truncated body or a byte count can never become
// the window a row reports.
static bool PlausibleCtx(long long v)
{
    return v >= 1024 && v <= 4 * 1024 * 1024;
}
// Auto-discovery cadences: the loopback LISTEN set is re-enumerated every
// 10 s (one tcp-table snapshot), vendor config keys re-read every 30 s.
// The probe list is capped so a crowded dev machine cannot stall a sweep.
static const long long kAutoPortsMs   = 10000;
static const long long kAutoKeysMs    = 30000;
static const size_t    kMaxProbePorts = 32;
// A port that answers HTTP 401 and that no key source unlocks is walked with
// the full classification chain for this many cycles - the fast retries exist
// because the vendor key map needs the owner pid, and that pid is only resolved
// by the first cycle. Afterwards the probe shrinks to a single request at the
// dead-port interval. This is a courtesy to the vendors' own logs: llama.cpp
// writes one line per refused request, so running five endpoints against a
// locked port every 5 s puts about 60 "unauthorized" lines per minute in the
// user's log (measured with LM Studio's backend, which listens on its own
// dynamic port and accepts nothing but /health without a key of its own).
static const int         kAuthFastTries = 2;

// ============================================================================
// Small text helpers (Prometheus line scan, tolerant JSON lookup).
// ============================================================================

// Reads a Prometheus series "name <value>" (gauge or counter); the name must be
// a complete token so a longer suffixed key cannot match ("prompt_tokens_total"
// must not hit "prompt_tokens_cached_total").
static bool ParsePromValue(const std::string& text, const char* name, double& out)
{
    const size_t nlen = strlen(name);
    size_t pos = 0;
    while ((pos = text.find(name, pos)) != std::string::npos)
    {
        const bool lineStart = (pos == 0) || (text[pos - 1] == '\n');
        const size_t after   = pos + nlen;
        if (lineStart && after < text.size() &&
            (text[after] == ' ' || text[after] == '\t'))
        {
            const char* s   = text.c_str() + after + 1;
            char*       end = nullptr;
            const double v  = strtod(s, &end);
            if (end != s)
            {
                out = v;
                return true;
            }
        }
        pos = after;
    }
    return false;
}

// Finds the first "key":"value" string member at or after `from`. Escape
// sequences inside the value are resolved for the two JSON escapes that can
// appear in model paths ("\\\" and "\\\\"); everything else is taken as is.
// Model names are capped so a malformed body cannot grow the result without
// bound.
static bool JsonFindString(const std::string& j, const char* key,
                           std::string& out, size_t from = 0)
{
    const std::string pat = std::string("\"") + key + "\"";
    size_t k = j.find(pat, from);
    if (k == std::string::npos) return false;
    k = j.find(':', k + pat.size());
    if (k == std::string::npos) return false;
    k = j.find('"', k + 1);
    if (k == std::string::npos) return false;

    std::string v;
    for (size_t i = k + 1; i < j.size(); ++i)
    {
        const char c = j[i];
        if (c == '\\')
        {
            if (i + 1 < j.size()) { v += j[i + 1]; ++i; }
        }
        else if (c == '"')
        {
            out = std::move(v);
            return true;
        }
        else v += c;
        if (v.size() > 512) return false;
    }
    return false;
}

// Finds the first "key":<number> member at or after `from`.
static bool JsonFindInt(const std::string& j, const char* key, long long& out,
                        size_t from = 0)
{
    const std::string pat = std::string("\"") + key + "\"";
    size_t k = j.find(pat, from);
    if (k == std::string::npos) return false;
    k = j.find(':', k + pat.size());
    if (k == std::string::npos) return false;
    ++k;
    while (k < j.size() && (j[k] == ' ' || j[k] == '\t')) ++k;
    const char* s   = j.c_str() + k;
    char*       end = nullptr;
    const long long v = strtoll(s, &end, 10);
    if (end == s) return false;
    out = v;
    return true;
}

// Same as JsonFindInt but for decimal numbers ("tps":61.9). strtod also
// accepts "null"-like garbage never starting with a digit, so a missing or
// non-numeric member simply fails to parse.
static bool JsonFindDouble(const std::string& j, const char* key, double& out,
                           size_t from = 0)
{
    const std::string pat = std::string("\"") + key + "\"";
    size_t k = j.find(pat, from);
    if (k == std::string::npos) return false;
    k = j.find(':', k + pat.size());
    if (k == std::string::npos) return false;
    ++k;
    while (k < j.size() && (j[k] == ' ' || j[k] == '\t')) ++k;
    const char* s   = j.c_str() + k;
    char*       end = nullptr;
    const double v = strtod(s, &end);
    if (end == s) return false;
    out = v;
    return true;
}

// Index of the ']' that closes the array opened at `open` (a '[' position), or
// npos when the body ends before the array is closed. Nesting is counted and
// brackets inside string literals are skipped, so a model path like
// "C:\\a[b" cannot end the scan early.
static size_t JsonArrayEnd(const std::string& j, size_t open)
{
    int  depth = 0;
    bool inStr = false;
    bool esc   = false;
    for (size_t i = open; i < j.size(); ++i)
    {
        const char c = j[i];
        if (inStr)
        {
            if (esc)             esc = false;
            else if (c == '\\')  esc = true;
            else if (c == '"')   inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '[' || c == '{')
        {
            ++depth;
        }
        else if (c == ']' || c == '}')
        {
            --depth;
            if (depth <= 0) return i;
        }
    }
    return std::string::npos;
}

// "2026-11-29T13:12:34.575Z" -> epoch milliseconds UTC, 0 on malformed
// input. Used for the freshness test of a Strata monitor request entry.
static long long ParseIsoUtcMs(const std::string& s)
{
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (sscanf(s.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6)
        return 0;
    struct tm tv{};
    tv.tm_year = y - 1900;
    tv.tm_mon  = mo - 1;
    tv.tm_mday = d;
    tv.tm_hour = h;
    tv.tm_min  = mi;
    tv.tm_sec  = sec;
#ifdef PLATFORM_WINDOWS
    const time_t tt = _mkgmtime(&tv);
#else
    const time_t tt = timegm(&tv);
#endif
    return (tt == static_cast<time_t>(-1)) ? 0 : static_cast<long long>(tt) * 1000;
}

// Non-overlapping occurrence count of a literal fragment.
static int JsonCount(const std::string& j, const char* frag)
{
    int n = 0;
    size_t pos = 0;
    const size_t flen = strlen(frag);
    while ((pos = j.find(frag, pos)) != std::string::npos)
    {
        ++n;
        pos += flen;
    }
    return n;
}

// Counts `"key":true` occurrences, tolerating whitespace between the colon
// and the literal (pretty-printed JSON bodies).
static int JsonCountKeyTrue(const std::string& j, const char* key)
{
    const std::string pat = std::string("\"") + key + "\"";
    int n = 0;
    size_t pos = 0;
    while ((pos = j.find(pat, pos)) != std::string::npos)
    {
        size_t k = pos + pat.size();
        while (k < j.size() && (j[k] == ' ' || j[k] == '\t' ||
                                j[k] == '\r' || j[k] == '\n')) ++k;
        if (k < j.size() && j[k] == ':')
        {
            ++k;
            while (k < j.size() && (j[k] == ' ' || j[k] == '\t' ||
                                    j[k] == '\r' || j[k] == '\n')) ++k;
            if (j.compare(k, 4, "true") == 0) ++n;
        }
        pos += pat.size();
    }
    return n;
}

// Counts `"key": [ ... ]` occurrences whose array is NOT empty. LM Studio
// pretty prints its model list ("loaded_instances": [],), so counting the key
// itself would report every registered model as loaded; the array is filled
// only while the model actually sits in the runtime. When `first` is given it
// receives the position just after the '[' of the first non-empty array, or
// npos when there is none.
static int JsonCountNonEmptyArray(const std::string& j, const char* key,
                                  size_t* first = nullptr)
{
    const std::string pat = std::string("\"") + key + "\"";
    int n = 0;
    size_t pos = 0;
    if (first) *first = std::string::npos;
    while ((pos = j.find(pat, pos)) != std::string::npos)
    {
        size_t k = pos + pat.size();
        while (k < j.size() && (j[k] == ' ' || j[k] == '\t' ||
                                j[k] == '\r' || j[k] == '\n')) ++k;
        if (k < j.size() && j[k] == ':')
        {
            ++k;
            while (k < j.size() && (j[k] == ' ' || j[k] == '\t' ||
                                    j[k] == '\r' || j[k] == '\n')) ++k;
            if (k < j.size() && j[k] == '[')
            {
                ++k;
                size_t open = k;
                while (k < j.size() && (j[k] == ' ' || j[k] == '\t' ||
                                        j[k] == '\r' || j[k] == '\n')) ++k;
                if (k < j.size() && j[k] != ']')
                {
                    ++n;
                    if (first && *first == std::string::npos) *first = open;
                }
            }
        }
        pos += pat.size();
    }
    return n;
}

// Keeps only the file name of a model path ("/m/models/x.gguf" or
// "C:\\m\\x.gguf" -> "x.gguf"); anything already short stays untouched.
static std::string BaseName(const std::string& path)
{
    const size_t sep = path.find_last_of("/\\");
    return (sep == std::string::npos) ? path : path.substr(sep + 1);
}

// ============================================================================
// LlmMonitor
// ============================================================================

LlmMonitor::LlmMonitor(std::vector<int> ports, std::string apiKey,
                       bool autoDiscover, int selfPort)
    : m_ports(std::move(ports)), m_apiKey(std::move(apiKey)),
      m_auto(autoDiscover), m_selfPort(selfPort)
{
    // Split llm_api_key into "PORT:KEY" entries and at most one bare
    // global key, so several auth-protected vendors can be covered by
    // one config line: "sk-global, 1234:sk-lm, 8888:sk-uns".
    const std::string raw = m_apiKey;
    m_apiKey.clear();
    size_t pos = 0;
    while (pos <= raw.size())
    {
        const size_t comma = raw.find(',', pos);
        std::string tok = raw.substr(pos, comma == std::string::npos
                                             ? std::string::npos : comma - pos);
        const size_t a = tok.find_first_not_of(" \t");
        const size_t b = tok.find_last_not_of(" \t");
        tok = (a == std::string::npos) ? std::string() : tok.substr(a, b - a + 1);
        const size_t colon = tok.find(':');
        bool ported = false;
        if (colon != std::string::npos && colon > 0 && colon + 1 < tok.size())
        {
            ported = true;
            for (size_t i = 0; i < colon; ++i)
                if (tok[i] < '0' || tok[i] > '9') { ported = false; break; }
            if (ported)
            {
                const int p = atoi(tok.substr(0, colon).c_str());
                if (p >= 1 && p <= 65535)
                    m_manualKeys[p] = tok.substr(colon + 1);
                else
                    ported = false;
            }
        }
        if (!ported && !tok.empty() && m_apiKey.empty())
            m_apiKey = tok;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }

#ifdef PLATFORM_WINDOWS
    WSADATA wsa{};
    // The WinHTTP-free socket client below needs Winsock initialized; the
    // call is reference counted, and the matching WSACleanup runs in the
    // destructor (m_wsaStarted records whether this instance owns one).
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) m_wsaStarted = true;
#endif
}

LlmMonitor::~LlmMonitor()
{
#ifdef PLATFORM_WINDOWS
    if (m_wsaStarted) WSACleanup();
#endif
}

std::vector<LlmServerMetrics> LlmMonitor::GetMetrics()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_metrics;
}

void LlmMonitor::Collect()
{
    const long long nowMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

    // Auto-discovery (llm_auto): fold every loopback LISTEN port into the
    // probe list (servers like Strata move their API port between runs and
    // record it nowhere), and refresh the per-port vendor key map.
    if (m_auto)
    {
        if (m_autoPortsMs == 0 || nowMs - m_autoPortsMs >= kAutoPortsMs)
        {
            m_autoPortsMs = nowMs;
            const std::vector<int> found = ListLoopbackListenPorts();
            for (const int p : found)
            {
                if (p == m_selfPort) continue;
                if (m_ports.size() >= kMaxProbePorts) break;
                if (std::find(m_ports.begin(), m_ports.end(), p) == m_ports.end())
                {
                    m_ports.push_back(p);
                    // Resolve the listener owner right away: RefreshAutoKeys
                    // runs below in this same tick and maps the vendor key by
                    // the owner's install path, so without this the FIRST probe
                    // of a freshly discovered port goes out without a key, hits
                    // 401, and the port only unlocks a key-map cadence later.
                    PortState& ns = m_state[p];
                    if (ns.pidMs == 0)
                    {
                        ns.pidMs   = nowMs;
                        ns.pid     = FindListenOwner(p);
                        ns.pidName = GpuProcMonitor::ProcessName(ns.pid);
                    }
                }
            }
        }
        RefreshAutoKeys(nowMs);
    }

    // Set when the sweep hit a 401 on a port that has no key at all. The
    // vendor key map can only be built from an owner pid, and that pid is
    // resolved for the first time by this very sweep, so the map has to be
    // rebuilt immediately and the port retried once - otherwise a server on a
    // dynamic port (Strata picks one per run) stays invisible for about a
    // minute: 30 s until the key map refreshes by cadence, then the next sweep.
    bool needKeyMap = false;

    for (const int port : m_ports)
    {
        // Shutdown aborts the sweep: a full sweep costs about a second per
        // silent listener, and making Stop() wait for the remainder is what
        // froze window teardown on machines with a crowded loopback table.
        if (m_stopFlag.load(std::memory_order_relaxed))
            break;
        PortState& st = m_state[port];
        // Auth-walled ports (401) retry faster than dead ones for the first
        // cycles: the vendor key map usually unlocks them within a couple of
        // cycles, and the probe chain there is cheap (the server answers
        // instantly). A wall that stayed locked after those cycles is not worth
        // five requests every 5 s - see kAuthFastTries.
        const long long ttl = st.hadServer   ? kTtlLiveMs
                            : st.sawAuthWall ? ((st.authTries < kAuthFastTries)
                                                    ? 5000 : kTtlDeadMs)
                                             : kTtlDeadMs;
        if (st.lastProbeMs == 0 || nowMs - st.lastProbeMs >= ttl)
        {
            st.lastProbeMs = nowMs;
            const bool wasLive = st.hadServer;
            ProbePort(port, st);
            // A server found in this sweep becomes visible at once: a full sweep
            // costs about a second per silent listener, and a row discovered on
            // the first port of the list must not wait for the rest of it. The
            // row travels without GPU attribution until the sweep end, which the
            // readers show as N/A.
            if (!wasLive && st.hadServer) PublishNow();
            if (st.sawAuthWall && !st.hadServer && st.authTries < kAuthFastTries &&
                m_apiKey.empty() &&
                ApiKeyForPort(port).empty() &&
                m_manualKeys.find(port) == m_manualKeys.end())
                needKeyMap = true;
            if (!st.hadServer && !st.sawAuthWall)
            {
                // Port went dead: drop the owner, a future server on the
                // same port is a different process until proven otherwise.
                st.pid = 0;
                st.pidName.clear();
                st.tree.clear();
                st.engines.clear();
                st.cachedCtx = 0;
                st.ctxMs = 0;
                st.pidMs = 0;
                st.authLogged = false;
                st.authTries  = 0;
                st.rateMs = 0;
                // The counter baseline belongs to this server instance: a
                // different server on the same port restarts the counters, and
                // a delta across that gap would be published as a rate.
                st.prom = PromCounters{};
            }
        }
        // Owner refresh cadence: the Windows tcp table is one cheap call, so
        // re-check it whenever the port is probed; the Linux /proc scan only
        // every 60 s. Auth-walled ports (401) are resolved too: the vendor
        // key map needs the owner's install path to unlock them.
        if ((st.hadServer || st.sawAuthWall) &&
            (st.pidMs == 0 || nowMs - st.pidMs >= kPidTtlMs))
        {
            st.pidMs = nowMs;
            const int owner = FindListenOwner(port);
            if (owner != st.pid)
            {
                st.pid = owner;
                st.pidName = GpuProcMonitor::ProcessName(owner);
            }
            // Rebuild the process tree on the same cadence: inference
            // children come and go when models load or unload.
            st.tree.clear();
            st.engines.clear();
            if (st.pid > 0) st.tree = ProcessTree(st.pid);
            // A server that names its engine process (Strata /api/monitor
            // engine.pid) is attributed directly - exact, no guessing.
            if (st.info.enginePid > 0 &&
                std::find(st.tree.begin(), st.tree.end(), st.info.enginePid) == st.tree.end())
                st.tree.push_back(st.info.enginePid);
            // Strata's CUDA engines can run under an unrelated launcher,
            // not under the node.exe that owns the API port: when the host
            // does not name the pid, match the engines by image path so the
            // GPU attribution still lands here.
            if (st.pid > 0 && st.info.kind == "strata" && st.info.enginePid <= 0)
            {
                st.engines = FindEngineProcesses("strata", "components/engine");
                for (const int p : st.engines)
                    if (std::find(st.tree.begin(), st.tree.end(), p) == st.tree.end())
                        st.tree.push_back(p);
            }
            // Refresh the launch-record context cache for Strata on the
            // same cadence: a few KB file read, and the engine pid set it
            // needs was just rebuilt above.
            if (st.info.kind == "strata" &&
                (st.ctxMs == 0 || nowMs - st.ctxMs >= kPidTtlMs))
            {
                st.ctxMs = nowMs;
                std::vector<int> epg;
                if (st.info.enginePid > 0) epg.push_back(st.info.enginePid);
                for (const int p : st.engines) epg.push_back(p);
                st.cachedCtx = ReadStrataMaxContext(epg);
            }
        }
    }

    // Unlock pass: the sweep just learned the owner pid of an auth-walled port,
    // so the vendor key map is rebuilt here (forcing past its cadence) and that
    // port is probed once more inside the same tick. Measured effect: the Strata
    // row used to appear ~49 s after start (19 s for the first sweep plus the
    // 30 s key-map cadence); now it lands in the first one.
    if (m_auto && needKeyMap)
    {
        RefreshAutoKeys(nowMs, true);
        for (const int port : m_ports)
        {
            if (m_stopFlag.load(std::memory_order_relaxed))
                break;
            PortState& st = m_state[port];
            if (st.hadServer || !st.sawAuthWall) continue;
            if (ApiKeyForPort(port).empty()) continue;   // still no key to try
            st.lastProbeMs = nowMs;
            ProbePort(port, st);
        }
    }

    // Rate-only pass (see kRateTtlMs): a server that is already classified gets
    // its throughput endpoint read on the metrics tick, independently of the
    // 3 s classification chain above.
    for (const int port : m_ports)
    {
        if (m_stopFlag.load(std::memory_order_relaxed))
            break;
        PortState& st = m_state[port];
        if (!st.hadServer || !st.info.alive) continue;
        if (st.rateMs != 0 && nowMs - st.rateMs < kRateTtlMs) continue;
        st.rateMs = nowMs;
        RefreshRates(port, st);
    }

    // Sliding average of the generating samples of every live server (see
    // kAvgWindowSamples). Computed here, once per tick, because this is the
    // point where each port holds its current throughput - refreshed either by
    // the classification chain or by the rate pass above. The viewers only
    // format these numbers, so the GUI line, the TTY line and the dashboard
    // card cannot drift apart.
    for (const int port : m_ports)
    {
        PortState& st = m_state[port];
        if (!st.hadServer || !st.info.alive) continue;
        if (st.info.genTokPerSec > 0.0)
            st.avgWin.push_back(st.info.genTokPerSec);
        // Only the five most recent minutes of generation are kept; nothing is
        // dropped while the server is idle, which is what preserves its last
        // working average across a pause.
        while (st.avgWin.size() > kAvgWindowSamples)
            st.avgWin.pop_front();
        // A vendor that publishes its own session average wins over the
        // per-second window: the viewer then prints exactly the number the
        // vendor's own screen prints. The window keeps filling either way, so
        // the fallback is warm the moment the vendor stops publishing (older
        // builds, engine outside the host supervisor).
        if (st.hostAvgTps > 0.0)
        {
            st.info.avgTokPerSec = st.hostAvgTps;
            st.info.avgSamples   = st.hostAvgReqs;
        }
        else if (st.avgWin.size() >= 2)
        {
            double sum = 0.0;
            for (const double s : st.avgWin)
                sum += s;
            st.info.avgTokPerSec = sum / static_cast<double>(st.avgWin.size());
            st.info.avgSamples   = static_cast<long long>(st.avgWin.size());
        }
        else
        {
            st.info.avgTokPerSec = -1.0;
            st.info.avgSamples   = 0;
        }
    }

    std::vector<LlmServerMetrics> res;
    for (const auto& kv : m_state)
        if (kv.second.hadServer && kv.second.info.alive)
            res.push_back(kv.second.info);
    // Port order keeps the GUI/TTY/dashboard rows stable between frames;
    // unordered_map iteration would shuffle them.
    std::sort(res.begin(), res.end(),
              [](const LlmServerMetrics& a, const LlmServerMetrics& b)
              { return a.port < b.port; });

    // One row per server (see CollapseDupes), then the process/GPU numbers
    // (see AttachAttribution).
    CollapseDupes(res);
    AttachAttribution(res);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_metrics = std::move(res);
}

// Keeps one row per server: Strata answers the same API on two listeners (a
// UI-proxy port and the raw API port), so the identical host can be classified
// twice. Two rows would double every summed chart and spam the TTY, so rows
// sharing kind AND the same listener owner pid collapse (the model name is the
// fallback while pids are not resolved yet).
void LlmMonitor::CollapseDupes(std::vector<LlmServerMetrics>& res)
{
    std::vector<LlmServerMetrics> uniq;
    for (const LlmServerMetrics& row : res)
    {
        const int owner = m_state[row.port].pid;
        bool dup = false;
        for (const LlmServerMetrics& u : uniq)
        {
            if (u.kind != row.kind) continue;
            const int uOwner = m_state[u.port].pid;
            if (uOwner > 0 && uOwner == owner) { dup = true; break; }
            if (uOwner == 0 && owner == 0 && !u.model.empty() &&
                u.model == row.model)
                { dup = true; break; }
        }
        if (!dup) uniq.push_back(row);
    }
    res.swap(uniq);
}

// Attaches the owner process and its GPU attribution to each server row.
// Attribution covers the server's whole process tree: the port owner answers
// HTTP (often just node.exe or a supervisor), while the GPU work happens in an
// inference child. Per-process utilizations are merged per GPU adapter (sum
// over the tree) and the row is described by its busiest adapter - 0..100,
// like the per-GPU Load charts; the per-adapter map travels with the row for
// cross-server charts. The charged VRAM is summed over adapters (memory is
// per-chunk real).
void LlmMonitor::AttachAttribution(std::vector<LlmServerMetrics>& res)
{
    std::vector<int> pids;
    for (size_t i = 0; i < res.size(); ++i)
    {
        const PortState& st = m_state[res[i].port];
        res[i].pid       = st.pid;
        res[i].procName  = st.pidName;
        for (const int p : st.tree) pids.push_back(p);
    }
    std::sort(pids.begin(), pids.end());
    pids.erase(std::unique(pids.begin(), pids.end()), pids.end());
    if (!pids.empty())
    {
        const std::map<int, GpuProcInfo> gpu = m_gpuProcs.Sample(pids);
        for (auto& row : res)
        {
            const PortState& st = m_state[row.port];
            long long vramSum = -1;
            // GPU: sum the tree's processes PER ADAPTER (they share an
            // adapter's time), then describe the row by its BUSIEST
            // adapter, keeping the 0..100 scale. A source without the
            // per-adapter map (Linux) falls back to the flat sum.
            std::map<std::string, double> perAd;
            double flat = -1.0;
            for (const int p : st.tree)
            {
                const auto it = gpu.find(p);
                if (it == gpu.end()) continue;
                if (!it->second.byAdapter.empty())
                {
                    // A process can occupy several adapters at once (model
                    // split across GPUs): it loads each of them separately.
                    for (const auto& a : it->second.byAdapter)
                        perAd[a.first] += a.second;
                }
                else if (it->second.gpuPct >= 0.0)
                {
                    if (flat < 0.0) flat = 0.0;
                    flat += it->second.gpuPct;
                }
                if (it->second.vramBytes >= 0)
                {
                    if (vramSum < 0) vramSum = 0;
                    vramSum += static_cast<long long>(it->second.vramBytes);
                }
            }
            if (!perAd.empty())
            {
                row.gpuByAdapter = std::move(perAd);
                double best = -1.0;
                for (const auto& a : row.gpuByAdapter)
                    if (a.second > best) best = a.second;
                row.gpuPct = best;
            }
            else if (flat >= 0.0)
                row.gpuPct = flat;
            if (vramSum >= 0)  row.vramBytes = static_cast<int64_t>(vramSum);
            // A proxy-fronted server (Strata's node.exe) never touches the
            // GPU itself: display the engine process instead, that is the
            // process the numbers belong to. Prefer the pid the server
            // names; otherwise pick the vendor engine with the largest
            // VRAM charge.
            int show = 0;
            if (row.gpuPct >= 0.0)
            {
                if (st.info.enginePid > 0)
                {
                    show = st.info.enginePid;
                }
                else if (!st.engines.empty())
                {
                    show = st.engines[0];
                    long long bestV = -1;
                    for (const int p : st.engines)
                    {
                        const auto it = gpu.find(p);
                        const long long v =
                            (it != gpu.end() && it->second.vramBytes >= 0)
                                ? static_cast<long long>(it->second.vramBytes) : -1;
                        if (v > bestV) { bestV = v; show = p; }
                    }
                }
            }
            if (show > 0)
            {
                row.pid      = show;
                row.procName = GpuProcMonitor::ProcessName(show);
            }
        }
    }
}

// Publishes a frame of rows to the readers (GUI, TTY, dashboard) mid-sweep.
// A full sweep costs about a second per silent listener (the connect and I/O
// timeouts), so on a crowded dev machine the whole sweep runs tens of seconds:
// without this, a server found at the very beginning of the list would stay
// invisible until the last port had been tried.
void LlmMonitor::Publish(std::vector<LlmServerMetrics>&& rows)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_metrics = std::move(rows);
}

void LlmMonitor::PublishNow()
{
    std::vector<LlmServerMetrics> rows;
    for (const auto& kv : m_state)
        if (kv.second.hadServer && kv.second.info.alive)
            rows.push_back(kv.second.info);
    std::sort(rows.begin(), rows.end(),
              [](const LlmServerMetrics& a, const LlmServerMetrics& b)
              { return a.port < b.port; });
    // The same collapsing rule as the end-of-sweep frame: two listeners of one
    // host must not appear side by side even for a moment, because the summed
    // charts and the TTY would count that server twice.
    CollapseDupes(rows);
    Publish(std::move(rows));
}

// ============================================================================
// Listen-socket owner (which process owns the server port)
// ============================================================================

#ifdef PLATFORM_WINDOWS
int LlmMonitor::FindListenOwner(int port)
{
    DWORD size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                            TCP_TABLE_OWNER_PID_ALL, 0) != ERROR_INSUFFICIENT_BUFFER
        || size == 0)
        return 0;
    std::vector<char> buf(size);
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET,
                            TCP_TABLE_OWNER_PID_ALL, 0) != NO_ERROR)
        return 0;
    auto* tbl = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buf.data());
    // Ports in this table are network-byte-order values in the low 16 bits;
    // 127.0.0.1 appears as 0x0100007F, and 0.0.0.0 (0) also serves localhost.
    const DWORD wantPort = static_cast<DWORD>(htons(static_cast<unsigned short>(port)));
    for (DWORD i = 0; i < tbl->dwNumEntries; ++i)
    {
        const MIB_TCPROW_OWNER_PID& row = tbl->table[i];
        if (row.dwState != MIB_TCP_STATE_LISTEN) continue;
        if (row.dwLocalPort != wantPort) continue;
        if (row.dwLocalAddr != 0x0100007Fu && row.dwLocalAddr != 0) continue;
        return static_cast<int>(row.dwOwningPid);
    }
    return 0;
}
#else
int LlmMonitor::FindListenOwner(int port)
{
    // Stage 1: find the socket inode of a LISTEN entry on this port in
    // /proc/net/tcp{,6}. Line fields: sl local rem st tx:rx tr when retrnsmt
    // uid timeout inode...; state 0A = LISTEN.
    char want[8];
    snprintf(want, sizeof(want), "%04X", static_cast<unsigned>(port));
    unsigned long inode = 0;
    const char* tables[2] = { "/proc/net/tcp", "/proc/net/tcp6" };
    for (const char* table : tables)
    {
        FILE* f = fopen(table, "r");
        if (!f) continue;
        char line[1024];
        if (fgets(line, sizeof(line), f) == nullptr) { fclose(f); continue; } // header
        while (fgets(line, sizeof(line), f))
        {
            char sl[16], local[68], rem[68], stTok[8];
            unsigned long ln = 0;
            if (sscanf(line, " %s %s %s %s %*s %*s %*s %*s %*s %lu",
                       sl, local, rem, stTok, &ln) != 5)
                continue;
            if (strcmp(stTok, "0A") != 0) continue; // not LISTEN
            const char* colon = strchr(local, ':');
            if (!colon || strcmp(colon + 1, want) != 0) continue;
            inode = ln;
            break;
        }
        fclose(f);
        if (inode != 0) break;
    }
    if (inode == 0) return 0;

    // Stage 2: which /proc/<pid>/fd entry points at that socket inode.
    char tag[40];
    snprintf(tag, sizeof(tag), "socket:[%lu]", inode);
    DIR* dir = opendir("/proc");
    if (!dir) return 0;
    int found = 0;
    struct dirent* ent = nullptr;
    // Two directory names (up to 255 chars each) plus the "/proc//fd/"
    // scaffolding have to fit: otherwise snprintf truncates the path silently
    // and the entry is skipped. GCC flags exactly that at -Wformat-truncation.
    char path[600];
    char link[80];
    while ((ent = readdir(dir)) != nullptr)
    {
        bool numeric = ent->d_name[0] != '\0';
        for (const char* c = ent->d_name; *c && numeric; ++c)
            if (!isdigit(static_cast<unsigned char>(*c))) numeric = false;
        if (!numeric) continue;
        snprintf(path, sizeof(path), "/proc/%s/fd", ent->d_name);
        DIR* fd = opendir(path);
        if (!fd) continue;
        struct dirent* fe = nullptr;
        while ((fe = readdir(fd)) != nullptr)
        {
            snprintf(path, sizeof(path), "/proc/%s/fd/%s", ent->d_name, fe->d_name);
            const ssize_t n = readlink(path, link, sizeof(link) - 1);
            if (n > 0)
            {
                link[n] = '\0';
                if (strcmp(link, tag) == 0) { found = atoi(ent->d_name); break; }
            }
        }
        closedir(fd);
        if (found) break;
    }
    closedir(dir);
    return found;
}
#endif

// ============================================================================
// Process tree of a server port owner (HTTP front + inference children)
// ============================================================================

// (pid, ppid) for every process on the machine.
#ifdef PLATFORM_WINDOWS
static std::vector<std::pair<int, int>> SnapshotProcesses()
{
    std::vector<std::pair<int, int>> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do
            out.emplace_back(static_cast<int>(pe.th32ProcessID),
                             static_cast<int>(pe.th32ParentProcessID));
        while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}
#else
static std::vector<std::pair<int, int>> SnapshotProcesses()
{
    std::vector<std::pair<int, int>> out;
    DIR* dir = opendir("/proc");
    if (!dir) return out;
    struct dirent* ent = nullptr;
    char path[80];
    while ((ent = readdir(dir)) != nullptr)
    {
        const int pid = atoi(ent->d_name);
        if (pid <= 0) continue;
        snprintf(path, sizeof(path), "/proc/%d/stat", pid);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        char line[1024];
        int ppid = 0;
        if (fgets(line, sizeof(line), f))
        {
            // Format: "pid (comm) state ppid ...". comm may contain spaces
            // and parentheses, so anchor the parse on the LAST ')'.
            char* cp = strrchr(line, ')');
            if (cp) sscanf(cp + 2, "%*c %d", &ppid);
        }
        fclose(f);
        if (ppid > 0) out.emplace_back(pid, ppid);
    }
    closedir(dir);
    return out;
}
#endif

std::vector<int> LlmMonitor::ProcessTree(int root)
{
    std::vector<int> tree;
    if (root <= 0) return tree;
    tree.push_back(root);
    const auto procs = SnapshotProcesses();
    // Breadth-first; the size cap bounds both the depth (servers nest one
    // or two levels) and the cost for pathological fork bombs.
    size_t head = 0;
    while (head < tree.size() && tree.size() < 32)
    {
        const int parent = tree[head++];
        for (const auto& pr : procs)
        {
            if (pr.second != parent) continue;
            if (std::find(tree.begin(), tree.end(), pr.first) == tree.end())
                tree.push_back(pr.first);
        }
    }
    return tree;
}

// ASCII case-insensitive substring test.
static bool CiContains(const std::string& hay, const char* needle)
{
    const size_t nlen = strlen(needle);
    if (nlen == 0) return false;
    for (size_t i = 0; i + nlen <= hay.size(); ++i)
    {
        size_t j = 0;
        while (j < nlen &&
               tolower(static_cast<unsigned char>(hay[i + j])) ==
               tolower(static_cast<unsigned char>(needle[j])))
            ++j;
        if (j == nlen) return true;
    }
    return false;
}

std::vector<int> LlmMonitor::FindEngineProcesses(const char* nameNeedle,
                                                 const char* pathNeedle)
{
    std::vector<int> out;

    // Cheap first pass on the short executable name, full image path only
    // for candidates (OpenProcess on every pid would be wasteful).
#ifdef PLATFORM_WINDOWS
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do
        {
            char nameA[260];
            WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1, nameA,
                                sizeof(nameA), nullptr, nullptr);
            if (nameA[0] == '\0' || !CiContains(nameA, nameNeedle)) continue;
            std::string full = GpuProcMonitor::ProcessName(
                static_cast<int>(pe.th32ProcessID));
            for (char& c : full) if (c == '\\') c = '/'; // one slash style
            if (CiContains(full, pathNeedle))
                out.push_back(static_cast<int>(pe.th32ProcessID));
        }
        while (Process32NextW(snap, &pe) && out.size() < 8);
    }
    CloseHandle(snap);
#else
    DIR* dir = opendir("/proc");
    if (!dir) return out;
    struct dirent* ent = nullptr;
    char path[80];
    while ((ent = readdir(dir)) != nullptr && out.size() < 8)
    {
        const int pid = atoi(ent->d_name);
        if (pid <= 0) continue;
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        char comm[128];
        const bool got = (fgets(comm, sizeof(comm), f) != nullptr);
        fclose(f);
        if (!got) continue;
        size_t len = strlen(comm);
        while (len > 0 && (comm[len - 1] == '\n' || comm[len - 1] == '\r'))
            comm[--len] = '\0';
        if (!CiContains(comm, nameNeedle)) continue;
        snprintf(path, sizeof(path), "/proc/%d/exe", pid);
        char exe[512];
        const ssize_t n = readlink(path, exe, sizeof(exe) - 1);
        if (n <= 0) continue;
        exe[n] = '\0';
        std::string full = exe;
        for (char& c : full) if (c == '\\') c = '/';
        if (CiContains(full, pathNeedle)) out.push_back(pid);
    }
    closedir(dir);
#endif
    return out;
}

// Reads a whole small text file into `out`, hard-capped at `cap` bytes.
static bool ReadFileBounded(const std::string& path, std::string& out, size_t cap)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        out.append(buf, n);
        if (out.size() >= cap) break;
    }
    fclose(f);
    return !out.empty();
}

// In a JSON document containing an args-style string array, returns the
// integer held in the string token right after the flag token (e.g.
// "--max-context", "524288"). 0 when absent or not a plain integer.
static long long FindArgValue(const std::string& json, const char* flag)
{
    const std::string pat = std::string("\"") + flag + "\"";
    const size_t p = json.find(pat);
    if (p == std::string::npos) return 0;
    const size_t open = json.find('"', p + pat.size());
    if (open == std::string::npos) return 0;
    const size_t close = json.find('"', open + 1);
    if (close == std::string::npos) return 0;
    const std::string v = json.substr(open + 1, close - open - 1);
    char* end = nullptr;
    const long long n = strtoll(v.c_str(), &end, 10);
    if (end == v.c_str() || (end && *end != '\0')) return 0;
    return n;
}

// Home directory of the current user with forward slashes (the root the
// vendors keep their config under), empty when the env does not say.
static std::string HomeDir()
{
#ifdef PLATFORM_WINDOWS
    const char* h = getenv("USERPROFILE");
#else
    const char* h = getenv("HOME");
#endif
    std::string out = h ? h : "";
    for (char& c : out) if (c == '\\') c = '/';
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out;
}

int LlmMonitor::ReadStrataMaxContext(const std::vector<int>& enginePids)
{
    for (const int pid : enginePids)
    {
        if (pid <= 0) continue;
        const std::string exe = GpuProcMonitor::ProcessName(pid);
        if (exe.empty()) continue;

        // Install root = everything before the "components" directory of
        // the engine image path; Strata's process registry sits beside it.
        std::string norm = exe;
        for (char& c : norm) if (c == '\\') c = '/';
        const size_t cut = norm.find("/components/");
        if (cut == std::string::npos) continue;

        std::string file = norm.substr(0, cut);
        file += "/procs/";
        file += std::to_string(pid);
        file += ".json";

        std::string body;
        if (!ReadFileBounded(file, body, 128 * 1024)) continue;

        // Sanity bounds for a context size (1K..4M tokens): reject junk.
        const long long v = FindArgValue(body, "--max-context");
        if (PlausibleCtx(v))
            return static_cast<int>(v);
    }
    return 0;
}

std::vector<int> LlmMonitor::ListLoopbackListenPorts()
{
    std::vector<int> out;
#ifdef PLATFORM_WINDOWS
    // IPv4 table only: loopback dev servers bind IPv4 or dual-stack, and
    // the same table FindListenOwner uses (one snapshot, microseconds).
    DWORD size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                            TCP_TABLE_OWNER_PID_ALL, 0) != ERROR_INSUFFICIENT_BUFFER
        || size == 0)
        return out;
    std::vector<char> buf(size);
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET,
                            TCP_TABLE_OWNER_PID_ALL, 0) != NO_ERROR)
        return out;
    const auto* tbl = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buf.data());
    for (DWORD i = 0; i < tbl->dwNumEntries; ++i)
    {
        const MIB_TCPROW_OWNER_PID& row = tbl->table[i];
        if (row.dwState != MIB_TCP_STATE_LISTEN) continue;
        if (row.dwLocalAddr != 0 && row.dwLocalAddr != 0x0100007Fu) continue;
        const int port =
            static_cast<int>(htons(static_cast<unsigned short>(row.dwLocalPort)));
        if (port < 1024) continue; // skip system services (RPC, SMB, ...)
        if (std::find(out.begin(), out.end(), port) == out.end())
            out.push_back(port);
    }
#else
    const char* tables[2] = { "/proc/net/tcp", "/proc/net/tcp6" };
    for (const char* table : tables)
    {
        FILE* f = fopen(table, "r");
        if (!f) continue;
        char line[1024];
        if (fgets(line, sizeof(line), f) == nullptr) { fclose(f); continue; } // header
        while (fgets(line, sizeof(line), f))
        {
            char local[80], stTok[8];
            unsigned int portH = 0;
            if (sscanf(line, " %*d: %79[0-9A-Fa-f]:%X %*s %7s",
                       local, &portH, stTok) != 3)
                continue;
            if (strcmp(stTok, "0A") != 0) continue; // 0A = LISTEN
            const size_t alen = strlen(local);
            bool loopback = false;
            if (alen == 8) // IPv4, little-endian hex words
                loopback = (strcmp(local, "00000000") == 0) ||
                           (local[6] == '7' && local[7] == 'F');
            else if (alen == 32) // IPv6: "::", "::1", "::ffff:127.x.x.x"
            {
                static const char zeros[33] = "00000000000000000000000000000000";
                loopback = (strcmp(local, zeros) == 0) ||
                           (strcmp(local + 24, "01000000") == 0) ||
                           (strcmp(local + 24, "0100007F") == 0);
            }
            const int port = static_cast<int>(portH);
            if (!loopback || port < 1024) continue;
            if (std::find(out.begin(), out.end(), port) == out.end())
                out.push_back(port);
        }
        fclose(f);
    }
#endif
    return out;
}

// Pairs the keys stored by an OpenAI-compatible client with the loopback ports
// they address. A server normally keeps its serving key in a file of its own,
// but that file can be missing or truncated - measured on this machine: Strata
// left a 0 byte ~/.strata/data/state.json after a run, so its key existed only
// in the config of the client that talks to it, and the server stayed invisible
// for that reason. The client config names both the URL and the key, so it can
// fill that gap. It is scanned tolerantly instead of parsed: the file may be
// JSONC, and the order of members inside one provider entry is not defined, so
// every "baseURL" is paired with the nearest "apiKey" that follows it.
static void AppendClientConfigKeys(const std::vector<int>& ports,
                                   std::vector<std::pair<int, std::string>>& out)
{
    const std::string home = HomeDir();
    if (home.empty()) return;

    static const char* const kClientConfigs[] = {
        "/.config/opencode/opencode.json",
        "/.config/opencode/opencode.jsonc",
    };
    static const char* const kLoopbackHosts[] = { "127.0.0.1:", "localhost:" };

    for (const char* const rel : kClientConfigs)
    {
        std::string body;
        if (!ReadFileBounded(home + rel, body, 256 * 1024)) continue;

        size_t at = 0;
        while ((at = body.find("\"baseURL\"", at)) != std::string::npos)
        {
            const size_t keyLen = 9; // strlen("\"baseURL\"")
            std::string url;
            if (!JsonFindString(body, "baseURL", url, at))
            {
                at += keyLen;
                continue;
            }
            at += keyLen;

            // Only a loopback URL can name a port this monitor probes.
            int port = 0;
            for (const char* const host : kLoopbackHosts)
            {
                const size_t p = url.find(host);
                if (p == std::string::npos) continue;
                const char* cp = url.c_str() + p + strlen(host);
                char* end = nullptr;
                const long v = strtol(cp, &end, 10);
                if (end != cp && v > 0 && v <= 65535) port = static_cast<int>(v);
                break;
            }
            if (port < 1024) continue;
            if (std::find(ports.begin(), ports.end(), port) == ports.end())
                continue;

            bool covered = false;
            for (const auto& kv : out)
                if (kv.first == port) { covered = true; break; }
            if (covered) continue;

            // The nearest key after this URL. A "{env:NAME}" placeholder is not
            // a key, and anything with whitespace or control characters is junk.
            std::string key;
            if (!JsonFindString(body, "apiKey", key, at)) continue;
            if (key.size() < 8 || key.size() > 256 || key[0] == '{') continue;
            bool clean = true;
            for (char c : key)
            {
                if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f)
                {
                    clean = false;
                    break;
                }
            }
            if (clean) out.emplace_back(port, key);
        }
    }
}

void LlmMonitor::RefreshAutoKeys(long long nowMs, bool force)
{
    // `force` skips the cadence: used right after a sweep found an auth-walled
    // port with no key for it, because the port's owner pid (and with it the
    // vendor key mapping) only becomes known after that first probe. Waiting
    // for the 30 s cadence to settle makes a server on a dynamic port show up
    // almost a minute after the program starts.
    if (!force && m_autoKeysMs != 0 && nowMs - m_autoKeysMs < kAutoKeysMs) return;
    m_autoKeysMs = nowMs;
    m_autoKeys.clear();

    const char* home =
#ifdef PLATFORM_WINDOWS
        getenv("USERPROFILE");
#else
        getenv("HOME");
#endif
    if (!home || !*home) return;
    std::string base = home;
    for (char& c : base) if (c == '\\') c = '/';
    if (!base.empty() && base.back() != '/') base += '/';

    // Strata: the public serving key (the app shows it to the user in its
    // settings; loadgraph.cfg no longer needs a copy). Only this one value
    // is read from the file; the per-instance private keys sitting beside
    // it are never touched.
    std::string body;
    std::string strataKey;
    if (ReadFileBounded(base + ".strata/data/state.json", body, 256 * 1024))
    {
        std::string k;
        if (JsonFindString(body, "apiKey", k) && k.size() >= 8 && k.size() <= 256)
        {
            bool ok = true;
            for (char c : k)
                if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f) { ok = false; break; }
            if (ok) strataKey = k;
        }
    }
    if (!strataKey.empty())
    {
        // Map the key onto every probed port whose listener runs from the
        // vendor's install tree (.../Programs/Strata/node/node.exe etc.).
        for (const auto& kv : m_state)
        {
            if (kv.second.pid <= 0) continue;
            std::string path = kv.second.pidName;
            for (char& c : path) if (c == '\\') c = '/';
            if (CiContains(path, "/strata/"))
                m_autoKeys.emplace_back(kv.first, strataKey);
        }
    }

    // Whatever the vendors did not publish themselves: the keys of a local
    // client config, matched to the probed ports by their URL. A port already
    // covered above keeps the vendor's own key.
    AppendClientConfigKeys(m_ports, m_autoKeys);
}

std::string LlmMonitor::ApiKeyForPort(int port) const
{
    for (const auto& kv : m_autoKeys)
        if (kv.first == port) return kv.second;
    return std::string();
}

bool LlmMonitor::HasKeyForPort(int port) const
{
    // Every source HttpGet is allowed to authenticate with: the vendor key map,
    // the single key from llm_api_key without a port prefix, and the manual
    // "PORT:KEY" entries.
    return !ApiKeyForPort(port).empty() ||
           !m_apiKey.empty()           ||
           m_manualKeys.find(port) != m_manualKeys.end();
}

int LlmMonitor::HttpGet(int port, const char* path, std::string& body,
                        int* httpStatus)
{
    body.clear();
    if (httpStatus) *httpStatus = 0;

#ifdef PLATFORM_WINDOWS
    using SockT = SOCKET;
    const SockT bad = INVALID_SOCKET;
    SockT s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == bad) return -1;
#else
    using SockT = int;
    const SockT bad = -1;
    SockT s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return -1;
#endif

    // Non-blocking connect bounded by select(); loopback refusals return
    // immediately, only a hung listener costs the full timeout.
#ifdef PLATFORM_WINDOWS
    u_long nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);
#else
    const int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<unsigned short>(port));
    // inet_pton exists on Windows since Vista; static loopback, no DNS.
    if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1)
    {
#ifdef PLATFORM_WINDOWS
        closesocket(s);
#else
        close(s);
#endif
        return -1;
    }

    bool connected = false;
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
        connected = true;
    else
    {
#ifdef PLATFORM_WINDOWS
        if (WSAGetLastError() == WSAEWOULDBLOCK)
#else
        if (errno == EINPROGRESS || errno == EWOULDBLOCK || errno == EINTR)
#endif
        {
            // A refused loopback connect is reported differently per OS:
            // Windows puts the socket in readfds+exceptfds (never writefds),
            // POSIX reports it as writable with SO_ERROR set. Watching all
            // three sets makes the failure return immediately instead of
            // burning the full connect timeout on every dead port.
            fd_set wfds, rfds, efds;
            FD_ZERO(&wfds); FD_SET(s, &wfds);
            FD_ZERO(&rfds); FD_SET(s, &rfds);
            FD_ZERO(&efds); FD_SET(s, &efds);
            timeval tv{};
            tv.tv_sec  = kConnectMs / 1000;
            tv.tv_usec = (kConnectMs % 1000) * 1000;
            if (select(static_cast<int>(s) + 1, &rfds, &wfds, &efds, &tv) > 0)
            {
                int err = 0;
#ifdef PLATFORM_WINDOWS
                int len = sizeof(err);
                getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
#else
                socklen_t len = sizeof(err);
                getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
#endif
                // Writable without an error = connected. Except/readable with
                // an error (or a zero-byte handshake) = refused/unreachable.
                connected = (err == 0) && FD_ISSET(s, &wfds);
            }
        }
    }

    if (!connected)
    {
#ifdef LLM_DEBUG
        printf("DBG connect-fail port=%d path=%s\n", port, path);
#endif
#ifdef PLATFORM_WINDOWS
        closesocket(s);
#else
        close(s);
#endif
        return -1;
    }

    // Back to blocking mode with bounded I/O so a stalled server cannot pin
    // the collector thread longer than kIoMs per phase.
#ifdef PLATFORM_WINDOWS
    {
        u_long block = 0;
        ioctlsocket(s, FIONBIO, &block);
        DWORD ms = kIoMs;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
    }
#else
    {
        const int fl2 = fcntl(s, F_GETFL, 0);
        if (fl2 >= 0) fcntl(s, F_SETFL, fl2 & ~O_NONBLOCK);
        timeval tv{};
        tv.tv_sec  = kIoMs / 1000;
        tv.tv_usec = (kIoMs % 1000) * 1000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
#endif

    // Request text: plain HTTP/1.1, Connection: close so the reply is bounded
    // by EOF instead of chunked-length parsing. Bearer token only when the
    // user configured one (LM Studio servers with API keys enabled).
    char head[512];
    int  hlen = snprintf(head, sizeof(head),
                         "GET %s HTTP/1.1\r\n"
                         "Host: 127.0.0.1:%d\r\n"
                         "User-Agent: LoadGraph\r\n"
                         "Accept: */*\r\n",
                         path, port);
    if (hlen <= 0 || hlen >= static_cast<int>(sizeof(head)))
    {
#ifdef PLATFORM_WINDOWS
        closesocket(s);
#else
        close(s);
#endif
        return 0;
    }
    std::string req(head, static_cast<size_t>(hlen));
    // Bearer choice per port, in order: manual "PORT:KEY" entry, then the
    // auto-discovered vendor key mapped to this port, then the manual
    // global key. So a Strata key never spoils an LM Studio probe and
    // several vendors can be authenticated at the same time.
    std::string bearer = ApiKeyForPort(port);
    const auto itMk = m_manualKeys.find(port);
    if (itMk != m_manualKeys.end()) bearer = itMk->second;
    if (bearer.empty()) bearer = m_apiKey;
    if (!bearer.empty())
    {
        // The key length is capped by the config parser (128 chars); reject
        // anything with control characters so it cannot inject headers.
        bool keyOk = true;
        for (char c : bearer)
            if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f) { keyOk = false; break; }
        if (keyOk)
        {
            req += "Authorization: Bearer ";
            req += bearer;
            req += "\r\n";
        }
    }
    req += "Connection: close\r\n\r\n";

    bool ok = false;
    size_t sent = 0;
    while (sent < req.size())
    {
        const int n = ::send(s, req.c_str() + sent,
                             static_cast<int>(req.size() - sent), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }

    if (sent == req.size())
    {
        std::string raw;
        raw.reserve(4096);
        char buf[4096];
        for (;;)
        {
#ifdef PLATFORM_WINDOWS
            const int n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
#else
            const int n = static_cast<int>(::recv(s, buf, sizeof(buf), 0));
#endif
            if (n <= 0) break; // EOF or timeout - the reply is what we got
            raw.append(buf, static_cast<size_t>(n));
            if (raw.size() >= kHttpMaxBody) break;
        }

        // Parse the HTTP/1.x status line. The body is handed back for ANY
        // status: several vendors self-identify in their 401/404 payloads,
        // and callers gate success on the rc==1 return (status 200) only.
        if (raw.compare(0, 7, "HTTP/1.") == 0)
        {
            const size_t sep = raw.find("\r\n\r\n");
            if (sep != std::string::npos)
            {
                const std::string status(raw, 9, 3);
                if (httpStatus) *httpStatus = atoi(status.c_str());
                body.assign(raw, sep + 4, raw.size() - sep - 4);
                if (status == "200") ok = true;
            }
        }
#ifdef LLM_DEBUG
        printf("DBG http %d %s -> raw=%zu status=%.3s ok=%d\n",
               port, path, raw.size(),
               raw.size() > 9 ? raw.c_str() + 9 : "", (int)ok);
#endif
    }
#ifdef LLM_DEBUG
    else
    {
        printf("DBG http %d %s send-fail sent=%zu/%zu\n", port, path, sent, req.size());
    }
#endif

#ifdef PLATFORM_WINDOWS
    closesocket(s);
#else
    close(s);
#endif
    return ok ? 1 : 0;
}

// Which branch of the probe chain a port already classified as `kind` should
// start at: 0 = the whole chain (also for llama-server/unsloth, whose own
// endpoint is the first probe), 1 = Ollama, 2 = LM Studio, 3 = Strata only.
// Unknown paths are not free: LM Studio answers any of them with HTTP 200 plus
// an "[ERROR] Unexpected endpoint or method" line in the user's own log, so
// asking it for /props and /api/ps every cycle only produces noise.
static int StickyStart(const std::string& kind)
{
    if (kind == "ollama")   return 1;
    if (kind == "lmstudio") return 2;
    if (kind == "strata")   return 3;
    return 0;
}

void LlmMonitor::ProbePort(int port, PortState& st)
{
    // How the PREVIOUS cycle ended. The fields below describe the current one,
    // and the quiet mode has to know that earlier cycles already hit a wall.
    const bool wasAuthWalled = st.sawAuthWall;

    st.hadServer = false;
    st.sawAuthWall = false;
    st.slotsOff = false;
    st.promOff  = false;

    LlmServerMetrics m{};
    m.port = port;
    std::string body;

    // Ports classified on an earlier cycle are probed at their own endpoint
    // first (see StickyStart). If that endpoint no longer identifies a server
    // the port is treated as down and the hint is dropped, so the next cycle
    // runs the full chain again and reclassifies a replaced server.
    const int from = StickyStart(st.kindHint);

    // Chain-wide probe helper: reads `path` into `out` and remembers a failed
    // TCP connect, because on a closed port every later GET fails identically.
    bool closed = false;
    auto Get = [&](const char* path, std::string& out, int* status) -> int {
        if (closed) return -1;
        const int r = HttpGet(port, path, out, status);
        if (r < 0) closed = true;
        return r;
    };

    // Quiet mode: a port that kept answering 401 for kAuthFastTries cycles and
    // that no key source can open gets one question instead of the whole chain
    // (see kAuthFastTries and PortState::authTries). Any other answer ends it at
    // once - a new server on this port, a key that appeared in the vendor map,
    // or a listener that stopped - so nothing is discovered later because of
    // this: the next cycle runs the chain again from the start.
    if (wasAuthWalled && st.authTries >= kAuthFastTries && !HasKeyForPort(port))
    {
        int status = 0;
        const int r = Get("/v1/models", body, &status);
        // Same wall: stay quiet. sawAuthWall keeps the owner pid refreshed by
        // the sweep, so a key found later unlocks this port on the next cycle.
        st.sawAuthWall = (r == 0 && status == 401);
        if (st.sawAuthWall) ++st.authTries;
        else
        {
            st.authTries = 0;
            st.kindHint.clear();
        }
        st.info = std::move(m);
        return;
    }

    int rc = 0;
    if (from == 0)
    {
        rc = Get("/props", body, nullptr);
        if (rc < 0)
        {
            // The TCP connect itself failed: nothing listens on this port, so
            // every further GET would fail identically. Ending the chain here
            // keeps a full sweep of dead ports to one attempt per port.
            m.alive = false;
            st.kindHint.clear();
            st.info = std::move(m);
            return;
        }
    }

    // 1. llama.cpp server: GET /props is answered by default; the mutation
    //    flag --props only enables POST. Shape check on the JSON keys, not
    //    on the exact text - the llama.cpp server's documented API shape.
    //
    //    Unsloth Studio proxies that payload while its engine runs, and keeps
    //    answering on the same URL after the engine is stopped or the model is
    //    unloaded - then /props carries only its own availability map:
    //      {"endpoint_props":false,"endpoint_slots":false,
    //       "endpoint_metrics":false,"build_info":"unsloth-studio/v0.1.925"}
    //    The vendor tag is in both shapes, so it also identifies the server on
    //    its own: the row stays listed (engine-only fields left N/A) instead of
    //    the port falling out of the list while Studio is open with no model
    //    loaded. The availability map is honoured so the endpoints the server
    //    declares off are not probed every cycle.
    const bool llamaShape =
        (body.find("model_path") != std::string::npos ||
         body.find("default_generation_settings") != std::string::npos);
    const bool vendorTag =
        (body.find("unsloth-studio/") != std::string::npos);
    // "endpoint_slots":false, tolerant of pretty-printed JSON (the value may
    // follow the colon on the next line).
    auto declaresOff = [&body](const char* key) -> bool {
        const size_t p = body.find(key);
        if (p == std::string::npos) return false;
        size_t q = p + strlen(key);
        auto skipWs = [&body](size_t i) {
            while (i < body.size() &&
                   (body[i] == ' ' || body[i] == '\t' ||
                    body[i] == '\n' || body[i] == '\r')) ++i;
            return i;
        };
        q = skipWs(q);
        if (q >= body.size() || body[q] != ':') return false;
        return body.compare(skipWs(q + 1), 5, "false") == 0;
    };
    if (from == 0 && rc == 1 && (llamaShape || vendorTag))
    {
        st.slotsOff = declaresOff("\"endpoint_slots\"");
        st.promOff  = declaresOff("\"endpoint_metrics\"");
        m.kind = "llama-server";
        // Unsloth Studio implements this same llama.cpp probe surface in its
        // FastAPI back end (routes/llama_compat.py) and tags props with
        // build_info "unsloth-studio/<version>"; its OpenAI API and /metrics
        // sit behind an sk-unsloth key. Label the row so the vendor is
        // visible, the parsing (model, n_ctx, slots, Prometheus gauges) is
        // identical.
        if (vendorTag)
            m.kind = "unsloth";

        std::string mp;
        if (JsonFindString(body, "model_path", mp))
            m.model = BaseName(mp);
        long long v = 0;
        if (JsonFindInt(body, "n_ctx", v) && v >= 0)
            m.nCtx = static_cast<int>(v);
        if (JsonFindInt(body, "total_slots", v) && v >= 0)
            m.slotsTotal = static_cast<int>(v);

        std::string body2;
        if (HttpGet(port, "/v1/models", body2) == 1)
            m.modelCount = JsonCountKeyTrue(body2, "loaded");

        if (!st.slotsOff && HttpGet(port, "/slots", body2) == 1)
        {
            // "is_processing" occurrences = total slots; the ":true" count
            // tolerates pretty-printed JSON ("is_processing": true).
            const int tot = JsonCount(body2, "\"is_processing\"");
            if (tot > 0) m.slotsTotal = tot;
            m.slotsBusy = JsonCountKeyTrue(body2, "is_processing");
        }

        // Tokens/s only when the server was started with --metrics; without
        // the flag /metrics is a 404 and the fields stay N/A.
        ReadPromRates(port, m, st);

        st.hadServer = true;
    }
    else
    {
        // 2. Ollama: GET /api/ps lists loaded models (no throughput exposed).
        //    A port known to be another vendor is not asked (from > 1); rc = 0
        //    then means "answered, nothing matched" and the chain continues.
        rc = (from <= 1) ? Get("/api/ps", body, nullptr) : 0;
        if (rc == 1 && body.find("\"models\"") != std::string::npos)
        {
            m.kind = "ollama";
            std::string name;
            if (JsonFindString(body, "name", name))
                m.model = name;
            m.modelCount = JsonCount(body, "\"size_vram\":");
            long long v = 0;
            if (JsonFindInt(body, "context_length", v) && v >= 0)
                m.nCtx = static_cast<int>(v);
            st.hadServer = true;
        }
        else if (rc >= 0)
        {
            // 3. LM Studio: /api/v1/models (0.3.x) with loaded_instances,
            //    older builds answer /api/v0/models with "state":"loaded".
            int lmStatus = 0;
            // from > 2 (a port known as Strata): skip the request, rc = -1 also
            // keeps the v0 fallback below from running.
            rc = (from <= 2) ? Get("/api/v1/models", body, &lmStatus) : -1;
            if (rc == 1 && body.find("\"models\"") != std::string::npos)
            {
                m.kind = "lmstudio";
                // loaded_instances is filled only for the models that are
                // actually running; every registered model carries the key,
                // so counting the key would show the catalog size instead.
                size_t li = std::string::npos;
                m.modelCount = JsonCountNonEmptyArray(body, "loaded_instances", &li);
                if (li != std::string::npos)
                {
                    // A model object identifies itself with "key" (and a
                    // human "display_name") ABOVE its loaded_instances array.
                    // Searching forward from the array - as an earlier version
                    // did for "id" - lands in the NEXT model instead.
                    std::string idv;
                    const size_t kp = body.rfind("\"key\"", li);
                    const size_t dp = body.rfind("\"display_name\"", li);
                    if (kp != std::string::npos && JsonFindString(body, "key", idv, kp))
                        m.model = idv;
                    else if (dp != std::string::npos &&
                             JsonFindString(body, "display_name", idv, dp))
                        m.model = idv;
                    long long v = 0;
                    if (JsonFindInt(body, "context_length", v, li) && v >= 0)
                        m.nCtx = static_cast<int>(v);
                    // config.parallel is this instance's llama.cpp "-np": how
                    // many predictions it serves at once, i.e. its slot count.
                    // The REST surface never says how many of them are busy, so
                    // only the total is known here (viewers print "?/N").
                    if (JsonFindInt(body, "parallel", v, li) && v >= 0)
                        m.slotsTotal = static_cast<int>(v);
                }
                st.hadServer = true;
            }
            else if (lmStatus == 401 &&
                     body.find("LM Studio") != std::string::npos)
            {
                // Auth-protected LM Studio: its 401 body self-identifies
                // the product ("An LM Studio API token is required..."),
                // so the row appears right away (model/ctx stay unknown
                // until a matching "1234:KEY" entry is set) and the GPU
                // attribution works via the owner's process tree - the
                // llama.cpp runtime engine is a child process.
                m.kind = "lmstudio";
                st.hadServer   = true;
                st.sawAuthWall = true;
            }
            else if (rc >= 0)
            {
                rc = Get("/api/v0/models", body, nullptr);
                if (rc == 1 &&
                    (body.find("\"data\"") != std::string::npos ||
                     body.find("\"state\"") != std::string::npos))
                {
                    m.kind = "lmstudio";
                    // Pair the first "state":"loaded" with the last "id"
                    // before it: v0 model objects put "id" near the start.
                    const size_t loaded = body.find("\"state\":\"loaded\"");
                    if (loaded != std::string::npos)
                    {
                        size_t p = 0, best = 0;
                        bool have = false;
                        while ((p = body.find("\"id\":", p)) != std::string::npos && p < loaded)
                        {
                            best = p;
                            have = true;
                            p += 5;
                        }
                        std::string idv;
                        if (have && JsonFindString(body, "id", idv, best))
                            m.model = idv;
                    }
                    m.modelCount = JsonCount(body, "\"state\":\"loaded\"");
                    long long v = 0;
                    if (JsonFindInt(body, "loaded_context_length", v) && v >= 0)
                        m.nCtx = static_cast<int>(v);
                    st.hadServer = true;
                }
            }
        }
    }

    // 4. Strata: its web UI answers every unknown path (including /props)
    //    with index.html, so the branches above miss it. The OpenAI-style
    //    API sits on the same port behind a Bearer key, and its model list
    //    carries an exact product tag ("owned_by":"strata").
    if (!st.hadServer)
    {
        std::string body2;
        int mstatus = 0;
        if (Get("/v1/models", body2, &mstatus) == 1 &&
            body2.find("\"owned_by\":\"strata\"") != std::string::npos)
        {
            m.kind = "strata";
            std::string label, idv;
            if (JsonFindString(body2, "label", label))
                m.model = label;
            else if (JsonFindString(body2, "id", idv))
                m.model = idv;
            m.modelCount = JsonCount(body2, "\"object\":\"model\"");
            // The vendor's own record of the loaded model carries the real
            // window ("context_length", with "meta.n_ctx" beside it). The
            // monitor read below starts context.maxTokens at its built-in
            // 32768 and keeps it until the host loaded the model itself, so
            // without this line the row would end up reporting a placeholder it
            // cannot believe: measured on this machine, the served model says
            // 524288 while the monitor says 32768 and the newest request carries
            // 334684 tokens - which the staleness guard reads as a contradiction
            // and turns into N/A.
            long long ctxv = 0;
            if (JsonFindInt(body2, "context_length", ctxv) && PlausibleCtx(ctxv))
                m.nCtx = static_cast<int>(ctxv);
            st.hadServer = true;

            // The host's own live monitor (the endpoint its Monitor screen
            // polls). Its request guard refuses browser pages from foreign
            // origins; a plain loopback GET with no Origin/Sec-Fetch headers
            // is treated like curl and answered. Parsing lives in
            // ApplyMonitorJson so the 1 s rate pass reuses it verbatim.
            std::string mon;
            if (Get("/api/monitor", mon, nullptr) == 1 &&
                mon.find("\"outputTps\"") != std::string::npos)
                ApplyMonitorJson(mon, st, m);
        }
        else if (mstatus == 401)
        {
            // Auth wall. Strata's key is readable from its config (the
            // RefreshAutoKeys map unlocks it next cycle). Unsloth Studio's
            // key is UI-only (hashed in a locked SQLite), but the launcher
            // drops a marker file naming the exact listener:
            // ~/.unsloth/studio/studio-<port>-<pid>.pid. Classify by it so
            // the row appears and the GPU attribution follows the python
            // process tree (its engine loads models in-process).
            st.sawAuthWall = true;
            const std::string home = HomeDir();
            const int owner = FindListenOwner(port);
            if (!home.empty() && owner > 0)
            {
                std::string marker = home + "/.unsloth/studio/studio-";
                marker += std::to_string(port);
                marker += '-';
                marker += std::to_string(owner);
                marker += ".pid";
                std::string discard;
                if (ReadFileBounded(marker, discard, 256))
                {
                    m.kind = "unsloth";
                    st.hadServer = true;
                }
            }
            if (!st.hadServer && !st.authLogged)
            {
                // A port behind an auth wall nothing can unlock is otherwise
                // silent: it is probed every few seconds and never becomes a
                // row. Say why, once per port until the state changes.
                st.authLogged = true;
                LOGI("LLM: port %d answers 401 and no key unlocks it (listener %s). "
                     "No vendor key file and no client config key matched it, so the "
                     "server stays unlisted until llm_api_key carries \"<port>:<key>\".",
                     port, st.pidName.empty() ? "unknown process"
                                              : st.pidName.c_str());
            }
        }
    }

    // Remember who answered so the next cycle starts at that endpoint, and
    // forget it when nothing matched - that port needs the whole chain again.
    st.kindHint = st.hadServer ? m.kind : std::string();
    if (st.hadServer || !st.sawAuthWall) st.authLogged = false;

    // Full-chain cycles behind a wall: from kAuthFastTries on this port is
    // probed quietly (one request, dead-port interval) - see the quiet mode at
    // the top of this function.
    if (st.sawAuthWall && !st.hadServer) ++st.authTries;
    else                                 st.authTries = 0;

    m.alive = st.hadServer;
    st.info = std::move(m);
}

// Reads one Strata monitor payload into an existing row. Split out of the probe
// chain so the 1 s rate pass applies exactly the same precedence: the live
// outputTps/promptTps gauges first; for an engine started outside the host
// supervisor the newest requests[] entry (accepted while unfinished, and for
// kReqFreshMs after it is done, so a stale request cannot freeze the rate);
// and a measured idle (0) when the endpoint answered but shows no current
// generation. Rates are expected to arrive as N/A (-1) in `m`, which is what
// the callers set before the call.
void LlmMonitor::ApplyMonitorJson(const std::string& mon, PortState& st,
                                  LlmServerMetrics& m)
{
    // Real Strata builds (the open source Niko1221/Strata,
    // app/host/server/monitor.mjs) expose outputTps/promptTps gauges,
    // context.maxTokens, engine.pid and the requests[] array described above.
    double v = 0.0;
    if (JsonFindDouble(mon, "outputTps", v) && v > 0.0)
        m.genTokPerSec = v;
    if (JsonFindDouble(mon, "promptTps", v) && v > 0.0)
        m.promptTokPerSec = v;
    long long iv = 0;
    // Only a value bigger than the built-in default counts. monitor.mjs starts
    // context.maxTokens at 32768 and keeps it until the host loaded the model
    // itself, so for an engine started elsewhere it is a placeholder, not a
    // window: accepting it would overwrite the real window the vendor published
    // in /v1/models during the same cycle, and the staleness guard below would
    // then reject the whole field, because a live request carries more tokens
    // than that placeholder.
    if (JsonFindInt(mon, "maxTokens", iv) && iv > kMonitorDefaultCtx)
        m.nCtx = static_cast<int>(iv);
    if (JsonFindInt(mon, "pid", iv) && iv > 0)
        m.enginePid = static_cast<int>(iv);

    // The host's own session average, scoped to its "totals" object: that is
    // the figure the vendor's Monitor screen prints, so publishing it in the
    // row keeps the two screens on the same number (see st.hostAvgTps). A
    // payload without it clears the cached value - the per-second window
    // below then carries the average instead.
    st.hostAvgTps  = -1.0;
    st.hostAvgReqs = 0;
    const size_t tot = mon.find("\"totals\"");
    if (tot != std::string::npos)
    {
        double av = 0.0;
        if (JsonFindDouble(mon, "avgTps", av, tot) && av > 0.0)
        {
            st.hostAvgTps = av;
            long long ur = 0;
            if (JsonFindInt(mon, "usageRequests", ur, tot) && ur > 0)
                st.hostAvgReqs = ur;
        }
    }

    // Newest request entry (requests[] is published newest first). Used for the
    // rate fallback below, for the live "in flight" flag and for the context
    // fill of an engine the host does not supervise.
    const size_t rq = mon.find("\"requests\":[");
    const size_t ob = (rq == std::string::npos)
                          ? std::string::npos
                          : mon.find('{', rq);
    // Live activity: the host names its phase, and an entry that has not
    // reached "done" is still running. Throughput for such an entry is only
    // published when it closes, so this flag is what lets the viewers say
    // "measuring" instead of showing a misleading "0.0 t/s".
    std::string phase;
    if (JsonFindString(mon, "phase", phase))
        m.generating = (phase != "idle");
    if (ob != std::string::npos)
    {
        std::string obState;
        JsonFindString(mon, "state", obState, ob);
        if (obState != "done") m.generating = true;
    }
    if (m.genTokPerSec <= 0.0)
    {
        if (ob != std::string::npos)
        {
            // Read twice on purpose: the entry state is needed for the live
            // flag above and again for the freshness rule below.
            std::string obState;
            JsonFindString(mon, "state", obState, ob);
            std::string atv;
            JsonFindString(mon, "at", atv, ob);
            const long long atMs = ParseIsoUtcMs(atv);
            const long long nowWall =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            const bool fresh =
                (obState != "done") ||
                (atMs > 0 && nowWall - atMs <= kReqFreshMs);
            double t = 0.0;
            if (fresh && JsonFindDouble(mon, "tps", t, ob) && t > 0.0)
            {
                m.genTokPerSec = t;
                double pt = 0.0;
                if (JsonFindDouble(mon, "promptTps", pt, ob) && pt > 0.0)
                    m.promptTokPerSec = pt;
            }

            // Staleness guard for ctx: whatever window the row ended up with -
            // the monitor's maxTokens (accepted only above the built-in 32768
            // placeholder) or the vendor's own context_length - a real one
            // cannot be smaller than what the server just accepted, so when the
            // newest request's tokensIn exceeds it, the field is reported as
            // unknown (N/A) instead of repeating a number the server's own
            // history contradicts.
            if (m.nCtx > 0)
            {
                long long tin = 0;
                if (JsonFindInt(mon, "tokensIn", tin, ob) && tin > m.nCtx)
                    m.nCtx = -1;
            }
        }
    }

    // The monitor only knows the real context for engines the host supervises
    // itself. For an externally started engine Collect() caches the
    // --max-context flag from Strata's own on-disk launch records; it outranks
    // the endpoint here: a value the staleness guard just rejected (-1), and
    // the untouched built-in default, are both replaced by it.
    if (st.cachedCtx > 0 && st.cachedCtx != m.nCtx &&
        (m.nCtx < 0 || m.nCtx == kMonitorDefaultCtx))
        m.nCtx = st.cachedCtx;

    // How full that window is - the "156k / 512k" figure of the host's own
    // monitor screen. The host's gauge wins when it has one. With an engine it
    // did not start, context.usedTokens stays 0 and the fill is taken from a
    // served request: tokensIn (the prompt it accepted into the window) plus
    // tokensOut (what the model wrote into the same window). Both stay null for
    // as long as a request runs - measured: for the whole 16 s of a live
    // generation the newest entry reads "state":"queued" with null counters -
    // so the newest entry that carries numbers is used, which is what the
    // host's own screen keeps showing while it generates. The scan is bounded
    // by the requests[] array on purpose: "tokensIn" is also published after it
    // in the session totals, and those sum every request instead of describing
    // the window.
    long long used = 0;
    if (JsonFindInt(mon, "usedTokens", used) && used > 0)
    {
        m.ctxUsed = static_cast<int>(used);
    }
    else if (rq != std::string::npos)
    {
        const size_t rb = mon.find('[', rq);
        const size_t re = (rb == std::string::npos)
                              ? std::string::npos
                              : JsonArrayEnd(mon, rb);
        // A body cut off before the array closes gives no safe bound. The
        // session totals that follow the array carry the same "tokensIn" name,
        // and their sum is not a window fill, so nothing is reported instead of
        // guessing where the requests end.
        if (re != std::string::npos)
        {
            static const char kTokIn[] = "\"tokensIn\"";
            for (size_t p = mon.find(kTokIn, rq);
                 p != std::string::npos && p < re;
                 p = mon.find(kTokIn, p + (sizeof(kTokIn) - 1u)))
            {
                long long tin = 0, tout = 0;
                if (!JsonFindInt(mon, "tokensIn", tin, p) || tin <= 0) continue;
                if (!JsonFindInt(mon, "tokensOut", tout, p) || tout < 0) tout = 0;
                const long long sum = tin + tout;
                m.ctxUsed = static_cast<int>(sum > 0x7FFFFFFF ? 0x7FFFFFFF : sum);
                break;
            }
        }
    }
    // A window cannot be more full than its size: a server that publishes a
    // bigger prompt than the limit it advertises is contradicted by its own
    // numbers, so the fill is capped instead of showing over 100%.
    if (m.ctxUsed > 0 && m.nCtx > 0 && m.ctxUsed > m.nCtx)
        m.ctxUsed = m.nCtx;

    // The endpoint answered, so "no current rate" is a measured idle (0), not
    // an unknown (-1): the charts may flatline honestly instead of showing N/A.
    if (m.genTokPerSec < 0.0)    m.genTokPerSec = 0.0;
    if (m.promptTokPerSec < 0.0) m.promptTokPerSec = 0.0;
}

// llama.cpp family throughput (llama-server, Unsloth Studio): Prometheus
// gauges, present only when the server was started with --metrics. A 404 left
// the fields untouched, so a server without the flag keeps N/A.
//
// The gauges alone are not enough for a live number: llama.cpp sets
// "predicted_tokens_seconds"/"prompt_tokens_seconds" (its own label says
// "Average ... throughput") only when a completion finishes, so during a
// request they still read 0 - which is what made the dashboard and the GUI
// show "gen 0.0 t/s" while the engine was busy. The counters below are
// cumulative and do move: tokens and seconds attributed to generation and to
// prompt processing. The throughput of this poll window is their ratio - the
// server's own measured time per measured token, not an extrapolation:
//
//   tokens/s = d(tokens_predicted_total) / d(tokens_predicted_seconds_total)
//
// Guards: the first poll only stores a baseline (no window to measure); a
// window without new tokens keeps the gauge value (idle 0, or the last
// finished request's average once llama.cpp publishes it); a window where the
// engine measured no time or the counters went backwards (server restart) is
// not reported.
void LlmMonitor::ReadPromRates(int port, LlmServerMetrics& m, PortState& st)
{
    // The server itself declared the endpoint off (Unsloth Studio with its
    // engine stopped answers /metrics with 503): nothing to read, and asking
    // once a second only adds traffic to the user's server. The flag is
    // refreshed on every probe cycle, so it clears as soon as the engine is
    // back.
    if (st.promOff) return;

    std::string body;
    if (HttpGet(port, "/metrics", body) != 1) return;

    double g = 0.0;
    if (ParsePromValue(body, "llamacpp:predicted_tokens_seconds", g) && g >= 0.0)
        m.genTokPerSec = g;
    if (ParsePromValue(body, "llamacpp:prompt_tokens_seconds", g) && g >= 0.0)
        m.promptTokPerSec = g;
    // Live activity, from the same body (no extra request): the number of
    // requests the server is processing at this instant.
    double busy = 0.0;
    if (ParsePromValue(body, "llamacpp:requests_processing", busy))
        m.generating = busy > 0.0;

    PromCounters c;
    ParsePromValue(body, "llamacpp:tokens_predicted_total", c.predTok);
    ParsePromValue(body, "llamacpp:tokens_predicted_seconds_total", c.predSec);
    ParsePromValue(body, "llamacpp:prompt_tokens_total", c.promptTok);
    ParsePromValue(body, "llamacpp:prompt_seconds_total", c.promptSec);
    const bool haveGen = c.predTok >= 0.0 && c.predSec >= 0.0;
    const bool havePrm = c.promptTok >= 0.0 && c.promptSec >= 0.0;

    // llama.cpp advances these counters only when a completion closes, which
    // two rules here take into account:
    //  - a window without new tokens keeps the old baseline, so an update that
    //    lands between two polls cannot fall into the gap and be lost; the next
    //    measured window simply spans two poll intervals, and because the
    //    denominator is the engine's own measured time (not wall clock), the
    //    ratio stays correct;
    //  - the last measurement is published for kReqFreshMs afterwards, otherwise
    //    a one-second window would show the speed once and drop to 0 again.
    if (haveGen && st.prom.predTok >= 0.0)
    {
        const double dTok = c.predTok - st.prom.predTok;
        const double dSec = c.predSec - st.prom.predSec;
        if (dTok > 0.0 && dSec > 0.0)
        {
            m.genTokPerSec = dTok / dSec;
            st.promRate    = m.genTokPerSec;
            st.promRateMs  = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch()).count();
        }
    }
    if (havePrm && st.prom.promptTok >= 0.0)
    {
        const double dTok = c.promptTok - st.prom.promptTok;
        const double dSec = c.promptSec - st.prom.promptSec;
        if (dTok > 0.0 && dSec > 0.0)
            m.promptTokPerSec = dTok / dSec;
    }

    // llama.cpp moves its counters only when a completion closes, so the
    // measured window can be shorter than the gap between two of its updates:
    // without this, the number would be published for a single poll and the
    // next one (one second later) would already show 0 again. The last
    // measurement is therefore kept for kReqFreshMs - the same horizon the
    // Strata path uses for a finished request entry.
    if (m.genTokPerSec <= 0.0 && st.promRate > 0.0 &&
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() - st.promRateMs <= kReqFreshMs)
        m.genTokPerSec = st.promRate;

    // Baselines for the next window: the current values become the reference
    // point. A series that disappeared, or a restarted server with smaller
    // numbers, resets them - a delta across that gap must never be published.
    st.prom.predTok    = haveGen ? c.predTok : -1.0;
    st.prom.predSec    = haveGen ? c.predSec : -1.0;
    st.prom.promptTok  = havePrm ? c.promptTok : -1.0;
    st.prom.promptSec  = havePrm ? c.promptSec : -1.0;
}

// Fast path for the numbers that move while a model generates. Only the rate
// endpoint of an already identified server is fetched, the classification
// chain is not re-run. Servers that expose no throughput at all (Ollama, LM
// Studio) are skipped - nothing is estimated in their place.
void LlmMonitor::RefreshRates(int port, PortState& st)
{
    if (st.info.kind == "strata")
    {
        std::string mon;
        // Auth-walled or gone: keep the last published row rather than
        // rewriting the rate with an unknown.
        if (HttpGet(port, "/api/monitor", mon) != 1) return;
        if (mon.find("\"outputTps\"") == std::string::npos) return;
        st.info.genTokPerSec    = -1.0;
        st.info.promptTokPerSec = -1.0;
        ApplyMonitorJson(mon, st, st.info);
    }
    else if (st.info.kind == "llama-server" || st.info.kind == "unsloth")
    {
        ReadPromRates(port, st.info, st);
    }
}

// ============================================================================

LlmMonitor* CreateLlmMonitor()
{
    const AppConfig cfg = LoadAppConfig();
    if (!cfg.llm_enabled) return nullptr;

    // Parse the comma separated port list; reject anything out of range and
    // cap the list so a hand-edited config cannot stall the probe loop.
    // Custom ports are ADDITIVE: a server on a dynamic port (Strata picks a
    // random one per run) must not cost the standard ports their probes.
    std::vector<int> ports = { 1234, 8080, 8081, 9931, 11434, 5000, 8000 };
    const char* p = cfg.llm_ports.c_str();
    while (*p && ports.size() < 16)
    {
        char* end = nullptr;
        const long v = strtol(p, &end, 10);
        if (end == p) { ++p; continue; }
        if (v >= 1 && v <= 65535 &&
            std::find(ports.begin(), ports.end(), static_cast<int>(v)) == ports.end())
            ports.push_back(static_cast<int>(v));
        p = end;
        while (*p == ',' || *p == ' ' || *p == '\t') ++p;
    }

    if (cfg.llm_ports.empty())
        LOGI("LLM monitor: probing loopback ports 1234,8080,8081,9931,11434,5000,8000%s",
             cfg.llm_auto ? " plus auto-discovered listeners" : "");
    else
        LOGI("LLM monitor: probing default ports plus custom list '%s'%s",
             cfg.llm_ports.c_str(),
             cfg.llm_auto ? " plus auto-discovered listeners" : "");
    return new LlmMonitor(std::move(ports), cfg.llm_api_key,
                          cfg.llm_auto, cfg.http_port);
}
