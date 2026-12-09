#include "platform.h"
#include "app_config.h"
#include "logger.h"

#include <cstring>   // strncmp, strlen, strncpy
#include <cstdlib>   // strtod
#include <cmath>     // std::isfinite
#include <filesystem>
#include <fstream>
#ifdef PLATFORM_WINDOWS
#include <windows.h>
#else
#include <unistd.h>   // getpid for the unique tmp file name
#endif

// ---------------------------------------------------------------------------
// Minimal JSON parser / emitter - no external dependencies.
// Only handles the subset we actually use: strings, numbers, booleans, objects.
// ---------------------------------------------------------------------------

namespace
{
    // Skip whitespace.
    static void SkipSpaces(const char*& p)
    {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
    }

    // Append a Unicode code point encoded as UTF-8 (used for \u escapes).
    static void AppendUtf8(std::string& out, unsigned cp)
    {
        if (cp < 0x80u)
        {
            out += static_cast<char>(cp);
        }
        else if (cp < 0x800u)
        {
            out += static_cast<char>(0xC0u | (cp >> 6));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        }
        else if (cp < 0x10000u)
        {
            out += static_cast<char>(0xE0u | (cp >> 12));
            out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        }
        else
        {
            out += static_cast<char>(0xF0u | (cp >> 18));
            out += static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
            out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        }
    }

