#include "cpu_monitor.h"
#include "power_table.h"
#include "platform.h"
#include "logger.h"

#ifdef PLATFORM_LINUX

#include <dirent.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <ctime>
#include <set>
#include <utility>
#include <vector>

// ----------------------------------------------------------------------------
// Linux-specific CPU monitor implementation.
// Uses /proc/stat for load and /sys/class/thermal for temperature.
// ----------------------------------------------------------------------------

namespace
{
    // Parse /proc/stat to get CPU times.
    // Format: cpu  user nice system idle iowait irq softirq steal guest guest_nice
    bool ReadProcStat(double& user, double& nice, double& system, double& idle)
    {
        std::string line;
        if (!ReadFileToString("/proc/stat", line))
            return false;

        std::istringstream iss(line);
        std::string label;
        iss >> label; // "cpu"
        if (label != "cpu") return false;

        double u, n, s, id, iw, irq, sq, st, g, gn;
        iss >> u >> n >> s >> id >> iw >> irq >> sq >> st >> g >> gn;

        user = u;
        nice = n;
        system = s;
        idle = id;
        return true;
    }

    // Average of the per-core "cpu MHz" lines of /proc/cpuinfo, -1.0 when the
    // file carries no such line (ARM does not publish one). This is the
    // frequency the kernel believes the cores run at; measured live on real
    // hardware it moves every second under load. Inside a WSL2 guest the
    // hypervisor presents a constant value there and that is reported as-is.
    double ReadCpuFrequencyMhz()
    {
        std::string content;
        if (!ReadFileToString("/proc/cpuinfo", content))
            return -1.0;

        double sum = 0.0;
        int    n   = 0;
        size_t pos = 0;
        while (pos < content.size())
        {
            const size_t nl  = content.find('\n', pos);
            const size_t end = (nl == std::string::npos) ? content.size() : nl;
            if (end > pos && content.compare(pos, 7, "cpu MHz") == 0)
            {
                const size_t colon = content.find(':', pos);
                if (colon != std::string::npos && colon < end)
                {
                    const double v = strtod(content.c_str() + colon + 1, nullptr);
                    if (v > 0.0)
                    {
                        sum += v;
                        ++n;
                    }
                }
            }
            if (nl == std::string::npos)
                break;
            pos = nl + 1;
        }
        return n > 0 ? sum / static_cast<double>(n) : -1.0;
    }

    // Read CPU temperature from thermal zones.
    // Returns temperature in Celsius, or -1.0 if unavailable.
    double ReadCpuTemperature()
    {
        // Try common thermal zone paths.
        const char* paths[] = {
            "/sys/class/thermal/thermal_zone0/temp",
            "/sys/class/thermal/zones/zone0/temp",
            nullptr
        };

        for (int i = 0; paths[i]; ++i)
        {
            std::string content;
            if (!ReadFileToString(paths[i], content))
                continue;

            // Temperature is in millidegrees Celsius.
            int raw = 0;
            try { raw = std::stoi(content); }
            catch (...) { continue; }

            if (raw < 0) continue;
            return static_cast<double>(raw) / 1000.0;
        }

        return -1.0;
    }

    // ------------------------------------------------------------------------
    // CPU fan through the hwmon class of the Linux kernel.
    //
    // A motherboard monitor chip (Nuvoton NCT677x/NCT679x, ITE IT86xx, Fintek
    // F718xx, Winbond W836xx, SMSC ...) is driven by a kernel driver that
    // publishes its tachometers as /sys/class/hwmon/hwmonN/fanM_input, already
    // decoded into RPM, with an optional fanM_label naming the connector
    // ("CPUFAN", "cpu_fan", "CPU OPT"). Reading those files needs neither root
    // nor port access because the driver owns the chip, which is why this fan
    // source is always on here while the Windows Super I/O probe is opt in.
    // ------------------------------------------------------------------------

