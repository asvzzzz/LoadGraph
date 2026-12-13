#ifndef LLM_MONITOR_H
#define LLM_MONITOR_H

#include "metrics_collector.h"
#include "gpu_proc_monitor.h"

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// Metrics of one detected local LLM inference server. Only localhost GETs are
// used, and only read-only endpoints (see the probe order in ProbePort()).
// llama.cpp-family servers expose Prometheus gauges through /metrics when the
// server is started with --metrics; those give real tokens/s numbers.
// Ollama and LM Studio expose loaded-model information only, so the rate
// fields stay -1 (N/A) for them - nothing is estimated in their place. LM
// Studio does publish tokens/s, but only in the "stats" member of an inference
// response (/api/v0|v1 chat/completions), so a passive monitor can never see
// the rates of the requests the user sends through other clients.
struct LlmServerMetrics
{
    std::string kind;                 // "llama-server" | "ollama" | "lmstudio"
    int         port          = 0;
    bool        alive         = false;
    std::string model;                // first loaded model name, empty = unknown
    int         modelCount    = 0;    // loaded models reported by the server
    double      genTokPerSec  = -1.0; // generated tokens/s, -1 = N/A
    // Mean throughput of THIS server. For a vendor that publishes its own
    // session average (Strata's /api/monitor "totals.avgTps", a mean of
    // per-request decode speeds) this IS the vendor's number, so LoadGraph
    // and the vendor's screen show the same figure. Everyone else falls back
    // to our own sliding window: the mean of the samples in which this server
    // actually generated, the five most recent minutes of generation
    // (see kAvgWindowSamples in llm_monitor.cpp); idle time neither adds nor
    // removes samples, so after a run stops the last working average stays -
    // it describes the model that was generating, not the wall clock.
    // avgSamples is how many samples/requests the printed average rests on;
    // viewers print the average from the second one on, so a single sample
    // is not a trend.
    double      avgTokPerSec  = -1.0;
    long long   avgSamples    = 0;
    // A request is being served right now. Live signal, separate from the rate:
    // llama.cpp publishes its throughput only when a completion finishes, so
    // while a request runs the rate is legitimately 0 - the viewers then say
    // "measuring" instead of showing "0.0 t/s" as if the model were idle.
    bool        generating    = false;
    double      promptTokPerSec = -1.0; // prompt processing tokens/s, -1 = N/A
    int         nCtx          = -1;   // context size of the loaded model
    // Tokens currently occupying that window (the same "156k / 512k" number the
    // Strata monitor screen shows). Sources, in order: the host's
    // context.usedTokens gauge, or - when the engine runs outside the host's
    // supervisor and the gauge stays empty - tokensIn + tokensOut of the newest
    // request the host reported. -1 = the server does not say.
    int         ctxUsed       = -1;
    int         slotsBusy     = -1;   // busy inference slots, -1 = not exposed
    int         slotsTotal    = -1;   // configured slot count, -1 = not exposed
    // Engine process named by the server itself (Strata's /api/monitor
    // "engine.pid"): more precise than guessing from the port owner's tree.
    // 0 = the server does not name it (attribution then falls back to the
    // process tree and the vendor engine path match).
    int         enginePid     = 0;
    // Process attribution ("how hard is THIS server hitting the GPU"): the
    // pid owning the LISTEN socket, its image path, and GPU numbers summed
    // over that pid's whole process tree via the GpuProcMonitor (Windows:
    // WDDM counters like Task Manager; Linux: NVML charged memory) - the
    // port owner is often only an HTTP front (Strata: node.exe), the GPU
    // work happens in an inference child. gpuPct/vramBytes are -1 when the
    // OS/source does not expose them.
    int         pid           = 0;    // 0 = unknown
    std::string procName;             // image path of pid, empty = unknown
    // GPU attribution scale: processes of the tree are summed PER ADAPTER
    // (they share that adapter's engine time), and gpuPct is the BUSIEST
    // adapter - the same 0..100 scale as the per-GPU Load charts. A flat
    // sum across engines and adapters is what made one server read 110%
    // and the summed chart 280% on a 3-adapter host. gpuByAdapter exposes
    // the per-adapter totals (key: PDH "luid_.._phys_<n>" id) so a viewer
    // that combines several servers can also merge per adapter instead of
    // over 100. Empty on Linux (no per-process utilization source).
    std::map<std::string, double> gpuByAdapter;
    double      gpuPct        = -1.0; // busiest-adapter utilization, -1 = N/A
    int64_t     vramBytes     = -1;   // VRAM charged to pid, -1 = N/A
};

