#include "runtime/property_access.hpp"
#include "frontend/lexer.hpp"
#include "vm/machine.hpp"
#include <algorithm>

namespace rockjs {
std::string_view rejectedIndex(Value base, Value key, KeyAccess access, bool compatibility) {
    if (!compatibility)
        return "cannot access property of null or undefined";
    if (access == KeyAccess::Update && !key.is(Tag::String) && !key.is(Tag::Symbol) &&
        !(key.is(Tag::Number) && key.integerOperand()))
        return "value has no property";
    return base.is(Tag::Null) ? "cannot read property of null" : "cannot read property of undefined";
}

namespace {
// The compatibility diagnostic uses ASCII names directly. For other names
// it starts a UTF-16 unit only while fewer than 58 bytes have been written.
std::string diagnosticKey(std::string_view key) {
    const auto prefix = key.substr(0, key.find('\0'));
    if (std::ranges::all_of(key, [](unsigned char c) { return c < 128; }))
        return std::string(prefix.substr(0, 255));
    size_t end = std::min<size_t>(prefix.size(), 64);
    while (end && end < prefix.size() && (uint8_t(prefix[end]) & 0xc0) == 0x80)
        --end;
    auto units = utf16(prefix.substr(0, end));
    size_t bytes = 0, length = 0;
    while (length < units.size() && bytes < 58) {
        auto unit = units[length++];
        bytes += unit < 128 ? 1 : unit < 2048 ? 2 : 3;
    }
    units.resize(length);
    return utf8(units);
}

} // namespace

std::string nameDiagnostic(std::string_view prefix, std::string_view name, std::string_view suffix) {
    std::string message(prefix);
    message += diagnosticKey(name);
    message += suffix;
    if (message.size() > 255)
        message.resize(255);
    return message;
}

std::string Machine::propertyMessage(PropertyFailure failure, const std::string &key, Value base) const {
    const bool symbol = !key.empty() && uint8_t(key.front()) == 255;
    if (!program.quickJSCompatibility) {
        std::string name = symbol ? "[symbol]" : key;
        switch (failure) {
        case PropertyFailure::Read:
            return "cannot read property '" + name + "'";
        case PropertyFailure::Write:
            return "cannot set property '" + name + "'";
        case PropertyFailure::ReadOnly:
            return "read-only property '" + name + "'";
        case PropertyFailure::FixedString:
            return "read-only string property";
        }
    }
    if (failure == PropertyFailure::Write && !base.nullish())
        return "not an object";
    std::string description;
    if (symbol) {
        if (auto it = symbolKeys.find(key); it != symbolKeys.end())
            description = utf8(static_cast<Symbol *>(it->second.cell())->description());
    }
    const auto &name = symbol ? description : key;
    if (failure == PropertyFailure::ReadOnly || failure == PropertyFailure::FixedString)
        return nameDiagnostic("'", name, "' is read-only");
    return nameDiagnostic(failure == PropertyFailure::Write ? "cannot set property '" : "cannot read property '",
                          name, base.is(Tag::Null) ? "' of null" : "' of undefined");
}
} // namespace rockjs
