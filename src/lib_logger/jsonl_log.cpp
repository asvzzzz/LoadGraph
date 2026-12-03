#include "jsonl_log.h"

#include "metrics_api.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cctype>
#include <cmath>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

// ============================================================================
// JSONL snapshot writer - see jsonl_log.h for the contract.
// Moved out of console_app.cpp so the GUI can log the same snapshots.
// ============================================================================

// Numeric JSON field, locale- and NaN-safe:
//  - a non-finite value (a driver can hand out NaN where -1 was expected)
//    would make std::to_string emit "nan"/"inf" and invalidate the whole
//    file for JSON.parse consumers, so it becomes 0, matching the
//    SafeDouble policy of the HTTP endpoint;
//  - std::to_string follows the C locale: in a comma-decimal locale it would
//    print "3,14". snprintf is equally locale-driven, so any comma that
//    slips in is replaced with a dot.
static std::string Num(double v)
{
    if (!std::isfinite(v)) v = 0.0;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3f", v);
    for (char* c = buf; *c; ++c)
        if (*c == ',') *c = '.';
    return buf;
}

// Minimal JSON string escaper for externally-sourced text (model names,
// process paths): quotes/backslashes escaped, control bytes replaced.
static std::string Esc(const std::string& s)
{
    std::string r;
    r.reserve(s.size() + 8);
    for (char c : s)
    {
        if (c == '"' || c == '\\') { r += '\\'; r += c; }
        else if (static_cast<unsigned char>(c) < 0x20) r += ' ';
        else r += c;
    }
    return r;
}

// GPU load classification - determine workload type from utilization patterns.
// Returns descriptive string for the "type" field.
static std::string ClassifyGpuLoad(double load, double temp, double power, double fanPct)
{
    // load < 0 means the driver does not report the utilization of this card
    // (an Intel/AMD card without PMU counters, see GpuMetrics::loadPercent).
    // Guessing "idle" from that would be wrong - a card drawing 200 W while its
    // utilization is unreadable is not idle - so the type is reported as such.
    if (load < 0.0)
        return "unknown";
    // High load + high temperature + high power = compute-intensive (LLM inference, rendering)
    if (load > 80.0 && temp > 65.0 && power > 50.0)
        return "compute";
    // Moderate load with variable patterns = general purpose
    if (load > 20.0)
        return "mixed";
    // Very low load = idle or light task
    if (load < 5.0)
        return "idle";
    // Medium load with cooling activity = sustained workload
    if (fanPct > 50.0)
        return "sustained";
    return "light";
}

// Path of the active log; empty = disabled. Set from the main thread, read by
// the writer timer - guarded so a future config change cannot race.
static std::string s_path;
static std::mutex   s_pathMtx;

// Cleared after the first successful write of this run. Only touched by
// the single writer thread, atomic keeps it race-free by construction.
static std::atomic<bool> s_freshWrite{true};

// 5 s throttle anchor. Updated on every write ATTEMPT (not only success)
// so a broken path cannot turn into a fopen retry storm.
static std::chrono::steady_clock::time_point s_lastWrite{};

void JsonlLogSetPath(const std::string& path)
{
    std::lock_guard<std::mutex> lock(s_pathMtx);
    s_path = path;
    s_freshWrite.store(true);
    // First snapshot becomes due 5 s after startup, matching the previous
    // console behavior (no partial-metrics line at launch).
    s_lastWrite = std::chrono::steady_clock::now();
}

void JsonlLogSnapshot(const CpuData& cpu, const RamData& ram,
                      const std::vector<GpuData>& gpus)
{
    std::string path;
    {
        std::lock_guard<std::mutex> lock(s_pathMtx);
        if (s_path.empty()) return;
        const auto nowT = std::chrono::steady_clock::now();
        if (nowT - s_lastWrite < std::chrono::seconds(5)) return;
        s_lastWrite = nowT;
        path = s_path;
    }

    // Get current timestamp. Local time, no UTC designator: the value is
    // what the wall clock shows, "Z" would falsely claim UTC. system_clock
    // (not the steady_clock used for throttling) is the wall-clock source.
    const auto sysNow = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(sysNow);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        sysNow.time_since_epoch()) % 1000;
    char timeBuf[64];
    struct tm tm_info{};
    bool timeOk = false;
#ifdef PLATFORM_WINDOWS
    timeOk = (localtime_s(&tm_info, &time_t_now) == 0);
#else
    timeOk = (localtime_r(&time_t_now, &tm_info) != nullptr);
