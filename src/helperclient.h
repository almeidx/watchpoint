#pragma once

// Runs watchpoint-helper (if installed with its capabilities) and exchanges batched requests with it.

#include "helperprotocol.h"

#include <sys/types.h>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace wp {

class HelperClient {
public:
    HelperClient() = default;
    ~HelperClient();
    HelperClient(const HelperClient &) = delete;
    HelperClient &operator=(const HelperClient &) = delete;

    // Starts the first candidate that reports itself privileged. Returns whether one runs.
    bool start(const std::vector<std::string> &candidates);
    bool active() const { return socket_ >= 0; }

    void add(pid_t pid, int32_t fd) { items_.push_back({pid, fd}); }
    bool empty() const { return items_.empty(); }

    using RecordHandler = std::function<void(const helper::Record &, std::string_view payload)>;
    // Sends the queued items and calls `handler` for each record of the reply. On any protocol or
    // I/O failure the helper is stopped and false is returned.
    bool exchange(const RecordHandler &handler);

private:
    bool readExact(void *dst, size_t n);
    bool writeAll(const void *src, size_t n);
    void stop();

    int socket_ = -1;
    pid_t child_ = -1;
    std::vector<helper::Item> items_;
    std::vector<char> buffer_ = std::vector<char>(64 * 1024);
    size_t begin_ = 0;
    size_t end_ = 0;
    std::vector<char> payload_ = std::vector<char>(helper::kMaxPayload);
};

} // namespace wp
