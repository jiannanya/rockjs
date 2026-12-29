#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <type_traits>

namespace rockjs {
using N = Native;
namespace {
constexpr unsigned halfBiasDelta = 1023 - 15;
constexpr unsigned halfShift = 52 - 10;

uint64_t roundToEven(uint64_t value, unsigned shift) {
    const auto halfway = UINT64_C(1) << (shift - 1);
    return (value + (halfway - 1) + ((value >> shift) & 1)) >> shift;
}
} // namespace

uint16_t encodeHalf(double value) {
    // Round directly from binary64. An intermediate float loses the low
    // bits that distinguish values on opposite sides of a halfway point.
    const uint64_t bits = std::bit_cast<uint64_t>(value);
    const auto sign = uint16_t((bits >> 48) & 0x8000);
    const auto magnitude = bits & UINT64_C(0x7fffffffffffffff);
    const unsigned exponent = unsigned(magnitude >> 52);
    if (exponent >= 1023 + 16)
        return uint16_t(sign | (magnitude > UINT64_C(0x7ff0000000000000) ? 0x7c01 : 0x7c00));
    if (exponent >= 1023 - 14) {
        // Rounding may carry into the exponent, including to infinity.
        const auto rounded = roundToEven(magnitude, halfShift);
        return uint16_t(sign | (rounded - (halfBiasDelta << 10)));
    }
    if (exponent < 1023 - 25)
        return sign;
    // Subnormal outputs are spaced 2^-24 apart. Restore the implicit
    // leading bit before shifting to this fixed scale.
    const auto significand = (magnitude & UINT64_C(0xfffffffffffff)) | (UINT64_C(1) << 52);
    return uint16_t(sign | roundToEven(significand, 1023 + 52 - 24 - exponent));
}

double decodeHalf(uint16_t bits) {
    const auto exponent = unsigned(bits >> 10) & 31;
    const auto fraction = uint64_t(bits & 1023);
    if (!exponent) {
        const double n = double(fraction) * 0x1p-24;
        return bits & 0x8000 ? -n : n;
    }
    const auto sign = uint64_t(bits & 0x8000) << 48;
    // Widen the payload and quiet signaling NaNs, as for binary32 reads.
    const auto wide = exponent == 31 ? 2047 : exponent + halfBiasDelta;
    const auto quiet = exponent == 31 && fraction ? UINT64_C(1) << 51 : 0;
    return std::bit_cast<double>(sign | (uint64_t(wide) << 52) | (fraction << halfShift) | quiet);
}
namespace {
// Specialize the width before copying. Offsets can be unaligned, including
// in a fixed buffer whose logical origin moved after a typed-array edit.
template <class Byte> uint64_t accessBytes(std::span<Byte> bytes, bool little, uint64_t bits = 0) {
    auto transfer = [&]<size_t width>() {
        uint64_t result = 0;
        for (size_t i = 0; i < width; ++i) {
            const auto pos = little ? i : width - 1 - i;
            if constexpr (std::is_const_v<Byte>)
                result |= uint64_t(bytes[pos]) << (8 * i);
            else
                bytes[pos] = std::byte((bits >> (8 * i)) & 255);
        }
        return result;
    };
    switch (bytes.size()) {
    case 1: return transfer.template operator()<1>();
    case 2: return transfer.template operator()<2>();
    case 4: return transfer.template operator()<4>();
    default:
        assert(bytes.size() == 8);
        return transfer.template operator()<8>();
    }
}
std::optional<uint32_t> checkedLength(const DataViewState &view, const BufferStorage &storage) {
    const auto size = storage.size();
    if (storage.detached || view.offset > size)
        return {};
    const auto available = uint32_t(size - view.offset);
    if (!view.tracksLength && view.fixedLength > available)
        return {};
    return view.tracksLength ? available : view.fixedLength;
}
} // namespace

uint64_t Machine::toIndex(Value value) {
    double index = std::trunc(number(value));
    if (std::isnan(index))
        return 0;
    if (index < 0 || index > 9007199254740991.)
        error("RangeError", "invalid byte index");
    return uint64_t(index);
}

bool DataViewState::outOfBounds() const {
    return !checkedLength(*this, payload<BufferObject>(buffer));
}
uint32_t DataViewState::length() const {
    return tracksLength ? uint32_t(payload<BufferObject>(buffer).size()) - offset : fixedLength;
}
Value Machine::dataViewBuiltin(Native n, Value self, std::span<const Value> args, bool construct,
                               Object *newTarget) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (n == N::DataViewCtor) {
        Value backing = arg(0);
        if (!construct || !backing.is(Tag::Object) || backing.object()->flavor != Flavor::Buffer)
            error("TypeError", "DataView requires new and an ArrayBuffer");
        uint64_t offset = toIndex(arg(1));
        auto &storage = payload<BufferObject>(backing.object());
        if (storage.detached)
            error("TypeError", "detached buffer");
        auto size = storage.size();
        if (offset > size)
            error("RangeError", "DataView starts beyond the buffer");
        uint64_t length = arg(2).is(Tag::Undefined) ? size - offset : toIndex(arg(2));
        if (length > size - offset)
            error("RangeError", "DataView extends beyond the buffer");
        auto *prototype = newTarget ? prototypeFromConstructor(newTarget, N::DataViewCtor) : dataViewProto;
        if (storage.detached)
            error("TypeError", "detached buffer");
        size = storage.size();
        if (offset > size || (!arg(2).is(Tag::Undefined) && length > size - offset))
            error("RangeError", "invalid view bounds after prototype lookup");
        auto *view = make(Flavor::DataView, prototype);
        payload<DataViewObject>(view) = {backing.object(), uint32_t(offset), uint32_t(length),
                                         storage.growable && arg(2).is(Tag::Undefined)};
        return obj(view);
    }
    if (construct || !self.is(Tag::Object) || self.object()->flavor != Flavor::DataView)
        error("TypeError", "invalid DataView receiver");
    const auto &view = payload<DataViewObject>(self.object());
    if (n == N::DataViewBuffer)
        return obj(view.buffer);
    if (n == N::DataViewLength || n == N::DataViewOffset) {
        // Use one bounds snapshot for a length-tracking view. Only the
        // metadata getters report zero, never a read or write operation.
        const auto length = checkedLength(view, payload<BufferObject>(view.buffer));
        if (!length) {
            if (program.quickJSCompatibility)
                error("TypeError", "invalid DataView bounds");
            return Value::number(0);
        }
        return Value::number(n == N::DataViewLength ? *length : view.offset);
    }
    return dataViewAccess(n, view, args, false);
}