#endif
    if (!timeOk || strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%dT%H:%M:%S", &tm_info) == 0)
    {
        // Never print a buffer built from an uninitialized struct tm.
        std::snprintf(timeBuf, sizeof(timeBuf), "1970-01-01T00:00:00");
    }
    std::string timestamp = std::string(timeBuf) + "." + std::to_string(ms.count());

    // Build JSON manually to avoid dependency on JSON library.
    std::string json;
    json += "{\"timestamp\":\"" + timestamp + "\",";
    json += "\"cpu\":{\"load\":" + Num(cpu.loadPercent) + ",";
    json += "\"temp\":" + Num(cpu.temperature) + ",";
    json += "\"fan\":" + std::to_string(cpu.fanRpm) + ",";
    json += "\"power\":" + Num(cpu.powerWatts) + ",";
    json += "\"tdp\":" + Num(cpu.tdpWatts) + "},";
    json += "\"ram\":{\"load\":" + Num(ram.loadPercent) + ",";
    json += "\"total\":" + Num(static_cast<double>(ram.totalBytes) / (1024.0*1024*1024)) + ",";
    // free > total (inconsistent counters) would wrap the unsigned difference
    // into an astronomically large number - same guard as the HTTP endpoint.
    json += "\"used\":" + Num((ram.freeBytes < ram.totalBytes
              ? ram.totalBytes - ram.freeBytes : static_cast<uint64_t>(0))
              / (1024.0*1024*1024)) + "},";
    json += "\"gpus\":[";

    for (size_t i = 0; i < gpus.size(); ++i)
    {
        const auto& g = gpus[i];
        std::string loadType = ClassifyGpuLoad(g.loadPercent, g.temperature, g.powerWatts, g.fanPercent);
        if (i > 0) json += ",";
        json += "{\"idx\":" + std::to_string(i) + ",";
        json += "\"load\":" + Num(g.loadPercent) + ",";
        json += "\"temp\":" + Num(g.temperature) + ",";
        json += "\"fan\":" + std::to_string(g.fanRpm) + ",";
        json += "\"power\":" + Num(g.powerWatts) + ",";
        json += "\"vram_total\":" + Num(static_cast<double>(g.vramTotalBytes) / (1024.0*1024*1024)) + ",";
        json += "\"vram_used\":" + Num(static_cast<double>(g.vramUsedBytes) / (1024.0*1024*1024)) + ",";
        json += "\"cuda_index\":" + std::to_string(g.cudaIndex) + ",";
        json += "\"type\":\"" + loadType + "\"}";
    }

    // Local LLM servers (tokens/s) - only when any is currently answering.
    json += "],\"llm\":[";
    const std::vector<LlmData> llms = MetricsGetLlm();
    for (size_t i = 0; i < llms.size(); ++i)
    {
        const LlmData& l = llms[i];
        if (i > 0) json += ",";
        // Model names and process paths come from outside: escape them the
        // same way the HTTP endpoint does, a quote in a path must not break
        // the JSONL line.
        json += "{\"kind\":\"" + l.kind + "\",";
        json += "\"port\":" + std::to_string(l.port) + ",";
        json += "\"model\":\"" + Esc(l.model) + "\",";
        json += "\"models\":" + std::to_string(l.modelCount) + ",";
        json += "\"gen\":" + Num(l.genTokPerSec) + ",";
        json += "\"prompt\":" + Num(l.promptTokPerSec) + ",";
        json += "\"ctx\":" + std::to_string(l.nCtx) + ",";
        json += "\"ctx_used\":" + std::to_string(l.ctxUsed) + ",";
        json += "\"slots_busy\":" + std::to_string(l.slotsBusy) + ",";
        json += "\"slots_total\":" + std::to_string(l.slotsTotal) + ",";
        json += "\"pid\":" + std::to_string(l.pid) + ",";
        json += "\"gpu\":" + Num(l.gpuPct) + ",";
        json += "\"vram\":" + Num(static_cast<double>(l.vramBytes) / (1024.0*1024*1024)) + ",";
        json += "\"proc\":\"" + Esc(l.procName) + "\"}";
    }

    json += "]}";

    // Write to file: the first snapshot of this run truncates it, the rest
    // append. The fresh flag is cleared only after a successful write, so a
    // failed open does not turn the next attempt into an append over the old
    // file of the previous run.
    const bool fresh = s_freshWrite.load();
    FILE* fp = nullptr;
#ifdef PLATFORM_WINDOWS
    fopen_s(&fp, path.c_str(), fresh ? "w" : "a");
#else
    fp = fopen(path.c_str(), fresh ? "w" : "a");
#endif
    if (fp)
    {
        fprintf(fp, "%s\n", json.c_str());
        fclose(fp);
        s_freshWrite.store(false);
    }
}
