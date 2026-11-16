#include "sysinfo.h"

#include "paths.h"
#include "procfs.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <algorithm>
#include <fstream>
#include <set>
#include <vector>

namespace wp::sysinfo {
namespace {

// A small sysfs or procfs file, without its trailing whitespace; empty when unreadable.
std::string readText(const std::string &path)
{
    char buf[4096];
    const ssize_t n = procfs::readFile(AT_FDCWD, path.c_str(), buf, sizeof buf);
    std::string_view text(buf, n > 0 ? static_cast<size_t>(n) : 0);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return std::string(text);
}

template<class T>
bool readNumber(const std::string &path, T &out)
{
    const std::string text = readText(path);
    std::string_view view = text;
    return procfs::number(view, out);
}

bool exists(const std::string &path)
{
    return ::access(path.c_str(), F_OK) == 0;
}

QString qstring(std::string_view s)
{
    return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())).trimmed();
}

template<class F>
void forEachEntry(const std::string &path, F &&f)
{
    DIR *dir = ::opendir(path.c_str());
    if (!dir)
        return;
    while (const dirent *entry = ::readdir(dir)) {
        const std::string_view name = entry->d_name;
        if (name != "." && name != "..")
            f(name);
    }
    ::closedir(dir);
}

// Text between the first '[' and the following ']', or empty.
std::string_view bracketed(std::string_view s)
{
    const size_t open = s.find('[');
    const size_t close = s.find(']', open);
    return open == std::string_view::npos || close == std::string_view::npos ? std::string_view() : s.substr(open + 1, close - open - 1);
}

// "Vendor Device" from the PCI ID database. `marketing`: prefer the bracketed part of the device
// name, which graphics cards use for their product name ("AD104 [GeForce RTX 4070]") and other
// devices for code names.
QString pciName(const std::string &sysDevice, bool marketing)
{
    std::string vendor = readText(sysDevice + "/vendor");
    std::string device = readText(sysDevice + "/device");
    if (vendor.size() != 6 || device.size() != 6) // "0x10de"
        return {};
    vendor.erase(0, 2);
    device.erase(0, 2);
    for (const char *path : {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids", "/usr/share/pci.ids"}) {
        std::ifstream file(path);
        if (!file)
            continue;
        std::string vendorName;
        for (std::string line; std::getline(file, line);) {
            if (vendorName.empty()) {
                if (line.starts_with(vendor) && line.size() > 6)
                    vendorName = line.substr(6);
                continue;
            }
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() != '\t')
                break; // the next vendor: device not listed
            if (line.size() > 7 && line[1] != '\t' && std::string_view(line).substr(1, 4) == device) {
                std::string_view name = std::string_view(line).substr(7);
                if (const std::string_view product = bracketed(name); marketing && !product.empty())
                    name = product;
                // "Advanced Micro Devices, Inc. [AMD/ATI]" -> "AMD", "NVIDIA Corporation" -> "NVIDIA".
                std::string_view brand = bracketed(vendorName);
                brand = brand.empty() ? std::string_view(vendorName) : brand;
                brand = brand.substr(0, brand.find_first_of(" /"));
                return qstring(brand) + u' ' + qstring(name);
            }
        }
        return {};
    }
    return {};
}

std::string driverOf(const std::string &sysDevice)
{
    return std::string(paths::baseName(paths::realPath(sysDevice + "/driver")));
}

// "48K", "1M": bytes.
uint64_t cacheSize(std::string_view text)
{
    uint64_t n = 0;
    if (!procfs::number(text, n))
        return 0;
    constexpr uint64_t kKiB = 1024;
    return text.starts_with('K') ? n * kKiB : text.starts_with('M') ? n * kKiB * kKiB : text.starts_with('G') ? n * kKiB * kKiB * kKiB : n;
}

// Whole disks beneath a block device: itself, the disk of a partition, or (recursively) the
// devices that device-mapper or md stack it on.
void baseDisks(const std::string &block, std::vector<std::string> &out, int depth = 0)
{
    const std::string sys = "/sys/class/block/" + block;
    if (exists(sys + "/partition")) {
        const std::string real = paths::realPath(sys); // .../block/nvme0n1/nvme0n1p2
        const size_t slash = real.rfind('/');
        if (slash != std::string::npos)
            out.emplace_back(paths::baseName(std::string_view(real).substr(0, slash)));
        return;
    }
    bool stacked = false;
    if (depth < 8) {
        forEachEntry(sys + "/slaves", [&](std::string_view slave) {
            stacked = true;
            baseDisks(std::string(slave), out, depth + 1);
        });
    }
    if (!stacked)
        out.push_back(block);
}