    // Hex digit value, -1 when not a hex character.
    static int HexVal(char c)
    {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    // Read a JSON string (assumes leading " is already consumed).
    static bool ReadJsonString(const char*& p, std::string& out)
    {
        out.clear();
        if (*p != '"') return false;
        ++p;
        while (*p && *p != '"')
        {
            if (*p == '\\' && *(p + 1))
            {
                ++p;
                switch (*p)
                {
                    case '"':  out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'n':  out += '\n'; break;
                    case 't':  out += '\t'; break;
                    case 'r':  out += '\r'; break;
                    case 'b':  out += '\b'; break;
                    case 'f':  out += '\f'; break;
                    case 'u':
                    {
                        // \uXXXX -> UTF-8. Without this a password or path
                        // containing an escape round-tripped as literal
                        // "u00e9"-style garbage, silently corrupting the value.
                        unsigned cp = 0;
                        const char* q = p + 1;
                        int i = 0;
                        for (; i < 4; ++i)
                        {
                            const int d = HexVal(*q);
                            if (d < 0) break;
                            cp = cp * 16u + static_cast<unsigned>(d);
                            ++q;
                        }
                        if (i == 4)
                        {
                            // Combine a surrogate pair into one code point.
                            if (cp >= 0xD800u && cp <= 0xDBFFu &&
                                q[0] == '\\' && q[1] == 'u')
                            {
                                unsigned lo = 0;
                                const char* r = q + 2;
                                int j = 0;
                                for (; j < 4; ++j)
                                {
                                    const int d = HexVal(*r);
                                    if (d < 0) break;
                                    lo = lo * 16u + static_cast<unsigned>(d);
                                    ++r;
                                }
                                if (j == 4 && lo >= 0xDC00u && lo <= 0xDFFFu)
                                {
                                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                                    q = r;
                                }
                            }
                            if (cp >= 0xD800u && cp <= 0xDFFFu)
                                cp = 0xFFFDu;   // unpaired surrogate
                            AppendUtf8(out, cp);
                            p = q - 1;   // the common ++p below lands on q
                        }
                        else
                        {
                            out += 'u';    // malformed escape: keep it literal
                        }
                        break;
                    }
                    default:   out += *p;   break;
                }
            }
            else
            {
                out += *p;
            }
            ++p;
        }
        return (*p == '"') && (++p, true);
    }

    // Read a JSON number (integer or float). Returns false on failure.
    // strtod() itself defines the consumed span: advancing by its end pointer
    // (instead of a hand-written scan) keeps the scanner and the parsed value
    // in sync for partial forms like "1e" or a lone "-".
    static bool ReadJsonNumber(const char*& p, double& out)
    {
        if (*p != '-' && !(*p >= '0' && *p <= '9')) return false;
        char* end = nullptr;
        out = strtod(p, &end);
        if (end == p) return false;
        p = end;
        return true;
    }

    // Read a JSON boolean or null. Returns false on null.
    static bool ReadJsonBool(const char*& p, bool& out)
    {
        if (strncmp(p, "true", 4) == 0)  { p += 4;  out = true;  return true; }
        if (strncmp(p, "false", 5) == 0) { p += 5;  out = false; return true; }
        if (strncmp(p, "null", 4) == 0)  { p += 4;  return false; }
        return false;
    }

    // Skip a malformed or unwanted value in full. Strings are consumed whole
    // (with escape handling), so braces inside a string cannot desync the
    // container depth counter - that desync used to swallow the remainder of
    // the file. Scalars end at the next ',' or '}' of the enclosing object.
    static void SkipValue(const char*& p)
    {
        if (*p == '"')
        {
            std::string dummy;
            ReadJsonString(p, dummy);   // always advances at least past the quote
            return;
        }
        if (*p == '{' || *p == '[')
        {
            int depth = 0;
            while (*p)
            {
                if (*p == '"')
                {
                    std::string dummy;
                    ReadJsonString(p, dummy);
                    continue;
                }
                if (*p == '{' || *p == '[') ++depth;
                else if (*p == '}' || *p == ']') --depth;
                ++p;
                if (depth == 0) break;
            }
            return;
        }
        while (*p && *p != ',' && *p != '}') ++p;
    }

    // Key names that SaveAppConfig re-emits without escaping (view_menu
    // entries): letters, digits, underscore, dash and dot only.
    static bool IsPlainConfigKey(const std::string& k)
    {
        if (k.empty() || k.size() > 64) return false;
        for (char c : k)
        {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            if (!ok) return false;
        }
        return true;
    }

    // Read a boolean value leniently: true/false literals, the "true"/"false"
    // string form, null (stays false); anything else is skipped whole so the
    // outer key loop can continue instead of losing the rest of the file.
    static void ReadBoolLoose(const char*& p, bool& v)
    {
        v = false;
        SkipSpaces(p);
        if (ReadJsonBool(p, v)) return;
        if (*p == '"')
        {
            std::string sv;
            if (ReadJsonString(p, sv))
                v = (sv == "true");
            return;
        }
        SkipValue(p);
    }

    // Emit a JSON string with escaping.
    static std::string EmitJsonString(const std::string& s)
    {
        std::string out = "\"";
        for (char c : s)
        {
            unsigned char uc = static_cast<unsigned char>(c);
            switch (uc)
            {
                case '"':   out += "\\\""; break;
                case '\\':  out += "\\\\"; break;
                case '\b':  out += "\\b";  break;
                case '\f':  out += "\\f";  break;
                case '\n':  out += "\\n";  break;
                case '\r':  out += "\\r";  break;
                case '\t':  out += "\\t";  break;
                default:
                    if (uc < 0x20)
                    { char t[8]; snprintf(t, sizeof(t), "\\u%04x", uc); out += t; }
                    else out += c;
                    break;
            }
        }
        out += '"';
        return out;
    }

    // Emit a JSON number.
    static std::string EmitJsonNumber(double v)
    {
        // Non-finite input must never reach the file (invalid JSON) and the
        // double -> long long comparison is UB outside the integer range.
        if (!std::isfinite(v)) return "0";
        char buf[64];
        if (v >= -1e15 && v <= 1e15 && v == static_cast<long long>(v))
            snprintf(buf, sizeof(buf), "%.0f", v);
        else
            snprintf(buf, sizeof(buf), "%g", v);
        // Locale-proof: a comma decimal separator would break the JSON.
        for (char* c = buf; *c; ++c)
            if (*c == ',') *c = '.';
        return buf;
    }

    // Get the directory containing the running executable.
    // Falls back to cwd on failure.
    static std::string GetExeDir()
    {
#ifdef PLATFORM_WINDOWS
        wchar_t path[MAX_PATH] = {};
        DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
        {
            // std::filesystem::path performs the wide -> narrow conversion the
            // same way the narrow fopen()/ofstream calls expect it. Building a
            // std::string from wchar_t iterators (C4244) truncates every symbol
            // above 0xFF, so a non-ASCII user name produced a broken path.
            std::filesystem::path p(std::wstring(path, n));
            const std::filesystem::path dir = p.parent_path();
            if (!dir.empty())
                return dir.string();
        }
#endif
        try { return std::filesystem::current_path().string(); }
        catch (...) { return "."; }
    }

    // Read entire file into string. Returns false on failure.
    static bool ReadFile(const std::string& path, std::string& out)
    {
        std::error_code ec;
        auto sz = std::filesystem::file_size(path, ec);
        if (ec || sz == 0 || sz > 1024 * 1024) return false;
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        out.resize(static_cast<size_t>(sz));
        f.read(&out[0], static_cast<std::streamsize>(sz));
        return static_cast<size_t>(f.gcount()) == sz;
    }

    // Write string to file atomically (write to tmp then rename).
    static bool WriteFile(const std::string& path, const std::string& content)
    {
        std::error_code ec;
        // Unique per-process tmp name: GUI and TTY writing at the same time
        // must not clobber each other's half-written file.
        const std::string tmp = path + "." + std::to_string(
        #ifdef PLATFORM_WINDOWS
            (unsigned long)GetCurrentProcessId()
        #else
            (unsigned long)getpid()
        #endif
        ) + ".tmp";

        // A pre-created symlink at the tmp path would make ofstream write
        // through it into an arbitrary file owned by this user - drop it first.
        std::filesystem::remove(tmp, ec);

        std::ofstream f(tmp, std::ios::binary);
        if (!f) return false;
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!f.good()) { std::filesystem::remove(tmp, ec); return false; }
        f.close();

        #ifndef PLATFORM_WINDOWS
        // The file holds the dashboard password: limit it to the owner even
        // if the process umask is permissive. rename() then preserves the mode.
        std::filesystem::permissions(tmp,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
            std::filesystem::perm_options::replace, ec);
        #endif

        std::filesystem::rename(tmp, path, ec);
        return !ec;
    }
} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

