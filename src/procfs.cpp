#include "procfs.h"

#include "procparse.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>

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

const char *pidPath(char (&buf)[48], pid_t pid, std::string_view leaf)
{
    char *p = std::to_chars(buf, buf + 16, pid).ptr;
    *p++ = '/';
    p = std::copy_n(leaf.data(), std::min(leaf.size(), sizeof buf - 18), p);
    *p = '\0';
    return buf;
}

bool parseStat(std::string_view text, Stat &out)
{
    // "pid (comm) S ppid ...": comm may contain spaces and parentheses, so it ends at the last ')'.
    const size_t open = text.find('(');
    const size_t close = text.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open
        || close + 3 > text.size())
        return false;
    out.comm = std::string_view(text.data() + open + 1, close - open - 1);
    std::string_view s(text.data() + close + 2, text.size() - close - 2);
    out.state = s.front();
    s.remove_prefix(1);
    // Fields 4..24 of proc(5): ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt
    // utime stime cutime cstime priority nice num_threads itrealvalue starttime vsize rss.
    int64_t f[21];
    for (int64_t &v : f) {
        if (!parse::number(s, v))
            return false;
    }
    out.ppid = static_cast<pid_t>(f[0]);
    out.flags = static_cast<uint32_t>(f[5]);
    out.utime = static_cast<uint64_t>(f[10]);
    out.stime = static_cast<uint64_t>(f[11]);
    out.startTime = static_cast<uint64_t>(f[18]);
    out.rssPages = static_cast<uint64_t>(f[20]);
    return true;
}

bool parseStatm(std::string_view text, uint64_t &residentPages, uint64_t &sharedPages)
{
    uint64_t size;
    return parse::number(text, size) && parse::number(text, residentPages) && parse::number(text, sharedPages);
}

std::string_view cgroupPath(std::string_view text)
{
    while (!text.empty()) {
        const std::string_view line = parse::nextLine(text);
        if (line.starts_with("0::"))
            return std::string_view(line.data() + 3, line.size() - 3);
    }
    return {};
}

bool parseStatusUid(std::string_view text, uid_t &uid)
{
    while (!text.empty()) {
        std::string_view line = parse::nextLine(text);
        if (line.starts_with("Uid:")) {
            line.remove_prefix(4);
            return parse::number(line, uid);
        }
    }
    return false;
}

} // namespace wp::procfs
