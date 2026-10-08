#include "sampler.h"

#include "collector.h"

#include <utility>

namespace wp {
namespace {

using namespace std::chrono_literals;

// Rates need two samples; the first useful one is taken this soon after a (re)start.
constexpr auto kWarmup = 250ms;

// The UI has not seen `older` (not taken yet, or a withheld baseline) and is about to receive `newer`
// instead: carry over what it would otherwise never see (new groups and users, and static info of
// processes that are still alive).
void carryOver(Snapshot &older, Snapshot &newer)
{
    newer.groups.insert(newer.groups.begin(), std::make_move_iterator(older.groups.begin()),
                        std::make_move_iterator(older.groups.end()));
    newer.users.insert(newer.users.begin(), std::make_move_iterator(older.users.begin()),
                       std::make_move_iterator(older.users.end()));
    auto it = newer.processes.begin();
    for (const ProcessSample &old : older.processes) {
        if (old.info < 0)
            continue;
        while (it != newer.processes.end() && it->pid < old.pid)
            ++it;
        if (it != newer.processes.end() && it->pid == old.pid && it->startTime == old.startTime && it->info < 0) {
            it->info = static_cast<int32_t>(newer.infos.size());
            newer.infos.push_back(std::move(older.infos[static_cast<size_t>(old.info)]));
        }
    }
}

} // namespace

Sampler::Sampler(const Settings &settings, std::function<void()> notify)
    : notify_(std::move(notify))
    , collector_(std::make_unique<Collector>())
    , interval_(settings.interval)
    , kernelThreads_(settings.kernelThreads)
    , gpu_(settings.gpu)
    , gpuMemory_(settings.gpuMemory)
    , thread_([this](std::stop_token stop) { run(stop); })
{
}

Sampler::~Sampler() = default;

std::unique_ptr<Snapshot> Sampler::take()
{
    std::lock_guard lock(mutex_);
    return std::move(ready_);
}

void Sampler::recycle(std::unique_ptr<Snapshot> snapshot)
{
    std::lock_guard lock(mutex_);
    if (!spare_)
        spare_ = std::move(snapshot);
}

void Sampler::setInterval(std::chrono::milliseconds interval)
{
    std::lock_guard lock(mutex_);
    interval_ = interval;
    wake();
}

void Sampler::setVisible(bool visible)
{
    std::lock_guard lock(mutex_);
    if (visible_ != visible) {
        visible_ = visible;
        wake();
    }
}

void Sampler::setKernelThreads(bool show)
{
    std::lock_guard lock(mutex_);
    kernelThreads_ = show;
    wake();
}

void Sampler::setGpu(bool gpu, bool gpuMemory)
{
    std::lock_guard lock(mutex_);
    gpu_ = gpu;
    gpuMemory_ = gpuMemory;
}

void Sampler::refreshNow()
{
    std::lock_guard lock(mutex_);
    refresh_ = true;
    wake();
}

void Sampler::wake()
{
    woken_ = true;
    wakeup_.notify_one();
}

void Sampler::run(std::stop_token stop)
{
    collector_->startHelper();
    bool first = true;
    bool baseline = true;
    std::unique_ptr<Snapshot> withheld;
    std::unique_lock lock(mutex_);
    while (!stop.stop_requested()) {
        const bool refresh = std::exchange(refresh_, false);
        if (!visible_ || (interval_ == 0ms && !refresh)) {
            wakeup_.wait(lock, stop, [this] { return woken_; });
            woken_ = false;
            // Counters went stale while idle, unless this wake-up is a "refresh now" while paused:
            // that one reports rates since the previous sample, like Windows' Task Manager.
            baseline = !refresh_;
            continue;
        }
        const Collector::Options options{kernelThreads_, gpu_, gpuMemory_};
        const auto interval = interval_;
        std::unique_ptr<Snapshot> snapshot = spare_ ? std::move(spare_) : std::make_unique<Snapshot>();
        lock.unlock();

        collector_->collect(*snapshot, options, baseline);
        if (withheld)
            carryOver(*withheld, *snapshot);

        lock.lock();
        if (withheld && !spare_)
            spare_ = std::move(withheld);
        withheld.reset();
        // A baseline has no rates; only the very first one is shown (to fill the list at start-up).
        // The others are withheld, and what they introduced travels on with the next snapshot.
        if (!baseline || first)
            publish(std::move(snapshot));
        else
            withheld = std::move(snapshot);
        const auto delay = baseline ? std::chrono::milliseconds(kWarmup) : interval;
        first = baseline = false;
        if (wakeup_.wait_for(lock, stop, delay, [this] { return woken_; }))
            woken_ = false;
    }
}

void Sampler::publish(std::unique_ptr<Snapshot> snapshot)
{
    if (ready_) { // not taken yet: a notification is already pending
        carryOver(*ready_, *snapshot);
        spare_ = std::move(ready_);
        ready_ = std::move(snapshot);
        return;
    }
    ready_ = std::move(snapshot);
    notify_();
}

} // namespace wp
