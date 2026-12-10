#ifndef STORAGE_MONITOR_H
#define STORAGE_MONITOR_H

#include "metrics_api.h"
#include <vector>
#include <string>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>

// How long StorageMonitor::Stop() waits for a stuck polling thread before
// reporting it stuck; same rationale as MetricsCollector's bounded shutdown.
static const long long kStorageJoinTimeoutMs = 2000;

// Enumerates the physical disks (name and interface type only) and estimates
// the draw of each device class for the Total Power figure. It never opens a
// disk handle and never queries device state: see the Windows implementation's
// Collect() for why that matters to a machine whose disks spin down when idle.
class StorageMonitor
{
public:
    StorageMonitor() = default;
    virtual ~StorageMonitor() { Stop(); }

    // Get current storage metrics (thread-safe copy).
    std::vector<StorageData> GetMetrics()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_metrics;
    }

    // Start background polling of the disk inventory (60000 ms intervals).
    virtual void Start() = 0;

    // Stop polling thread gracefully - wakes it immediately via cv and waits
    // for its exit at most kStorageJoinTimeoutMs.  True when the thread
    // exited; false when it is stuck inside a WMI/COM call and has been left
    // detached: the caller MUST NOT delete() the object in that case (the
    // stuck thread still runs its member code).  MetricsShutdown leaks it
    // instead; the OS reclaims everything at process exit.
    virtual bool Stop()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        if (!m_started.load())
            return true; // Never started: nothing to reap.
        std::unique_lock<std::mutex> lock(m_mutex);
        const bool done = m_cv.wait_for(lock, std::chrono::milliseconds(kStorageJoinTimeoutMs),
                                        [this] { return m_done; });
        if (done)
            m_started.store(false);
        return done;
    }

protected:
    virtual void Collect() = 0;

    std::vector<StorageData> m_metrics;
    bool m_stop = false;
    std::atomic<bool> m_started{false};  // Start() ran, thread not reaped yet
    bool m_done = false;                 // Poll loop left, set under m_mutex
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_cv;
};

// Platform-specific factory.
StorageMonitor* CreateStorageMonitor();

#endif // STORAGE_MONITOR_H
