#pragma once

// Allocation-free parsers for /proc text formats, shared by the GUI and the privileged helper.

#include <charconv>
#include <cstdint>
#include <string_view>

namespace wp::parse {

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

struct IoCounters {
    uint64_t readBytes = 0;
    uint64_t writeBytes = 0;
    uint64_t cancelledWriteBytes = 0;
};

// /proc/<pid>/io. Only the block-layer counters are taken: rchar/wchar count every read()/write()
// (pipes, sockets, ttys) rather than disk traffic.
inline bool ioCounters(std::string_view text, IoCounters &out)
{
    int found = 0;
    forEachField(text, [&](std::string_view key, std::string_view value) {
        uint64_t *dst = key == "read_bytes"                ? &out.readBytes
                      : key == "write_bytes"               ? &out.writeBytes
                      : key == "cancelled_write_bytes"     ? &out.cancelledWriteBytes
                                                           : nullptr;
        if (dst && number(value, *dst))
            ++found;
    });
    return found == 3;
}

} // namespace wp::parse
