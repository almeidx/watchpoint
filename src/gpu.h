#pragma once

// GPU utilisation per process and per device.
//  - NVIDIA's proprietary driver: NVML, loaded with dlopen so it stays an optional runtime dependency.
//  - Other DRM drivers (amdgpu, i915, xe, ...): per-client engine counters from the fdinfo of
//    descriptors that point at /dev/dri nodes.

#include "procfs.h"
#include "snapshot.h"

#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wp {

class GpuMonitor {
public:
    GpuMonitor();
    ~GpuMonitor();
    GpuMonitor(const GpuMonitor &) = delete;
    GpuMonitor &operator=(const GpuMonitor &) = delete;

    // Loads or unloads NVML (when an NVIDIA GPU is present). NVML start-up is slow and costs ~20 MiB
    // (it initialises libcuda), so it is only kept while GPU figures are wanted.
    void setNvmlEnabled(bool enabled);

    // Whether some DRM device reports per-client statistics through fdinfo.
    bool fdinfoCapable() const { return !drmNodes_.empty(); }
    // Whether a /proc/<pid>/fd link target is one of those devices.
    bool isDrmNode(std::string_view linkTarget) const;

    void begin(uint64_t nowNs);
    enum class Client : uint8_t { None, Idle, Active };
    // Accounts one fdinfo text (its drm-* lines). Active: some engine ran since the client's previous
    // reading, or there is no previous reading yet.
    Client addFdinfo(pid_t pid, std::string_view text);
    // Callers read an idle client's fdinfo at least this often (in begin() ticks); a client unread
    // for several of these periods is forgotten.
    static constexpr uint32_t kIdleReadTicks = 4;
    void sampleNvml(bool memory);
    void end();

    struct Usage {
        pid_t pid;
        float percent;   // busiest engine
        uint64_t memory; // dedicated memory
    };
    const std::vector<Usage> &usage() const { return usage_; } // ascending pid, valid after end()
    float total() const { return total_; }                     // busiest device; negative without a GPU

    // DRM devices, then NVML's while it is loaded; valid after end().
    const std::vector<GpuSample> &devices() const { return deviceUsage_; }

private:
    struct Device {
        std::string pdev;   // PCI slot, as in "drm-pdev"
        procfs::Fd busy;    // amdgpu's gpu_busy_percent
        procfs::Fd vramUsed; // amdgpu's mem_info_vram_used and mem_info_vram_total
        procfs::Fd vramTotal;
        float engineBusy = 0;
    };
    struct Counter {
        uint8_t engine = 0;
        uint64_t value = 0;  // busy ns, or busy cycles when `total` is set
        uint64_t total = 0;  // total cycles (xe)
        uint32_t capacity = 1;
    };
    struct ClientState {
        std::vector<Counter> counters;
        uint64_t lastNs = 0;
        uint32_t seen = 0;
    };
    struct Sample {
        pid_t pid;
        uint8_t device;
        uint8_t engine;
        float percent;
        uint64_t memory;
    };
    struct Nvml;

    static constexpr uint8_t kMemoryEngine = 0xff;
    static constexpr uint8_t kNvmlDeviceBase = 0x40;

    uint8_t engineId(std::string_view name);
    Counter &counter(std::string_view engine);

    std::vector<Device> devices_;
    std::vector<std::string> drmNodes_;
    std::vector<std::string> engines_;
    std::unordered_map<uint64_t, ClientState> clients_;
    std::vector<Counter> parsed_;
    std::vector<Sample> samples_;
    std::vector<Usage> usage_;
    std::vector<GpuSample> deviceUsage_;
    std::unique_ptr<Nvml> nvml_;
    bool nvidiaPresent_ = false;
    bool nvmlFailed_ = false; // not retried every sample
    uint64_t nowNs_ = 0;
    uint32_t tick_ = 0;
    float total_ = -1;
};

} // namespace wp