struct PromCounters
{
    // -1 = the server did not publish that series.
    double predTok = -1.0;      // llamacpp:tokens_predicted_total
    double predSec = -1.0;      // llamacpp:tokens_predicted_seconds_total
    double promptTok = -1.0;    // llamacpp:prompt_tokens_total
    double promptSec = -1.0;    // llamacpp:prompt_seconds_total
};

// Last Prometheus counter snapshot of one llama.cpp family server (the counters
// are cumulative, the window rate is their ratio). Lives in the per-port state,
// which only the collector thread touches. Declared before the per-port state
// struct below, which holds one.

// Polls the configured localhost ports and classifies the responder by the
// endpoint shapes documented by each vendor (verified empirically on live
// servers):
//   GET /props                 -> llama.cpp server (llama-server)
//   GET /api/ps                -> Ollama
//   GET /api/v1/models,
//       /api/v0/models         -> LM Studio
//   GET /v1/models + /api/monitor -> Strata host
// A port already classified on an earlier cycle is probed at its own endpoint
// only; the full chain runs again as soon as that endpoint stops answering.
// Live servers are refreshed every 3 s, dead ports are retried every 30 s, so
// an idle machine spends a handful of connect attempts per minute (<1 ms each
// on loopback). One HTTP GET blocks at most ~0.4 s (socket timeouts).
//
// autoDiscover (config "llm_auto", default on) removes the need to keep
// loadgraph.cfg in sync with what the user runs:
//   - ports: every process LISTENing on a loopback/wildcard socket above
//     port 1023 becomes a probe candidate (the OS tcp table knows them all;
//     Strata's API port moves between runs and is not recorded anywhere).
//   - api key: when no manual llm_api_key is set, the vendor's own config
//     file is consulted (~/.strata/data/state.json, serving.apiKey). The
//     key is only ever sent as Bearer to the same loopback port it was
//     read for and never written to logs.
// Manual llm_ports / llm_api_key stay as additive overrides.
class LlmMonitor : public MetricsCollector
{
public:
    LlmMonitor(std::vector<int> ports, std::string apiKey,
               bool autoDiscover = false, int selfPort = 0);
    ~LlmMonitor() override;

