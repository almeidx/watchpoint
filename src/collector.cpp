#include "collector.h"

#include "paths.h"

#include <fcntl.h>
#include <pwd.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <optional>

namespace wp {
namespace {

constexpr uint64_t kSettleNs = 3'000'000'000;   // re-examine young processes once they are this old
constexpr uint32_t kRescanTicks = 64;           // DRM descriptor rescan period per process
constexpr uint32_t kIdleIoTicks = 4;            // I/O counters of processes that did not run are read this rarely
constexpr uint32_t kHiddenCheckTicks = 16;      // a hidden kernel thread's pid is re-checked for a takeover this often
constexpr size_t kCommandLineCap = 4096;

uint64_t boottimeNs()
{
    timespec ts{};
    ::clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000 + static_cast<uint64_t>(ts.tv_nsec);
}

// Each tracked process holds up to three /proc descriptors.
void raiseDescriptorLimit()
{
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < limit.rlim_max) {
        limit.rlim_cur = limit.rlim_max;
        ::setrlimit(RLIMIT_NOFILE, &limit);
    }
}

// comm is cut to 15 characters; recover the full name from argv[0] when it extends comm.
std::string displayName(std::string_view comm, std::string_view argv)
{
    if (comm.size() == 15 && !argv.empty()) {
        const size_t nul = argv.find('\0');
        std::string_view arg0 = argv.substr(0, nul);
        if (nul == std::string_view::npos)
            arg0 = arg0.substr(0, arg0.find(' ')); // argv rewritten into one string
        const size_t slash = arg0.find_last_of("/\\");
        if (slash != std::string_view::npos)
            arg0.remove_prefix(slash + 1);
        if (arg0.size() > comm.size() && arg0.starts_with(comm))
            return std::string(arg0);
    }
    return std::string(comm);
}

// Steam starts every game through "reaper SteamLaunch AppId=<id> -- ...".
std::optional<uint32_t> steamAppId(std::string_view argv)
{
    bool launch = false;
    std::optional<uint32_t> id;
    for (int i = 0; i < 8 && !argv.empty(); ++i) {
        const size_t nul = argv.find('\0');
        const std::string_view arg = argv.substr(0, nul);
        argv.remove_prefix(nul == std::string_view::npos ? argv.size() : nul + 1);
        if (arg == "SteamLaunch") {
            launch = true;
        } else if (arg.starts_with("AppId=")) {
            uint32_t value;
            if (std::from_chars(arg.data() + 6, arg.data() + arg.size(), value).ec == std::errc{})
                id = value;
        }
    }
    return launch ? id : std::nullopt;
}

// RAM held by a zram device: the third figure of its mm_stat (orig_data_size compr_data_size
// mem_used_total ...). Opened anew each time, as a device may be removed and added again.
uint64_t zramMemory(const char *mmStat)
{
    char buf[128];
    const ssize_t n = procfs::readFile(AT_FDCWD, mmStat, buf, sizeof buf);
    std::string_view text(buf, n > 0 ? static_cast<size_t>(n) : 0);
    uint64_t original, compressed, used;
    return procfs::number(text, original) && procfs::number(text, compressed) && procfs::number(text, used) ? used : 0;
}

} // namespace

struct Collector::Proc {
    enum class Io : uint8_t { Direct, Helper, Unavailable };
    // Examined from its /proc entries: not yet, while young (looked at again once settled), or for good.
    enum class Looks : uint8_t { None, Young, Settled };

    pid_t pid = 0;
    pid_t ppid = 0;
    uid_t uid = 0;
    uint64_t startTime = 0;
    char state = 'R';
    bool kernelThread = false;
    Looks looks = Looks::None;
    Io io = Io::Unavailable;
    bool hasPrev = false;     // prevCpuTicks belongs to the previous sample
    bool infoDirty = true;
    // I/O counters are read when the process ran (or every kIdleIoTicks); rates are measured over
    // the time between two readings.
    bool ioValid = false;     // ioBytes/ioNs hold a reading
    bool ioFresh = false;     // ...taken during this sample
    bool prevIoValid = false; // prevIoBytes/prevIoNs hold the reading the next rate starts from
    procfs::Fd statFd;
    procfs::Fd statusFd;
    procfs::Fd ioFd;
    uint64_t cpuTicks = 0;
    uint64_t prevCpuTicks = 0;
    // status is re-read when stat's RSS moves, as swapping does to it, or when a process holding
    // swap ran: freeing what is swapped out leaves the RSS alone.
    uint64_t rssPages = UINT64_MAX;
    uint64_t memory = 0;
    uint64_t swap = 0; // the part of `memory` swapped out
    uint32_t threads = 1;
    uint64_t ioBytes = 0;
    uint64_t ioNs = 0;
    uint64_t prevIoBytes = 0;
    uint64_t prevIoNs = 0;
    uint64_t ioCredit = 0;    // I/O of reaped children, which the kernel adds to our counters
    uint32_t creditTick = 0;
    uint32_t nextIoRead = 0;
    uint32_t group = 0;
    Section section = Section::System;
    // Placement by the cgroup alone (examine), which resolve() refines by relations to other processes.
    uint32_t cgroupGroup = 0;
    Section cgroupSection = Section::System;
    size_t unit = 0;           // see AppRegistry::Placement
    bool tentativeApp = false; // see AppRegistry::Placement
    bool userManager = false;  // the user's service manager (systemd --user)
    uint32_t steamApp = 0;     // from a SteamLaunch command line
    uint32_t examined = 0;     // tick of the latest examine()
    uint32_t resolved = 0;     // tick of the latest resolve()
    uint32_t nextFdScan = 0;
    uint32_t nextDrmRead = 0;
    std::vector<int32_t> drmFds;
    std::string comm;
    std::string name;
    std::string commandLine;
};