Value Machine::dataViewAccess(Native n, const DataViewState &view, std::span<const Value> args, bool primitiveOnly) {
    const auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    const bool writing = n >= N::DataSetFirst;
    auto &storage = payload<BufferObject>(view.buffer);
    if (writing && storage.isImmutable()) {
        if (primitiveOnly)
            return Value::empty();
        error("TypeError", "cannot write to an immutable buffer");
    }
    const auto format = DataFormat(int(n) - int(writing ? N::DataSetFirst : N::DataGetFirst));
    const auto width = dataFormats[int(format)].width;
    uint64_t offset, bits = 0;
    if (primitiveOnly) {
        // No call roots have been installed. Reject observable conversions
        // and leave errors to the ordinary call with its full stack trace.
        const auto expected = format >= DataFormat::BigInt64 ? Tag::BigInt : Tag::Number;
        if (!arg(0).is(Tag::Number) || (writing && !arg(1).is(expected)))
            return Value::empty();
        const double index = std::trunc(args[0].asNumber());
        if (!(index >= 0 && index <= maxBufferBytes))
            return Value::empty();
        offset = uint32_t(index);
    } else
        offset = toIndex(arg(0));
    if (writing) {
        if (format >= DataFormat::BigInt64)
            bits = (primitiveOnly ? args[1] : toBigInt(arg(1))).big().low64();
        else {
            const double x = primitiveOnly ? args[1].asNumber() : number(arg(1));
            switch (format) {
            case DataFormat::Float16:
                bits = encodeHalf(x);
                break;
            case DataFormat::Float32:
                bits = std::bit_cast<uint32_t>(float(x));
                break;
            case DataFormat::Float64:
                bits = std::bit_cast<uint64_t>(x);
                break;
            default:
                bits = uint32(x);
                break;
            }
        }
    }
    const bool little = width > 1 && truth(arg(writing ? 2 : 1));
    const auto length = checkedLength(view, storage);
    if (!length || offset + width > *length) {
        if (primitiveOnly)
            return Value::empty();
        // QuickJS tests the requested range against the nominal length
        // before reporting a shrunk view. A tracking view then has length
        // zero. A detached buffer still takes precedence in either mode.
        const bool rangeFirst = program.quickJSCompatibility && !storage.detached &&
                                (view.tracksLength || offset + width > view.fixedLength);
        if (!length && !rangeFirst)
            error("TypeError", "invalid DataView bounds");
        error("RangeError", "access beyond DataView bounds");
    }
    const auto start = view.offset + size_t(offset);
    if (writing) {
        storage.editRange(start, width, [&](auto bytes) { accessBytes(bytes, little, bits); });
        return {};
    }
    const auto floating = [&](double value) {
        return program.quickJSCompatibility ? Value::floating(value, heap) : Value::number(value, heap);
    };
    bits = storage.withBytes([&](auto bytes) { return accessBytes(bytes.subspan(start, width), little); });
    switch (format) {
    case DataFormat::Int8:
        return Value::number(std::bit_cast<int8_t>(uint8_t(bits)));
    case DataFormat::Int16:
        return Value::number(std::bit_cast<int16_t>(uint16_t(bits)));
    case DataFormat::Int32:
        return Value::number(std::bit_cast<int32_t>(uint32_t(bits)));
    case DataFormat::Float16:
        return floating(decodeHalf(uint16_t(bits)));
    case DataFormat::Float32:
        return floating(std::bit_cast<float>(uint32_t(bits)));
    case DataFormat::Float64:
        return floating(std::bit_cast<double>(bits));
    case DataFormat::BigInt64:
        return typedBigInt(ElementType::BigI64, bits);
    case DataFormat::BigUint64:
        return typedBigInt(ElementType::BigU64, bits);
    default:
        return Value::constant(double(bits));
    }
}
} // namespace rockjs
