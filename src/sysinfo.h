#pragma once

// What the Performance tab tells about the hardware, read from /proc, /sys and pci.ids. Static
// descriptions are read once per device, when first shown; they cost a few milliseconds.

#include <QString>
#include <QStringList>

#include <cstdint>
#include <string>

namespace wp::sysinfo {

struct Cpu {
    enum class Virtualization : uint8_t { Unknown, Unsupported, Supported, Enabled };

    QString model;
    double baseMHz = 0; // 0: not reported
    double maxMHz = 0;
    int sockets = 0;
    int cores = 0;
    int logical = 0;
    Virtualization virtualization = Virtualization::Unknown;
    uint64_t cache[3] = {}; // L1 (data and instruction), L2, L3: bytes over all instances
};
Cpu cpu();

struct Disk {
    enum class Kind : uint8_t { Hdd, Ssd, Nvme, Removable };

    QString model;
    Kind kind = Kind::Ssd;
    uint64_t capacity = 0; // bytes
    QStringList mounts;    // mount points of its partitions and of what is stacked on them, shortest first
};
Disk disk(const std::string &name);

struct Network {
    QString adapter; // hardware name; empty when unknown
    QString driver;
    bool wireless = false;
};
Network network(const std::string &name);

struct NetworkState {
    QString ipv4;
    QString ipv6;
    int linkMbps = 0; // 0: not reported (Wi-Fi, no link)
};
NetworkState networkState(const std::string &name);

struct Gpu {
    QString name;
    QString driver;
};
Gpu gpu(const std::string &slot);

} // namespace wp::sysinfo
