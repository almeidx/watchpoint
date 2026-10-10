#include "collector.h"

#include "procparse.h"

#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstring>
#include <optional>

namespace wp {
namespace {

constexpr uint64_t kSettleNs = 3'000'000'000;   // re-examine young processes once they are this old
constexpr uint32_t kRescanTicks = 64;           // DRM descriptor rescan period per process
constexpr uint32_t kIdleDrmTicks = 4;           // fdinfo of idle GPU clients is read this rarely
constexpr uint32_t kIdleIoTicks = 4;            // I/O counters of processes that did not run, likewise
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

// "<pid>/<dir>/<fd>"
const char *fdPath(char (&buf)[48], pid_t pid, std::string_view dir, int32_t fd)
{
    procfs::pidPath(buf, pid, dir);
    char *end = buf + std::strlen(buf);
    *end++ = '/';
    *std::to_chars(end, buf + sizeof buf - 1, fd).ptr = '\0';
    return buf;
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

} // namespace

struct Collector::Proc {
    enum class Io : uint8_t { Direct, Helper, Unavailable };

    pid_t pid = 0;
    pid_t ppid = 0;
    uid_t uid = 0;
    uint64_t startTime = 0;
    char state = 'R';
    bool kernelThread = false;
    uint8_t looks = 0;        // 0: not examined, 1: examined while young, 2: settled
    Io io = Io::Unavailable;
    bool hasPrev = false;     // prevCpuTicks belongs to the previous sample
    bool infoDirty = true;
    // I/O counters are read when the process ran (or every kIdleIoTicks); rates are measured over
    // the time between two readings.
    bool ioValid = false;     // ioBytes/ioNs hold a reading
    bool ioFresh = false;     // ...taken during this sample
    bool prevIoValid = false; // prevIoBytes/prevIoNs hold the reading the next rate starts from
    procfs::Fd statFd;
    procfs::Fd statmFd;
    procfs::Fd ioFd;
    uint64_t cpuTicks = 0;
    uint64_t prevCpuTicks = 0;
    uint64_t rssPages = UINT64_MAX; // statm is re-read only when stat's RSS moves
    uint64_t memory = 0;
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

Collector::Collector()
    : proc_(::open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC))
    , stat_(::open("/proc/stat", O_RDONLY | O_CLOEXEC))
    , meminfo_(::open("/proc/meminfo", O_RDONLY | O_CLOEXEC))
    , diskstats_(::open("/proc/diskstats", O_RDONLY | O_CLOEXEC))
    , dents_(64 * 1024)
    , text_(64 * 1024) // one pread of /proc/stat or /proc/diskstats must not be truncated on large systems
{
    if (const long ticks = ::sysconf(_SC_CLK_TCK); ticks > 0)
        nsPerTick_ = 1'000'000'000 / static_cast<uint64_t>(ticks);
    if (const long page = ::sysconf(_SC_PAGESIZE); page > 0)
        pageSize_ = static_cast<uint64_t>(page);
    raiseDescriptorLimit();
}

Collector::~Collector() = default;

void Collector::startHelper()
{
    std::vector<std::string> candidates;
    char self[4096];
    const ssize_t n = ::readlink("/proc/self/exe", self, sizeof self - 1);
    if (n > 0) {
        const std::string_view exe(self, static_cast<size_t>(n));
        candidates.emplace_back(std::string(exe.substr(0, exe.rfind('/') + 1)) + "watchpoint-helper");
    }
    candidates.emplace_back(WATCHPOINT_HELPER_PATH);
    helper_.start(candidates);
}

uint64_t Collector::startNs(uint64_t startTicks) const
{
    return startTicks * nsPerTick_;
}

Collector::Proc *Collector::find(pid_t pid)
{
    const auto it = std::lower_bound(procs_.begin(), procs_.end(), pid, [](const Proc &p, pid_t v) { return p.pid < v; });
    return it != procs_.end() && it->pid == pid ? &*it : nullptr;
}

void Collector::collect(Snapshot &out, const Options &options, bool baseline)
{
    out.clear();
    ++tick_;
    const uint64_t now = nowNs_ = boottimeNs();
    const double seconds = lastNs_ ? static_cast<double>(now - lastNs_) / 1e9 : 0.0;
    const bool rates = !baseline && seconds > 0.01;
    if (options.kernelThreads != kernelThreads_)
        setKernelThreads(options.kernelThreads);

    sampleTotals(out.totals, rates, seconds);
    listPids();

    // Merge the sorted pid listing with the sorted table of known processes.
    next_.clear();
    reaped_.clear();
    size_t i = 0;
    for (const pid_t pid : pids_) {
        while (i < procs_.size() && procs_[i].pid < pid)
            retire(procs_[i++]);
        if (i < procs_.size() && procs_[i].pid == pid) {
            Proc &p = procs_[i++];
            const bool hidden = p.kernelThread && !kernelThreads_;
            if (hidden ? stillHiddenThread(p) : refresh(p, now)) {
                next_.push_back(std::move(p));
                continue;
            }
            retire(p); // exited, or the pid now belongs to another process
        }
        if (!admit(next_.emplace_back(), pid, rates, now))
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
                readIo(*p, now);
            else
                p->nextIoRead = tick_;
        }
    }
    classify(now);
    // NVML start-up is slow: never on the first sample, which should reach the screen at once.
    const bool gpu = options.gpu && tick_ > 1;
    gpu_.setNvmlEnabled(gpu);
    sampleDevices(options, gpu, now);
    emit(out, rates, seconds, gpu);
    lastNs_ = now;
}

void Collector::sampleTotals(Totals &totals, bool rates, double seconds)
{
    ssize_t n = procfs::reread(stat_.get(), text_.data(), text_.size());
    if (n > 0) {
        std::string_view text(text_.data(), static_cast<size_t>(n));
        std::string_view line = parse::nextLine(text);
        if (line.starts_with("cpu ")) {
            line.remove_prefix(4);
            uint64_t v[8] = {}; // user nice system idle iowait irq softirq steal (guest is inside user)
            for (uint64_t &value : v)
                parse::number(line, value);
            const uint64_t busy = v[0] + v[1] + v[2] + v[5] + v[6] + v[7];
            const uint64_t total = busy + v[3] + v[4];
            if (rates && total > cpuTotal_ && busy >= cpuBusy_)
                totals.cpu = static_cast<float>(static_cast<double>(busy - cpuBusy_) * 100.0 / static_cast<double>(total - cpuTotal_));
            cpuBusy_ = busy;
            cpuTotal_ = total;
        }
        int cpus = 0;
        while (!text.empty()) {
            line = parse::nextLine(text);
            if (line.size() < 4 || !line.starts_with("cpu") || line[3] < '0' || line[3] > '9')
                break;
            ++cpus;
        }
        if (cpus > 0)
            cpus_ = cpus;
    }

    n = procfs::reread(meminfo_.get(), text_.data(), text_.size());
    if (n > 0) {
        uint64_t total = 0, available = 0;
        parse::forEachField(std::string_view(text_.data(), static_cast<size_t>(n)), [&](std::string_view key, std::string_view value) {
            if (key == "MemTotal")
                parse::number(value, total);
            else if (key == "MemAvailable")
                parse::number(value, available);
        });
        if (total > 0 && available <= total) {
            totals.memoryTotal = total * 1024;
            totals.memory = static_cast<float>(static_cast<double>(total - available) * 100.0 / static_cast<double>(total));
        }
    }

    // Busiest physical disk: share of wall time with I/O in flight (field 13 of /proc/diskstats).
    n = procfs::reread(diskstats_.get(), text_.data(), text_.size());
    for (std::string_view text(text_.data(), n > 0 ? static_cast<size_t>(n) : 0); !text.empty();) {
        std::string_view line = parse::nextLine(text);
        unsigned major, minor;
        if (!parse::number(line, major) || !parse::number(line, minor))
            continue;
        parse::skipBlanks(line);
        const std::string_view name = line.substr(0, line.find(' '));
        line.remove_prefix(name.size());
        uint64_t f[10] = {};
        bool ok = true;
        for (uint64_t &value : f)
            ok = ok && parse::number(line, value);
        if (!ok)
            continue;
        auto disk = std::find_if(disks_.begin(), disks_.end(), [&](const Disk &d) { return d.name == name; });
        if (disk == disks_.end()) {
            Disk &d = disks_.emplace_back();
            d.name = name;
            d.physical = ::access(("/sys/block/" + d.name + "/device").c_str(), F_OK) == 0;
            d.ioMs = f[9];
            continue;
        }
        if (disk->physical && rates && f[9] >= disk->ioMs)
            totals.disk = std::max(totals.disk, std::min(100.0f, static_cast<float>(static_cast<double>(f[9] - disk->ioMs) / (seconds * 10.0))));
        disk->ioMs = f[9];
    }
}

void Collector::listPids()
{
    pids_.clear();
    ::lseek(proc_.get(), 0, SEEK_SET);
    for (long n; (n = ::syscall(SYS_getdents64, proc_.get(), dents_.data(), dents_.size())) > 0;) {
        for (long offset = 0; offset < n;) {
            const auto *entry = reinterpret_cast<const dirent64 *>(dents_.data() + offset);
            offset += entry->d_reclen;
            pid_t pid;
            const char *name = entry->d_name;
            const auto [end, ec] = std::from_chars(name, name + std::strlen(name), pid);
            if (ec == std::errc{} && *end == '\0' && pid > 0)
                pids_.push_back(pid);
        }
    }
    if (!std::is_sorted(pids_.begin(), pids_.end()))
        std::sort(pids_.begin(), pids_.end());
}

bool Collector::admit(Proc &p, pid_t pid, bool rates, uint64_t now)
{
    char path[48];
    p.pid = pid;
    const int fd = procfs::openAt(proc_.get(), procfs::pidPath(path, pid, "stat"));
    if (fd < 0)
        return false;
    p.statFd.reset(fd);
    procfs::Stat stat;
    const ssize_t n = procfs::reread(fd, text_.data(), text_.size());
    if (n <= 0 || !procfs::parseStat(std::string_view(text_.data(), static_cast<size_t>(n)), stat))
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
        p.looks = 2;
        p.ioValid = true; // their I/O is charged to the processes they work for
        if (!kernelThreads_)
            p.statFd.reset();
        return true;
    }
    if (const int statm = procfs::openAt(proc_.get(), procfs::pidPath(path, pid, "statm")); statm >= 0)
        p.statmFd.reset(statm);
    const int io = procfs::openAt(proc_.get(), procfs::pidPath(path, pid, "io"));
    if (io >= 0) {
        p.ioFd.reset(io);
        p.io = Proc::Io::Direct;
    } else {
        p.io = (io == -EACCES || io == -EPERM) && helper_.active() ? Proc::Io::Helper : Proc::Io::Unavailable;
    }
    readCounters(p, stat, now);
    return true;
}

