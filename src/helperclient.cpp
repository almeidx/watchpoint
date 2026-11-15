#include "helperclient.h"

#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>

namespace wp {
namespace {

constexpr int kTimeoutMs = 2000;

bool waitFor(int fd, short events)
{
    pollfd p{fd, events, 0};
    int r;
    do
        r = ::poll(&p, 1, kTimeoutMs);
    while (r < 0 && errno == EINTR);
    return r == 1 && (p.revents & events) != 0;
}

} // namespace

HelperClient::~HelperClient()
{
    stop();
}

bool HelperClient::start()
{
    std::vector<std::string> candidates;
    char self[4096];
    const ssize_t n = ::readlink("/proc/self/exe", self, sizeof self - 1);
    if (n > 0) {
        const std::string_view exe(self, static_cast<size_t>(n));
        candidates.emplace_back(std::string(exe.substr(0, exe.rfind('/') + 1)) + "watchpoint-helper");
    }
    candidates.emplace_back(WATCHPOINT_HELPER_PATH);
    for (const std::string &path : candidates) {
        if (::access(path.c_str(), X_OK) != 0)
            continue;
        int sockets[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0)
            return false;
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, sockets[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclosefrom_np(&actions, 3); // the helper inherits only stdio
        char *argv[] = {const_cast<char *>(path.c_str()), nullptr};
        char *envp[] = {nullptr};
        const int spawned = ::posix_spawn(&child_, path.c_str(), &actions, nullptr, argv, envp);
        posix_spawn_file_actions_destroy(&actions);
        ::close(sockets[1]);
        if (spawned != 0) {
            ::close(sockets[0]);
            child_ = -1;
            continue;
        }
        socket_ = sockets[0];
        begin_ = end_ = 0;
        helper::Hello hello{};
        if (readExact(&hello, sizeof hello) && hello.magic == helper::kMagic && hello.version == helper::kVersion && hello.privileged == 1)
            return true;
        stop();
    }
    return false;
}

bool HelperClient::exchange(const RecordHandler &handler)
{
    if (!active()) {
        items_.clear();
        return false;
    }
    const helper::RequestHeader header{static_cast<uint32_t>(std::min<size_t>(items_.size(), helper::kMaxItems))};
    bool ok = writeAll(&header, sizeof header) && writeAll(items_.data(), header.count * sizeof(helper::Item));
    items_.clear();
    while (ok) {
        helper::Record record{};
        if (!readExact(&record, sizeof record) || record.size > helper::kMaxPayload) {
            ok = false;
            break;
        }
        if (record.pid == 0)
            return true;
        if (record.size > 0 && !readExact(payload_.data(), record.size)) {
            ok = false;
            break;
        }
        handler(record, std::string_view(payload_.data(), record.size));
    }
    stop();
    return false;
}

bool HelperClient::readExact(void *dst, size_t n)
{
    auto *out = static_cast<char *>(dst);
    while (n > 0) {
        if (begin_ == end_) {
            if (!waitFor(socket_, POLLIN))
                return false;
            ssize_t r;
            do
                r = ::read(socket_, buffer_.data(), buffer_.size());
            while (r < 0 && errno == EINTR);
            if (r <= 0)
                return false;
            begin_ = 0;
            end_ = static_cast<size_t>(r);
        }
        const size_t chunk = std::min(n, end_ - begin_);
        std::memcpy(out, buffer_.data() + begin_, chunk);
        begin_ += chunk;
        out += chunk;
        n -= chunk;
    }
    return true;
}

bool HelperClient::writeAll(const void *src, size_t n)
{
    const auto *p = static_cast<const char *>(src);
    while (n > 0) {
        if (!waitFor(socket_, POLLOUT))
            return false;
        const ssize_t w = ::send(socket_, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return false;
        }
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

void HelperClient::stop()
{
    if (socket_ >= 0) {
        ::close(socket_);
        socket_ = -1;
    }
    if (child_ > 0) {
        ::kill(child_, SIGKILL);
        while (::waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
        child_ = -1;
    }
    begin_ = end_ = 0;
}

} // namespace wp
