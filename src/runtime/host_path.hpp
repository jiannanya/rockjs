#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace rockjs {
inline std::filesystem::path hostPath(std::string_view bytes) {
    // Host paths cross a NUL-terminated operating system API.
    bytes = bytes.substr(0, bytes.find('\0'));
#ifdef _WIN32
    return std::filesystem::path(std::u8string(bytes.begin(), bytes.end()));
#else
    return std::filesystem::path(bytes);
#endif
}

inline std::string hostPathBytes(const std::filesystem::path &path) {
#ifdef _WIN32
    const auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
#else
    return path.native();
#endif
}
} // namespace rockjs
