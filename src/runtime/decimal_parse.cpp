#include "runtime/decimal_parse.hpp"
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <string>

namespace rockjs {
namespace {
constexpr double infinity = std::numeric_limits<double>::infinity();
constexpr double nan = std::numeric_limits<double>::quiet_NaN();

double outOfRange(std::string_view text) {
    const auto marker = text.find_first_of("eE");
    const auto mantissa = text.substr(0, marker);
    const auto first = mantissa.find_first_not_of("0.");
    if (first == mantissa.npos)
        return 0;
    const auto point = mantissa.find('.');
    const auto whole = point == mantissa.npos ? mantissa.size() : point;
    // Decide which end of binary64 was exceeded using the leading significant digit.
    const auto place = int64_t(whole) - int64_t(first) - int64_t(first < whole);
    int64_t exponent = 0;
    if (marker != text.npos) {
        auto digits = text.substr(marker + 1);
        if (digits.front() == '+')
            digits.remove_prefix(1);
        const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), exponent);
        if (result.ec == std::errc::result_out_of_range)
            return digits.front() == '-' ? 0 : infinity;
    }
    return exponent < -place ? 0 : infinity;
}
} // namespace

double parseDecimalNumber(std::string_view text) {
    const bool negative = text.starts_with('-');
    if (negative || text.starts_with('+'))
        text.remove_prefix(1);
    if (text.empty() || ((text.front() < '0' || text.front() > '9') && text.front() != '.'))
        return nan;
    double magnitude;
    const auto *end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, magnitude);
    if (result.ptr != end || result.ec == std::errc::invalid_argument)
        return nan;
    if (result.ec == std::errc::result_out_of_range)
        magnitude = outOfRange(text);
    return negative ? -magnitude : magnitude;
}

double parseDecimalNumber(std::u16string_view text) {
    std::array<char, 96> inlineBytes;
    std::string extended;
    auto *bytes = inlineBytes.data();
    if (text.size() > inlineBytes.size()) {
        extended.resize(text.size());
        bytes = extended.data();
    }
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] > 127)
            return nan;
        bytes[i] = char(text[i]);
    }
    return parseDecimalNumber(std::string_view(bytes, text.size()));
}
} // namespace rockjs
