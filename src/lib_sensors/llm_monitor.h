#ifndef LLM_MONITOR_H
#define LLM_MONITOR_H

#include "metrics_collector.h"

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
    };

    // Plain HTTP/1.1 GET over TCP to 127.0.0.1:port (no TLS - all the probe
    // targets are loopback dev servers). Returns 1 on HTTP 200 (body filled,
    // capped), 0 on any other HTTP answer, and -1 when the TCP connect failed
    // (port closed - the caller then skips the rest of the probe chain since
    // nothing listens there). Bearer auth is sent when configured.
    int HttpGet(int port, const char* path, std::string& body);

    // Runs the probe chain for one port and updates st (hadServer/info).
    void ProbePort(int port, PortState& st);

    std::vector<int>                     m_ports;
    std::string                          m_apiKey;
    std::unordered_map<int, PortState>   m_state;

    std::vector<LlmServerMetrics>        m_metrics; // guarded by m_mutex

    // Winsock startup refcount for this module (Windows; no-op on Linux).
    bool                                 m_wsaStarted = false;
};

// Creates the monitor from loadgraph.cfg (llm_enabled, llm_ports,
// llm_api_key). Returns nullptr when the feature is disabled.
LlmMonitor* CreateLlmMonitor();

#endif // LLM_MONITOR_H
