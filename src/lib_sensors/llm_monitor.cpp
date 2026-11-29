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
#include <mutex>

#ifdef PLATFORM_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#endif

// Response body cap for one probe request. The largest legitimate answer is a
// /metrics dump of a busy server; anything past the cap is truncated and the
// gauges are near the top of the text anyway.
static const size_t kHttpMaxBody   = 256 * 1024;
static const int    kConnectMs     = 300;   // TCP connect timeout (loopback)
static const int    kIoMs          = 400;   // send/recv inactivity timeout
static const long long kTtlLiveMs  = 3000;  // refresh interval for a found server
static const long long kTtlDeadMs  = 30000; // retry interval for a silent port

// ============================================================================
// Small text helpers (Prometheus line scan, tolerant JSON lookup).
// ============================================================================

// Reads a Prometheus gauge: a line that starts exactly with `name` followed
// by whitespace, then strtod on the value. The name is an exact token
// ("llamacpp:predicted_tokens_seconds" must not match a longer suffixed key),
// so the character after the name has to be a space or a tab.
static bool ParsePromGauge(const std::string& text, const char* name, double& out)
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

LlmMonitor::LlmMonitor(std::vector<int> ports, std::string apiKey)
    : m_ports(std::move(ports)), m_apiKey(std::move(apiKey))
{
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

    for (const int port : m_ports)
    {
        PortState& st = m_state[port];
        const long long ttl = st.hadServer ? kTtlLiveMs : kTtlDeadMs;
        if (st.lastProbeMs == 0 || nowMs - st.lastProbeMs >= ttl)
        {
            st.lastProbeMs = nowMs;
            ProbePort(port, st);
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

    std::lock_guard<std::mutex> lock(m_mutex);
    m_metrics = std::move(res);
}

int LlmMonitor::HttpGet(int port, const char* path, std::string& body)
{
    body.clear();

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
    if (!m_apiKey.empty())
    {
        // The key length is capped by the config parser (128 chars); reject
        // anything with control characters so it cannot inject headers.
        bool keyOk = true;
        for (char c : m_apiKey)
            if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f) { keyOk = false; break; }
        if (keyOk)
        {
            req += "Authorization: Bearer ";
            req += m_apiKey;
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

        // Accept only HTTP/1.x 200 and strip the headers.
        if (raw.compare(0, 7, "HTTP/1.") == 0)
        {
            const size_t sep = raw.find("\r\n\r\n");
            if (sep != std::string::npos)
            {
                const std::string status(raw, 9, 3);
                if (status == "200")
                {
                    body.assign(raw, sep + 4, raw.size() - sep - 4);
                    ok = true;
                }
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

void LlmMonitor::ProbePort(int port, PortState& st)
{
    st.hadServer = false;

    LlmServerMetrics m{};
    m.port = port;
    std::string body;

    int rc = HttpGet(port, "/props", body);
    if (rc < 0)
    {
        // The TCP connect itself failed: nothing listens on this port, so
        // every further GET would fail identically. Ending the chain here
        // keeps a full sweep of dead ports to one attempt per port.
        m.alive = false;
        st.info = std::move(m);
        return;
    }

    // 1. llama.cpp server: GET /props is answered by default; the mutation
    //    flag --props only enables POST. Shape check on the JSON keys, not
    //    on the exact text, mirrors what GPU Task Manager relies on.
    if (rc == 1 &&
        (body.find("model_path") != std::string::npos ||
         body.find("default_generation_settings") != std::string::npos))
    {
        m.kind = "llama-server";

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
            m.modelCount = JsonCount(body2, "\"id\":");

        if (HttpGet(port, "/slots", body2) == 1)
        {
            // "is_processing" occurrences = total slots; the ":true" count
            // tolerates pretty-printed JSON ("is_processing": true).
            const int tot = JsonCount(body2, "\"is_processing\"");
            if (tot > 0) m.slotsTotal = tot;
            m.slotsBusy = JsonCountKeyTrue(body2, "is_processing");
        }

        // Tokens/s only when the server was started with --metrics; without
        // the flag /metrics is a 404 and the fields stay N/A.
        if (HttpGet(port, "/metrics", body2) == 1)
        {
            double g = 0.0;
            if (ParsePromGauge(body2, "llamacpp:predicted_tokens_seconds", g) && g >= 0.0)
                m.genTokPerSec = g;
            if (ParsePromGauge(body2, "llamacpp:prompt_tokens_seconds", g) && g >= 0.0)
                m.promptTokPerSec = g;
        }

        st.hadServer = true;
    }
    else
    {
        // 2. Ollama: GET /api/ps lists loaded models (no throughput exposed).
        rc = HttpGet(port, "/api/ps", body);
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
            rc = HttpGet(port, "/api/v1/models", body);
            if (rc == 1 && body.find("\"models\"") != std::string::npos)
            {
                m.kind = "lmstudio";
                std::string idv;
                const size_t li = body.find("\"loaded_instances\"");
                if (li != std::string::npos)
                {
                    if (JsonFindString(body, "id", idv, li))
                        m.model = idv;
                    m.modelCount = JsonCount(body, "\"loaded_instances\"");
                    long long v = 0;
                    if (JsonFindInt(body, "context_length", v, li) && v >= 0)
                        m.nCtx = static_cast<int>(v);
                }
                st.hadServer = true;
            }
            else if (rc >= 0)
            {
                rc = HttpGet(port, "/api/v0/models", body);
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

    m.alive = st.hadServer;
    st.info = std::move(m);
}

// ============================================================================

LlmMonitor* CreateLlmMonitor()
{
    const AppConfig cfg = LoadAppConfig();
    if (!cfg.llm_enabled) return nullptr;

    // Parse the comma separated port list; reject anything out of range and
    // cap the list so a hand-edited config cannot stall the probe loop.
    std::vector<int> ports;
    const char* p = cfg.llm_ports.c_str();
    while (*p && ports.size() < 12)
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
    if (ports.empty())
    {
        // Compiled defaults: LM Studio (1234), llama.cpp classic (8080) and
        // current llama-server default (9931), Ollama (11434), vLLM and
        // text-generation-webui style ports.
        ports = { 1234, 8080, 8081, 9931, 11434, 5000, 8000 };
    }

    LOGI("LLM monitor: probing loopback ports [%s]", cfg.llm_ports.empty()
         ? "1234,8080,8081,9931,11434,5000,8000 (defaults)"
         : cfg.llm_ports.c_str());
    return new LlmMonitor(std::move(ports), cfg.llm_api_key);
}