// Return the per-user config directory for the current platform, created on
// demand. XDG layout on both OS: %USERPROFILE%/.config/loadgraph on Windows,
// $XDG_CONFIG_HOME/loadgraph (default ~/.config/loadgraph) on Linux. Empty
// result means no user directory is available at all.
std::string GetAppConfigDir()
{
#ifdef PLATFORM_WINDOWS
    // Windows: %USERPROFILE%\.config\loadgraph - same layout as on Linux, so
    // one config/log location works for both builds (also inside WSL).
    const char* home = getenv("USERPROFILE");
    if (!home || !home[0]) home = getenv("HOME");
    std::string dir;
    if (home && home[0])
        dir = std::string(home) + "/.config";
    else
        dir = GetExeDir();
    dir += "/loadgraph";
#else
    // Linux: XDG_CONFIG_HOME/loadgraph (default ~/.config/loadgraph).
    const char* xdg = getenv("XDG_CONFIG_HOME");
    std::string dir;
    if (xdg && xdg[0])
        dir = xdg;
    else
    {
        const char* home = getenv("HOME");
        if (home && home[0])
            dir = std::string(home) + "/.config";
    }
    if (dir.empty()) return std::string();
    dir += "/loadgraph";
#endif
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    #ifndef PLATFORM_WINDOWS
    // The directory holds loadgraph.cfg with the dashboard password: owner-only.
    std::filesystem::permissions(dir,
        std::filesystem::perms::owner_all,
        std::filesystem::perm_options::replace, ec);
    #endif
    return dir;
}

// Path of loadgraph.cfg inside the per-user config directory.
static std::string GetConfigPath()
{
    const std::string dir = GetAppConfigDir();
    if (dir.empty()) return "./loadgraph.cfg";
    return dir + "/loadgraph.cfg";
}