    // Current servers (thread-safe copy). Empty while nothing answers.
    std::vector<LlmServerMetrics> GetMetrics();

protected:
    void Collect() override;

private:
    // Per-port probe bookkeeping. Touched only by the collector thread.
    struct PortState
    {
        long long            lastProbeMs = 0; // steady_clock ms, 0 = never
        bool                 hadServer   = false;
        LlmServerMetrics     info;
        // Owning pid of the LISTEN socket; refreshed with its own cadence
        // (one GetExtendedTcpTable call is cheap on Windows, the /proc scan
        // on Linux is not, so Linux refreshes it rarely).
        long long            pidMs   = 0;
        int                  pid     = 0;
        std::string          pidName;
        // The LISTEN owner plus its descendant processes: real inference
        // often runs in a child (Strata serves HTTP through node.exe and
        // spawns an engine process, Ollama runs a llama.cpp child), and
        // that child - not the port owner - carries the GPU usage.
        std::vector<int>     tree;
        // Vendor engine processes found outside the tree (Strata spawns its
        // CUDA engines from a separate launcher, so the process tree alone
        // misses them; they are matched by image path instead).
        std::vector<int>     engines;
        // Strata's real context window read from its launch records
        // (ReadStrataMaxContext), refreshed on the pid cadence; the
        // monitor endpoint only knows it for host-supervised engines.
        // 0 = never read / not found.
        int                  cachedCtx = 0;
        long long            ctxMs     = 0;
        // Set by ProbePort on the current cycle when the port answered
        // HTTP 401: an auth wall. It keeps owner-pid resolution running
        // for unidentified ports so the vendor key map can unlock them.
        bool                 sawAuthWall = false;
        // Set once an auth wall has been explained in the log, so a port that
        // no key source can unlock says why once instead of once per probe.
        // Cleared when the port becomes a server or stops answering 401.
        bool                 authLogged  = false;
        // Cycles in a row this port answered 401 without becoming a server.
        // The first ones retry fast (see the sweep): the vendor key map is
        // built from the owner pid, and that pid is only known after the first
        // cycle. From kAuthFastTries on the port is considered locked, and the
        // probe shrinks to one request at the dead-port interval. This is a
        // courtesy to the vendors: llama.cpp writes one line per refused
        // request, so walking the whole classification chain against a locked
        // port every 5 s puts 60 such lines per minute in the user's own log
        // (measured with LM Studio's backend, which listens on its own dynamic
        // port and accepts nothing but /health without a key we cannot have).
        int                  authTries   = 0;
        // Vendor identified on the previous cycle ("llama-server", "ollama",
        // "lmstudio", "strata"), empty = not classified. ProbePort starts its
        // chain at that vendor's endpoint while the classification holds, so a
        // live server is not asked for foreign endpoints every 3 s (several
        // vendors log every unknown path as an error in their own output).
        std::string          kindHint;
        // Engine endpoints the server itself declares off, read from the
        // availability map Unsloth Studio answers on /props while its engine is
        // stopped: "endpoint_slots":false, "endpoint_metrics":false). Probing an
        // endpoint the server says is off only collects 503 answers, so these
        // flags gate the /slots probe and the 1 s Prometheus pass until the next
        // /props read refreshes them.
        bool                 slotsOff = false;
        bool                 promOff  = false;
        // Last Prometheus counter snapshot of a llama.cpp family server, used
        // to turn cumulative counters into the throughput of this window (see
        // ReadPromRates). -1 = no baseline yet.
        PromCounters         prom;
        // Last measured Prometheus throughput and when it was measured: the
        // server updates its counters only as a completion closes, so the value
        // is held for kReqFreshMs instead of flashing for a single window.
        double               promRate   = -1.0;
        long long            promRateMs = 0;
        // Last rate-only refresh of this port (see kRateTtlMs), steady_clock
        // ms; 0 = not refreshed yet (the next metrics tick does it).
        long long            rateMs = 0;
        // Window of this server's generating samples: the throughput of each
        // sample, oldest first. Fed once per metrics tick, and it only ever
        // holds generating ticks, so its length IS generation time: kAvgWindow-
        // Samples entries are five minutes of work. Sliding, not bucketed - at
        // any moment the average covers the five most recent minutes this
        // server spent generating. An idle period neither adds nor drops
        // anything, so the last working average simply stays on screen.
        std::deque<double> avgWin;
        // The vendor's own session average, read from its live payload
        // (Strata's /api/monitor "totals.avgTps" over "usageRequests" served
        // requests). It averages per-REQUEST decode speeds, a different
        // weighting than the per-second window above, and it is what the
        // vendor's own screen prints - so for a server that publishes it the
        // row shows this number and the two screens agree.
        double             hostAvgTps    = -1.0;
        long long          hostAvgReqs   = 0;
    };

    // Plain HTTP/1.1 GET over TCP to 127.0.0.1:port (no TLS - all the probe
    // targets are loopback dev servers). Returns 1 on HTTP 200 (body filled,
    // capped), 0 on any other HTTP answer, and -1 when the TCP connect failed
    // (port closed - the caller then skips the rest of the probe chain since
    // nothing listens there). Bearer auth is sent when configured (manual
    // global key, or the auto-discovered per-port vendor key). When
    // `httpStatus` is given, it receives the numeric HTTP status (0 when no
    // status line arrived).
    int HttpGet(int port, const char* path, std::string& body,
                int* httpStatus = nullptr);

    // Runs the probe chain for one port and updates st (hadServer/info).
    void ProbePort(int port, PortState& st);

    // Applies one Strata /api/monitor payload to a row: rate gauges, the
    // newest-request fallback, engine pid and the context precedence. Used by
    // the probe chain and by the 1 s rate pass, so both read the numbers the
    // same way.
    void ApplyMonitorJson(const std::string& mon, PortState& st,
                          LlmServerMetrics& m);

    // llama.cpp family Prometheus gauges (needs the server's --metrics flag).
    // `st` carries the previous counter snapshot, see the definition below.
    void ReadPromRates(int port, LlmServerMetrics& m, PortState& st);