Collector::Collector(const char *procDir)
    : proc_(procfs::openDir(AT_FDCWD, procDir))
    , stat_(procfs::openAt(proc_.get(), "stat"))
    , meminfo_(procfs::openAt(proc_.get(), "meminfo"))
    , diskstats_(procfs::openAt(proc_.get(), "diskstats"))
    , netdev_(procfs::openAt(proc_.get(), "net/dev"))
    , dents_(64 * 1024)
    , text_(64 * 1024) // one pread of /proc/stat or /proc/diskstats must not be truncated on large systems
{
    if (const long ticks = ::sysconf(_SC_CLK_TCK); ticks > 0)
        nsPerTick_ = 1'000'000'000 / static_cast<uint64_t>(ticks);
    raiseDescriptorLimit();
    helper_.start();
}

Collector::~Collector() = default;

uint64_t Collector::startNs(uint64_t startTicks) const
{
    return startTicks * nsPerTick_;
}

Collector::Proc *Collector::find(pid_t pid)
{
    const auto it = std::lower_bound(procs_.begin(), procs_.end(), pid, [](const Proc &p, pid_t v) { return p.pid < v; });
    return it != procs_.end() && it->pid == pid ? &*it : nullptr;
}

void Collector::collect(Snapshot &out, const SampleOptions &options, bool baseline)
{
    out.clear();
    ++tick_;
    const uint64_t now = nowNs_ = boottimeNs();
    const double seconds = lastNs_ ? static_cast<double>(now - lastNs_) / 1e9 : 0.0;
    const bool rates = !baseline && seconds > 0.01;
    if (options.kernelThreads != kernelThreads_)
        setKernelThreads(options.kernelThreads);

    out.baseline = !rates;
    sampleCpu(out.totals, rates);
    sampleMemory(out.totals, out.system);
    sampleDisks(out.totals, out.system, rates, seconds);
    sampleNetworks(out.system, rates, seconds);
    if (options.cpuFrequency)
        sampleCpuFrequency(out.system);
    listPids();

    next_.clear();
    reaped_.clear();
    size_t i = 0;
    for (const pid_t pid : pids_) {
        while (i < procs_.size() && procs_[i].pid < pid)
            retire(procs_[i++]);
        if (i < procs_.size() && procs_[i].pid == pid) {
            Proc &p = procs_[i++];
            const bool hidden = p.kernelThread && !kernelThreads_;
            if (hidden ? stillHiddenThread(p) : refresh(p)) {
                next_.push_back(std::move(p));
                continue;
            }
            retire(p); // exited, or the pid now belongs to another process
        }
        if (!admit(next_.emplace_back(), pid, rates))
            next_.pop_back();
    }
    while (i < procs_.size())
        retire(procs_[i++]);
    procs_.swap(next_);
    next_.clear(); // closes the descriptors of retired processes

    for (const auto &[parent, bytes] : reaped_) {
        if (Proc *p = find(parent)) {
            p->ioCredit += bytes;
            p->creditTick = tick_;
            // Its counters jumped by the child's total: take the reading now so the credit applies.
            if (p->io == Proc::Io::Direct && !p->ioFresh)
                readIo(*p);
            else
                p->nextIoRead = tick_;
        }
    }
    classify();
    // NVML start-up is slow: never on the first sample, which should reach the screen at once.
    const bool gpu = options.gpu && tick_ > 1;
    gpu_.setNvmlEnabled(gpu);
    sampleDevices(gpu, options.gpuMemory);
    emit(out, rates, seconds, gpu);
    lastNs_ = now;
}