    // Tachometer readings outside this range are not plausible: 0 means the
    // input is stopped or unconnected, the upper bound rejects a broken sensor.
    // The GPU hwmon reader uses the same bound.
    constexpr long long kHwmonMaxRpm = 30000;

    // Ticks between two scans while no CPU tachometer was found: the monitor
    // chip driver module can be loaded long after LoadGraph started.
    constexpr int kHwmonRetryTicks = 30;

    // Sorted names of the subdirectories of a sysfs class root. Sorting keeps
    // the channel selection below stable across runs, readdir order is not.
    std::vector<std::string> ListHwmonDirs(const std::string& base)
    {
        std::vector<std::string> out;
        DIR* dir = opendir(base.c_str());
        if (!dir) return out;
        dirent* ent = nullptr;
        while ((ent = readdir(dir)) != nullptr)
        {
            if (ent->d_name[0] == '.') continue;
            out.push_back(ent->d_name);
        }
        closedir(dir);
        std::sort(out.begin(), out.end());
        return out;
    }

    // Reads one numeric sysfs file. Returns false when the file is missing or
    // does not hold a number.
    bool ReadSysfsLong(const std::string& path, long long& value)
    {
        std::string content;
        if (!ReadFileToString(path.c_str(), content)) return false;
        try { value = std::stoll(content); }
        catch (...) { return false; }
        return true;
    }

    // Trims the line ending sysfs appends and folds ASCII letters to lower
    // case, so device names and fan labels can be matched case insensitively.
    std::string NormalizeSysfsText(std::string s)
    {
        const size_t end = s.find_last_not_of(" \t\r\n");
        if (end == std::string::npos) return std::string();
        s.erase(end + 1);
        for (char& c : s)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    }

    // True when the sensors of this hwmon device belong to a board part that is
    // reported elsewhere (a graphics card fan already fills the GPU Fan row) or
    // that never has a fan connector.
    bool IsOtherDeviceHwmon(const std::string& name)
    {
        static const char* kSkip[] = {
            "amdgpu", "radeon", "nouveau", "nvidia", "i915", "drm_hwmon",
            "nvme", "iwlwifi_1", "mlx5_core",
        };
        for (const char* s : kSkip)
            if (name == s) return true;
        return false;
    }

    // True for the driver names of the motherboard monitor chips, which own the
    // CPU fan header. Used when a tachometer channel publishes no label.
    bool IsBoardMonitorHwmon(const std::string& name)
    {
        static const char* kParts[] = {
            "nct", "it8", "f718", "fintek", "w83", "smsc", "sch",
        };
        for (const char* s : kParts)
            if (name.find(s) != std::string::npos) return true;
        return false;
    }

    // Picks the tachometer of the CPU fan header. A channel whose label names
    // the CPU wins, then a channel of a board monitor chip, then any channel
    // that reports a running fan. Channels reading 0 are skipped: an
    // unconnected input also reads 0, so only a running value proves that a
    // fan is attached to the header.
    bool SelectHwmonCpuFan(std::string& pathOut, std::string& sourceOut)
    {
        int bestScore = -1;
        std::string bestPath, bestSource;

        for (const std::string& entry : ListHwmonDirs("/sys/class/hwmon"))
        {
            const std::string dir = "/sys/class/hwmon/" + entry;

            std::string name;
            if (!ReadFileToString((dir + "/name").c_str(), name)) continue;
            name = NormalizeSysfsText(name);
            if (IsOtherDeviceHwmon(name)) continue;

            for (int ch = 1; ch <= 16; ++ch)
            {
                char suffix[24];
                snprintf(suffix, sizeof(suffix), "fan%d_input", ch);
                const std::string input = dir + "/" + suffix;

                long long rpm = 0;
                if (!ReadSysfsLong(input, rpm)) continue;              // no such channel
                if (rpm <= 0 || rpm > kHwmonMaxRpm) continue;          // stopped or absurd

                snprintf(suffix, sizeof(suffix), "fan%d_label", ch);
                std::string label;
                if (ReadFileToString((dir + "/" + suffix).c_str(), label))
                    label = NormalizeSysfsText(label);

                int score = 0;
                if (label.find("cpu") != std::string::npos) score = 2;
                else if (IsBoardMonitorHwmon(name))         score = 1;

                if (score <= bestScore) continue;
                bestScore  = score;
                bestPath   = input;
                bestSource = name + " channel " + std::to_string(ch) +
                             (label.empty() ? std::string(" unlabeled")
                                            : std::string(" label ") + label);
            }
        }

        if (bestScore < 0) return false;
        pathOut   = bestPath;
        sourceOut = bestSource;
        return true;
    }

