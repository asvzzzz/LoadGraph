#include "metrics_collector.h"
#include "platform.h"
#include "logger.h"
#include <chrono>
#include <thread>

#ifdef PLATFORM_WINDOWS
#include <windows.h>
#endif

// How long Stop() waits for a polling thread before reporting it stuck.  A
// healthy thread finishes its current Collect() inside one poll interval plus
// one slow driver call, so two seconds are generous; a thread inside a hung
// driver call never gets there, and blocking the UI thread on it is what
// froze window teardown on machines with a misbehaving GPU driver.
static const long long kJoinTimeoutMs = 2000;

void MetricsCollector::PollLoop()
{
    m_running.store(true, std::memory_order_release);
    while (!m_stopFlag.load(std::memory_order_relaxed))
    {
        // Collect metrics (implemented by derived classes).
        Collect();

        // Sleep up to 1000 ms; Stop() notifies the condition variable so the
        // thread wakes immediately instead of waiting out the full interval.
        std::unique_lock<std::mutex> lock(m_wakeMutex);
        m_wakeCv.wait_for(lock, std::chrono::milliseconds(1000), [this] {
            return m_stopFlag.load(std::memory_order_relaxed);
        });
    }
    m_running.store(false, std::memory_order_release);
    // Completion handshake for Stop(): m_done is set under the wake mutex so
    // a waiting Stop() cannot miss it between the timeout and the notify.
    {
        std::lock_guard<std::mutex> lock(m_wakeMutex);
        m_done.store(true, std::memory_order_release);
    }
    m_wakeCv.notify_all();
}

void MetricsCollector::Start()
{
    bool expected = false;
    if (!m_started.compare_exchange_strong(expected, true))
        return; // Already running.
    m_done.store(false, std::memory_order_release);
    m_stopFlag.store(false, std::memory_order_relaxed);
    // Detached on purpose: Stop() reaps the thread through the m_done
    // handshake instead of join(), so a thread stuck in a driver call can
    // never block its caller.  MetricsShutdown() leaks the object when Stop()
    // reports it stuck, so the detached thread always finds its object alive.
    std::thread(&MetricsCollector::PollLoop, this).detach();
}

bool MetricsCollector::Stop()
{
    {
        std::lock_guard<std::mutex> lock(m_wakeMutex);
        m_stopFlag.store(true, std::memory_order_release);
    }
    m_wakeCv.notify_all();
    if (!m_started.load(std::memory_order_acquire))
        return true; // Never started: nothing to reap.

    std::unique_lock<std::mutex> lock(m_wakeMutex);
    const bool done = m_wakeCv.wait_for(lock, std::chrono::milliseconds(kJoinTimeoutMs),
                                        [this] {
                                            return m_done.load(std::memory_order_acquire);
                                        });
    if (done)
    {
        m_started.store(false, std::memory_order_release);
        return true;
    }
    // The thread is still inside Collect(): a blocking driver or WMI call.
    // The object stays alive (detached thread, leaked by MetricsShutdown) and
    // dies with the process; reporting false tells the caller not to delete.
    LOGE("collector: poll thread stuck in a driver call after %lld ms, left detached",
         kJoinTimeoutMs);
    return false;
}

bool MetricsCollector::IsRunning() const
{
    return m_running.load(std::memory_order_acquire);
}

// Derived classes must implement this method.
void MetricsCollector::Collect()
{
    // Abstract - implemented by CPU/RAM/GPU subclasses.
}