// mountinfo escapes blanks and backslashes in octal.
std::string unescape(std::string_view s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '3') {
            out += static_cast<char>((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0'));
            i += 3;
        } else {
            out += s[i];
        }
    }
    return out;
}

QStringList mountsOf(const std::string &disk)
{
    std::ifstream file("/proc/self/mountinfo");
    std::vector<std::string> mounts;
    std::vector<std::string> disks;
    for (std::string line; std::getline(file, line);) {
        // id parent major:minor root mount-point options [optional fields] - type source super-options
        std::vector<std::string_view> fields;
        for (std::string_view rest = line; !rest.empty();) {
            const size_t space = rest.find(' ');
            fields.push_back(rest.substr(0, space));
            rest.remove_prefix(space == std::string_view::npos ? rest.size() : space + 1);
        }
        const auto dash = std::find(fields.begin(), fields.end(), "-");
        if (fields.size() < 5 || fields.end() - dash < 3)
            continue;
        // Btrfs reports an anonymous device number: the source names the real one.
        std::string number(fields[2]);
        const std::string source(dash[2]);
        if (struct stat st{}; source.starts_with("/dev/") && ::stat(source.c_str(), &st) == 0 && S_ISBLK(st.st_mode))
            number = std::to_string(major(st.st_rdev)) + ':' + std::to_string(minor(st.st_rdev));
        const std::string block(paths::baseName(paths::realPath("/sys/dev/block/" + number)));
        if (block.empty())
            continue;
        disks.clear();
        baseDisks(block, disks);
        if (std::find(disks.begin(), disks.end(), disk) != disks.end())
            mounts.push_back(unescape(fields[4]));
    }
    std::sort(mounts.begin(), mounts.end(),
              [](const std::string &a, const std::string &b) { return a.size() != b.size() ? a.size() < b.size() : a < b; });
    mounts.erase(std::unique(mounts.begin(), mounts.end()), mounts.end());
    QStringList out;
    for (const std::string &mount : mounts)
        out << QString::fromStdString(mount);
    return out;
}

} // namespace

Cpu cpu()
{
    Cpu out;
    char buf[16 * 1024]; // the first processor's block is enough
    const ssize_t n = procfs::readFile(AT_FDCWD, "/proc/cpuinfo", buf, sizeof buf);
    bool flagsSeen = false;
    bool virtualization = false;
    procfs::forEachField(std::string_view(buf, n > 0 ? static_cast<size_t>(n) : 0), [&](std::string_view key, std::string_view value) {
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
            key.remove_suffix(1);
        if (out.model.isEmpty() && (key == "model name" || key == "Model" || key == "cpu model"))
            out.model = qstring(value);
        if (!flagsSeen && key == "flags") {
            flagsSeen = true;
            for (std::string_view flags = value; !flags.empty();) {
                const size_t space = flags.find(' ');
                const std::string_view flag = flags.substr(0, space);
                virtualization = virtualization || flag == "vmx" || flag == "svm";
                flags.remove_prefix(space == std::string_view::npos ? flags.size() : space + 1);
            }
        }
    });
    if (flagsSeen)
        out.virtualization = !virtualization    ? Cpu::Virtualization::Unsupported
                           : exists("/dev/kvm") ? Cpu::Virtualization::Enabled
                                                : Cpu::Virtualization::Supported;

    const std::string root = "/sys/devices/system/cpu/";
    if (uint64_t kHz = 0; readNumber(root + "cpu0/cpufreq/base_frequency", kHz)) // intel_pstate
        out.baseMHz = static_cast<double>(kHz) / 1000.0;
    else if (uint64_t mhz = 0; readNumber(root + "cpu0/acpi_cppc/nominal_freq", mhz))
        out.baseMHz = static_cast<double>(mhz);
    if (uint64_t kHz = 0; readNumber(root + "cpu0/cpufreq/cpuinfo_max_freq", kHz))
        out.maxMHz = static_cast<double>(kHz) / 1000.0;

    std::set<std::string> packages, cores, caches;
    forEachEntry(root, [&](std::string_view name) {
        if (name.size() < 4 || !name.starts_with("cpu") || name[3] < '0' || name[3] > '9')
            return;
        const std::string cpu = root + std::string(name);
        const std::string package = readText(cpu + "/topology/physical_package_id");
        if (package.empty())
            return; // offline
        ++out.logical;
        packages.insert(package);
        std::string core = readText(cpu + "/topology/core_cpus_list");
        if (core.empty())
            core = readText(cpu + "/topology/thread_siblings_list"); // before Linux 5.7
        cores.insert(package + '/' + core);
        forEachEntry(cpu + "/cache", [&](std::string_view index) {
            if (!index.starts_with("index"))
                return;
            const std::string dir = cpu + "/cache/" + std::string(index);
            unsigned level = 0;
            if (!readNumber(dir + "/level", level) || level < 1 || level > 3)
                return;
            // One cache instance per level, type and set of CPUs sharing it.
            const std::string type = readText(dir + "/type");
            if (caches.insert(std::to_string(level) + type + readText(dir + "/shared_cpu_list")).second)
                out.cache[level - 1] += cacheSize(readText(dir + "/size"));
        });
    });
    out.sockets = static_cast<int>(packages.size());
    out.cores = static_cast<int>(cores.size());
    return out;
}

