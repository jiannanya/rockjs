#pragma once

#include "platform/small_vector.hpp"
#include <bit>
#include <concepts>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace rockjs::bundle {
// A byte-order independent representation of a *trusted* program embedded by
// rockjsc. No process addresses, native size fields, padding or VM caches enter
// the image. The decoder is not a verifier for third-party VM instructions.
class Archive {
    std::vector<uint8_t> *output = nullptr;
    std::span<const uint8_t> input;
    bool bigEndian;

    [[noreturn]] static void malformed() { throw std::runtime_error("invalid rockjs program image"); }
    uint8_t take() {
        if (input.empty())
            malformed();
        auto byte = input.front();
        input = input.subspan(1);
        return byte;
    }
    void putUnsigned(uint64_t bits) {
        while (bits >= 128) {
            output->push_back(uint8_t(bits) | 128);
            bits >>= 7;
        }
        output->push_back(uint8_t(bits));
    }
    uint64_t getUnsigned() {
        uint64_t result = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const auto byte = take();
            if (shift == 63 && byte > 1)
                malformed();
            result |= uint64_t(byte & 127) << shift;
            if (byte < 128)
                return result;
        }
        malformed();
    }
    void item(bool &value) {
        if (reading()) {
            auto byte = take();
            if (byte > 1)
                malformed();
            value = byte != 0;
        } else
            output->push_back(uint8_t(value));
    }
    template <std::integral T> void item(T &value) {
        using U = std::make_unsigned_t<T>;
        if (reading()) {
            auto n = getUnsigned();
            if (n > std::numeric_limits<U>::max())
                malformed();
            if constexpr (std::is_signed_v<T>)
                value = std::bit_cast<T>(U((n >> 1) ^ (0ull - (n & 1))));
            else
                value = T(n);
        } else if constexpr (std::is_signed_v<T>) {
            putUnsigned(U((U(value) << 1) ^ (U(0) - U(value < 0))));
        } else
            putUnsigned(value);
    }
    template <class T> requires std::is_enum_v<T>
    void item(T &value) {
        using U = std::underlying_type_t<T>;
        U raw = reading() ? U{} : U(value);
        item(raw);
        if (reading())
            value = T(raw);
    }
    void item(double &value) {
        uint64_t bits = reading() ? 0 : std::bit_cast<uint64_t>(value);
        for (unsigned offset = 0; offset != 64; offset += 8) {
            const auto i = bigEndian ? 56 - offset : offset;
            if (reading())
                bits |= uint64_t(take()) << i;
            else
                output->push_back(uint8_t(bits >> i));
        }
        if (reading())
            value = std::bit_cast<double>(bits);
    }
    template <class A> void item(std::basic_string<char, std::char_traits<char>, A> &value) {
        auto length = count(value.size());
        if (reading()) {
            if (length)
                value.assign(reinterpret_cast<const char *>(input.data()), length);
            else
                value.clear();
            input = input.subspan(length);
        } else
            output->insert(output->end(), value.begin(), value.end());
    }
    template <class Sequence> void sequence(Sequence &values) {
        const auto length = count(values.size());
        if (reading())
            values.resize(length);
        for (auto &v : values)
            item(v);
    }
    void item(std::u16string &value) { sequence(value); }
    template <class T, class A> void item(std::vector<T, A> &items) { sequence(items); }
    template <class T, class A> void item(std::deque<T, A> &items) { sequence(items); }
    template <class A, class B> void item(std::pair<A, B> &pair) { (*this)(pair.first, pair.second); }
    template <class T, uint32_t N> void item(SmallVector<T, N> &items) {
        const auto length = count(items.size());
        if (reading()) {
            for (size_t n = 0; n != length; ++n) {
                T value{};
                item(value);
                items.push_back(value);
            }
        } else
            for (auto value : items)
                item(value);
    }
    template <class Wrapper, class Create> void nullable(Wrapper &value, Create create) {
        bool present = bool(value);
        item(present);
        if (present) {
            if (reading())
                create();
            item(*value);
        } else if (reading())
            value.reset();
    }
    template <class T> void item(std::optional<T> &value) {
        nullable(value, [&] { value.emplace(); });
    }
    template <class T> void item(std::unique_ptr<T> &value) {
        nullable(value, [&] { value = std::make_unique<T>(); });
    }
    template <class T> void item(std::shared_ptr<T> &value) {
        nullable(value, [&] { value = std::make_shared<T>(); });
    }
    template <class T> requires std::is_class_v<T>
    void item(T &value) { record(*this, value); }

  public:
    explicit Archive(std::vector<uint8_t> &bytes, bool swap = false) : output(&bytes), bigEndian(swap) {}
    explicit Archive(std::span<const uint8_t> bytes, bool swap = false) : input(bytes), bigEndian(swap) {}
    bool reading() const { return output == nullptr; }
    size_t count(size_t current) {
        if (reading()) {
            const auto n = getUnsigned();
            if (n > input.size() || n > INT32_MAX)
                malformed();
            return size_t(n);
        }
        if (current > INT32_MAX)
            throw std::length_error("compiled table is too large");
        putUnsigned(current);
        return current;
    }
    void finish() const {
        if (!input.empty())
            malformed();
    }
    template <class... T> void operator()(T &...fields) { (item(fields), ...); }
};
} // namespace rockjs::bundle