// Hidden kernel threads hold no descriptor and are not re-read each sample. If one exits and another
// process takes its pid before the next sample, only the start time tells them apart, so it is
// checked every kHiddenCheckTicks ticks (staggered by pid).
bool Collector::stillHiddenThread(const Proc &p)
{
    if ((tick_ + static_cast<uint32_t>(p.pid)) % kHiddenCheckTicks != 0)
        return true;
    char path[48];
    const ssize_t n = procfs::readFile(proc_.get(), procfs::pidPath(path, p.pid, "stat"), text_.data(), text_.size());
    procfs::Stat stat;
    const bool parsed = n > 0 && procfs::parseStat(std::string_view(text_.data(), static_cast<size_t>(n)), stat);
    return parsed && stat.startTime == p.startTime;
}

bool Collector::refresh(Proc &p, uint64_t now)
{
    if (!p.statFd) { // kernel thread that was hidden until now
        char path[48];
        const int fd = procfs::openAt(proc_.get(), procfs::pidPath(path, p.pid, "stat"));
        if (fd < 0)
            return false;
        p.statFd.reset(fd);
    }
    const ssize_t n = procfs::reread(p.statFd.get(), text_.data(), text_.size());
    procfs::Stat stat;
    if (n <= 0 || !procfs::parseStat(std::string_view(text_.data(), static_cast<size_t>(n)), stat)
        || stat.startTime != p.startTime)
        return false;
    applyStat(p, stat);
    if (!p.kernelThread)
        readCounters(p, stat, now);
    return true;
}