Disk disk(const std::string &name)
{
    Disk out;
    const std::string sys = "/sys/block/" + name;
    out.model = QString::fromStdString(readText(sys + "/device/model"));
    if (out.model.isEmpty())
        out.model = QString::fromStdString(readText(sys + "/device/name")); // MMC
    uint64_t sectors = 0;
    if (readNumber(sys + "/size", sectors))
        out.capacity = sectors * 512;
    int rotational = 0, removable = 0;
    readNumber(sys + "/queue/rotational", rotational);
    readNumber(sys + "/removable", removable);
    out.kind = removable                ? Disk::Kind::Removable
             : name.starts_with("nvme") ? Disk::Kind::Nvme
             : rotational               ? Disk::Kind::Hdd
                                        : Disk::Kind::Ssd;
    out.mounts = mountsOf(name);
    return out;
}

Network network(const std::string &name)
{
    Network out;
    const std::string sys = "/sys/class/net/" + name;
    out.wireless = exists(sys + "/wireless") || exists(sys + "/phy80211");
    out.adapter = pciName(sys + "/device", false);
    out.driver = QString::fromStdString(driverOf(sys + "/device"));
    return out;
}

NetworkState networkState(const std::string &name)
{
    NetworkState out;
    int speed = 0;
    if (readNumber("/sys/class/net/" + name + "/speed", speed) && speed > 0)
        out.linkMbps = speed;
    ifaddrs *list = nullptr;
    if (::getifaddrs(&list) != 0)
        return out;
    bool globalIpv6 = false;
    for (const ifaddrs *a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || name != a->ifa_name)
            continue;
        char text[INET6_ADDRSTRLEN];
        if (a->ifa_addr->sa_family == AF_INET && out.ipv4.isEmpty()) {
            if (::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in *>(a->ifa_addr)->sin_addr, text, sizeof text))
                out.ipv4 = QString::fromLatin1(text);
        } else if (a->ifa_addr->sa_family == AF_INET6 && !globalIpv6) {
            const in6_addr &address = reinterpret_cast<const sockaddr_in6 *>(a->ifa_addr)->sin6_addr;
            // A global address when there is one, else the link-local one.
            const bool global = !IN6_IS_ADDR_LINKLOCAL(&address);
            if ((global || out.ipv6.isEmpty()) && ::inet_ntop(AF_INET6, &address, text, sizeof text)) {
                out.ipv6 = QString::fromLatin1(text);
                globalIpv6 = global;
            }
        }
    }
    ::freeifaddrs(list);
    return out;
}

Gpu gpu(const std::string &slot)
{
    Gpu out;
    std::string sys = "/sys/bus/pci/devices/" + slot;
    if (exists(sys))
        out.name = pciName(sys, true);
    else
        sys = "/sys/bus/platform/devices/" + slot;
    out.driver = QString::fromStdString(driverOf(sys));
    if (out.name.isEmpty())
        out.name = out.driver.isEmpty() ? QString::fromStdString(slot) : out.driver;
    return out;
}

} // namespace wp::sysinfo