void Collector::sampleCpu(Totals &totals, bool rates)
{
    const ssize_t n = procfs::reread(stat_.get(), text_.data(), text_.size());
    if (n <= 0)
        return;
    std::string_view text(text_.data(), static_cast<size_t>(n));
    std::string_view line = procfs::nextLine(text);
    if (line.starts_with("cpu ")) {
        line.remove_prefix(4);
        uint64_t v[8] = {}; // user nice system idle iowait irq softirq steal (guest is inside user)
        for (uint64_t &value : v)
            procfs::number(line, value);
        const uint64_t busy = v[0] + v[1] + v[2] + v[5] + v[6] + v[7];
        const uint64_t total = busy + v[3] + v[4];
        if (rates && total > cpuTotal_ && busy >= cpuBusy_)
            totals.cpu = static_cast<float>(static_cast<double>(busy - cpuBusy_) * 100.0 / static_cast<double>(total - cpuTotal_));
        cpuBusy_ = busy;
        cpuTotal_ = total;
    }
    int cpus = 0;
    while (!text.empty()) {
        line = procfs::nextLine(text);
        if (line.size() < 4 || !line.starts_with("cpu") || line[3] < '0' || line[3] > '9')
            break;
        ++cpus;
    }
    if (cpus > 0)
        cpus_ = cpus;
}

void Collector::sampleMemory(Totals &totals, System &system)
{
    const ssize_t n = procfs::reread(meminfo_.get(), text_.data(), text_.size());
    if (n <= 0)
        return;
    // In KiB.
    uint64_t total = 0, available = 0, buffers = 0, cached = 0, committed = 0, commitLimit = 0, swapTotal = 0, swapFree = 0, zswap = 0;
    const std::pair<std::string_view, uint64_t *> fields[] = {
        {"MemTotal", &total},      {"MemAvailable", &available}, {"Buffers", &buffers},
        {"Cached", &cached},       {"Committed_AS", &committed}, {"CommitLimit", &commitLimit},
        {"SwapTotal", &swapTotal}, {"SwapFree", &swapFree},      {"Zswap", &zswap},
    };
    procfs::forEachField(std::string_view(text_.data(), static_cast<size_t>(n)), [&](std::string_view key, std::string_view value) {
        for (const auto &[name, field] : fields) {
            if (key == name) {
                procfs::number(value, *field);
                break;
            }
        }
    });
    if (total > 0 && available <= total) {
        totals.memoryTotal = total * 1024;
        totals.memory = static_cast<float>(static_cast<double>(total - available) * 100.0 / static_cast<double>(total));
    }
    system.memoryAvailable = available * 1024;
    system.memoryCached = (buffers + cached) * 1024;
    system.committed = committed * 1024;
    system.commitLimit = commitLimit * 1024;
    system.swapTotal = swapTotal * 1024;
    system.swapFree = swapFree * 1024;
    system.zswap = zswap * 1024;
}

// Physical disks: share of wall time with I/O in flight (field 13 of /proc/diskstats) and throughput.
// zram devices, which are listed here too, report the RAM they hold.
void Collector::sampleDisks(Totals &totals, System &system, bool rates, double seconds)
{
    const ssize_t n = procfs::reread(diskstats_.get(), text_.data(), text_.size());
    for (std::string_view text(text_.data(), n > 0 ? static_cast<size_t>(n) : 0); !text.empty();) {
        std::string_view line = procfs::nextLine(text);
        unsigned major, minor;
        if (!procfs::number(line, major) || !procfs::number(line, minor))
            continue;
        procfs::skipBlanks(line);
        const std::string_view name = line.substr(0, line.find(' '));
        line.remove_prefix(name.size());
        // reads, merged, sectors read, ms reading, writes, merged, sectors written, ms writing, in flight, ms doing I/O
        uint64_t f[10] = {};
        bool ok = true;
        for (uint64_t &value : f)
            ok = ok && procfs::number(line, value);
        if (!ok)
            continue;
        auto disk = std::find_if(disks_.begin(), disks_.end(), [&](const Disk &d) { return d.name == name; });
        if (disk == disks_.end()) {
            disk = disks_.emplace(disks_.end());
            disk->name = name;
            disk->physical = ::access(("/sys/block/" + disk->name + "/device").c_str(), F_OK) == 0;
            if (name.starts_with("zram"))
                disk->mmStat = "/sys/block/" + disk->name + "/mm_stat";
        } else if (disk->physical && rates) {
            DiskSample &sample = system.disks.emplace_back();
            sample.name = disk->name;
            if (f[9] >= disk->ioMs)
                sample.active = std::min(100.0f, static_cast<float>(static_cast<double>(f[9] - disk->ioMs) / (seconds * 10.0)));
            // Sectors are 512 bytes, whatever the device's own sector size.
            if (f[2] >= disk->sectorsRead)
                sample.readRate = static_cast<double>(f[2] - disk->sectorsRead) * 512.0 / seconds;
            if (f[6] >= disk->sectorsWritten)
                sample.writeRate = static_cast<double>(f[6] - disk->sectorsWritten) * 512.0 / seconds;
            totals.disk = std::max(totals.disk, sample.active);
        }
        disk->ioMs = f[9];
        disk->sectorsRead = f[2];
        disk->sectorsWritten = f[6];
        if (!disk->mmStat.empty())
            system.zram += zramMemory(disk->mmStat.c_str());
    }
}

