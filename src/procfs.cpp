#include "procfs.h"

#include <fcntl.h>

#include <algorithm>
#include <cerrno>

namespace wp::procfs {

void Fd::reset(int fd) noexcept
{
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = fd;
}

int openAt(int dirfd, const char *path)
{
    const int fd = ::openat(dirfd, path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    return fd >= 0 ? fd : -errno;
}

int openDir(int dirfd, const char *path)
{
    const int fd = ::openat(dirfd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return fd >= 0 ? fd : -errno;
}

ssize_t reread(int fd, char *buf, size_t cap)
{
    ssize_t n;
    do
        n = ::pread(fd, buf, cap, 0);
    while (n < 0 && errno == EINTR);
    return n >= 0 ? n : -errno;
}

ssize_t readFile(int dirfd, const char *path, char *buf, size_t cap)
{
    const int fd = openAt(dirfd, path);
    if (fd < 0)
        return fd;
    // /proc files deliver their whole content (up to `cap`) in one read.
    ssize_t n;
    do
        n = ::read(fd, buf, cap);
    while (n < 0 && errno == EINTR);
    const int error = errno;
    ::close(fd);
    return n >= 0 ? n : -error;
}

const char *pidPath(char (&buf)[48], pid_t pid, std::string_view leaf, int32_t fd)
{
    char *const last = buf + sizeof buf - 1;
    char *p = std::to_chars(buf, buf + 16, pid).ptr;
    *p++ = '/';
    p = std::copy_n(leaf.data(), std::min<size_t>(leaf.size(), static_cast<size_t>(last - 12 - p)), p);
    if (fd >= 0) {
        *p++ = '/';
        p = std::to_chars(p, last, fd).ptr;
    }
    *p = '\0';
    return buf;
}

bool parseStat(std::string_view text, Stat &out)
{
    // "pid (comm) S ppid ...": comm may contain spaces and parentheses, so it ends at the last ')'.
    const size_t open = text.find('(');
    const size_t close = text.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open || close + 3 > text.size())
        return false;
    out.comm = std::string_view(text.data() + open + 1, close - open - 1);
    std::string_view s(text.data() + close + 2, text.size() - close - 2);
    out.state = s.front();
    s.remove_prefix(1);
    // Fields 4..24 of proc(5): ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt
    // utime stime cutime cstime priority nice num_threads itrealvalue starttime vsize rss.
    int64_t f[21];
    for (int64_t &v : f) {
        if (!number(s, v))
            return false;
    }
    out.ppid = static_cast<pid_t>(f[0]);
    out.flags = static_cast<uint32_t>(f[5]);
    out.utime = static_cast<uint64_t>(f[10]);
    out.stime = static_cast<uint64_t>(f[11]);
    out.threads = static_cast<uint32_t>(f[16]);
    out.startTime = static_cast<uint64_t>(f[18]);
    out.rssPages = static_cast<uint64_t>(f[20]);
    return true;
}

bool readStat(int procDir, pid_t pid, char *buf, size_t cap, Stat &out)
{
    char path[48];
    const ssize_t n = readFile(procDir, pidPath(path, pid, "stat"), buf, cap);
    return n > 0 && parseStat(std::string_view(buf, static_cast<size_t>(n)), out);
}

std::string_view cgroupPath(std::string_view text)
{
    while (!text.empty()) {
        const std::string_view line = nextLine(text);
        if (line.starts_with("0::"))
            return std::string_view(line.data() + 3, line.size() - 3);
    }
    return {};
}

bool parseStatusUid(std::string_view text, uid_t &uid)
{
    while (!text.empty()) {
        std::string_view line = nextLine(text);
        if (line.starts_with("Uid:")) {
            line.remove_prefix(4);
            return number(line, uid);
        }
    }
    return false;
}

bool parseStatusMemory(std::string_view text, uint64_t &anonKiB, uint64_t &swapKiB)
{
    int found = 0;
    forEachField(text, [&](std::string_view key, std::string_view value) {
        uint64_t *dst = key == "RssAnon" ? &anonKiB : key == "VmSwap" ? &swapKiB : nullptr;
        if (dst && number(value, *dst))
            ++found;
    });
    return found == 2;
}

bool parseIoBytes(std::string_view text, uint64_t &bytes)
{
    uint64_t read = 0, written = 0;
    int found = 0;
    forEachField(text, [&](std::string_view key, std::string_view value) {
        uint64_t *dst = key == "read_bytes" ? &read : key == "write_bytes" ? &written : nullptr;
        if (dst && number(value, *dst))
            ++found;
    });
    bytes = read + written;
    return found == 2;
}

std::string_view exePath(int procDir, pid_t pid, char (&buf)[PATH_MAX])
{
    char path[48];
    const ssize_t n = ::readlinkat(procDir, pidPath(path, pid, "exe"), buf, sizeof buf);
    std::string_view exe(buf, n > 0 ? static_cast<size_t>(n) : 0);
    if (exe.ends_with(" (deleted)"))
        exe.remove_suffix(10);
    return exe;
}

} // namespace wp::procfs