void Collector::applyStat(Proc &p, const procfs::Stat &stat)
{
    p.state = stat.state;
    p.ppid = stat.ppid;
    p.cpuTicks = stat.utime + stat.stime;
    if (stat.comm != p.comm) {
        if (p.kernelThread) {
            p.name = stat.comm; // kworkers append their current workqueue
            p.infoDirty = true;
        } else if (!p.comm.empty()) {
            p.looks = 0; // exec: name, command line, uid and group may all have changed
        }
        p.comm = stat.comm;
    }
}

void Collector::readCounters(Proc &p, const procfs::Stat &stat, uint64_t now)
{
    if (p.statmFd && stat.rssPages != p.rssPages) {
        p.rssPages = stat.rssPages;
        char buf[256];
        const ssize_t n = procfs::reread(p.statmFd.get(), buf, sizeof buf);
        uint64_t resident, shared;
        if (n > 0 && procfs::parseStatm(std::string_view(buf, static_cast<size_t>(n)), resident, shared))
            p.memory = (resident > shared ? resident - shared : 0) * pageSize_;
    }
    if (p.io == Proc::Io::Direct && ioDue(p))
        readIo(p, now);
}

bool Collector::ioDue(const Proc &p) const
{
    // A process that did not run issued no I/O worth showing now; it is still read every few
    // ticks so that small amounts are not deferred for long.
    return !p.prevIoValid || p.cpuTicks != p.prevCpuTicks || tick_ >= p.nextIoRead;
}