// Physical network interfaces (virtual ones, such as VPN tunnels and bridges, carry the same
// traffic again).
void Collector::sampleNetworks(System &system, bool rates, double seconds)
{
    const ssize_t n = procfs::reread(netdev_.get(), text_.data(), text_.size());
    std::string_view text(text_.data(), n > 0 ? static_cast<size_t>(n) : 0);
    procfs::nextLine(text); // two header lines
    procfs::nextLine(text);
    while (!text.empty()) {
        std::string_view line = procfs::nextLine(text);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        std::string_view name = line.substr(0, colon);
        procfs::skipBlanks(name);
        line.remove_prefix(colon + 1);
        // Receive: bytes packets errs drop fifo frame compressed multicast; transmit: bytes ...
        uint64_t f[9] = {};
        bool ok = true;
        for (uint64_t &value : f)
            ok = ok && procfs::number(line, value);
        if (!ok)
            continue;
        auto it = std::find_if(interfaces_.begin(), interfaces_.end(), [&](const Interface &i) { return i.name == name; });
        if (it == interfaces_.end()) {
            it = interfaces_.emplace(interfaces_.end());
            it->name = name;
            it->physical = ::access(("/sys/class/net/" + it->name + "/device").c_str(), F_OK) == 0;
        } else if (it->physical && rates) {
            NetworkSample &sample = system.networks.emplace_back();
            sample.name = it->name;
            if (f[0] >= it->received)
                sample.receiveRate = static_cast<double>(f[0] - it->received) / seconds;
            if (f[8] >= it->sent)
                sample.sendRate = static_cast<double>(f[8] - it->sent) / seconds;
        }
        it->received = f[0];
        it->sent = f[8];
    }
}

void Collector::sampleCpuFrequency(System &system)
{
    if (!cpuFrequencyOpened_) {
        cpuFrequencyOpened_ = true;
        if (DIR *dir = ::opendir("/sys/devices/system/cpu")) {
            while (const dirent *entry = ::readdir(dir)) {
                const std::string_view name = entry->d_name;
                if (name.size() > 3 && name.starts_with("cpu") && name[3] >= '0' && name[3] <= '9') {
                    const std::string path = "/sys/devices/system/cpu/" + std::string(name) + "/cpufreq/scaling_cur_freq";
                    if (const int fd = procfs::openAt(AT_FDCWD, path.c_str()); fd >= 0)
                        cpuFrequency_.emplace_back(fd);
                }
            }
            ::closedir(dir);
        }
    }
    uint64_t sum = 0;
    unsigned count = 0;
    for (const procfs::Fd &fd : cpuFrequency_) {
        if (uint64_t kHz = 0; procfs::rereadNumber(fd.get(), kHz)) {
            sum += kHz;
            ++count;
        }
    }
    system.cpuFrequency = count ? static_cast<float>(static_cast<double>(sum) / count / 1000.0) : 0.0f;
}

void Collector::listPids()
{
    pids_.clear();
    ::lseek(proc_.get(), 0, SEEK_SET);
    procfs::forEachNumbered<pid_t>(proc_.get(), dents_.data(), dents_.size(), [this](pid_t pid, const char *) {
        if (pid > 0)
            pids_.push_back(pid);
        return true;
    });
    if (!std::is_sorted(pids_.begin(), pids_.end()))
        std::sort(pids_.begin(), pids_.end());
}

bool Collector::admit(Proc &p, pid_t pid, bool rates)
{
    p.pid = pid;
    procfs::Stat stat;
    if (!readStat(p, stat))
        return false;
    p.startTime = stat.startTime;
    p.kernelThread = (stat.flags & procfs::kPfKthread) != 0;
    applyStat(p, stat);
    // A process born since the previous sample spent all of its counters inside this interval.
    if (rates && startNs(stat.startTime) > lastNs_) {
        p.hasPrev = p.prevIoValid = true;
        p.prevIoNs = startNs(stat.startTime);
    }

    if (p.kernelThread) {
        noteUser(p.uid); // root
        p.group = apps_.kernelGroup();
        p.section = Section::System;
        p.name = p.comm;
        p.looks = Proc::Looks::Settled;
        p.ioValid = true; // their I/O is charged to the processes they work for
        if (!kernelThreads_)
            p.statFd.reset();
        return true;
    }
    char path[48];
    if (const int status = procfs::openAt(proc_.get(), procfs::pidPath(path, pid, "status")); status >= 0)
        p.statusFd.reset(status);
    if (const int io = procfs::openAt(proc_.get(), procfs::pidPath(path, pid, "io")); io >= 0) {
        p.ioFd.reset(io);
        p.io = Proc::Io::Direct;
    } else {
        loseIo(p, io);
    }
    readCounters(p, stat);
    return true;
}

