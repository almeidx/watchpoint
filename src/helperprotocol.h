#pragma once

// Wire protocol between watchpoint and watchpoint-helper over a local stream socket.
// Both ends are built from the same tree, so structs travel in native layout.

#include <cstdint>

namespace wp::helper {

inline constexpr uint32_t kMagic = 0x31485057; // "WPH1"
inline constexpr uint32_t kVersion = 2;

// Sent once by the helper after start-up.
struct Hello {
    uint32_t magic;
    uint32_t version;
    uint32_t privileged; // 1 when it can read other users' /proc entries
};

// A request is a RequestHeader followed by `count` Items.
struct RequestHeader {
    uint32_t count;
};

inline constexpr int32_t kIo = -2;      // Item.fd: block I/O counters of the process
inline constexpr int32_t kScanDrm = -1; // Item.fd: report every DRM file descriptor of the process
// Item.fd >= 0: the DRM fdinfo of that descriptor.

struct Item {
    int32_t pid;
    int32_t fd;
};

inline constexpr uint32_t kMaxItems = 1u << 16;
inline constexpr uint32_t kMaxPayload = 4096;

// The response is a sequence of Records, each followed by `size` payload bytes, terminated by a
// Record with pid 0.
//  - kIo: payload is a uint64_t, the bytes of block I/O (procfs::parseIoBytes); empty when unreadable.
//  - fd >= 0: payload holds the drm-* lines of /proc/<pid>/fdinfo/<fd>; empty when that descriptor
//    is not (or no longer) a DRM client.
//  - kScanDrm: one Record per DRM descriptor found, with Record.fd set and the same payload.
struct Record {
    int32_t pid;
    int32_t fd;
    uint32_t size;
};

} // namespace wp::helper
