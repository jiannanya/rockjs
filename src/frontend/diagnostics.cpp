#include "frontend/diagnostics.hpp"
#include <algorithm>

namespace rockjs {
size_t sourceColumn(std::string_view input, size_t offset, bool quickJSCompatibility) {
    size_t column = 1;
    for (size_t i = std::min(offset, input.size()); i > 0; --i) {
        const auto byte = static_cast<unsigned char>(input[i - 1]);
        if (byte == '\n')
            break;
        if (!quickJSCompatibility) {
            if (byte == '\r' ||
                ((byte == 0xa8 || byte == 0xa9) && i >= 3 && input.substr(i - 3, 2) == "\xe2\x80"))
                break;
        }
        column += (byte & 0xc0) != 0x80;
    }
    return column;
}

[[noreturn]] void raiseSyntaxError(std::string_view file, int line, std::string_view message, bool incomplete) {
    raiseSyntaxError(file, SyntaxLocation{line}, message, incomplete);
}

#if defined(__GNUC__) || defined(__clang__)
[[gnu::cold, gnu::noinline]]
#endif
[[noreturn]] void raiseSyntaxError(std::string_view file, SyntaxLocation location, std::string_view message,
                                  bool incomplete) {
    std::string diagnostic(file);
    diagnostic += ':';
    diagnostic += std::to_string(location.line);
    diagnostic += ": SyntaxError: ";
    diagnostic += message;
    if (incomplete)
        throw IncompleteSource(diagnostic, location, message);
    throw SyntaxError(diagnostic, location, message);
}
} // namespace rockjs