// Hidden kernel threads hold no descriptor and are not re-read each sample. If one exits and another
// process takes its pid before the next sample, only the start time tells them apart, so it is
// checked every kHiddenCheckTicks ticks (staggered by pid).
bool Collector::stillHiddenThread(const Proc &p)
{
    if ((tick_ + static_cast<uint32_t>(p.pid)) % kHiddenCheckTicks != 0)
        return true;
    char buf[1024];
    procfs::Stat stat;
    return procfs::readStat(proc_.get(), p.pid, buf, sizeof buf, stat) && stat.startTime == p.startTime;
}

bool Collector::refresh(Proc &p)
{
    procfs::Stat stat;
    if (!readStat(p, stat) || stat.startTime != p.startTime)
        return false;
    applyStat(p, stat);
    if (!p.kernelThread)
        readCounters(p, stat);
    return true;
}

// stat is held open, except by hidden kernel threads.
bool Collector::readStat(Proc &p, procfs::Stat &stat)
{
    if (!p.statFd) {
        char path[48];
        const int fd = procfs::openAt(proc_.get(), procfs::pidPath(path, p.pid, "stat"));
        if (fd < 0)
            return false;
        p.statFd.reset(fd);
    }
    const ssize_t n = procfs::reread(p.statFd.get(), text_.data(), text_.size());
    return n > 0 && procfs::parseStat(std::string_view(text_.data(), static_cast<size_t>(n)), stat);
}

void Collector::applyStat(Proc &p, const procfs::Stat &stat)
{
    p.state = stat.state;
    p.ppid = stat.ppid;
    p.cpuTicks = stat.utime + stat.stime;
    p.threads = stat.threads;
    if (stat.comm != p.comm) {
        if (p.kernelThread) {
            p.name = stat.comm; // kworkers append their current workqueue
            p.infoDirty = true;
        } else if (!p.comm.empty()) {
            p.looks = Proc::Looks::None; // exec: name, command line, uid and group may all have changed
        }
        p.comm = stat.comm;
    }
}

void Collector::readCounters(Proc &p, const procfs::Stat &stat)
{
    if (p.statusFd && (stat.rssPages != p.rssPages || (p.swap != 0 && p.cpuTicks != p.prevCpuTicks))) {
        p.rssPages = stat.rssPages;
        char buf[4096]; // not text_, which `stat` points into
        const ssize_t n = procfs::reread(p.statusFd.get(), buf, sizeof buf);
        uint64_t anonKiB, swapKiB;
        if (n <= 0 || !procfs::parseStatusMemory(std::string_view(buf, static_cast<size_t>(n)), anonKiB, swapKiB))
            anonKiB = swapKiB = 0; // a zombie has neither
        p.memory = (anonKiB + swapKiB) * 1024;
        p.swap = swapKiB * 1024;
    }
    if (p.io == Proc::Io::Direct && ioDue(p))
        readIo(p);
}

bool Collector::ioDue(const Proc &p) const
{
    // A process that did not run issued no I/O worth showing now; it is still read every few
    // ticks so that small amounts are not deferred for long.
    return !p.prevIoValid || p.cpuTicks != p.prevCpuTicks || tick_ >= p.nextIoRead;
}

void Collector::readIo(Proc &p)
{
    char buf[512];
    const ssize_t n = procfs::reread(p.ioFd.get(), buf, sizeof buf);
    uint64_t bytes;
    if (n > 0 && procfs::parseIoBytes(std::string_view(buf, static_cast<size_t>(n)), bytes)) {
        recordIo(p, bytes);
        p.nextIoRead = tick_ + kIdleIoTicks;
        return;
    }
    loseIo(p, static_cast<int>(n)); // e.g. it exec'd a setuid binary
}

void Collector::recordIo(Proc &p, uint64_t bytes) const
{
    p.ioBytes = bytes;
    p.ioNs = nowNs_;
    p.ioValid = p.ioFresh = true;
}

// After `error` (-errno) from opening or reading /proc/<pid>/io: the helper may still read it.
void Collector::loseIo(Proc &p, int error) const
{
    p.ioFd.reset();
    p.ioValid = false;
    p.io = (error == -EACCES || error == -EPERM) && helper_.active() ? Proc::Io::Helper : Proc::Io::Unavailable;
}

void Collector::retire(const Proc &p)
{
    // The parent's counters absorb the I/O of children it reaps; remember what was already shown.
    if (!p.kernelThread && p.ioValid && p.ioBytes > 0)
        reaped_.emplace_back(p.ppid, p.ioBytes);
}

