#pragma once

// The sampling engine: reads /proc, the privileged helper and the GPU backends into a Snapshot.
// Not thread-safe: created, driven and destroyed by the Sampler thread (the helper it starts lives
// as long as it does).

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
    // `procDir`: where procfs is mounted; the tests pass a directory of recorded processes.
    explicit Collector(const char *procDir = "/proc");
    ~Collector();
    Collector(const Collector &) = delete;
    Collector &operator=(const Collector &) = delete;

    // Samples into `out`. A baseline sample only establishes counters: all rates are zero.
    void collect(Snapshot &out, const SampleOptions &options, bool baseline);

private:
    struct Proc;
    struct Disk {
        std::string name;
        uint64_t ioMs = 0;
        uint64_t sectorsRead = 0;
        uint64_t sectorsWritten = 0;
        bool physical = false;
        std::string mmStat; // zram devices: path of their mm_stat
    };
    struct Interface {
        std::string name;
        uint64_t received = 0; // bytes
        uint64_t sent = 0;
        bool physical = false;
    };

    void sampleCpu(Totals &totals, bool rates);
    void sampleMemory(Totals &totals, System &system);
    void sampleDisks(Totals &totals, System &system, bool rates, double seconds);
    void sampleNetworks(System &system, bool rates, double seconds);
    void sampleCpuFrequency(System &system);
    void listPids();
    bool admit(Proc &p, pid_t pid, bool rates);
    bool refresh(Proc &p);
    bool readStat(Proc &p, procfs::Stat &stat);
    bool stillHiddenThread(const Proc &p);
    void applyStat(Proc &p, const procfs::Stat &stat);
    void readCounters(Proc &p, const procfs::Stat &stat);
    bool ioDue(const Proc &p) const;
    void readIo(Proc &p);
    void recordIo(Proc &p, uint64_t bytes) const;
    void loseIo(Proc &p, int error) const;
    void retire(const Proc &p);
    void classify();
    void examine(Proc &p);
    void resolve(Proc &p);
    bool unitPredates(const Proc &p, uint64_t startTime) const;
    // The application a shared Electron runtime is running, by its command line; 0: none.
    uint32_t electronApp(const Proc &p);
    void sampleDevices(bool gpu, bool gpuMemory);
    void scanDrmFds(Proc &p);
    void readDrmFds(Proc &p);
    void takeFdinfo(Proc &p, int32_t fd, std::string_view fdinfo);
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
    procfs::Fd netdev_;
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
    std::vector<Interface> interfaces_;
    std::vector<procfs::Fd> cpuFrequency_; // scaling_cur_freq of each CPU, opened on first use
    bool cpuFrequencyOpened_ = false;
    std::vector<char> dents_;
    std::vector<char> text_;
    std::vector<Proc *> examined_;  // by the current classify()

    uint64_t cpuBusy_ = 0;
    uint64_t cpuTotal_ = 0;
    int cpus_ = 1;
    uint64_t nsPerTick_ = 10'000'000;
    uint64_t lastNs_ = 0;
    uint64_t nowNs_ = 0;
    uint32_t tick_ = 0;
    bool kernelThreads_ = false;
};

} // namespace wp
