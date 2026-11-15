#pragma once

// Runs the Collector on a background thread and hands snapshots to the UI through a one-slot
// mailbox. Snapshot buffers are recycled, so steady-state sampling does not allocate.

#include "snapshot.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace wp {

class Sampler {
public:
    // `notify` runs on the sampling thread whenever the mailbox goes from empty to full.
    Sampler(std::chrono::milliseconds interval, const SampleOptions &options, std::function<void()> notify);
    ~Sampler();
    Sampler(const Sampler &) = delete;
    Sampler &operator=(const Sampler &) = delete;

    std::unique_ptr<Snapshot> take();
    void recycle(std::unique_ptr<Snapshot> snapshot);

    void setInterval(std::chrono::milliseconds interval); // zero pauses
    void setVisible(bool visible);                        // sampling stops while hidden
    void setOptions(const SampleOptions &options);
    void refreshNow();

private:
    void run(const std::stop_token &stop);
    void publish(std::unique_ptr<Snapshot> snapshot);
    void wake();

    std::function<void()> notify_;

    std::mutex mutex_;
    std::condition_variable_any wakeup_;
    std::chrono::milliseconds interval_;
    SampleOptions options_;
    bool visible_ = true;
    bool woken_ = false;
    bool refresh_ = false; // "refresh now" requested
    std::unique_ptr<Snapshot> ready_;
    std::unique_ptr<Snapshot> spare_;

    std::jthread thread_; // last: joined before the members above are destroyed
};

} // namespace wp