void Collector::classify()
{
    examined_.clear();
    for (Proc &p : procs_) {
        if (p.looks == Proc::Looks::Settled)
            continue;
        const uint64_t start = startNs(p.startTime);
        const bool settled = nowNs_ > start && nowNs_ - start >= kSettleNs;
        if (p.looks == Proc::Looks::Young && !settled)
            continue;
        examine(p);
        examined_.push_back(&p);
        p.looks = settled ? Proc::Looks::Settled : Proc::Looks::Young;
        if (settled)
            p.nextFdScan = tick_; // look for DRM descriptors once the process has initialised
    }
    // Relations come second: a parent may follow its child in pid order.
    for (Proc *p : examined_)
        resolve(*p);
}

void Collector::examine(Proc &p)
{
    char path[48];
    if (p.looks == Proc::Looks::None) {
        const ssize_t n = procfs::reread(p.statusFd.get(), text_.data(), text_.size());
        if (n > 0)
            procfs::parseStatusUid(std::string_view(text_.data(), static_cast<size_t>(n)), p.uid);
        noteUser(p.uid);
    }

    const ssize_t n = procfs::readFile(proc_.get(), procfs::pidPath(path, p.pid, "cmdline"), text_.data(), kCommandLineCap);
    std::string_view argv(text_.data(), n > 0 ? static_cast<size_t>(n) : 0);
    while (!argv.empty() && argv.back() == '\0')
        argv.remove_suffix(1);
    p.steamApp = steamAppId(argv).value_or(0);
    std::string name = displayName(p.comm, argv);
    std::string commandLine(argv);
    std::replace(commandLine.begin(), commandLine.end(), '\0', ' ');
    if (name != p.name || commandLine != p.commandLine) {
        p.name = std::move(name);
        p.commandLine = std::move(commandLine);
        p.infoDirty = true;
    }

    const ssize_t c = procfs::readFile(proc_.get(), procfs::pidPath(path, p.pid, "cgroup"), text_.data(), text_.size());
    const std::string_view cgroup = c > 0 ? procfs::cgroupPath(std::string_view(text_.data(), static_cast<size_t>(c))) : std::string_view();
    const AppRegistry::Placement placement = apps_.place(cgroup, p.uid);
    p.cgroupGroup = placement.group;
    p.cgroupSection = placement.section;
    p.tentativeApp = placement.tentativeApp;
    p.userManager = placement.userManager;
    p.unit = placement.unit;
    p.examined = tick_;
}

void Collector::resolve(Proc &p)
{
    if (p.resolved == tick_)
        return;
    p.resolved = tick_;
    Proc *parent = find(p.ppid);
    if (parent && parent->examined == tick_)
        resolve(*parent); // its final group decides ours

    uint32_t group = p.cgroupGroup;
    Section section = p.cgroupSection;
    if (p.steamApp) {
        group = apps_.steamGame(p.steamApp);
        section = Section::Apps;
    } else if (parent && apps_.inheritedByChildren(parent->group) && parent->cgroupGroup == p.cgroupGroup) {
        group = parent->group;
        section = parent->section;
    } else if (parent && apps_.isApp(parent->group)
               && (p.tentativeApp || p.cgroupSection == Section::Background
                   || (parent->cgroupGroup == p.cgroupGroup && parent->group != p.cgroupGroup)
                   || (p.cgroupSection == Section::Apps && parent->unit != p.unit && unitPredates(p, parent->startTime)))) {
        // Started by an application, outside a unit of its own: in a terminal tab's scope, in the
        // unit of the launcher its parent was attributed away from (below), or left behind in the
        // launcher's unit when the app moved itself into a scope (Chromium, Electron). A launcher
        // that is an application itself was running there before the app; a unit made for the
        // process was not.
        group = parent->group;
        section = Section::Apps;
    } else if (p.cgroupSection != Section::System && parent && parent->userManager && unitPredates(p, p.startTime)) {
        // A detached process that appeared in a running unit: an application started by a launcher
        // that does not give each app a unit of its own, itself run as a service or as an application
        // (e.g. from the desktop's autostart).
        if (const uint32_t app = identify(p)) {
            group = app;
            section = Section::Apps;
        }
    } else if (apps_.isUnidentifiedApp(group)) {
        // Chromium's default scope name, for one, is the same for every application that keeps it.
        if (const uint32_t app = identify(p))
            group = app;
    }
    p.group = group;
    p.section = section;
}

