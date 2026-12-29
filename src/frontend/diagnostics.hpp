#pragma once
#include "rockjs/engine.hpp"

namespace rockjs {
struct SyntaxLocation {
    int line;
    size_t column = 0;
    bool regexp = false;
};
struct SyntaxError : Error {
    SyntaxLocation location;
    std::string detail;
    SyntaxError(const std::string &diagnostic, SyntaxLocation location, std::string_view detail)
        : Error(diagnostic), location(location), detail(detail) {}
};
struct IncompleteSource : SyntaxError { using SyntaxError::SyntaxError; };
size_t sourceColumn(std::string_view input, size_t offset, bool quickJSCompatibility);
[[noreturn]] void raiseSyntaxError(std::string_view file, int line, std::string_view message, bool incomplete = false);
[[noreturn]] void raiseSyntaxError(std::string_view file, SyntaxLocation, std::string_view message,
                                  bool incomplete = false);
} // namespace rockjs
