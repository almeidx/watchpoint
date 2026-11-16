#include "gpu.h"

#include "paths.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <time.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <tuple>
#include <type_traits>

namespace wp {
namespace {

bool isNumber(std::string_view s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// "12 KiB" / "3 MiB" / "4096" (bytes) -> bytes.
uint64_t parseSize(std::string_view value)
{
    uint64_t n = 0;
    if (!procfs::number(value, n))
        return 0;
    procfs::skipBlanks(value);
    if (value.starts_with("KiB"))
        return n << 10;
    if (value.starts_with("MiB"))
        return n << 20;
    if (value.starts_with("GiB"))
        return n << 30;
    return n;
}

// Memory regions that are dedicated to the GPU (as opposed to system memory mapped into it).
bool dedicatedRegion(std::string_view region)
{
    return region.starts_with("vram") || region.starts_with("local");
}

// --- NVML ABI (from nvml.h; the library is loaded at run time) ---------------------------------
using NvmlDevice = struct NvmlDeviceOpaque *;
constexpr int kNvmlSuccess = 0;
constexpr int kNvmlInsufficientSize = 7;
constexpr unsigned long long kNvmlValueNotAvailable = ~0ULL;

struct NvmlUtilization {
    unsigned int gpu;
    unsigned int memory;
};

struct NvmlMemory {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

struct NvmlProcessSample {
    unsigned int pid;
    unsigned long long timeStamp; // CPU timestamp, microseconds
    unsigned int smUtil;
    unsigned int memUtil;
    unsigned int encUtil;
    unsigned int decUtil;
};

struct NvmlProcessInfo {
    unsigned int pid;
    unsigned long long usedGpuMemory;
    unsigned int gpuInstanceId;
    unsigned int computeInstanceId;
};
static_assert(sizeof(NvmlProcessInfo) == 24);

struct NvmlPciInfo {
    char busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busId[32];
};

} // namespace

struct GpuMonitor::Nvml {
    void *library = nullptr;
    int (*shutdown)() = nullptr;
    int (*utilizationRates)(NvmlDevice, NvmlUtilization *) = nullptr;
    int (*memoryInfo)(NvmlDevice, NvmlMemory *) = nullptr;
    int (*encoderUtilization)(NvmlDevice, unsigned int *, unsigned int *) = nullptr;
    int (*decoderUtilization)(NvmlDevice, unsigned int *, unsigned int *) = nullptr;
    int (*processUtilization)(NvmlDevice, NvmlProcessSample *, unsigned int *, unsigned long long) = nullptr;
    int (*graphicsProcesses)(NvmlDevice, unsigned int *, NvmlProcessInfo *) = nullptr;
    int (*computeProcesses)(NvmlDevice, unsigned int *, NvmlProcessInfo *) = nullptr;

    struct Gpu {
        NvmlDevice handle = nullptr;
        std::string slot;
        procfs::Fd runtimeStatus; // PCI runtime PM state: NVML calls would wake a suspended GPU
        unsigned long long lastSeen = 0;
        float busy = 0;
        uint64_t memoryUsed = 0;
        uint64_t memoryTotal = 0;
        // The running-process lists cost ~1 ms per call: refreshed every kMemoryTicks samples.
        std::vector<std::pair<pid_t, uint64_t>> memory;
        uint32_t memoryAge = 0;
    };
    static constexpr uint32_t kMemoryTicks = 3;
    std::vector<Gpu> gpus;
    std::vector<NvmlProcessSample> processSamples = std::vector<NvmlProcessSample>(64);

    ~Nvml()
    {
        if (shutdown)
            shutdown();
        if (library)
            ::dlclose(library); // releases the ~20 MiB libcuda allocated
    }

    bool suspended(const Gpu &gpu) const
    {
        char state[32];
        const ssize_t n = gpu.runtimeStatus ? procfs::reread(gpu.runtimeStatus.get(), state, sizeof state) : 0;
        return n > 0 && std::string_view(state, static_cast<size_t>(n)).starts_with("suspended");
    }

    // Appends (pid, used memory) of one running-process list. NVML has revised its process struct
    // before, so the buffer is oversized: a newer, larger layout cannot write past its end.
    static void readProcesses(int (*list)(NvmlDevice, unsigned int *, NvmlProcessInfo *), NvmlDevice device,
                              std::vector<std::pair<pid_t, uint64_t>> &out)
    {
        static constexpr unsigned int kCapacity = 256;
        static NvmlProcessInfo buffer[kCapacity * 3];
        unsigned int count = kCapacity;
        if (!list || list(device, &count, buffer) != kNvmlSuccess)
            return;
        for (unsigned int i = 0; i < std::min(count, kCapacity); ++i) {
            if (buffer[i].pid != 0 && buffer[i].usedGpuMemory != kNvmlValueNotAvailable)
                out.emplace_back(static_cast<pid_t>(buffer[i].pid), buffer[i].usedGpuMemory);
        }
    }

    // Per-process memory, largest entry per pid (a process using graphics and compute appears in
    // both lists with the same total).
    void refreshMemory(Gpu &gpu) const
    {
        gpu.memory.clear();
        readProcesses(graphicsProcesses, gpu.handle, gpu.memory);
        readProcesses(computeProcesses, gpu.handle, gpu.memory);
        std::sort(gpu.memory.begin(), gpu.memory.end());
        const auto last = std::unique(gpu.memory.rbegin(), gpu.memory.rend(),
                                      [](const auto &a, const auto &b) { return a.first == b.first; });
        gpu.memory.erase(gpu.memory.begin(), last.base());
    }
};

GpuMonitor::GpuMonitor()
{
    DIR *dir = ::opendir("/sys/class/drm");
    if (!dir)
        return;
    while (const dirent *entry = ::readdir(dir)) {
        const std::string_view name = entry->d_name;
        const bool node = (name.starts_with("card") && isNumber(name.substr(4)))
                       || (name.starts_with("renderD") && isNumber(name.substr(7)));
        if (!node)
            continue;
        const std::string link = "/sys/class/drm/" + std::string(name) + "/device";
        const std::string device = paths::realPath(link);
        if (device.empty())
            continue;
        if (paths::baseName(paths::realPath(link + "/driver")) == "nvidia") {
            nvidiaPresent_ = true; // its fdinfo carries no statistics: NVML covers it
            continue;
        }
        drmNodes_.push_back("/dev/dri/" + std::string(name));
        const std::string pdev(paths::baseName(device));
        if (std::none_of(devices_.begin(), devices_.end(), [&](const Device &d) { return d.pdev == pdev; })) {
            Device &d = devices_.emplace_back();
            d.pdev = pdev;
            d.busy.reset(::open((device + "/gpu_busy_percent").c_str(), O_RDONLY | O_CLOEXEC));
            d.vramUsed.reset(::open((device + "/mem_info_vram_used").c_str(), O_RDONLY | O_CLOEXEC));
            d.vramTotal.reset(::open((device + "/mem_info_vram_total").c_str(), O_RDONLY | O_CLOEXEC));
        }
    }
    ::closedir(dir);
}

GpuMonitor::~GpuMonitor() = default;

void GpuMonitor::setNvmlEnabled(bool enabled)
{
    if (!enabled) {
        nvml_.reset();
        return;
    }
    if (!nvidiaPresent_ || nvml_ || nvmlFailed_)
        return;
    void *library = ::dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        nvmlFailed_ = true;
        return;
    }
    auto nvml = std::make_unique<Nvml>();
    nvml->library = library;
    const auto resolve = [&](auto &fn, const char *symbol) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(::dlsym(library, symbol));
        return fn != nullptr;
    };
    int (*init)() = nullptr;
    int (*count)(unsigned int *) = nullptr;
    int (*handleByIndex)(unsigned int, NvmlDevice *) = nullptr;
    int (*pciInfo)(NvmlDevice, NvmlPciInfo *) = nullptr;
    int (*shutdown)() = nullptr;
    const bool complete = resolve(init, "nvmlInit_v2") && resolve(shutdown, "nvmlShutdown") && resolve(count, "nvmlDeviceGetCount_v2")
                       && resolve(handleByIndex, "nvmlDeviceGetHandleByIndex_v2")
                       && resolve(nvml->utilizationRates, "nvmlDeviceGetUtilizationRates")
                       && resolve(nvml->processUtilization, "nvmlDeviceGetProcessUtilization");
    if (!complete || init() != kNvmlSuccess) {
        nvmlFailed_ = true;
        return;
    }
    nvml->shutdown = shutdown;
    resolve(nvml->memoryInfo, "nvmlDeviceGetMemoryInfo");
    resolve(nvml->encoderUtilization, "nvmlDeviceGetEncoderUtilization");
    resolve(nvml->decoderUtilization, "nvmlDeviceGetDecoderUtilization");
    resolve(nvml->graphicsProcesses, "nvmlDeviceGetGraphicsRunningProcesses_v3");
    resolve(nvml->computeProcesses, "nvmlDeviceGetComputeRunningProcesses_v3");
    resolve(pciInfo, "nvmlDeviceGetPciInfo_v3");