uint32_t Collector::identify(const Proc &p)
{
    char path[48];
    const ssize_t n = procfs::readFile(proc_.get(), procfs::pidPath(path, p.pid, "cmdline"), text_.data(), kCommandLineCap);
    std::string_view argv(text_.data(), n > 0 ? static_cast<size_t>(n) : 0);
    std::string_view first;
    for (int i = 0; !argv.empty(); ++i) {
        const size_t nul = argv.find('\0');
        const std::string_view arg = argv.substr(0, nul);
        argv.remove_prefix(nul == std::string_view::npos ? argv.size() : nul + 1);
        if (i == 1)
            first = arg;
        uint32_t app = 0;
        if (arg.starts_with('/') && (arg.ends_with(".asar") || arg.contains("/resources/app/")))
            app = apps_.electronApp(arg);
        else if (arg.ends_with(".kioworker.socket"))
            app = apps_.kioWorkerApp(arg);
        if (app)
            return app;
    }
    char exe[PATH_MAX];
    return apps_.launchedApp(procfs::exePath(proc_.get(), p.pid, exe), p.name, first);
}

// Whether the unit of `p` has a process started before `startTime`.
bool Collector::unitPredates(const Proc &p, uint64_t startTime) const
{
    return std::any_of(procs_.begin(), procs_.end(), [&](const Proc &q) { return q.unit == p.unit && q.startTime < startTime; });
}

void Collector::sampleDevices(bool gpu, bool gpuMemory)
{
    if (gpu)
        gpu_.begin(nowNs_);
    const bool drm = gpu && gpu_.fdinfoCapable();
    for (Proc &p : procs_) {
        if (p.kernelThread)
            continue;
        const bool rescan = drm && p.looks == Proc::Looks::Settled && tick_ >= p.nextFdScan;
        if (rescan)
            p.nextFdScan = tick_ + kRescanTicks + static_cast<uint32_t>(p.pid % 16);
        // Reading fdinfo is not free (drivers walk their buffer lists): idle clients back off.
        const bool readDrm = rescan || (drm && !p.drmFds.empty() && tick_ >= p.nextDrmRead);
        if (readDrm)
            p.nextDrmRead = tick_ + GpuMonitor::kIdleReadTicks; // takeFdinfo shortens it for active clients
        if (p.io == Proc::Io::Helper) {
            if (ioDue(p)) {
                helper_.add(p.pid, helper::kIo);
                p.nextIoRead = tick_ + kIdleIoTicks;
            }
            if (rescan) {
                p.drmFds.clear();
                helper_.add(p.pid, helper::kScanDrm);
            } else if (readDrm) {
                for (const int32_t fd : p.drmFds)
                    helper_.add(p.pid, fd);
            }
        } else if (p.io == Proc::Io::Direct && readDrm) {
            if (rescan)
                scanDrmFds(p);
            readDrmFds(p);
        }
    }
    if (!helper_.empty()) {
        const bool ok = helper_.exchange(
            [this](const helper::Record &record, std::string_view payload) { onHelperRecord(record, payload); });
        if (!ok) {
            for (Proc &p : procs_) {
                if (p.io == Proc::Io::Helper) {
                    p.io = Proc::Io::Unavailable;
                    p.ioValid = false;
                }
            }
        }
    }
    if (gpu) {
        gpu_.sampleNvml(gpuMemory);
        gpu_.end();
    }
}

void Collector::scanDrmFds(Proc &p)
{
    p.drmFds.clear();
    char path[48];
    const procfs::Fd dir(procfs::openDir(proc_.get(), procfs::pidPath(path, p.pid, "fd")));
    if (!dir)
        return;
    procfs::forEachNumbered<int32_t>(dir.get(), dents_.data(), dents_.size(), [&](int32_t fd, const char *name) {
        char target[64];
        const ssize_t len = ::readlinkat(dir.get(), name, target, sizeof target);
        if (len > 0 && gpu_.isDrmNode(std::string_view(target, static_cast<size_t>(len))))
            p.drmFds.push_back(fd);
        return true;
    });
}

void Collector::readDrmFds(Proc &p)
{
    char path[48];
    for (size_t i = p.drmFds.size(); i-- > 0;) {
        const ssize_t n = procfs::readFile(proc_.get(), procfs::pidPath(path, p.pid, "fdinfo", p.drmFds[i]), text_.data(), text_.size());
        takeFdinfo(p, p.drmFds[i], std::string_view(text_.data(), n > 0 ? static_cast<size_t>(n) : 0));
    }
}

// One fdinfo reading of a DRM descriptor, from /proc or the helper; empty when it is not (or no
// longer) a DRM client.
void Collector::takeFdinfo(Proc &p, int32_t fd, std::string_view fdinfo)
{
    const auto known = std::find(p.drmFds.begin(), p.drmFds.end(), fd);
    const GpuMonitor::Client client = fdinfo.empty() ? GpuMonitor::Client::None : gpu_.addFdinfo(p.pid, fdinfo);
    if (client == GpuMonitor::Client::None) {
        if (known != p.drmFds.end())
            p.drmFds.erase(known);
        return;
    }
    if (known == p.drmFds.end())
        p.drmFds.push_back(fd);
    if (client == GpuMonitor::Client::Active)
        p.nextDrmRead = tick_ + 1;
}