    // Read CPU name from /proc/cpuinfo.
    std::string ReadCpuName()
    {
        std::string content;
        if (!ReadFileToString("/proc/cpuinfo", content))
            return "";

        std::istringstream iss(content);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.find("model name") == 0)
            {
                auto pos = line.find(':');
                if (pos != std::string::npos)
                    return line.substr(pos + 2); // Skip ": "
            }
        }
        return "";
    }

    // Compute uptime in milliseconds from /proc/uptime.
    uint64_t ReadUptimeMs()
    {
        std::string content;
        if (!ReadFileToString("/proc/uptime", content))
            return 0;

        double seconds = 0.0;
        try { seconds = std::stod(content); }
        catch (...) { return 0; }

        return static_cast<uint64_t>(seconds * 1000.0);
    }

    // Build the "family_model" key from /proc/cpuinfo (e.g. "6_79").
    // Format in the file: "cpu family\t: 6" and "model\t\t: 79".
    std::string ReadCpuFamilyModel()
    {
        std::string content;
        if (!ReadFileToString("/proc/cpuinfo", content))
            return "";

        std::istringstream iss(content);
        std::string line;
        std::string family, model;
        while (std::getline(iss, line))
        {
            if (line.compare(0, 10, "cpu family") == 0)
            {
                auto pos = line.find(':');
                if (pos != std::string::npos)
                    family = line.substr(pos + 1);
            }
            else if (line.compare(0, 5, "model") == 0 &&
                     line.compare(0, 10, "model name") != 0)
            {
                auto pos = line.find(':');
                if (pos != std::string::npos)
                    model = line.substr(pos + 1);
            }
            if (!family.empty() && !model.empty())
                break;
        }

        // Trim whitespace/CR around the captured numbers.
        auto trim = [](std::string& s) {
            size_t b = s.find_first_not_of(" \t\r");
            size_t e = s.find_last_not_of(" \t\r");
            s = (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
        };
        trim(family);
        trim(model);
        if (family.empty() || model.empty())
            return "";
        return family + "_" + model;
    }

    // Count unique physical cores from /proc/cpuinfo ("physical id" + "core id"
    // pairs, one pair per physical core regardless of hyperthreading).
    // Used by the idle-floor power estimate (P_idle scales with core count).
    // Falls back to the logical processor count when the fields are absent
    // (ARM, some VMs/WSL); returns 0 only if /proc/cpuinfo is unreadable.
    uint32_t CountPhysicalCores()
    {
        std::string content;
        if (!ReadFileToString("/proc/cpuinfo", content))
            return 0;

        std::set<std::pair<int, int>> cores;
        int processors = 0;

        std::istringstream iss(content);
        std::string line;
        int physId = -1, coreId = -1;
        while (std::getline(iss, line))
        {
            if (line.empty())
            {
                if (physId >= 0 && coreId >= 0)
                    cores.insert(std::make_pair(physId, coreId));
                physId = coreId = -1;
                continue;
            }

            if (line.compare(0, 9, "processor") == 0)
                ++processors;

            const size_t colon = line.find(':');
            if (colon == std::string::npos)
                continue;

            // Key is everything left of ':', trailing spaces/tabs trimmed.
            std::string key = line.substr(0, colon);
            const size_t keyEnd = key.find_last_not_of(" \t");
            if (keyEnd == std::string::npos)
                continue;
            key.erase(keyEnd + 1);

            const int value = std::atoi(line.c_str() + colon + 1);
            if (key == "physical id")
                physId = value;
            else if (key == "core id")
                coreId = value;
        }
        if (physId >= 0 && coreId >= 0)
            cores.insert(std::make_pair(physId, coreId));

        if (!cores.empty())
            return static_cast<uint32_t>(cores.size());
        return (processors > 0) ? static_cast<uint32_t>(processors) : 0;
    }

} // anonymous namespace

