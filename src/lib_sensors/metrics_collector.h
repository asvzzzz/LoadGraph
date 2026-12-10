#ifndef METRICS_COLLECTOR_H
#define METRICS_COLLECTOR_H

#include <atomic>
#include <mutex>
#include <condition_variable>
#include <vector>

// Base abstract class for all metric collectors.
// Handles polling thread lifecycle and synchronization.
//
// Shutdown contract: the polling thread is detached at Start() and Stop()
// waits for its exit through a completion handshake for at most
// kJoinTimeoutMs.  Stop() returns false when the thread did not exit - it
// is stuck inside a blocking driver or WMI call (ADL, NVML, COM) and will
// die with the process.  In that case the caller MUST NOT delete() the
// collector: the stuck thread is still executing its member code and
// freeing the object underneath it would be use-after-free.  MetricsShutdown
// leaks such collectors instead; the OS reclaims everything at process exit.
class MetricsCollector
{
public:
    virtual ~MetricsCollector() = default;

    // Start background polling at 1000ms intervals.
    void Start();

    // Stop polling thread gracefully.  True when the thread exited within
    // the bounded wait; false when it is stuck in a driver call and has been
    // left detached (do not delete this object in that case).
    bool Stop();

    // True between Start() and the moment PollLoop() leaves its loop.
    bool IsRunning() const;

    // Force a synchronous collection (blocks until done).
    // Must be called only before Start() or after Stop() - calling it while
    // the polling thread is running races on collector-specific state (PDH handles,
    // /proc/stat deltas, NVML device handles).
    void CollectNow() { Collect(); }

protected:
    MetricsCollector() = default;

    std::atomic<bool> m_stopFlag{false};
    std::atomic<bool> m_started{false};   // Start() ran, thread not reaped yet
    std::atomic<bool> m_running{false};   // PollLoop() is inside its loop
    std::atomic<bool> m_done{false};      // PollLoop() left the loop
    std::mutex        m_mutex;

    // Wakes the polling thread immediately on Stop() instead of waiting for
    // the current 1000 ms sleep to finish (keeps shutdown fast).  Also the
    // completion channel: PollLoop() sets m_done under this mutex before its
    // final notify, and Stop() waits on it with a timeout.
    std::mutex        m_wakeMutex;
    std::condition_variable m_wakeCv;

    // Derived classes must implement this to collect metrics.
    virtual void Collect() = 0;

private:
    void PollLoop();
};

#endif // METRICS_COLLECTOR_H
