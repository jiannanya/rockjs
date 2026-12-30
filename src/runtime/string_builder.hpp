#pragma once
#include "platform/memory_account.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <variant>

namespace rockjs {
class StringBuilder {
    // Keep Latin-1 strings in their final storage and widen only for larger code units.
    std::variant<std::string, std::u16string> text;

    template <class To, class From>
    static void appendConverted(std::basic_string<To> &output, std::basic_string_view<From> input) {
        const auto start = output.size();
        if (input.size() > output.max_size() - start)
            throw std::length_error("invalid string length");
        output.resize(start + input.size());
        std::ranges::transform(input, output.data() + start, [](From unit) {
            return To(static_cast<std::make_unsigned_t<From>>(unit));
        });
    }

    std::u16string &widen() {
        std::u16string result;
        appendConverted(result, std::string_view(std::get<std::string>(text)));
        return text.emplace<std::u16string>(std::move(result));
    }

  public:
    size_t size() const {
        return std::visit([](const auto &buffer) { return buffer.size(); }, text);
    }
    void reserveHint(size_t expected, bool wide = false) {
        const bool needsWide = wide || std::holds_alternative<std::u16string>(text);
        if (activeAccount && expected > activeAccount->headroom() / (needsWide ? 2 : 1))
            return;
        try {
            if (wide && std::holds_alternative<std::string>(text))
                widen();
            std::visit([&](auto &buffer) { buffer.reserve(expected); }, text);
        } catch (const std::bad_alloc &) {
            // Continue with incremental growth when the estimated capacity is unavailable.
        }
    }
    void appendPrevious(size_t offset, size_t length) {
        std::visit([&](auto &buffer) { buffer.append(buffer, offset, length); }, text);
    }
    StringBuilder &operator+=(char16_t unit) {
        if (auto *wide = std::get_if<std::u16string>(&text))
            wide->push_back(unit);
        else if (unit <= UINT8_MAX)
            std::get<std::string>(text).push_back(char(unit));
        else
            widen().push_back(unit);
        return *this;
    }
    StringBuilder &operator+=(std::string_view latin1) {
        if (auto *bytes = std::get_if<std::string>(&text))
            bytes->append(latin1);
        else
            appendConverted(std::get<std::u16string>(text), latin1);
        return *this;
    }
    StringBuilder &operator+=(std::u16string_view units) {
        if (auto *wide = std::get_if<std::u16string>(&text))
            wide->append(units);
        else if (std::ranges::all_of(units, [](char16_t unit) { return unit <= UINT8_MAX; }))
            appendConverted(std::get<std::string>(text), units);
        else
            widen().append(units);
        return *this;
    }
    Value finish(Machine &machine) && {
        // The final string owns the buffer and is charged for its capacity.
        // Release substantial slack after an overestimate or geometric growth.
        std::visit(
            [](auto &buffer) {
                if (buffer.capacity() > 4096 && buffer.capacity() - buffer.size() > buffer.size() / 4)
                    buffer.shrink_to_fit();
            },
            text);
        if (auto *bytes = std::get_if<std::string>(&text))
            return machine.latin1String(std::move(*bytes));
        return machine.string(std::move(std::get<std::u16string>(text)));
    }
};
} // namespace rockjs
