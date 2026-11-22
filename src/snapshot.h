#pragma once

// Data exchanged between the UI and the sampler thread: the options the UI asks for, and one
// Snapshot per refresh back.

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <vector>

namespace wp {

struct SampleOptions {
    bool kernelThreads = false;
    bool gpu = true;        // GPU usage, per process and per device (NVML is loaded only while set)
    bool gpuMemory = false; // per-process GPU memory (extra NVML queries)
    bool cpuFrequency = false; // System::cpuFrequency (one sysfs read per CPU)
};

enum class Section : uint8_t { Apps, Background, System };
inline constexpr int kSectionCount = 3;

enum class GroupKind : uint8_t { App, Service, Kernel };

// Groups are immutable once created; ids are never reused.
struct GroupInfo {
    uint32_t id = 0;
    GroupKind kind = GroupKind::Service;
    Section section = Section::System;
    std::string name;         // empty: named after its first process
    std::string icon;         // icon theme name or absolute path; empty: generic icon
    std::string iconFallback; // tried when `icon` is not in the theme
};

struct ProcessInfo {
    std::string name;
    std::string commandLine;
};

struct UserInfo {
    uid_t uid = 0;
    std::string name; // account name, or the uid when it has none
};

struct ProcessSample {
    pid_t pid = 0;
    uid_t uid = 0;           // real user id
    uint64_t startTime = 0;  // clock ticks after boot; (pid, startTime) identifies a process
    uint32_t group = 0;      // 0: ungrouped
    Section section = Section::System;
    char state = 'R';
    float cpu = 0;           // percent of the whole machine
    float gpu = 0;           // percent of the busiest GPU engine
    uint64_t memory = 0;     // private bytes, resident or swapped out
    uint64_t swap = 0;       // the part of `memory` swapped out
    uint64_t gpuMemory = 0;  // dedicated GPU memory bytes
    double diskRate = -1;    // bytes per second; negative when not readable
    int32_t info = -1;       // index into Snapshot::infos when the static info is new or changed
};

struct Totals {
    float cpu = 0;            // percent busy
    float memory = 0;         // percent in use
    uint64_t memoryTotal = 0; // bytes
    float disk = 0;           // busiest disk, percent of time active
    float gpu = -1;           // busiest GPU engine; negative without a GPU
};

// Per-device figures of the Performance tab. Devices go by their kernel names.
struct DiskSample {
    std::string name;    // "nvme0n1"
    float active = 0;    // percent of time with I/O in flight
    double readRate = 0; // bytes per second
    double writeRate = 0;
};

struct NetworkSample {
    std::string name;       // "wlan0"
    double receiveRate = 0; // bytes per second
    double sendRate = 0;
};

struct GpuSample {
    std::string slot;         // bus address: "0000:03:00.0"
    float busy = 0;           // busiest engine, percent
    uint64_t memoryUsed = 0;  // dedicated memory, bytes
    uint64_t memoryTotal = 0; // 0: not reported
};

struct System {
    uint32_t processes = 0; // those in Snapshot::processes
    uint32_t threads = 0;   // of those processes
    float cpuFrequency = 0; // MHz, mean over all CPUs; 0 when not sampled or not reported
    uint64_t memoryAvailable = 0;
    uint64_t memoryCached = 0; // page cache and buffers
    uint64_t zswap = 0;        // RAM holding compressed swap: the zswap pool...
    uint64_t zram = 0;         // ...and all zram devices
    uint64_t committed = 0;
    uint64_t commitLimit = 0;
    uint64_t swapTotal = 0;
    uint64_t swapFree = 0;
    std::vector<DiskSample> disks;       // physical disks
    std::vector<NetworkSample> networks; // physical interfaces
    std::vector<GpuSample> gpus;
    bool gpusSampled = false; // `gpus` is empty while GPUs are not sampled (see SampleOptions::gpu)

    void clear()
    {
        processes = threads = 0;
        cpuFrequency = 0;
        memoryAvailable = memoryCached = zswap = zram = committed = commitLimit = swapTotal = swapFree = 0;
        disks.clear();
        networks.clear();
        gpus.clear();
        gpusSampled = false;
    }
};

struct Snapshot {
    std::vector<ProcessSample> processes; // ascending pid
    std::vector<ProcessInfo> infos;
    std::vector<GroupInfo> groups;        // created since the previous snapshot
    std::vector<UserInfo> users;          // looked up since the previous snapshot
    Totals totals;
    System system;
    bool helperActive = false;
    bool baseline = false; // counters only: every rate is zero

    void clear()
    {
        processes.clear();
        infos.clear();
        groups.clear();
        users.clear();
        totals = {};
        system.clear();
        helperActive = false;
        baseline = false;
    }
};

} // namespace wp
