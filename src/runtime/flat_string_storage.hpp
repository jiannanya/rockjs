#pragma once
#include "platform/memory_account.hpp"
#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace rockjs {
// Test a block of code units together. Stop at the first wide block so
// an early non-Latin character avoids scanning the rest of a long string.
inline bool canNarrowToLatin1(std::u16string_view text) {
    constexpr size_t block = 16;
    while (text.size() >= block) {
        char16_t units = 0;
        for (size_t i = 0; i < block; ++i)
            units |= text[i];
        if (units > 255)
            return false;
        text.remove_prefix(block);
    }
    return std::all_of(text.begin(), text.end(), [](char16_t c) { return c <= 255; });
}

// The owning String supplies its immutable length and releases the backing
// before it changes representation. Medium strings need only an exact-size
// buffer. Keep the string object for large values to transfer an existing buffer.
template <class Char> union FlatStringStorage {
    using Text = std::basic_string<Char>;
    using View = std::basic_string_view<Char>;
    static constexpr size_t inlineCapacity = 2 * sizeof(void *) / sizeof(Char);
    static constexpr size_t bufferCapacity = 256 / sizeof(Char) - 1;
    Char small[inlineCapacity];
    struct {
        union {
            Char *buffer;
            Text *large;
        };
        MemoryAccount *account;
    } owned;

    template <class Input>
        requires(std::same_as<std::remove_cvref_t<Input>, Text> ||
                 std::same_as<std::remove_cvref_t<Input>, View> ||
                 (std::same_as<Char, char> &&
                  std::same_as<std::remove_cvref_t<Input>, std::u16string_view>))
    explicit FlatStringStorage(Input &&text) : small{} {
        // The caller already checked that every unit fits in one byte.
        // Narrow directly into the final backing, including medium strings.
        constexpr bool narrow = !std::same_as<typename std::remove_cvref_t<Input>::value_type, Char>;
        auto copy = [&](Char *out) {
            if constexpr (narrow)
                std::copy(text.begin(), text.end(), out);
            else
                std::memcpy(out, text.data(), text.size() * sizeof(Char));
        };
        if (text.size() > bufferCapacity) {
            std::unique_ptr<Text> value;
            if constexpr (narrow)
                value = std::make_unique<Text>(text.begin(), text.end());
            else
                value = std::make_unique<Text>(std::forward<Input>(text));
            owned.large = value.get();
            owned.account = activeAccount;
            if (owned.account) [[unlikely]]
                owned.account->reserve(backingBytes(value->size()));
            value.release();
        } else if (text.size() > inlineCapacity) {
            owned.account = activeAccount;
            Reservation charge(owned.account, (text.size() + 1) * sizeof(Char));
            owned.buffer = new Char[text.size() + 1];
            charge.commit();
            copy(owned.buffer);
            owned.buffer[text.size()] = 0;
        } else if (!text.empty()) {
            copy(small);
        }
    }

    View view(size_t size) const {
        if (size <= inlineCapacity)
            return {small, size};
        if (size <= bufferCapacity)
            return {owned.buffer, size};
        return *owned.large;
    }
    void release(size_t size) const {
        if (size > inlineCapacity && owned.account) [[unlikely]]
            owned.account->release(backingBytes(size));
        if (size > bufferCapacity)
            delete owned.large;
        else if (size > inlineCapacity)
            delete[] owned.buffer;
    }
    size_t backingBytes(size_t size) const {
        if (size <= inlineCapacity)
            return 0;
        if (size <= bufferCapacity)
            return (size + 1) * sizeof(Char);
        return sizeof(Text) + (owned.large->capacity() + 1) * sizeof(Char);
    }
};
} // namespace rockjs
