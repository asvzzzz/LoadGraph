#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include <map>
#include <string>

// Minimal JSON-like config loader for loadgraph.cfg.
// Stores chart colors, HTTP server port/credentials, window position/size
// and view menu state.
// File is created with defaults if missing.

struct AppConfig
{
    // Chart colors (hex without #).
    std::string cpu_load_color   = "76B900";
    std::string cpu_temp_color   = "00bcd4";
    std::string cpu_power_color  = "ffc107";
    std::string cpu_freq_color   = "e040fb";  // CPU effective frequency chart, MHz
    std::string cpu_name_color   = "00bcd4";  // CPU model name in header
    std::string ram_color        = "AEB4E1";
    std::string gpu_load_color   = "e91e63";
    std::string gpu_temp_color   = "00bcd4";
    std::string gpu_vram_color   = "AEB4E1";
    std::string gpu_name_color   = "76B900";  // GPU title labels (green, matches web dashboard)
    std::string gpu_fan_color    = "3154E1";
    std::string gpu_freq_color   = "ab47bc";  // GPU core clock chart, MHz
    std::string gpu_memfreq_color = "009688"; // GPU VRAM clock chart, MHz
    std::string gpu_power_color  = "ffc107";
    std::string total_power_color = "ff5722";
    std::string llm_color        = "03a9f4";  // LLM tokens/s charts

    // Background colors (hex without #).
    std::string page_bg_color    = "1a1a2e";
    std::string section_bg_color = "16213e";
    std::string chart_bg_color   = "0f3460";

    int     http_port      = 9115;
    bool    http_enabled   = false;

    // Interface the dashboard listens on: "all" (default, INADDR_ANY - the
    // dashboard is reachable from the whole network), "localhost" / "loopback"
    // (127.0.0.1 only) or a concrete dotted IPv4 address.
    std::string http_bind   = "all";

    // Extra Host-header names accepted by the DNS-rebinding guard, comma
    // separated (e.g. "jxjxj.ru,monitor.example.net"). Without this entry the
    // guard accepts only IP literals, "localhost" and dot-free LAN names, so
    // serving the dashboard under your own domain would be a 403. A single
    // "*" accepts any Host (not recommended). Case-insensitive.
    std::string http_hosts;

    // HTTP Basic auth for the web dashboard (RFC 7617). Stored in plaintext
    // in loadgraph.cfg: protect the file via user/profile permissions.
    // Empty http_user disables auth entirely.
    std::string http_user  = "load";
    std::string http_pass  = "graph";

    // Auth on/off switch: false serves the dashboard with no login prompt.
    bool    http_auth      = true;
    // Separate HTTP access log (loadgraph_http.log in the config dir):
    // invalid requests only (no request bytes / 401 / 404) with client
    // IP:port and raw request text. Created lazily on the first event and
    // appended to across restarts, never truncated.
    bool    http_log       = true;
    bool    log_file       = false; // GUI and console (TTY): write loadgraph.jsonl snapshots when true
    bool    superio_fan    = false; // enable Super I/O fan probe via WinRing0
    // Which Super I/O tachometer channel drives the CPU fan chart:
    // 0 = automatic, the first channel that reports a running fan (default);
    // 1..7 = force FAN1..FAN7 (register 0x4C0 + 2*(n-1)). On AIO / water
    // cooling boards the radiator fan tachs often never reach the Super I/O
    // (the pump and fans run on their own controller), so the automatic pick
    // may land on the pump or a chassis tach; the transition log names every
    // channel that changes, and this key pins the intended one.
    int     superio_fan_channel = 0;
    // Local LLM server monitor (tokens/s). The collector runs read-only GET
    // probes against localhost only (llama.cpp /props + /metrics, Ollama
    // /api/ps, LM Studio /api/v1|v0/models) - nothing is ever sent to remote
    // hosts, and no inference endpoint is touched.
    bool    llm_enabled = true;
    // Ports to probe, comma separated ("1234,8080"). Empty means the built-in
    // default list: 1234 (LM Studio), 8080/8081/9931 (llama.cpp server),
    // 11434 (Ollama), 5000/8000 (vLLM / text-generation-webui style).
    std::string llm_ports;
    // Optional Bearer token for servers that demand authentication (the
    // "API key" switch of an LM Studio server). Plaintext like http_pass.
    // Also accepts "PORT:KEY" entries, comma separated ("1234:sk-lm,...")
    // when several auth-protected vendors run at once; port-scoped keys
    // win over the global one on their port.
    std::string llm_api_key;
    // Auto-discovery (default on): every loopback LISTEN socket becomes a
    // probe candidate (servers such as Strata move their API port between
    // runs), and when llm_api_key is empty the key is read from the
    // vendor's own config file (Strata: ~/.strata/data/state.json).
    // llm_ports and llm_api_key stay as manual, additive overrides.
    bool    llm_auto = true;
    // One time notice shown the first time the probe is switched on from the
    // View menu. Set to true once the user confirmed it, so the dialog does
    // not repeat on every start.
    bool    superio_warn_ok = false;
    // Window position and size saved between sessions.
    // (0,0,0,0 means "let OS decide" - default placement).
    int     window_x       = 0;
    int     window_y       = 0;
    int     window_w       = 0;
    int     window_h       = 0;
    // View menu visibility state: key = toggle label, value = visible.
    std::map<std::string, bool> view_menu;
};

// Load config from the per-user config directory (same layout on both OS):
//   Windows: %USERPROFILE%\.config\loadgraph\loadgraph.cfg
//   Linux:   $XDG_CONFIG_HOME/loadgraph/loadgraph.cfg (default ~/.config/...)
// The directory is created on demand; the file is created with defaults if missing.
AppConfig LoadAppConfig();

// Serialize current AppConfig back to loadgraph.cfg (call after user edits).
void SaveAppConfig(const AppConfig& cfg);

// Per-user directory that holds loadgraph.cfg and the log files. Created on
// demand. Returns an empty string only when no user directory could be
// determined, in which case callers should fall back to the current directory.
std::string GetAppConfigDir();

#endif // APP_CONFIG_H