AppConfig LoadAppConfig()
{
    AppConfig cfg;

    const std::string path = GetConfigPath();

    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
    {
        // Create default config file.
        SaveAppConfig(cfg);
        LOGI("Created default loadgraph.cfg");
        return cfg;
    }

    std::string data;
    if (!ReadFile(path, data))
    {
        LOGE("Failed to read loadgraph.cfg, using defaults");
        return cfg;
    }


    // An embedded NUL byte would silently truncate the c_str()-based parse:
    // replace NULs with spaces so the JSON structure keeps its shape.
    if (data.find('\0') != std::string::npos)
    {
        LOGE("loadgraph.cfg: NUL byte(s) inside file, replaced with spaces");
        for (char& c : data)
            if (c == '\0') c = ' ';
    }

    // A UTF-8 byte order mark is what several Windows editors add by default. It
    // is not part of the JSON, and a file that is otherwise perfectly valid used
    // to fail here with "expected {", which silently loses every setting at once
    // (the application then runs on defaults: no HTTP server, no fan probe).
    // Skip it and say so in the log.
    if (data.size() >= 3 &&
        static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB &&
        static_cast<unsigned char>(data[2]) == 0xBF)
    {
        LOGI("loadgraph.cfg: UTF-8 BOM skipped");
        data.erase(0, 3);
    }

    // Parse top-level object.
    const char* p = data.c_str();
    SkipSpaces(p);
    if (*p != '{') { LOGE("loadgraph.cfg: expected {"); return cfg; }
    ++p;

    while (*p && *p != '}')
    {
        SkipSpaces(p);
        if (*p == ',') { ++p; continue; }
        if (*p == '}') break;

        std::string key;
        if (!ReadJsonString(p, key)) break;

        SkipSpaces(p);
        if (*p != ':') break;
        ++p;
        SkipSpaces(p);

        // Parse value based on key. A value the branch cannot consume is
        // skipped WHOLE (SkipValue) so the remaining keys of the file still
        // parse - previously the loop desynced and broke out, silently
        // discarding everything after the first malformed value.
        if (key == "http_port")
        {
            double v = 0.0;
            if (!ReadJsonNumber(p, v)) SkipValue(p);
            else if (v >= 1 && v <= 65535)
                cfg.http_port = static_cast<int>(v);
        }
        else if (key == "http_bind")
        {
            // Listen interface: "all", "localhost"/"loopback" or a dotted
            // IPv4 address. Length-capped; the server validates the value.
            std::string v;
            if (!ReadJsonString(p, v)) SkipValue(p);
            else if (v.size() <= 64)
                cfg.http_bind = v;
        }
        else if (key == "http_enabled")
        {
            ReadBoolLoose(p, cfg.http_enabled);
        }
        else if (key == "log_file")
        {
            ReadBoolLoose(p, cfg.log_file);
        }
        else if (key == "superio_fan")
        {
            ReadBoolLoose(p, cfg.superio_fan);
        }
        else if (key == "superio_fan_channel")
        {
            // 0 = auto, 1..7 = pin FAN1..FAN7.
            double v = 0.0;
            if (!ReadJsonNumber(p, v)) SkipValue(p);
            else if (v >= 0 && v <= 7)
                cfg.superio_fan_channel = static_cast<int>(v);
        }
        else if (key == "superio_warn_ok")
        {
            // Set by the View menu once the user confirmed the one time
            // notice about direct port access.
            ReadBoolLoose(p, cfg.superio_warn_ok);
        }
        else if (key == "http_user")
        {
            // Auth login, length-capped. An explicit empty string in the
            // file disables auth; a missing key keeps the default.
            std::string v;
            if (!ReadJsonString(p, v)) SkipValue(p);
            else if (v.size() <= 128)
                cfg.http_user = v;
        }
        else if (key == "http_pass")
        {
            // Auth password: any string up to 128 chars (empty = no auth).
            std::string v;
            if (!ReadJsonString(p, v)) SkipValue(p);
            else if (v.size() <= 128)
                cfg.http_pass = v;
        }
        else if (key == "http_auth")
        {
            ReadBoolLoose(p, cfg.http_auth);
        }
        else if (key == "http_hosts")
        {
            // Extra Host names for the rebinding guard, length-capped.
            std::string v;
            if (!ReadJsonString(p, v)) SkipValue(p);
            else if (v.size() <= 512)
                cfg.http_hosts = v;
        }
        else if (key == "http_log")
        {
            ReadBoolLoose(p, cfg.http_log);
        }
        else if (key == "llm_enabled")
        {
            ReadBoolLoose(p, cfg.llm_enabled);
        }
        else if (key == "llm_ports")
        {
            // Comma separated loopback port list, length-capped.
            std::string v;
            if (!ReadJsonString(p, v)) SkipValue(p);
            else if (v.size() <= 128)
                cfg.llm_ports = v;
        }
        else if (key == "llm_api_key")
        {
            // Bearer token(s) for auth-protected servers: a bare global key
            // or "PORT:KEY" entries, comma separated; length-capped.
            std::string v;
            if (!ReadJsonString(p, v)) SkipValue(p);
            else if (v.size() <= 512)
                cfg.llm_api_key = v;
        }
        else if (key == "llm_auto")
        {
            ReadBoolLoose(p, cfg.llm_auto);
        }
        else if (key == "window_x")
        {
            double v = 0.0;
            if (!ReadJsonNumber(p, v)) SkipValue(p);
            else if (v >= -32000 && v <= 32000)
                cfg.window_x = static_cast<int>(v);
        }
        else if (key == "window_y")
        {
            double v = 0.0;
            if (!ReadJsonNumber(p, v)) SkipValue(p);
            else if (v >= -32000 && v <= 32000)
                cfg.window_y = static_cast<int>(v);
        }
        else if (key == "window_w")
        {
            double v = 0.0;
            if (!ReadJsonNumber(p, v)) SkipValue(p);
            else if (v >= 0 && v <= 10000)
                cfg.window_w = static_cast<int>(v);
        }
        else if (key == "window_h")
        {
            double v = 0.0;
            if (!ReadJsonNumber(p, v)) SkipValue(p);
            else if (v >= 0 && v <= 10000)
                cfg.window_h = static_cast<int>(v);
        }
        else if (key == "colors")
        {
            // Parse inner object. On a malformed entry the inner loop aborts
            // and the WHOLE object is re-skipped from its opening brace, so
            // the keys that FOLLOW it in the file still get parsed.
            const char* objStart = p;
            bool abort = false;
            if (*p != '{') { SkipValue(p); continue; }
            ++p;
            while (*p && *p != '}')
            {
                SkipSpaces(p);
                if (*p == ',') { ++p; continue; }
                if (*p == '}') break;

                std::string ck;
                if (!ReadJsonString(p, ck)) { abort = true; break; }

                SkipSpaces(p);
                if (*p != ':') { abort = true; break; }
                ++p;
                SkipSpaces(p);

                std::string cv;
                if (!ReadJsonString(p, cv)) { abort = true; break; }

                // Validate: must be 6-hex-char color.
                if (cv.size() == 6)
                {
                    bool hexok = true;
                    for (char c : cv)
                    {
                        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
                        { hexok = false; break; }
                    }
                    if (!hexok) continue;
                }
                else
                { continue; } // skip invalid color

                if      (ck == "cpu_load")     cfg.cpu_load_color     = cv;
                else if (ck == "cpu_temp")     cfg.cpu_temp_color     = cv;
                else if (ck == "cpu_power")    cfg.cpu_power_color    = cv;
                else if (ck == "cpu_freq")     cfg.cpu_freq_color     = cv;
                else if (ck == "ram")          cfg.ram_color          = cv;
                else if (ck == "gpu_load")     cfg.gpu_load_color     = cv;
                else if (ck == "gpu_temp")     cfg.gpu_temp_color     = cv;
                else if (ck == "gpu_vram")     cfg.gpu_vram_color     = cv;
                else if (ck == "gpu_fan")      cfg.gpu_fan_color      = cv;
                else if (ck == "gpu_freq")     cfg.gpu_freq_color     = cv;
                else if (ck == "gpu_memfreq")  cfg.gpu_memfreq_color  = cv;
                else if (ck == "gpu_power")    cfg.gpu_power_color    = cv;
                else if (ck == "total_power")  cfg.total_power_color  = cv;
                else if (ck == "cpu_name")     cfg.cpu_name_color     = cv;
                else if (ck == "gpu_name")     cfg.gpu_name_color     = cv;
                else if (ck == "llm")          cfg.llm_color          = cv;
            }
            if (abort) { p = objStart; SkipValue(p); }
            else if (*p == '}') ++p;
        }
        else if (key == "backgrounds")
        {
            // Same recovery strategy as "colors": abort the inner loop and
            // skip the whole object so later top-level keys survive.
            const char* objStart = p;
            bool abort = false;
            if (*p != '{') { SkipValue(p); continue; }
            ++p;
            while (*p && *p != '}')
            {
                SkipSpaces(p);
                if (*p == ',') { ++p; continue; }
                if (*p == '}') break;

                std::string ck;
                if (!ReadJsonString(p, ck)) { abort = true; break; }

                SkipSpaces(p);
                if (*p != ':') { abort = true; break; }
                ++p;
                SkipSpaces(p);

                std::string cv;
                if (!ReadJsonString(p, cv)) { abort = true; break; }

                if (cv.size() == 6)
                {
                    bool hexok = true;
                    for (char c : cv)
                    {
                        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
                        { hexok = false; break; }
                    }
                    if (!hexok) continue;
                }
                else { continue; }

                if      (ck == "page")       cfg.page_bg_color      = cv;
                else if (ck == "section")    cfg.section_bg_color   = cv;
                else if (ck == "chart")      cfg.chart_bg_color     = cv;
            }
            if (abort) { p = objStart; SkipValue(p); }
            else if (*p == '}') ++p;
        }
        else if (key == "view_menu")
        {
            // Parse view menu visibility state: {"cpu_load":true,"ram":false,...}
            // Keys are validated here because SaveAppConfig writes them back
            // verbatim: a hand-edited key containing a quote or a brace would
            // otherwise inject arbitrary extra entries on the next save.
            const char* objStart = p;
            bool abort = false;
            if (*p != '{') { SkipValue(p); continue; }
            ++p;
            while (*p && *p != '}')
            {
                SkipSpaces(p);
                if (*p == ',') { ++p; continue; }
                if (*p == '}') break;

                std::string ck;
                if (!ReadJsonString(p, ck)) { abort = true; break; }

                SkipSpaces(p);
                if (*p != ':') { abort = true; break; }
                ++p;
                SkipSpaces(p);

                bool cv = false;
                ReadBoolLoose(p, cv);
                if (IsPlainConfigKey(ck))
                    cfg.view_menu[ck] = cv;
            }
            if (abort) { p = objStart; SkipValue(p); }
            else if (*p == '}') ++p;
        }
        else
        {
            // Unknown key: consume its value whole, string-aware, so a brace
            // inside a string cannot desync the parser.
            SkipValue(p);
        }
    }

    LOGI("Config: port=%d http=%s log_file=%s win=(%d,%d) sz=%dx%d",
         cfg.http_port, cfg.http_enabled ? "on" : "off",
         cfg.log_file ? "on" : "off",
         cfg.window_x, cfg.window_y, cfg.window_w, cfg.window_h);

    return cfg;
}