// ----------------------------------------------------------------------------
// CpuMonitor implementation for Linux
// ----------------------------------------------------------------------------

CpuMonitor::CpuMonitor()
{
    LOGI("CPU monitor initializing (Linux /proc path)...");

    // Read CPU name once at startup.
    std::string name = ReadCpuName();
    if (!name.empty())
        strncpy(m_metrics.cpuName, name.c_str(), sizeof(m_metrics.cpuName) - 1);
    LOGI("CPU name: %s", m_metrics.cpuName);

    // Resolve the TDP limit once from the static table via family+model key.
    const std::string famModel = ReadCpuFamilyModel();
    if (!famModel.empty())
    {
        m_metrics.tdpWatts = static_cast<double>(
            PowerTable::GetCpuTdp(famModel.c_str()));
        LOGI("CPU family/model: %s, TDP: %.0f W",
             famModel.c_str(), m_metrics.tdpWatts);
    }
    else
    {
        m_metrics.tdpWatts = 125.0;
        LOGI("CPU family/model unavailable, TDP default: 125 W");
    }

    // Physical core count feeds the idle-floor power estimate (used when the
    // RAPL counter is unavailable, e.g. under WSL2).
    const uint32_t cores = CountPhysicalCores();
    m_coreCount.store(cores, std::memory_order_relaxed);
    LOGI("Physical cores detected: %u", cores);

    // Initial uptime read.
    m_metrics.uptimeMs = ReadUptimeMs();
}

CpuMonitor::~CpuMonitor()
{
}

void CpuMonitor::GetMetrics(CpuMetrics& out)
{
    // Copy fields individually under the lock. We must NOT use a temporary
    // and assign it to `out` because NRVO may alias `tmp` with `out`, causing
    // the destructor of `tmp` (which runs when GetMetrics returns) to free
    // memory that `out` still needs. Copying field-by-field avoids this trap.
    std::lock_guard<std::mutex> lock(m_mutex);
    out.loadPercent   = m_metrics.loadPercent;
    out.temperature   = m_metrics.temperature;
    out.fanRpm        = m_metrics.fanRpm;
    out.uptimeMs      = m_metrics.uptimeMs;
    strncpy(out.cpuName, m_metrics.cpuName, sizeof(out.cpuName) - 1);
    out.powerWatts    = m_metrics.powerWatts;
    out.tdpWatts      = m_metrics.tdpWatts;
    out.freqMhz       = m_metrics.freqMhz;
}

