#pragma once
#include "platform/memory_account.hpp"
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
        requires (std::same_as<std::remove_cvref_t<Input>, Text> || std::same_as<std::remove_cvref_t<Input>, View>)
    explicit FlatStringStorage(Input &&text) : small{} {
        if (text.size() > bufferCapacity) {
            auto value = std::make_unique<Text>(std::forward<Input>(text));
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
            std::memcpy(owned.buffer, text.data(), text.size() * sizeof(Char));
            owned.buffer[text.size()] = 0;
        } else if (!text.empty()) {
            std::memcpy(small, text.data(), text.size() * sizeof(Char));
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