void SaveAppConfig(const AppConfig& cfg)
{
    const std::string path = GetConfigPath();

    std::string out;
    out += "{\n";
    out += "  \"http_port\": "   + EmitJsonNumber((double)cfg.http_port)   + ",\n";
    out += "  \"http_enabled\": " + std::string(cfg.http_enabled ? "true" : "false") + ",\n";
    out += "  \"http_bind\": "   + EmitJsonString(cfg.http_bind)   + ",\n";
    out += "  \"http_hosts\": "  + EmitJsonString(cfg.http_hosts)  + ",\n";
    out += "  \"http_user\": "   + EmitJsonString(cfg.http_user)   + ",\n";
    out += "  \"http_pass\": "   + EmitJsonString(cfg.http_pass)   + ",\n";
    out += "  \"http_auth\": "   + std::string(cfg.http_auth ? "true" : "false") + ",\n";
    out += "  \"http_log\": "    + std::string(cfg.http_log  ? "true" : "false") + ",\n";
    out += "  \"llm_enabled\": " + std::string(cfg.llm_enabled ? "true" : "false") + ",\n";
    out += "  \"llm_ports\": "   + EmitJsonString(cfg.llm_ports)   + ",\n";
    out += "  \"llm_api_key\": " + EmitJsonString(cfg.llm_api_key) + ",\n";
    out += "  \"llm_auto\": " + std::string(cfg.llm_auto ? "true" : "false") + ",\n";
    out += "  \"log_file\": "    + std::string(cfg.log_file     ? "true"  : "false") + ",\n";
    out += "  \"superio_fan\": "  + std::string(cfg.superio_fan  ? "true"  : "false") + ",\n";
    out += "  \"superio_fan_channel\": " + EmitJsonNumber((double)cfg.superio_fan_channel) + ",\n";
    out += "  \"superio_warn_ok\": " + std::string(cfg.superio_warn_ok ? "true" : "false") + ",\n";
    out += "  \"window_x\": "    + EmitJsonNumber((double)cfg.window_x)     + ",\n";
    out += "  \"window_y\": "    + EmitJsonNumber((double)cfg.window_y)     + ",\n";
    out += "  \"window_w\": "    + EmitJsonNumber((double)cfg.window_w)     + ",\n";
    out += "  \"window_h\": "    + EmitJsonNumber((double)cfg.window_h)     + ",\n";
    out += "  \"colors\": {\n";
    out += "    \"cpu_load\":     " + EmitJsonString(cfg.cpu_load_color)      + ",\n";
    out += "    \"cpu_temp\":     " + EmitJsonString(cfg.cpu_temp_color)      + ",\n";
    out += "    \"cpu_power\":    " + EmitJsonString(cfg.cpu_power_color)     + ",\n";
    out += "    \"cpu_freq\":     " + EmitJsonString(cfg.cpu_freq_color)      + ",\n";
    out += "    \"ram\":          " + EmitJsonString(cfg.ram_color)           + ",\n";
    out += "    \"gpu_load\":     " + EmitJsonString(cfg.gpu_load_color)      + ",\n";
    out += "    \"gpu_temp\":     " + EmitJsonString(cfg.gpu_temp_color)      + ",\n";
    out += "    \"gpu_vram\":     " + EmitJsonString(cfg.gpu_vram_color)      + ",\n";
    out += "    \"gpu_fan\":      " + EmitJsonString(cfg.gpu_fan_color)       + ",\n";
    out += "    \"gpu_freq\":     " + EmitJsonString(cfg.gpu_freq_color)      + ",\n";
    out += "    \"gpu_memfreq\":  " + EmitJsonString(cfg.gpu_memfreq_color)   + ",\n";
    out += "    \"gpu_power\":    " + EmitJsonString(cfg.gpu_power_color)     + ",\n";
    out += "    \"total_power\":  " + EmitJsonString(cfg.total_power_color)   + ",\n";
    out += "    \"cpu_name\":     " + EmitJsonString(cfg.cpu_name_color)      + ",\n";
    out += "    \"gpu_name\":     " + EmitJsonString(cfg.gpu_name_color)      + ",\n";
    out += "    \"llm\":          " + EmitJsonString(cfg.llm_color)           + "\n";
    out += "  },\n";
    out += "  \"backgrounds\": {\n";
    out += "    \"page\":       " + EmitJsonString(cfg.page_bg_color)       + ",\n";
    out += "    \"section\":    " + EmitJsonString(cfg.section_bg_color)    + ",\n";
    out += "    \"chart\":      " + EmitJsonString(cfg.chart_bg_color)      + "\n";
    out += "  }\n";
    // View menu state. A comma after the previous member is written only when
    // another member actually follows: an object must not end with one, and a
    // loadgraph.cfg that does cannot be read by a strict JSON parser (jq,
    // python -m json.tool, the VS Code language server) even though ours
    // tolerates it.
    if (!cfg.view_menu.empty())
    {
        out += ",\n";
        out += "  \"view_menu\": {\n";
        size_t idx = 0;
        for (const auto& kv : cfg.view_menu)
        {
            out += "    \"" + kv.first + "\": " + std::string(kv.second ? "true" : "false");
            if (++idx < cfg.view_menu.size()) out += ",";
            out += "\n";
        }
        out += "  }\n";
    }
    out += "}\n";

    if (!WriteFile(path, out))
        LOGE("Failed to write loadgraph.cfg");
    else
        LOGI("Saved loadgraph.cfg");
}