// Read the RAPL energy counter and return package power in watts.
// Returns -1.0 when RAPL is unavailable (WSL2, AMD, root-only perms).
double CpuMonitor::ReadRaplPowerWatts()
{
    if (!m_rapl.opened)
    {
        m_rapl.opened = true;
        const char* paths[] = {
            "/sys/class/powercap/intel-rapl:0/energy_uj",
            "/sys/class/powercap/intel-rapl/intel-rapl:0/energy_uj",
            nullptr
        };
        for (int i = 0; paths[i]; ++i)
        {
            std::string probe;
            if (ReadFileToString(paths[i], probe))
            {
                m_rapl.path  = paths[i];
                m_rapl.valid = true;
                break;
            }
        }
        if (m_rapl.valid)
        {
            // max_energy_range_uj lives next to energy_uj.
            std::string dir = m_rapl.path.substr(0, m_rapl.path.rfind('/'));
            std::string maxContent;
            if (ReadFileToString((dir + "/max_energy_range_uj").c_str(), maxContent))
            {
                try { m_rapl.maxEnergyUj = std::stoll(maxContent); }
                catch (...) { m_rapl.maxEnergyUj = 0; }
            }
            LOGI("RAPL energy counter found: %s", m_rapl.path.c_str());
        }
        else
        {
            LOGI("RAPL unavailable - CPU power uses idle-floor estimate.");
        }
    }
    if (!m_rapl.valid)
        return -1.0;

    std::string content;
    if (!ReadFileToString(m_rapl.path.c_str(), content))
    {
        m_rapl.valid = false; // counter disappeared (module unloaded)
        LOGI("RAPL energy counter became unreadable - disabling.");
        return -1.0;
    }

    long long energyUj = 0;
    try { energyUj = std::stoll(content); }
    catch (...) { return -1.0; }

    const auto now = std::chrono::steady_clock::now();
    const double nowSec =
        std::chrono::duration<double>(now.time_since_epoch()).count();

    double watts = -1.0;
    if (m_rapl.prevTimeSec > 0.0)
    {
        long long dE = energyUj - m_rapl.prevEnergyUj;
        // The 64-bit counter wraps at max_energy_range_uj.
        if (dE < 0 && m_rapl.maxEnergyUj > 0)
            dE += m_rapl.maxEnergyUj;
        const double dt = nowSec - m_rapl.prevTimeSec;
        if (dE >= 0 && dt > 0.1)
            watts = static_cast<double>(dE) / 1000000.0 / dt; // uJ -> J
    }
    m_rapl.prevEnergyUj = energyUj;
    m_rapl.prevTimeSec  = nowSec;
    return watts;
}

// Returns the RPM of the CPU fan tachometer selected in sysfs, or -1 while no
// channel reports a running fan. The channel is chosen on the first call and
// its file is re-read every tick - one small sysfs read is far below the CPU
// budget and keeps the chart live.
int CpuMonitor::ReadHwmonFanRpm()
{
    if (!m_hwmonFan.found)
    {
        if (m_hwmonFan.searched && m_hwmonFan.cooldown > 0)
        {
            --m_hwmonFan.cooldown;
            return -1;
        }

        const bool firstScan = !m_hwmonFan.searched;
        m_hwmonFan.searched  = true;
        m_hwmonFan.cooldown  = kHwmonRetryTicks;

        std::string path, source;
        if (SelectHwmonCpuFan(path, source))
        {
            m_hwmonFan.path   = std::move(path);
            m_hwmonFan.source = std::move(source);
            m_hwmonFan.found  = true;
            LOGI("CPU fan tachometer found: hwmon %s", m_hwmonFan.source.c_str());
        }
        else if (firstScan)
        {
            // Reported once: a machine whose monitor chip has no driver simply
            // has no tachometer to show, and the retry cycle must not repeat
            // that line every 30 s.
            LOGI("No CPU fan tachometer in /sys/class/hwmon - fan speed is N/A.");
        }

        if (!m_hwmonFan.found) return -1;
    }

    long long rpm = 0;
    if (!ReadSysfsLong(m_hwmonFan.path, rpm))
    {
        // The sysfs entry is gone (driver unloaded): drop the selection so the
        // next scan walks the hwmon class again.
        m_hwmonFan.found   = false;
        m_hwmonFan.path.clear();
        m_hwmonFan.cooldown = kHwmonRetryTicks;
        LOGI("CPU fan tachometer %s became unreadable.", m_hwmonFan.source.c_str());
        return -1;
    }

    if (rpm <= 0 || rpm > kHwmonMaxRpm)
        return -1;                     // stopped fan or implausible reading
    return static_cast<int>(rpm);
}

