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
    bool gpu = true;        // per-process GPU usage (NVML is loaded only while set)
    bool gpuMemory = false; // per-process GPU memory (extra NVML queries)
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
    uint64_t memory = 0;     // private resident bytes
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

struct Snapshot {
    std::vector<ProcessSample> processes; // ascending pid
    std::vector<ProcessInfo> infos;
    std::vector<GroupInfo> groups;        // created since the previous snapshot
    std::vector<UserInfo> users;          // looked up since the previous snapshot
    Totals totals;
    bool helperActive = false;

    void clear()
    {
        processes.clear();
        infos.clear();
        groups.clear();
        users.clear();
        totals = {};
        helperActive = false;
    }
};

} // namespace wp
