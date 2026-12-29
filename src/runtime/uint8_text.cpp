#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <limits>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include "runtime/uint8_text_neon.hpp"
#endif

namespace rockjs {
namespace {
constexpr std::string_view base64Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view base64UrlAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::string_view hexAlphabet = "0123456789abcdef";

enum class LastChunk { Loose, Strict, StopBeforePartial };
struct Base64Options {
    bool url = false, omitPadding = false;
    LastChunk lastChunk = LastChunk::Loose;
};
struct DecodeResult {
    size_t read;
    bool invalid = false;
};

class ByteOutput {
    std::span<std::byte> target;
    std::vector<std::byte> *growing;

  public:
    size_t count = 0;
    ByteOutput(std::span<std::byte> target, std::vector<std::byte> *growing)
        : target(target), growing(growing) {}
    size_t remaining() const {
        return growing ? std::numeric_limits<size_t>::max() : target.size() - count;
    }
    void push(unsigned byte) {
        if (growing) {
            if (count < maxBufferBytes)
                growing->push_back(std::byte(byte & 255));
        } else
            target[count] = std::byte(byte & 255);
        ++count;
    }
    template <size_t Size> std::byte *block(std::array<std::byte, Size> &scratch) {
        return growing ? scratch.data() : target.data() + count;
    }
    void commit(std::span<const std::byte> block) {
        if (growing && count < maxBufferBytes) {
            const auto length = std::min<size_t>(block.size(), maxBufferBytes - count);
            growing->insert(growing->end(), block.begin(), block.begin() + length);
        }
        count += block.size();
    }
};

constexpr auto decodingTable(std::string_view alphabet) {
    std::array<int8_t, 128> table;
    table.fill(-1);
    for (size_t i = 0; i < alphabet.size(); ++i)
        table[static_cast<unsigned char>(alphabet[i])] = int8_t(i);
    return table;
}
constexpr auto standardDigits = decodingTable(base64Alphabet);
constexpr auto urlDigits = decodingTable(base64UrlAlphabet);
#if defined(__aarch64__) && defined(__ARM_NEON)
constexpr auto biasedDecodingTable(std::string_view alphabet) {
    std::array<uint8_t, 128> table{};
    for (size_t i = 0; i < alphabet.size(); ++i)
        table[static_cast<unsigned char>(alphabet[i])] = uint8_t(i + 1);
    return table;
}
constexpr auto normalVector = biasedDecodingTable(base64Alphabet);
constexpr auto urlVector = biasedDecodingTable(base64UrlAlphabet);
#endif
bool space(char16_t unit) {
    return unit == 9 || unit == 10 || unit == 12 || unit == 13 || unit == 32;
}
template <typename Unit> char16_t codeUnit(Unit unit) {
    if constexpr (sizeof(Unit) == 1)
        return static_cast<unsigned char>(unit);
    else
        return unit;
}
template <typename Unit>
DecodeResult decodeBase64(std::basic_string_view<Unit> input, ByteOutput &out, Base64Options options) {
    const auto &digits = options.url ? urlDigits : standardDigits;
    if (!out.remaining())
        return {0};
    size_t index = 0, read = 0;
    unsigned length = 0;
    uint32_t bits = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const byte_text::Base64Decoder vectorDecoder(options.url ? urlVector : normalVector);
    std::array<std::byte, 48> decoded;
    size_t retryVectorAt = 0;
#endif
    auto skipSpace = [&] {
        while (index < input.size() && space(codeUnit(input[index])))
            ++index;
    };
    auto writeChunk = [&] {
        const unsigned unused = length == 2 ? 4 : length == 3 ? 2 : 0;
        if (options.lastChunk == LastChunk::Strict && (bits & ((1u << unused) - 1)))
            return false;
        auto bytes = (length * 6 - unused) / 8;
        for (unsigned byte = bytes; byte > 0; --byte)
            out.push(bits >> (unused + (byte - 1) * 8));
        return true;
    };
    for (;;) {
#if defined(__aarch64__) && defined(__ARM_NEON)
        if constexpr (sizeof(Unit) == 1) {
            if (!length && index >= retryVectorAt && input.size() - index >= 64 && out.remaining() >= 48) {
                auto *destination = out.block(decoded);
                if (vectorDecoder.decode(input.data() + index, destination)) {
                    out.commit({destination, decoded.size()});
                    read = index += 64;
                    if (!out.remaining())
                        return {read};
                    continue;
                }
            }
            if (!length && index >= retryVectorAt && input.size() - index >= 16 && out.remaining() >= 12) {
                auto *destination = out.block(decoded);
                if (vectorDecoder.decodeSixteen(input.data() + index, destination)) {
                    out.commit({destination, 12});
                    read = index += 16;
                    if (!out.remaining())
                        return {read};
                    continue;
                }
                retryVectorAt = index + 16;
            }
        }
#endif
        if (!length && input.size() - index >= 4 && out.remaining() >= 3) {
            const auto a = codeUnit(input[index]), b = codeUnit(input[index + 1]);
            const auto c = codeUnit(input[index + 2]), d = codeUnit(input[index + 3]);
            if ((a | b | c | d) < 128) {
                const int x = digits[a], y = digits[b], z = digits[c], w = digits[d];
                if ((x | y | z | w) >= 0) {
                    out.push(unsigned((x << 2) | (y >> 4)));
                    out.push(unsigned((y << 4) | (z >> 2)));
                    out.push(unsigned((z << 6) | w));
                    read = index += 4;
                    if (!out.remaining())
                        return {read};
                    continue;
                }
            }
        }
        skipSpace();
        if (index == input.size()) {
            if (!length)
                return {index};
            if (options.lastChunk == LastChunk::StopBeforePartial)
                return {read};
            if (options.lastChunk == LastChunk::Strict || length == 1)
                return {read, true};
            writeChunk();
            return {index};
        }
        auto unit = codeUnit(input[index++]);
        if (unit == '=') {
            if (length < 2)
                return {read, true};
            skipSpace();
            if (length == 2) {
                if (index == input.size())
                    return {read, options.lastChunk != LastChunk::StopBeforePartial};
                if (codeUnit(input[index++]) != '=')
                    return {read, true};
                skipSpace();
            }
            if (index != input.size() || !writeChunk())
                return {read, true};
            return {index};
        }
        if (unit >= digits.size() || digits[unit] < 0)
            return {read, true};
        const auto available = out.remaining();
        if ((available == 1 && length == 2) || (available == 2 && length == 3))
            return {read};
        bits = (bits << 6) | uint32_t(digits[unit]);
        if (++length == 4) {
            writeChunk();
            length = bits = 0;
            read = index;
            if (!out.remaining())
                return {read};
        }
    }
}

// This path writes into a new buffer, so the streaming decoder can retry with
// the full whitespace and partial-chunk grammar if the input is irregular.
std::optional<size_t> decodeBase64Contiguous(std::string_view input, std::span<std::byte> output,
                                             Base64Options options) {
    if (input.empty())
        return 0;
    if (input.size() % 4)
        return {};
    const auto &digits = options.url ? urlDigits : standardDigits;
    const bool padded = input.back() == '=';
    const size_t full = input.size() - (padded ? 4 : 0);
    size_t read = 0, written = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const byte_text::Base64Decoder decoder(options.url ? urlVector : normalVector);
    for (; full - read >= 64; read += 64, written += 48)
        if (!decoder.decode(input.data() + read, output.data() + written))
            return {};
    for (; full - read >= 16; read += 16, written += 12)
        if (!decoder.decodeSixteen(input.data() + read, output.data() + written))
            return {};
#endif
    auto digit = [&](char value) {
        const auto code = static_cast<unsigned char>(value);
        return code < digits.size() ? int(digits[code]) : -1;
    };
    for (; read < full; read += 4, written += 3) {
        const int a = digit(input[read]), b = digit(input[read + 1]);
        const int c = digit(input[read + 2]), d = digit(input[read + 3]);
        if ((a | b | c | d) < 0)
            return {};
        output[written] = std::byte((a << 2) | (b >> 4));
        output[written + 1] = std::byte((b << 4) | (c >> 2));
        output[written + 2] = std::byte((c << 6) | d);
    }
    if (padded) {
        const int a = digit(input[read]), b = digit(input[read + 1]);
        if ((a | b) < 0)
            return {};
        const bool strict = options.lastChunk == LastChunk::Strict;
        if (input[read + 2] == '=') {
            if (strict && (b & 15))
                return {};
        } else {
            const int c = digit(input[read + 2]);
            if (c < 0 || (strict && (c & 3)))
                return {};
            output[written + 1] = std::byte((b << 4) | (c >> 2));
        }
        output[written++] = std::byte((a << 2) | (b >> 4));
        written += input[read + 2] != '=';
    }
    return written;
}

int hexDigit(char16_t x) {
    if (x >= '0' && x <= '9')
        return x - '0';
    x |= 0x20;
    return x >= 'a' && x <= 'f' ? x - 'a' + 10 : -1;
}
template <typename Unit> DecodeResult decodeHex(std::basic_string_view<Unit> input, ByteOutput &out) {
    if (input.size() % 2)
        return {0, true};
    const auto count = std::min(input.size() / 2, out.remaining());
    size_t read = 0, i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    if constexpr (sizeof(Unit) == 1) {
        std::array<std::byte, 16> decoded;
        while (count - i >= decoded.size()) {
            auto *destination = out.block(decoded);
            if (!byte_text::decodeHexBlock(input.data() + read, destination))
                break;
            out.commit({destination, decoded.size()});
            i += decoded.size();
            read += 2 * decoded.size();
        }
    }
#endif
    for (; i < count; ++i) {
        int high = hexDigit(codeUnit(input[read])), low = hexDigit(codeUnit(input[read + 1]));
        if (high < 0 || low < 0)
            return {read, true};
        out.push(unsigned((high << 4) | low));
        read += 2;
    }
    return {read};
}

std::string encodeBase64(std::span<const std::byte> bytes, Base64Options options, size_t size) {
    auto alphabet = options.url ? base64UrlAlphabet : base64Alphabet;
    std::string text(size, '=');
    size_t from = 0, to = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto table = vld1q_u8_x4(reinterpret_cast<const uint8_t *>(alphabet.data()));
    while (bytes.size() - from >= 48) {
        byte_text::encodeBase64Block(bytes.data() + from, text.data() + to, table);
        from += 48;
        to += 64;
    }
    while (bytes.size() - from >= 16) {
        byte_text::encodeBase64Twelve(bytes.data() + from, text.data() + to, table);
        from += 12;
        to += 16;
    }
#endif
    while (bytes.size() - from >= 3) {
        auto first = std::to_integer<unsigned>(bytes[from++]);
        auto second = std::to_integer<unsigned>(bytes[from++]);
        auto third = std::to_integer<unsigned>(bytes[from++]);
        text[to++] = alphabet[first >> 2];
        text[to++] = alphabet[((first & 3) << 4) | (second >> 4)];
        text[to++] = alphabet[((second & 15) << 2) | (third >> 6)];
        text[to++] = alphabet[third & 63];
    }
    if (from != bytes.size()) {
        auto first = std::to_integer<unsigned>(bytes[from++]);
        auto second = from < bytes.size() ? std::to_integer<unsigned>(bytes[from]) : 0;
        text[to++] = alphabet[first >> 2];
        text[to++] = alphabet[((first & 3) << 4) | (second >> 4)];
        if (from < bytes.size())
            text[to] = alphabet[(second & 15) << 2];
    }
    return text;
}

std::string encodeHex(std::span<const std::byte> bytes, size_t size) {
    std::string text(size, '\0');
    size_t from = 0, to = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto table = vld1q_u8(reinterpret_cast<const uint8_t *>(hexAlphabet.data()));
    while (bytes.size() - from >= 16) {
        byte_text::encodeHexBlock(bytes.data() + from, text.data() + to, table);
        from += 16;
        to += 32;
    }
#endif
    for (auto item : bytes.subspan(from)) {
        auto number = std::to_integer<unsigned>(item);
        text[to++] = hexAlphabet[number >> 4];
        text[to++] = hexAlphabet[number & 15];
    }
    return text;
}

Base64Options base64Options(Machine &vm, Value options, bool encoding) {
    Base64Options result;
    if (options.is(Tag::Undefined))
        return result;
    if (!options.is(Tag::Object))
        vm.error("TypeError", "base64 options must be an object");
    auto alphabet = vm.get(options, "alphabet");
    if (!alphabet.is(Tag::Undefined)) {
        if (!alphabet.is(Tag::String))
            vm.error("TypeError", "base64 alphabet must be a string");
        result.url = alphabet.stringCell()->equals(u"base64url");
        if (!result.url && !alphabet.stringCell()->equals(u"base64"))
            vm.error("TypeError", "invalid base64 alphabet");
    }
    if (encoding)
        result.omitPadding = truth(vm.get(options, "omitPadding"));
    else {
        auto tail = vm.get(options, "lastChunkHandling");
        if (!tail.is(Tag::Undefined)) {
            if (!tail.is(Tag::String))
                vm.error("TypeError", "lastChunkHandling must be a string");
            if (tail.stringCell()->equals(u"strict"))
                result.lastChunk = LastChunk::Strict;
            else if (tail.stringCell()->equals(u"stop-before-partial"))
                result.lastChunk = LastChunk::StopBeforePartial;
            else if (!tail.stringCell()->equals(u"loose"))
                vm.error("TypeError", "invalid lastChunkHandling");
        }
    }
    return result;
}
} // namespace

Value Machine::uint8TextBuiltin(Native method, Value receiver, std::span<const Value> args) {
    const bool creates = method == Native::Uint8FromBase64 || method == Native::Uint8FromHex;
    const bool encoding = method == Native::Uint8ToBase64 || method == Native::Uint8ToHex;
    const bool hex = method == Native::Uint8FromHex || method == Native::Uint8SetFromHex || method == Native::Uint8ToHex;
    auto argument = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto *view = !creates && receiver.is(Tag::Object) ? payloadIf<ViewObject>(receiver.object()) : nullptr;
    if (!creates && (!view || view->type != ElementType::U8))
        error("TypeError", "expected a Uint8Array receiver");
    if (view && !encoding && view->immutable())
        error("TypeError", "cannot decode into an immutable buffer");
    auto input = argument(0);
    if (!encoding && !input.is(Tag::String))
        error("TypeError", "expected a string to decode");
    const auto options = hex ? Base64Options{} : base64Options(*this, argument(encoding ? 0 : 1), encoding);
    if (encoding) {
        if (view->outOfBounds())
            error("TypeError", "invalid Uint8Array bounds");
        return payload<BufferObject>(view->buffer).withBytes([&](auto data) {
            auto bytes = data.subspan(view->offset, view->length());
            const auto tail = bytes.size() % 3;
            const size_t size = hex ? bytes.size() * 2 : bytes.size() / 3 * 4 + (tail ? (options.omitPadding ? tail + 1 : 4) : 0);
            if (size > String::maxLength)
                error("RangeError", "invalid string length");
            return latin1String(hex ? encodeHex(bytes, size) : encodeBase64(bytes, options, size));
        });
    }
    auto process = [&](std::span<std::byte> bytes) -> Value {
        std::vector<std::byte> decoded;
        auto *sourceString = input.stringCell();
        const auto encodedLength = sourceString->length;
        // The rounded allocation can fill up only when all input was a full set of quanta.
        // Keep streaming allocation for large input, where spacing can make the bound loose.
        const bool direct = creates && !hex && encodedLength <= 65536;
        if (direct) {
            decoded.resize((encodedLength + 3) / 4 * 3);
            bytes = decoded;
        } else if (creates)
            decoded.reserve(std::min<size_t>(65536, encodedLength / (hex ? 2 : 4) * (hex ? 1 : 3)));
        ByteOutput out(bytes, creates && !direct ? &decoded : nullptr);
        auto decode = [&](auto source) { return hex ? decodeHex(source, out) : decodeBase64(source, out, options); };
        auto latin = sourceString->latin1View();
        std::u16string scratch;
        const auto fast = direct && latin ? decodeBase64Contiguous(*latin, bytes, options) : std::nullopt;
        DecodeResult result{encodedLength};
        if (fast)
            out.count = *fast;
        else
            result = latin ? decode(*latin) : decode(sourceString->view(scratch));
        if (result.invalid)
            error("SyntaxError", hex ? "invalid hexadecimal string" : "invalid base64 string");
        if (creates) {
            if (out.count > maxBufferBytes)
                error("RangeError", "buffer allocation limit");
            if (direct)
                decoded.resize(out.count);
            auto *buffer = createBuffer(std::move(decoded));
            return obj(createTypedView(buffer, ElementType::U8, 0, buffer->length));
        }
        auto *counts = plain(objectProto);
        counts->define("read", Value::number(result.read));
        counts->define("written", Value::number(out.count));
        return obj(counts);
    };
    if (creates)
        return process({});
    if (view->outOfBounds())
        error("TypeError", "invalid Uint8Array bounds");
    return payload<BufferObject>(view->buffer).editBytes([&](auto bytes) {
        return process(bytes.subspan(view->offset, view->length()));
    });
}
} // namespace rockjs