void Collector::onHelperRecord(const helper::Record &record, std::string_view payload)
{
    Proc *p = find(record.pid);
    if (!p)
        return;
    if (record.fd != helper::kIo) {
        takeFdinfo(*p, record.fd, payload);
        return;
    }
    uint64_t bytes;
    if (payload.size() == sizeof bytes) {
        std::memcpy(&bytes, payload.data(), sizeof bytes);
        recordIo(*p, bytes);
    } else {
        p->ioValid = false;
    }
}

void Collector::noteUser(uid_t uid)
{
    const auto it = std::lower_bound(users_.begin(), users_.end(), uid);
    if (it != users_.end() && *it == uid)
        return;
    users_.insert(it, uid);
    // Once per uid, here rather than on the UI thread: NSS may ask services (userdb, LDAP) that
    // are slow to answer.
    passwd entry{};
    passwd *found = nullptr;
    char buf[16 * 1024];
    UserInfo &user = newUsers_.emplace_back();
    user.uid = uid;
    if (::getpwuid_r(uid, &entry, buf, sizeof buf, &found) == 0 && found)
        user.name = found->pw_name;
    else
        user.name = std::to_string(uid);
}

void Collector::setKernelThreads(bool show)
{
    kernelThreads_ = show;
    for (Proc &p : procs_) {
        if (!p.kernelThread)
            continue;
        if (show) {
            p.hasPrev = false;
            p.infoDirty = true;
        } else {
            p.statFd.reset();
        }
    }
}

void Collector::emit(Snapshot &out, bool rates, double seconds, bool gpuEnabled)
{
    static const std::vector<GpuMonitor::Usage> noGpu;
    const double cpuScale = rates ? 100.0 / (seconds * 1e9 / static_cast<double>(nsPerTick_) * cpus_) : 0.0;
    const std::vector<GpuMonitor::Usage> &gpu = gpuEnabled ? gpu_.usage() : noGpu;
    auto g = gpu.begin();
    out.processes.reserve(procs_.size());
    for (Proc &p : procs_) {
        if (p.kernelThread && !kernelThreads_)
            continue;
        ProcessSample &s = out.processes.emplace_back();
        out.system.threads += p.threads;
        s.pid = p.pid;
        s.uid = p.uid;
        s.startTime = p.startTime;
        s.group = p.group;
        s.section = p.section;
        s.state = p.state;
        s.memory = p.memory;
        s.swap = p.swap;
        const bool deltas = rates && p.hasPrev;
        if (deltas && p.cpuTicks >= p.prevCpuTicks)
            s.cpu = static_cast<float>(static_cast<double>(p.cpuTicks - p.prevCpuTicks) * cpuScale);
        if (p.ioValid) {
            s.diskRate = 0;
            if (p.ioFresh) {
                if (rates && p.prevIoValid && p.ioBytes >= p.prevIoBytes && p.ioNs > p.prevIoNs) {
                    uint64_t bytes = p.ioBytes - p.prevIoBytes;
                    const uint64_t credited = std::min(bytes, p.ioCredit);
                    bytes -= credited;
                    p.ioCredit -= credited;
                    s.diskRate = static_cast<double>(bytes) * 1e9 / static_cast<double>(p.ioNs - p.prevIoNs);
                }
                p.prevIoBytes = p.ioBytes;
                p.prevIoNs = p.ioNs;
                p.prevIoValid = true;
            }
        }
        p.ioFresh = false;
        if (p.ioCredit > 0 && tick_ - p.creditTick >= 2)
            p.ioCredit = 0;
        while (g != gpu.end() && g->pid < p.pid)
            ++g;
        if (g != gpu.end() && g->pid == p.pid) {
            s.gpu = g->percent;
            s.gpuMemory = g->memory;
        }
        if (p.infoDirty) {
            s.info = static_cast<int32_t>(out.infos.size());
            out.infos.push_back({p.name, p.commandLine});
            p.infoDirty = false;
        }
        p.prevCpuTicks = p.cpuTicks;
        p.hasPrev = true;
    }
    apps_.takeNew(out.groups);
    out.users.swap(newUsers_); // out.users was empty, so newUsers_ is now
    out.system.processes = static_cast<uint32_t>(out.processes.size());
    out.totals.gpu = gpuEnabled ? gpu_.total() : -1.0f;
    out.system.gpusSampled = gpuEnabled;
    if (gpuEnabled)
        out.system.gpus = gpu_.devices(); // reuses the recycled snapshot's capacity
    out.helperActive = helper_.active();
}

} // namespace wp
