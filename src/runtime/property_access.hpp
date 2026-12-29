#pragma once
#include <string>
#include <string_view>

namespace rockjs {
class Value;

// Op::Key can coerce a key immediately, or check the reference before
// coercion. A computed update has its own nullish-base diagnostic.
enum class KeyAccess { Convert, Read, Update };
std::string_view rejectedIndex(Value base, Value key, KeyAccess access, bool compatibility);

enum class PropertyFailure { Read, Write, ReadOnly, FixedString };
std::string nameDiagnostic(std::string_view prefix, std::string_view name, std::string_view suffix);
constexpr const char *deletionFailure(bool compatibility, const char *detail) {
    return compatibility ? "could not delete property" : detail;
}
constexpr const char *lengthFailure(bool compatibility) {
    return compatibility ? "'length' is read-only" : "read-only array length";
}
} // namespace rockjs
