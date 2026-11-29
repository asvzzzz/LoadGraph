#ifndef LLM_MONITOR_H
#define LLM_MONITOR_H

#include "metrics_collector.h"
#include "gpu_proc_monitor.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Metrics of one detected local LLM inference server. Only localhost GETs are
// used, and only read-only endpoints (see the probe order in ProbePort()).
// llama.cpp-family servers expose Prometheus gauges through /metrics when the
// server is started with --metrics; those give real tokens/s numbers.
// Ollama and LM Studio expose loaded-model information only, so the rate
// fields stay -1 (N/A) for them - nothing is estimated in their place.
struct LlmServerMetrics
{
    std::string kind;                 // "llama-server" | "ollama" | "lmstudio"
    int         port          = 0;
    bool        alive         = false;
    std::string model;                // first loaded model name, empty = unknown
    int         modelCount    = 0;    // loaded models reported by the server
    double      genTokPerSec  = -1.0; // generated tokens/s, -1 = N/A
    double      promptTokPerSec = -1.0; // prompt processing tokens/s, -1 = N/A
    int         nCtx          = -1;   // context size of the loaded model
    int         slotsBusy     = -1;   // busy llama.cpp slots, -1 = N/A
    int         slotsTotal    = -1;   // total llama.cpp slots, -1 = N/A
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
    double      gpuPct        = -1.0; // busiest-engine utilization, -1 = N/A
    int64_t     vramBytes     = -1;   // VRAM charged to pid, -1 = N/A
};

// Polls the configured localhost ports and classifies the responder by the
// endpoint shapes (same probes GPU Task Manager uses):
//   GET /props                 -> llama.cpp server (llama-server)
//   GET /api/ps                -> Ollama
//   GET /api/v1/models,
//       /api/v0/models         -> LM Studio
// Live servers are refreshed every 3 s, dead ports are retried every 30 s, so
// an idle machine spends a handful of connect attempts per minute (<1 ms each
// on loopback). One HTTP GET blocks at most ~0.4 s (socket timeouts).
class LlmMonitor : public MetricsCollector
{
public:
    LlmMonitor(std::vector<int> ports, std::string apiKey);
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
    };

    // Plain HTTP/1.1 GET over TCP to 127.0.0.1:port (no TLS - all the probe
    // targets are loopback dev servers). Returns 1 on HTTP 200 (body filled,
    // capped), 0 on any other HTTP answer, and -1 when the TCP connect failed
    // (port closed - the caller then skips the rest of the probe chain since
    // nothing listens there). Bearer auth is sent when configured.
    int HttpGet(int port, const char* path, std::string& body);

    // Runs the probe chain for one port and updates st (hadServer/info).
    void ProbePort(int port, PortState& st);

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

    std::vector<int>                     m_ports;
    std::string                          m_apiKey;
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