double CpuMonitor::SampleLoad()
{
    double user = 0, nice = 0, system = 0, idle = 0;
    if (!ReadProcStat(user, nice, system, idle))
        return -1.0;

    // Calculate CPU usage since last sample.
    // State lives in class members (m_prevUser etc.) so multiple CpuMonitor
    // instances do not share counters - the old statics were a latent bug.
    if (m_loadFirst)
    {
        m_prevUser  = user;
        m_prevNice  = nice;
        m_prevSystem = system;
        m_prevIdle  = idle;
        m_loadFirst = false;
        return -1.0;
    }

    double dUser = user - m_prevUser;
    double dNice = nice - m_prevNice;
    double dSystem = system - m_prevSystem;
    double dIdle = idle - m_prevIdle;

    m_prevUser  = user;
    m_prevNice  = nice;
    m_prevSystem = system;
    m_prevIdle  = idle;

    double total = dUser + dNice + dSystem + dIdle;
    if (total <= 0.0) return -1.0;

    // CPU usage = (total - idle) / total * 100
    double load = (total - dIdle) / total * 100.0;

    // CPU power: RAPL energy delta when readable, otherwise the idle-floor
    // estimate (plain load x TDP showed ~1 W at idle under WSL2 where RAPL is
    // not exposed). The RAPL file read happens outside the lock (I/O); all
    // m_metrics writes happen under the mutex for GetMetrics().
    {
        double watts = ReadRaplPowerWatts();
        // Exactly 0.0 W over a 1 s window means a stuck/bogus reading -
        // fall back to the estimate instead of drawing a flat zero line.
        const bool real = (watts > 0.0);

        std::lock_guard<std::mutex> lock(m_mutex);
        m_metrics.loadPercent = load;
        if (!real)
        {
            const double tdp = (m_metrics.tdpWatts > 0.0) ? m_metrics.tdpWatts : 125.0;
            watts = PowerTable::EstimateCpuPowerWatts(
                load,
                static_cast<uint32_t>(tdp + 0.5),
                m_coreCount.load(std::memory_order_relaxed));
        }
        m_metrics.powerWatts = watts;
        m_powerReal.store(real, std::memory_order_relaxed);
    }

    return load;
}

void CpuMonitor::QueryCpuName()
{
    // Already read in constructor on Linux.
}

void CpuMonitor::Collect()
{
    // CPU load: /proc/stat delta. SampleLoad writes loadPercent and powerWatts
    // into m_metrics under its own lock - called here so the delta is single-threaded.
    (void)SampleLoad();

    const uint64_t uptimeMs = ReadUptimeMs();

    // Temperature: availability is probed once (guarded); after a successful
    // probe the sysfs value is re-read every tick - a file read is cheap and
    // keeps the graph live (the previous one-shot read froze it at the value
    // from startup). A failed re-read keeps the last known value.
    double temp = -1.0;
    bool   probe = false;
    if (!m_wmiTried)
    {
        m_wmiTried = true;
        temp = ReadCpuTemperature();
        m_wmiOk = (temp >= 0.0);
        probe = true;
    }
    else if (m_wmiOk)
    {
        temp = ReadCpuTemperature();
    }

    // CPU fan: tachometer of the CPU header as published by the hwmon driver of
    // the motherboard monitor chip. Always read, no switch and no warning: the
    // kernel driver owns the chip and sysfs reads cannot change anything.
    const int fanRpm = ReadHwmonFanRpm();

    // Effective CPU frequency: the kernel's own per-core view, averaged.
    const double freq = ReadCpuFrequencyMhz();

    // All writes to m_metrics must hold the mutex: GetMetrics() reads it from
    // the GUI thread (data race otherwise).
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_metrics.uptimeMs = uptimeMs;
        if (temp >= 0.0)
            m_metrics.temperature = temp;
        if (fanRpm > 0)
            m_metrics.fanRpm = fanRpm;
        m_metrics.freqMhz = freq;
    }

    if (probe)
    {
        if (m_wmiOk)
            LOGI("CPU temp sensor found: %.1f C", temp);
        else
            LOGI("CPU temp sensor unavailable");
    }
}

#endif // PLATFORM_LINUX