void Collector::readIo(Proc &p, uint64_t now)
{
    char buf[512];
    const ssize_t n = procfs::reread(p.ioFd.get(), buf, sizeof buf);
    parse::IoCounters counters;
    if (n > 0 && parse::ioCounters(std::string_view(buf, static_cast<size_t>(n)), counters)) {
        p.ioBytes = counters.readBytes + counters.writeBytes;
        p.ioNs = now;
        p.ioValid = p.ioFresh = true;
        p.nextIoRead = tick_ + kIdleIoTicks;
        return;
    }
    // e.g. it exec'd a setuid binary
    p.ioFd.reset();
    p.ioValid = false;
    p.io = (n == -EACCES || n == -EPERM) && helper_.active() ? Proc::Io::Helper : Proc::Io::Unavailable;
}

void Collector::retire(const Proc &p)
{
    // The parent's counters absorb the I/O of children it reaps; remember what was already shown.
    if (!p.kernelThread && p.ioValid && p.ioBytes > 0)
        reaped_.emplace_back(p.ppid, p.ioBytes);
}

void Collector::classify(uint64_t now)
{
    examined_.clear();
    for (Proc &p : procs_) {
        if (p.looks >= 2)
            continue;
        const uint64_t start = startNs(p.startTime);
        const bool settled = now > start && now - start >= kSettleNs;
        if (p.looks == 1 && !settled)
            continue;
        examine(p);
        examined_.push_back(&p);
        p.looks = settled ? 2 : 1;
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
    if (p.looks == 0) {
        const ssize_t n = procfs::readFile(proc_.get(), procfs::pidPath(path, p.pid, "status"), text_.data(), text_.size());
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
                   || (parent->cgroupGroup == p.cgroupGroup && parent->group != p.cgroupGroup))) {
        // Started by an application, outside a unit of its own: in a terminal tab's scope, left
        // behind in the launcher's unit when the app moved itself into a scope (Chromium, Electron),
        // or in the unit of the launcher its parent was attributed away from (below).
        group = parent->group;
        section = Section::Apps;
    } else if (p.cgroupSection != Section::System && parent && parent->userManager && joinedLater(p)) {
        // A detached process that appeared in a running unit: an application started by a launcher
        // that does not give each app a unit of its own (e.g. Vicinae without a launch prefix, run as
        // a service or as an application itself, such as from Plasma's autostart). Attributed by its
        // program.
        if (const uint32_t app = appOfExecutable(p)) {
            group = app;
            section = Section::Apps;
        }
    }
    p.group = group;
    p.section = section;
}

bool Collector::joinedLater(const Proc &p)
{
    if (oldestTick_ != tick_) {
        oldestTick_ = tick_;
        oldest_.assign(apps_.groupCount() + 1, UINT64_MAX);
        for (const Proc &q : procs_) {
            if (q.cgroupGroup < oldest_.size())
                oldest_[q.cgroupGroup] = std::min(oldest_[q.cgroupGroup], q.startTime);
        }
    }
    // Not the first process of its unit, which is the service itself.
    return p.cgroupGroup < oldest_.size() && oldest_[p.cgroupGroup] < p.startTime;
}

uint32_t Collector::appOfExecutable(const Proc &p)
{
    char path[48];
    char target[PATH_MAX];
    const ssize_t n = ::readlinkat(proc_.get(), procfs::pidPath(path, p.pid, "exe"), target, sizeof target);
    std::string_view exe(target, n > 0 ? static_cast<size_t>(n) : 0);
    if (exe.ends_with(" (deleted)")) // replaced by an upgrade while running
        exe.remove_suffix(10);
    if (const size_t slash = exe.rfind('/'); slash != std::string_view::npos)
        exe.remove_prefix(slash + 1);
    return apps_.launchedApp(exe, p.name);
}

