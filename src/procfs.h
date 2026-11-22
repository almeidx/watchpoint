#pragma once

// /proc access shared by the GUI and the privileged helper: owned descriptors, single-syscall reads,
// directory walks and allocation-free parsers of the /proc text formats.
//
// The helper runs part of this code (openDir, readFile, pidPath, forEachNumbered, the text parsers)
// under its seccomp allowlist (confineSyscalls() in helper/main.cpp), without exceptions or heap.
// Those may only use what it allows: a call outside it kills the helper, and the GUI silently loses
// what only the helper can read.

#include <dirent.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <charconv>
#include <climits>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

namespace wp::procfs {

class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(Fd &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd &operator=(Fd &&other) noexcept
    {
        if (this != &other)
            reset(std::exchange(other.fd_, -1));
        return *this;
    }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    ~Fd() { reset(); }

    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }
    void reset(int fd = -1) noexcept;

private:
    int fd_ = -1;
};

// open(2) relative to `dirfd`, read-only and close-on-exec. Returns the descriptor or -errno.
int openAt(int dirfd, const char *path);
int openDir(int dirfd, const char *path);

// Regenerates a /proc file from a held descriptor: a single pread at offset 0, which makes seq_file
// produce fresh content. Returns the length or -errno.
ssize_t reread(int fd, char *buf, size_t cap);

// open + read + close. Returns the length or -errno.
ssize_t readFile(int dirfd, const char *path, char *buf, size_t cap);

// "<pid>/<leaf>[/<fd>]", for use with a /proc directory descriptor.
const char *pidPath(char (&buf)[48], pid_t pid, std::string_view leaf, int32_t fd = -1);

// Calls f(number, name) for each entry of `dir` named by a decimal number (pids in /proc, descriptors
// in fd/), until f returns false. Reads from the descriptor's current offset.
template<class T, class F>
void forEachNumbered(int dir, char *buf, size_t cap, F &&f)
{
    for (long n; (n = ::syscall(SYS_getdents64, dir, buf, cap)) > 0;) {
        for (long offset = 0; offset < n;) {
            const auto *entry = reinterpret_cast<const dirent64 *>(buf + offset);
            offset += entry->d_reclen;
            const char *name = entry->d_name;
            T value;
            const auto [end, ec] = std::from_chars(name, name + std::strlen(name), value);
            if (ec == std::errc{} && *end == '\0' && !f(value, name))
                return;
        }
    }
}

// --- Text parsers ---------------------------------------------------------------------------------

inline void skipBlanks(std::string_view &s)
{
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
        ++i;
    s.remove_prefix(i);
}

// Parses an integer at the start of `s` (after blanks) and consumes it.
template<class T>
bool number(std::string_view &s, T &out)
{
    skipBlanks(s);
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    if (ec != std::errc{})
        return false;
    s.remove_prefix(static_cast<size_t>(end - s.data()));
    return true;
}

// A /proc or /sys file holding one number, re-read through its descriptor (see reread()).
template<class T>
bool rereadNumber(int fd, T &out)
{
    char text[32];
    const ssize_t n = reread(fd, text, sizeof text);
    std::string_view s(text, n > 0 ? static_cast<size_t>(n) : 0);
    return number(s, out);
}

// Splits off the first line of `text` (without the newline).
inline std::string_view nextLine(std::string_view &text)
{
    const size_t nl = text.find('\n');
    const size_t len = nl == std::string_view::npos ? text.size() : nl;
    const std::string_view line(text.data(), len);
    text.remove_prefix(len == text.size() ? len : len + 1);
    return line;
}

// Invokes f(key, value) for every "key: value" line; the value has leading blanks removed.
template<class F>
void forEachField(std::string_view text, F &&f)
{
    while (!text.empty()) {
        const std::string_view line = nextLine(text);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        std::string_view value(line.data() + colon + 1, line.size() - colon - 1);
        skipBlanks(value);
        f(std::string_view(line.data(), colon), value);
    }
}

inline constexpr uint32_t kPfKthread = 0x00200000;

struct Stat {
    std::string_view comm;
    char state = 0;
    pid_t ppid = 0;
    uint32_t flags = 0;
    uint64_t utime = 0;
    uint64_t stime = 0;
    uint64_t startTime = 0;
    uint64_t rssPages = 0;
    uint32_t threads = 1;
};

bool parseStat(std::string_view text, Stat &out);
// /proc/<pid>/stat of `pid`, read through `procDir`; `out.comm` points into `buf`.
bool readStat(int procDir, pid_t pid, char *buf, size_t cap, Stat &out);
// The cgroup v2 path ("0::<path>" line), or empty.
std::string_view cgroupPath(std::string_view text);
// Real uid from /proc/<pid>/status.
bool parseStatusUid(std::string_view text, uid_t &uid);
// Private memory from /proc/<pid>/status: resident anonymous pages (RssAnon) and those swapped out
// (VmSwap). False for a process without an address space, which has neither line.
bool parseStatusMemory(std::string_view text, uint64_t &anonKiB, uint64_t &swapKiB);
// /proc/<pid>/io: bytes read plus bytes written at the block layer. rchar/wchar are not taken: they
// count every read()/write() (pipes, sockets, ttys) rather than disk traffic.
bool parseIoBytes(std::string_view text, uint64_t &bytes);

// Target of /proc/<pid>/exe without the " (deleted)" suffix of a replaced file; empty when unreadable.
std::string_view exePath(int procDir, pid_t pid, char (&buf)[PATH_MAX]);

} // namespace wp::procfs