    unsigned int devices = 0;
    if (count(&devices) != kNvmlSuccess)
        devices = 0;
    for (unsigned int i = 0; i < devices && i < 0x40; ++i) {
        Nvml::Gpu gpu;
        if (handleByIndex(i, &gpu.handle) != kNvmlSuccess)
            continue;
        NvmlPciInfo pci{};
        if (pciInfo && pciInfo(gpu.handle, &pci) == kNvmlSuccess) {
            // NVML reports "00000000:01:00.0"; sysfs uses a 16-bit domain: "0000:01:00.0".
            std::string slot(pci.busId, ::strnlen(pci.busId, sizeof pci.busId));
            if (slot.size() > 13 && slot[8] == ':')
                slot.erase(0, 4);
            std::transform(slot.begin(), slot.end(), slot.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            gpu.runtimeStatus.reset(::open(("/sys/bus/pci/devices/" + slot + "/power/runtime_status").c_str(), O_RDONLY | O_CLOEXEC));
            gpu.slot = std::move(slot);
        }
        nvml->gpus.push_back(std::move(gpu));
    }
    nvml_ = std::move(nvml);
}

bool GpuMonitor::isDrmNode(std::string_view linkTarget) const
{
    return std::find(drmNodes_.begin(), drmNodes_.end(), linkTarget) != drmNodes_.end();
}

uint8_t GpuMonitor::engineId(std::string_view name)
{
    for (size_t i = 0; i < engines_.size(); ++i) {
        if (engines_[i] == name)
            return static_cast<uint8_t>(i);
    }
    if (engines_.size() >= kMemoryEngine) // engine names come from drivers; this never happens
        return kMemoryEngine - 1;
    engines_.emplace_back(name);
    return static_cast<uint8_t>(engines_.size() - 1);
}

GpuMonitor::Counter &GpuMonitor::counter(std::string_view engine)
{
    const uint8_t id = engineId(engine);
    for (Counter &c : parsed_) {
        if (c.engine == id)
            return c;
    }
    Counter &c = parsed_.emplace_back();
    c.engine = id;
    return c;
}

void GpuMonitor::begin(uint64_t nowNs)
{
    nowNs_ = nowNs;
    ++tick_;
    samples_.clear();
}

GpuMonitor::Client GpuMonitor::addFdinfo(pid_t pid, std::string_view text)
{
    std::string_view pdev;
    uint64_t clientId = 0;
    bool isClient = false;
    uint64_t resident = 0;
    uint64_t legacyVram = 0;
    bool haveResident = false;
    parsed_.clear();
    procfs::forEachField(text, [&](std::string_view key, std::string_view value) {
        if (!key.starts_with("drm-"))
            return;
        key.remove_prefix(4);
        const auto field = [&](std::string_view prefix) {
            if (!key.starts_with(prefix))
                return false;
            key.remove_prefix(prefix.size());
            return true;
        };
        if (key == "pdev") {
            pdev = value;
        } else if (key == "client-id") {
            isClient = procfs::number(value, clientId);
        } else if (field("engine-capacity-")) {
            procfs::number(value, counter(key).capacity);
        } else if (field("engine-") || field("cycles-")) {
            procfs::number(value, counter(key).value);
        } else if (field("total-cycles-")) {
            procfs::number(value, counter(key).total);
        } else if (field("resident-")) {
            if (dedicatedRegion(key)) {
                resident += parseSize(value);
                haveResident = true;
            }
        } else if (key == "memory-vram") {
            legacyVram = parseSize(value);
        }
    });
    if (!isClient)
        return Client::None;

    uint8_t device = 0xfe; // unknown device: still deduplicated by client id
    for (size_t i = 0; i < devices_.size(); ++i) {
        if (devices_[i].pdev == pdev)
            device = static_cast<uint8_t>(i);
    }
    ClientState &client = clients_[(uint64_t{device} << 56) | (clientId & ((uint64_t{1} << 56) - 1))];
    if (client.seen == tick_)
        return Client::Idle; // the same client through another descriptor or process: counted once

    bool active = client.lastNs == 0;
    const double elapsed = client.lastNs ? static_cast<double>(nowNs_ - client.lastNs) : 0.0;
    for (const Counter &now : parsed_) {
        float percent = 0;
        const auto prev = std::find_if(client.counters.begin(), client.counters.end(),
                                       [&](const Counter &c) { return c.engine == now.engine; });
        if (prev == client.counters.end()) {
            active = true; // engine used for the first time
        } else if (now.value > prev->value) {
            active = true;
            const auto busy = static_cast<double>(now.value - prev->value);
            if (now.total > prev->total)
                percent = static_cast<float>(busy / static_cast<double>(now.total - prev->total) * 100.0);
            else if (now.total == 0 && elapsed > 0)
                percent = static_cast<float>(busy / elapsed * 100.0 / std::max(now.capacity, 1u));
        }
        samples_.push_back({pid, device, now.engine, std::min(percent, 100.0f), 0});
    }
    samples_.push_back({pid, device, kMemoryEngine, 0, haveResident ? resident : legacyVram});
    client.counters.assign(parsed_.begin(), parsed_.end());
    client.lastNs = nowNs_;
    client.seen = tick_;
    return active ? Client::Active : Client::Idle;
}

void GpuMonitor::sampleNvml(bool memory)
{
    if (!nvml_)
        return;
    const uint8_t engine = engineId("nvml");
    for (size_t i = 0; i < nvml_->gpus.size(); ++i) {
        Nvml::Gpu &gpu = nvml_->gpus[i];
        const auto device = static_cast<uint8_t>(kNvmlDeviceBase + i);
        gpu.busy = 0;
        if (nvml_->suspended(gpu))
            continue;

        NvmlUtilization utilization{};
        if (nvml_->utilizationRates(gpu.handle, &utilization) == kNvmlSuccess)
            gpu.busy = static_cast<float>(utilization.gpu);
        unsigned int value = 0, period = 0;
        if (nvml_->encoderUtilization && nvml_->encoderUtilization(gpu.handle, &value, &period) == kNvmlSuccess)
            gpu.busy = std::max(gpu.busy, static_cast<float>(value));
        if (nvml_->decoderUtilization && nvml_->decoderUtilization(gpu.handle, &value, &period) == kNvmlSuccess)
            gpu.busy = std::max(gpu.busy, static_cast<float>(value));
        NvmlMemory memoryInfo{};
        if (nvml_->memoryInfo && nvml_->memoryInfo(gpu.handle, &memoryInfo) == kNvmlSuccess) {
            gpu.memoryUsed = memoryInfo.used;
            gpu.memoryTotal = memoryInfo.total;
        }

        if (gpu.busy == 0) {
            // Nothing ran: skip the per-process query (~1.5 ms) and restart its window from now.
            timespec now{};
            ::clock_gettime(CLOCK_REALTIME, &now); // NVML sample timestamps are wall-clock µs
            gpu.lastSeen = static_cast<unsigned long long>(now.tv_sec) * 1'000'000 + static_cast<unsigned long long>(now.tv_nsec) / 1000;
        } else {
            // Per-process averages since the previous query.
            auto &buffer = nvml_->processSamples;
            auto count = static_cast<unsigned int>(buffer.size());
            int result = nvml_->processUtilization(gpu.handle, buffer.data(), &count, gpu.lastSeen);
            if (result == kNvmlInsufficientSize) {
                buffer.resize(count + 16);
                count = static_cast<unsigned int>(buffer.size());
                result = nvml_->processUtilization(gpu.handle, buffer.data(), &count, gpu.lastSeen);
            }
            if (result == kNvmlSuccess) {
                const size_t first = samples_.size();
                for (unsigned int j = 0; j < std::min<size_t>(count, buffer.size()); ++j) {
                    const NvmlProcessSample &s = buffer[j];
                    gpu.lastSeen = std::max(gpu.lastSeen, s.timeStamp);
                    const unsigned int busiest = std::max({s.smUtil, s.encUtil, s.decUtil});
                    if (s.pid != 0)
                        samples_.push_back({static_cast<pid_t>(s.pid), device, engine, std::min(static_cast<float>(busiest), 100.0f), 0});
                }
                // One sample per process is documented; end() sums per pid, so keep only the largest.
                const auto range = samples_.begin() + static_cast<ptrdiff_t>(first);
                std::sort(range, samples_.end(),
                          [](const Sample &a, const Sample &b) { return a.pid != b.pid ? a.pid < b.pid : a.percent > b.percent; });
                samples_.erase(std::unique(range, samples_.end(), [](const Sample &a, const Sample &b) { return a.pid == b.pid; }),
                               samples_.end());
            }
        }

        if (!memory) {
            gpu.memoryAge = 0;
            continue;
        }
        if (gpu.memoryAge++ % Nvml::kMemoryTicks == 0)
            nvml_->refreshMemory(gpu);
        for (const auto &[pid, bytes] : gpu.memory)
            samples_.push_back({pid, device, kMemoryEngine, 0, bytes});
    }
}

void GpuMonitor::end()
{
    std::erase_if(clients_, [&](const auto &entry) { return tick_ - entry.second.seen > 4 * kIdleReadTicks; });
    std::sort(samples_.begin(), samples_.end(), [](const Sample &a, const Sample &b) {
        if (a.pid != b.pid)
            return a.pid < b.pid;
        if (a.device != b.device)
            return a.device < b.device;
        return a.engine < b.engine;
    });

    for (Device &device : devices_)
        device.engineBusy = 0;
    // Engine totals per DRM device, for devices without a hardware busy counter.
    std::vector<std::tuple<uint8_t, uint8_t, float>> engineTotals;

    usage_.clear();
    for (size_t i = 0; i < samples_.size();) {
        Usage usage{samples_[i].pid, 0, 0};
        while (i < samples_.size() && samples_[i].pid == usage.pid) {
            const uint8_t device = samples_[i].device, engine = samples_[i].engine;
            float percent = 0;
            for (; i < samples_.size() && samples_[i].pid == usage.pid && samples_[i].device == device && samples_[i].engine == engine;
                 ++i) {
                percent += samples_[i].percent;
                usage.memory += samples_[i].memory;
            }
            if (engine == kMemoryEngine)
                continue;
            usage.percent = std::max(usage.percent, std::min(percent, 100.0f));
            if (device < devices_.size()) {
                const auto it = std::find_if(engineTotals.begin(), engineTotals.end(),
                                             [&](const auto &t) { return std::get<0>(t) == device && std::get<1>(t) == engine; });
                if (it != engineTotals.end())
                    std::get<2>(*it) += percent;
                else
                    engineTotals.emplace_back(device, engine, percent);
            }
        }
        usage_.push_back(usage);
    }

    for (const auto &[device, engine, percent] : engineTotals)
        devices_[device].engineBusy = std::max(devices_[device].engineBusy, std::min(percent, 100.0f));

    deviceUsage_.resize(devices_.size() + (nvml_ ? nvml_->gpus.size() : 0));
    total_ = !devices_.empty() || nvidiaPresent_ ? 0.0f : -1.0f;
    for (size_t i = 0; i < devices_.size(); ++i) {
        const Device &device = devices_[i];
        GpuSample &usage = deviceUsage_[i];
        usage.slot = device.pdev;
        uint64_t value = 0;
        usage.busy = procfs::rereadNumber(device.busy.get(), value) ? static_cast<float>(value) : device.engineBusy;
        if (!procfs::rereadNumber(device.vramUsed.get(), usage.memoryUsed)
            || !procfs::rereadNumber(device.vramTotal.get(), usage.memoryTotal))
            usage.memoryUsed = usage.memoryTotal = 0;
        total_ = std::max(total_, usage.busy);
    }
    if (nvml_) {
        for (size_t i = 0; i < nvml_->gpus.size(); ++i) {
            const Nvml::Gpu &gpu = nvml_->gpus[i];
            deviceUsage_[devices_.size() + i] = {gpu.slot, gpu.busy, gpu.memoryUsed, gpu.memoryTotal};
            total_ = std::max(total_, gpu.busy);
        }
    }
}

} // namespace wp
