#pragma once

// Low-level /proc access: owned descriptors, single-syscall reads and per-file parsers.

#include <sys/types.h>

#include <cstdint>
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

// Regenerates a /proc file from a held descriptor: a single pread at offset 0, which makes seq_file
// produce fresh content. Returns the length or -errno.
ssize_t reread(int fd, char *buf, size_t cap);

// open + read + close. Returns the length or -errno.
ssize_t readFile(int dirfd, const char *path, char *buf, size_t cap);

// "<pid>/<leaf>" into `buf`, for use with a /proc directory descriptor.
const char *pidPath(char (&buf)[48], pid_t pid, std::string_view leaf);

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
};

bool parseStat(std::string_view text, Stat &out);
bool parseStatm(std::string_view text, uint64_t &residentPages, uint64_t &sharedPages);
// The cgroup v2 path ("0::<path>" line), or empty.
std::string_view cgroupPath(std::string_view text);
// Real uid from /proc/<pid>/status.
bool parseStatusUid(std::string_view text, uid_t &uid);

} // namespace wp::procfs
