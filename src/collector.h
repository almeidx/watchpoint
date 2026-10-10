#pragma once

// The sampling engine: reads /proc, the privileged helper and the GPU backends into a Snapshot.
// Not thread-safe; owned and driven by the Sampler thread.

#include "apps.h"
#include "gpu.h"
#include "helperclient.h"
#include "procfs.h"
#include "snapshot.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wp {

class Collector {
public:
    struct Options {
        bool kernelThreads = false;
        bool gpu = true;        // per-process GPU usage (NVML is loaded only while set)
        bool gpuMemory = false; // per-process GPU memory (extra NVML queries)
    };

    Collector();
    ~Collector();
    Collector(const Collector &) = delete;
    Collector &operator=(const Collector &) = delete;

    // Spawns the privileged helper if it is installed; call on the sampling thread.
    void startHelper();

    // Samples into `out`. A baseline sample only establishes counters: all rates are zero.
    void collect(Snapshot &out, const Options &options, bool baseline);

private:
    struct Proc;
    struct Disk {
        std::string name;
        uint64_t ioMs = 0;
        bool physical = false;
    };

    void sampleTotals(Totals &totals, bool rates, double seconds);
    void listPids();
    bool admit(Proc &p, pid_t pid, bool rates, uint64_t now);
    bool refresh(Proc &p, uint64_t now);
    bool stillHiddenThread(const Proc &p);
    void applyStat(Proc &p, const procfs::Stat &stat);
    void readCounters(Proc &p, const procfs::Stat &stat, uint64_t now);
    bool ioDue(const Proc &p) const;
    void readIo(Proc &p, uint64_t now);
    void retire(const Proc &p);
    void classify(uint64_t now);
    void examine(Proc &p);
    void resolve(Proc &p);
    bool joinedLater(const Proc &p);
    uint32_t appOfExecutable(const Proc &p);
    void sampleDevices(const Options &options, bool gpu, uint64_t now);
    void scanDrmFds(Proc &p);
    bool readDrmFds(Proc &p); // whether any client was active
    void onHelperRecord(const helper::Record &record, std::string_view payload);
    void noteUser(uid_t uid);
    void setKernelThreads(bool show);
    void emit(Snapshot &out, bool rates, double seconds, bool gpu);
    Proc *find(pid_t pid);
    uint64_t startNs(uint64_t startTicks) const;

    procfs::Fd proc_;
    procfs::Fd stat_;
    procfs::Fd meminfo_;
    procfs::Fd diskstats_;
    AppRegistry apps_;
    GpuMonitor gpu_;
    HelperClient helper_;

    std::vector<Proc> procs_; // ascending pid
    std::vector<Proc> next_;
    std::vector<pid_t> pids_;
    std::vector<std::pair<pid_t, uint64_t>> reaped_; // (parent pid, I/O bytes of the reaped child)
    std::vector<uid_t> users_;      // ascending: uids whose name was looked up
    std::vector<UserInfo> newUsers_; // looked up since the previous emit()
    std::vector<Disk> disks_;
    std::vector<char> dents_;
    std::vector<char> text_;
    std::vector<Proc *> examined_;  // by the current classify()
    std::vector<uint64_t> oldest_;  // per group: start time of its oldest process
    uint32_t oldestTick_ = 0;

    uint64_t cpuBusy_ = 0;
    uint64_t cpuTotal_ = 0;
    int cpus_ = 1;
    uint64_t nsPerTick_ = 10'000'000;
    uint64_t pageSize_ = 4096;
    uint64_t lastNs_ = 0;
    uint64_t nowNs_ = 0;
    uint32_t tick_ = 0;
    bool kernelThreads_ = false;
};

} // namespace wp
