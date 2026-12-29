#pragma once
#include <optional>
#include <string>
#include <string_view>

namespace rockjs {
enum class NormalizationForm { NFC = 1, NFD = 2, NFKC = 4, NFKD = 8 };
std::optional<std::u16string> normalizeUnicode(std::u16string_view, NormalizationForm);
} // namespace rockjs