    // Refreshes only the throughput of an already classified server (Strata's
    // monitor endpoint, llama.cpp family /metrics). Runs once per metrics tick
    // so a generating model moves like it does on the vendor's own screen.
    void RefreshRates(int port, PortState& st);

    void Publish(std::vector<LlmServerMetrics>&& rows);

    // Builds the current frame from the per-port state and publishes it (the
    // GPU attribution may still be missing for rows found mid-sweep).
    void PublishNow();

    // Reduces a frame to one row per server (kind + listener owner pid).
    void CollapseDupes(std::vector<LlmServerMetrics>& rows);

    // Adds the owner process and the per-adapter GPU numbers to each row.
    void AttachAttribution(std::vector<LlmServerMetrics>& rows);

    // Pid of the process LISTENing on 127.0.0.1/0.0.0.0:port, 0 when not
    // found. Windows: one GetExtendedTcpTable snapshot. Linux: /proc/net/tcp*
    // inode lookup plus an /proc/<pid>/fd scan (slower, hence its cadence).
    static int FindListenOwner(int port);

    // root plus all of its descendant pids (breadth-first, capped at 32
    // members). The GPU work of an HTTP server usually happens in an
    // inference child, so attribution must cover the whole tree.
    static std::vector<int> ProcessTree(int root);

    // Pids of processes whose executable name contains nameNeedle AND whose
    // full image path contains pathNeedle (ASCII, case-insensitive): the
    // vendor engine processes that run outside the server's own tree
    // (Strata spawns its CUDA engines from a separate launcher).
    static std::vector<int> FindEngineProcesses(const char* nameNeedle,
                                                const char* pathNeedle);

    // Strata's real context window: its supervisor records every launched
    // process in <install root>/procs/<pid>.json, where "cmd"/"args" repeat
    // the exact engine flags ("--max-context", "524288"). The install root
    // is derived from the engine image path (.../Strata/components/engine/
    // <ver>/strata.exe -> .../Strata). Only the context number is extracted
    // from these files - they also hold a private API key that is never
    // read or logged. Returns 0 when no engine pid has the flag.
    static int ReadStrataMaxContext(const std::vector<int>& enginePids);

    // Auto-discovery helpers (llm_auto).
    // Every port with a LISTEN socket on a loopback or wildcard address,
    // above 1023: the tcp tables the OS already maintains, so a server that
    // moves its port between runs is found without any config.
    static std::vector<int> ListLoopbackListenPorts();

    // Vendor API keys read from the vendors' own local config files, keyed
    // by the port they belong to: Strata's serving.apiKey (~/.strata/data/
    // state.json) and its runtime records (runtime/app-*.json can name the
    // host API port). A key is only ever sent as Bearer to its own port;
    // nothing is logged.
    void RefreshAutoKeys(long long nowMs, bool force = false);
    std::string ApiKeyForPort(int port) const;

    // True when any key source (the single config key, a manual "PORT:KEY"
    // entry, or the vendor key map) can open this port. A locked port with a
    // key still gets the whole classification chain, because that key is what
    // identifies the server behind the wall.
    bool HasKeyForPort(int port) const;

    std::vector<int>                     m_ports;
    std::string                          m_apiKey;   // manual global key
    // Manual per-port keys ("PORT:KEY" entries in llm_api_key): win over
    // the global key and the vendor auto-key on their own port.
    std::unordered_map<int, std::string> m_manualKeys;
    bool                                 m_auto      = false;
    int                                  m_selfPort  = 0; // our own http server
    std::vector<std::pair<int, std::string>> m_autoKeys;  // port -> vendor key
    long long                            m_autoPortsMs = 0;
    long long                            m_autoKeysMs  = 0;
    std::unordered_map<int, PortState>   m_state;
    // Per-process GPU attribution for the server pids (Windows WDDM
    // counters / Linux NVML lists). Owned by the collector thread only.
    GpuProcMonitor                       m_gpuProcs;

    std::vector<LlmServerMetrics>        m_metrics; // guarded by m_mutex

    // Winsock startup refcount for this module (Windows; no-op on Linux).
    bool                                 m_wsaStarted = false;
};

// Creates the monitor from loadgraph.cfg (llm_enabled, llm_ports,
// llm_api_key). Returns nullptr when the feature is disabled.
LlmMonitor* CreateLlmMonitor();

#endif // LLM_MONITOR_H
