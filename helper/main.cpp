// watchpoint-helper: reads block I/O counters and DRM fdinfo of processes the unprivileged GUI
// cannot inspect (other users' processes, and non-dumpable ones such as kwin_wayland).
//
// It is installed with file capabilities (cap_sys_ptrace,cap_dac_read_search=ep), so the attack
// surface is kept minimal by construction:
//  - the only input is a stream of (pid, fd) integer pairs on stdin; every path is built from them;
//  - no heap, no environment, no locale, no stdio;
//  - output is limited to block-layer byte counters (rchar/wchar would leak keystroke timing) and
//    the drm-* lines of fdinfo files whose descriptor points at /dev/dri;
//  - before reading any request it installs a seccomp allowlist of
//    read/write/openat/close/getdents64/readlinkat/exit. (Landlock is not usable: its ptrace scoping
//    denies exactly the cross-process /proc reads this helper exists for.)

#include "helperprotocol.h"
#include "procfs.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <string_view>

namespace {

using namespace wp;
using namespace wp::helper;

int g_proc = -1;

char g_out[1 << 16];
size_t g_outLen = 0;

Item g_items[kMaxItems];

bool writeAll(const char *p, size_t n)
{
    while (n > 0) {
        const ssize_t w = write(STDOUT_FILENO, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

bool flush()
{
    const bool ok = writeAll(g_out, g_outLen);
    g_outLen = 0;
    return ok;
}

bool put(const void *data, size_t n)
{
    if (g_outLen + n > sizeof g_out && !flush())
        return false;
    std::memcpy(g_out + g_outLen, data, n);
    g_outLen += n;
    return true;
}

bool putRecord(int32_t pid, int32_t fd, const void *payload, uint32_t size)
{
    const Record record{pid, fd, size};
    return put(&record, sizeof record) && (size == 0 || put(payload, size));
}

bool readExact(void *dst, size_t n)
{
    auto *p = static_cast<char *>(dst);
    while (n > 0) {
        const ssize_t r = read(STDIN_FILENO, p, n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        p += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

bool isDrmLink(int dirfd, const char *path)
{
    static constexpr std::string_view kPrefix = "/dev/dri/";
    char target[64];
    const ssize_t n = readlinkat(dirfd, path, target, sizeof target);
    return n > static_cast<ssize_t>(kPrefix.size()) && std::string_view(target, kPrefix.size()) == kPrefix;
}

// Emits the drm-* lines of /proc/<pid>/fdinfo/<fd>. Without a drm-client-id the descriptor is not
// a DRM client: an empty record is sent when `emitEmpty`, nothing otherwise.
bool putFdinfo(int32_t pid, int32_t fd, bool emitEmpty)
{
    char path[48];
    char text[8192];
    const ssize_t n = procfs::readFile(g_proc, procfs::pidPath(path, pid, "fdinfo", fd), text, sizeof text);
    char payload[kMaxPayload];
    uint32_t size = 0;
    bool client = false;
    for (std::string_view rest(text, n > 0 ? static_cast<size_t>(n) : 0); !rest.empty();) {
        const size_t nl = rest.find('\n');
        const size_t len = nl == std::string_view::npos ? rest.size() : nl + 1;
        const std::string_view line(rest.data(), len);
        rest.remove_prefix(line.size());
        if (!line.starts_with("drm-") || size + line.size() > sizeof payload)
            continue;
        client |= line.starts_with("drm-client-id:");
        std::memcpy(payload + size, line.data(), line.size());
        size += static_cast<uint32_t>(line.size());
    }
    if (!client)
        return emitEmpty ? putRecord(pid, fd, nullptr, 0) : true;
    return putRecord(pid, fd, payload, size);
}

bool handleIo(int32_t pid)
{
    char path[48];
    char text[512];
    const ssize_t n = procfs::readFile(g_proc, procfs::pidPath(path, pid, "io"), text, sizeof text);
    uint64_t bytes;
    if (n > 0 && procfs::parseIoBytes(std::string_view(text, static_cast<size_t>(n)), bytes))
        return putRecord(pid, kIo, &bytes, sizeof bytes);
    return putRecord(pid, kIo, nullptr, 0);
}

bool handleFd(int32_t pid, int32_t fd)
{
    char path[48];
    if (!isDrmLink(g_proc, procfs::pidPath(path, pid, "fd", fd)))
        return putRecord(pid, fd, nullptr, 0);
    return putFdinfo(pid, fd, true);
}

bool handleScan(int32_t pid)
{
    char path[48];
    const int dir = procfs::openDir(g_proc, procfs::pidPath(path, pid, "fd"));
    if (dir < 0)
        return true;
    alignas(dirent64) char entries[8192];
    bool ok = true;
    procfs::forEachNumbered<int32_t>(dir, entries, sizeof entries, [&](int32_t fd, const char *name) {
        if (isDrmLink(dir, name))
            ok = putFdinfo(pid, fd, false);
        return ok;
    });
    close(dir);
    return ok;
}

bool privileged()
{
    char text[512];
    return procfs::readFile(g_proc, "1/io", text, sizeof text) > 0;
}

bool confineSyscalls()
{
#if defined(__x86_64__)
    constexpr uint32_t arch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    constexpr uint32_t arch = AUDIT_ARCH_AARCH64;
#else
#error "watchpoint-helper: define the seccomp audit arch for this architecture"
#endif
#define WP_ALLOW(name) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_##name, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        WP_ALLOW(read),
        WP_ALLOW(write),
        WP_ALLOW(openat),
        WP_ALLOW(close),
        WP_ALLOW(getdents64),
        WP_ALLOW(readlinkat),
        WP_ALLOW(exit),
        WP_ALLOW(exit_group),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
    };
#undef WP_ALLOW
    const sock_fprog program{static_cast<unsigned short>(sizeof filter / sizeof filter[0]), filter};
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}

} // namespace

int main()
{
    g_proc = procfs::openDir(AT_FDCWD, "/proc");
    if (g_proc < 0)
        return 1;
    const Hello hello{kMagic, kVersion, privileged() ? 1u : 0u};

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
        return 1;
    if (!confineSyscalls())
        return 1;

    if (!put(&hello, sizeof hello) || !flush())
        return 0;
    for (;;) {
        RequestHeader header;
        if (!readExact(&header, sizeof header) || header.count > kMaxItems || !readExact(g_items, header.count * sizeof(Item)))
            return 0;
        for (uint32_t i = 0; i < header.count; ++i) {
            const auto [pid, fd] = g_items[i];
            if (pid <= 0)
                continue;
            // clang-format off
            const bool ok = fd == kIo     ? handleIo(pid)
                          : fd == kScanDrm ? handleScan(pid)
                          : fd >= 0        ? handleFd(pid, fd)
                                           : true;
            // clang-format on
            if (!ok)
                return 0;
        }
        if (!putRecord(0, 0, nullptr, 0) || !flush())
            return 0;
    }
}
