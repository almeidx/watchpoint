#pragma once

// File path helpers shared by the application lookups and GPU discovery.

#include <climits>
#include <cstdlib>
#include <string>
#include <string_view>

namespace wp::paths {

// The part after the last '/', or the whole path.
inline std::string_view baseName(std::string_view path)
{
    const size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// The canonical absolute path (realpath(3)); empty when it does not resolve.
inline std::string realPath(const std::string &path)
{
    char resolved[PATH_MAX];
    return ::realpath(path.c_str(), resolved) ? std::string(resolved) : std::string();
}

} // namespace wp::paths