void Collector::sampleDevices(const Options &options, bool gpu, uint64_t now)
{
    if (gpu)
        gpu_.begin(now);
    const bool drm = gpu && gpu_.fdinfoCapable();
    for (Proc &p : procs_) {
        if (p.kernelThread)
            continue;
        const bool rescan = drm && p.looks == 2 && tick_ >= p.nextFdScan;
        if (rescan)
            p.nextFdScan = tick_ + kRescanTicks + static_cast<uint32_t>(p.pid % 16);
        // Reading fdinfo is not free (drivers walk their buffer lists): idle clients back off.
        const bool readDrm = rescan || (!p.drmFds.empty() && tick_ >= p.nextDrmRead);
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
            if (readDrm)
                p.nextDrmRead = tick_ + kIdleDrmTicks; // onHelperRecord shortens it for active clients
        } else if (drm && p.io == Proc::Io::Direct && readDrm) {
            if (rescan)
                scanDrmFds(p);
            p.nextDrmRead = tick_ + (readDrmFds(p) ? 1 : kIdleDrmTicks);
        }
    }
    if (!helper_.empty()) {
        const bool ok = helper_.exchange([this](const helper::Record &record, std::string_view payload) {
            onHelperRecord(record, payload);
        });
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
        gpu_.sampleNvml(options.gpuMemory);
        gpu_.end();
    }
}

void Collector::scanDrmFds(Proc &p)
{
    p.drmFds.clear();
    char path[48];
    procfs::Fd dir(::openat(proc_.get(), procfs::pidPath(path, p.pid, "fd"), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dir)
        return;
    for (long n; (n = ::syscall(SYS_getdents64, dir.get(), dents_.data(), dents_.size())) > 0;) {
        for (long offset = 0; offset < n;) {
            const auto *entry = reinterpret_cast<const dirent64 *>(dents_.data() + offset);
            offset += entry->d_reclen;
            int32_t fd;
            const char *name = entry->d_name;
            const auto [end, ec] = std::from_chars(name, name + std::strlen(name), fd);
            if (ec != std::errc{} || *end != '\0')
                continue;
            char target[64];
            const ssize_t len = ::readlinkat(dir.get(), name, target, sizeof target);
            if (len > 0 && gpu_.isDrmNode(std::string_view(target, static_cast<size_t>(len))))
                p.drmFds.push_back(fd);
        }
    }
}

bool Collector::readDrmFds(Proc &p)
{
    char path[48];
    bool active = false;
    for (size_t i = 0; i < p.drmFds.size();) {
        const ssize_t n = procfs::readFile(proc_.get(), fdPath(path, p.pid, "fdinfo", p.drmFds[i]), text_.data(), text_.size());
        const GpuMonitor::Client client = n > 0 ? gpu_.addFdinfo(p.pid, std::string_view(text_.data(), static_cast<size_t>(n)))
                                                : GpuMonitor::Client::None;
        if (client == GpuMonitor::Client::None) {
            p.drmFds.erase(p.drmFds.begin() + static_cast<ptrdiff_t>(i)); // closed or reused for something else
            continue;
        }
        active |= client == GpuMonitor::Client::Active;
        ++i;
    }
    return active;
}

void Collector::onHelperRecord(const helper::Record &record, std::string_view payload)
{
    Proc *p = find(record.pid);
    if (!p)
        return;
    if (record.fd == helper::kIo) {
        parse::IoCounters counters;
        if (payload.size() == sizeof counters) {
            std::memcpy(&counters, payload.data(), sizeof counters);
            p->ioBytes = counters.readBytes + counters.writeBytes;
            p->ioNs = nowNs_;
            p->ioValid = p->ioFresh = true;
        } else {
            p->ioValid = false;
        }
        return;
    }
    const auto known = std::find(p->drmFds.begin(), p->drmFds.end(), record.fd);
    const GpuMonitor::Client client = payload.empty() ? GpuMonitor::Client::None : gpu_.addFdinfo(p->pid, payload);
    if (client == GpuMonitor::Client::None) {
        if (known != p->drmFds.end())
            p->drmFds.erase(known);
        return;
    }
    if (known == p->drmFds.end())
        p->drmFds.push_back(record.fd);
    if (client == GpuMonitor::Client::Active)
        p->nextDrmRead = tick_ + 1;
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
        s.pid = p.pid;
        s.uid = p.uid;
        s.startTime = p.startTime;
        s.group = p.group;
        s.section = p.section;
        s.state = p.state;
        s.memory = p.memory;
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
    out.totals.gpu = gpuEnabled ? gpu_.total() : -1.0f;
    out.helperActive = helper_.active();
}

} // namespace wp
