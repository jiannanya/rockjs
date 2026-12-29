#pragma once
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#if defined(__APPLE__) && defined(__LP64__)
#include <mach/vm_param.h>
#endif
namespace rockjs {
class BigInt;
class BigIntView;
class Heap;
struct Cell;
struct Object;
struct String;
struct Integer;
struct WordInteger;
template<size_t> struct PackedInteger;
using FourLimbInteger = PackedInteger<4>;
using NineLimbInteger = PackedInteger<9>;
enum class IntegerStorage : uint64_t { General, Word = 2, FourLimbs = 4, NineLimbs = 6 };
// Reference tags form a contiguous suffix. BigInt can also encode an inline integer.
enum class Tag { Empty, Undefined, Null, Boolean, Number, String, BigInt, Symbol, Object };

namespace detail {
// Only numeric NaNs can have any of the reserved high words.
struct CompactValue {
    static constexpr uint64_t firstTag = UINT64_C(0xfff1000000000000);
    static constexpr uint64_t negativeInfinity = UINT64_C(0xfff0000000000000);
    // The word below firstTag also holds integral floats, two lossless
    // encodings for common negative NaNs and aligned pointers for the rest.
    static constexpr uint64_t floatIntegerBase = UINT64_C(0xfff0800000000000);
    static constexpr uint64_t highPayload = UINT64_C(0xfff0900000000000);
    static constexpr uint64_t splitPayload = UINT64_C(0xfff0a00000000000);
    static constexpr uint64_t storedPayload = UINT64_C(0xfff0e00000000000);
    static constexpr uint64_t fractionMask = (UINT64_C(1) << 44) - 1;
    static constexpr uint64_t payloadMask = (UINT64_C(1) << 48) - 1;
    static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == 8);
    static uint64_t encodeNaN(uint64_t raw, Heap &);
    double decodeNaN() const;
    bool storedNaN() const { return bits >= storedPayload && bits < firstTag; }
    WordInteger *nanWord() const {
        assert(storedNaN());
        return reinterpret_cast<WordInteger *>(uintptr_t((bits - storedPayload) << 3));
    }
    uint64_t bits;
    CompactValue(Tag t, uint64_t payload) : bits(firstTag + (uint64_t(t) << 48) + payload) {}
    explicit CompactValue(double n) : bits(std::bit_cast<uint64_t>(n)) {
        // Even invalid input to the immediate-only path must never forge
        // a pointer. A negative canonical NaN can arise in folded arithmetic.
        if (bits > negativeInfinity) [[unlikely]] {
            assert(bits == UINT64_C(0xfff8000000000000));
            bits = highPayload | (UINT64_C(1) << 43);
        }
    }
    CompactValue(double n, Heap &heap) : bits(std::bit_cast<uint64_t>(n)) {
        if (bits > negativeInfinity) [[unlikely]]
            bits = encodeNaN(bits, heap);
    }
    Tag tag() const {
        return bits < firstTag ? Tag::Number : Tag((bits - firstTag) >> 48);
    }
    bool is(Tag t) const {
        if (t == Tag::Number)
            return bits < firstTag;
        return (bits >> 48) == (firstTag >> 48) + uint64_t(t);
    }
    bool hasReferenceTag() const {
        return bits >= firstTag + (uint64_t(Tag::String) << 48) || storedNaN();
    }
    bool asBoolean() const {
        return bits & 1;
    }
    bool sameEncoding(CompactValue other) const { return bits == other.bits; }
    bool plainNumber() const { return bits < floatIntegerBase; }
    void retainFloat(int32_t n) { bits = floatIntegerBase | uint32_t(n); }
    bool retainedFloat() const { return bits >> 32 == floatIntegerBase >> 32; }
    double asNumber() const {
        if (bits >= floatIntegerBase && bits < firstTag) [[unlikely]]
            return retainedFloat() ? double(int32_t(bits)) : decodeNaN();
        return std::bit_cast<double>(bits);
    }
    Cell *cell() const {
        return reinterpret_cast<Cell *>(uintptr_t(bits & payloadMask));
    }
    uint64_t tagPayload() const { return bits & payloadMask; }
};
struct WideValue {
    Tag kind;
    bool fromFloat = false;
    uint64_t payload;
    bool sameEncoding(WideValue other) const {
        return kind == other.kind && payload == other.payload && fromFloat == other.fromFloat;
    }
    bool plainNumber() const { return kind == Tag::Number && !fromFloat; }
    void retainFloat(int32_t) { fromFloat = true; }
    bool retainedFloat() const { return fromFloat; }
    WideValue(Tag t, uint64_t data) : kind(t), payload(data) {}
    explicit WideValue(double n) : kind(Tag::Number), payload(std::bit_cast<uint64_t>(n)) {}
    WideValue(double n, Heap &) : WideValue(n) {}
    WordInteger *nanWord() const { return nullptr; }
    Tag tag() const {
        return kind;
    }
    bool is(Tag t) const {
        return kind == t;
    }
    bool hasReferenceTag() const { return kind >= Tag::String; }
    bool asBoolean() const {
        return payload != 0;
    }
    double asNumber() const {
        return std::bit_cast<double>(payload);
    }
    Cell *cell() const {
        return reinterpret_cast<Cell *>(uintptr_t(payload));
    }
    uint64_t tagPayload() const { return payload; }
};
#if defined(__has_feature)
#if __has_feature(hwaddress_sanitizer) || __has_feature(memtag_sanitizer)
#define ROCKJS_TAGGED_POINTERS 1
#endif
#endif
#if defined(ROCKJS_WIDE_VALUES) || defined(ROCKJS_TAGGED_POINTERS) || defined(__ARM_FEATURE_MEMORY_TAGGING)
using ValueStorage = WideValue;
#elif defined(__APPLE__) && defined(__LP64__) && TARGET_OS_OSX && !defined(__arm64e__)
using ValueStorage =
    std::conditional_t<(MACH_VM_MAX_ADDRESS <= CompactValue::payloadMask), CompactValue, WideValue>;
#else
using ValueStorage =
    std::conditional_t<(UINTPTR_MAX <= CompactValue::payloadMask), CompactValue, WideValue>;
#endif
static_assert(!std::is_same_v<ValueStorage, CompactValue> || sizeof(ValueStorage) == 8);
} // namespace detail
class Value : private detail::ValueStorage {
    using Storage = detail::ValueStorage;
    using Storage::Storage;
    static constexpr uint64_t inlineIntegerBit = 1;
    static constexpr uint64_t integerKindMask = 7;
    static uint64_t encodeAddress(const void *pointer) {
        const auto address = reinterpret_cast<uintptr_t>(pointer);
        if constexpr (std::is_same_v<Storage, detail::CompactValue>)
            assert(address <= detail::CompactValue::payloadMask);
        return address;
    }
    static Value integerReference(const void *integer, IntegerStorage storage) {
        const auto address = encodeAddress(integer);
        assert(!(address & integerKindMask));
        return Value(Tag::BigInt, address | uint64_t(storage));
    }
    template<class T> T *storedInteger(IntegerStorage storage) const {
        assert(integerStorage() == storage);
        (void)storage;
        return reinterpret_cast<T *>(uintptr_t(tagPayload() & ~integerKindMask));
    }

  public:
    using Storage::asBoolean;
    using Storage::asNumber;
    using Storage::is;
    using Storage::tag;
    // Fast arithmetic paths can fall back for marked integral floats and
    // non-numbers with one test. The language-level number tag covers both
    // numeric encodings.
    using Storage::plainNumber;
    static bool sameRepresentation(Value a, Value b) { return a.sameEncoding(b); }
    Value() : Storage(Tag::Undefined, 0) {}
    static Value empty() {
        return Value(Tag::Empty, 0);
    }
    static Value null() {
        return Value(Tag::Null, 0);
    }
    static Value boolean(bool b) {
        return Value(Tag::Boolean, b);
    }
    template<class T> requires std::is_integral_v<T>
    static Value number(T x) {
        return Value(double(x));
    }
    // For known constants and checked finite values only. Arbitrary JS
    // doubles can require storage even when their type is Number.
    static Value constant(double x) {
        return Value(x);
    }
    static Value number(double x, Heap &heap) {
        return Value(x, heap);
    }
    WordInteger *storedNumber() const {
        assert(is(Tag::Number) && needsTracing());
        return nanWord();
    }
    static bool fitsInt32(double x) {
        return x >= INT32_MIN && x <= INT32_MAX && double(int32_t(x)) == x &&
               std::bit_cast<uint64_t>(x) != (UINT64_C(1) << 63);
    }
    static Value floating(double x, Heap &heap) {
        Value value(x, heap);
        if (fitsInt32(x))
            value.retainFloat(int32_t(x));
        return value;
    }
    bool integerOperand() const { return !retainedFloat() && fitsInt32(asNumber()); }
    static Value reference(Tag t, Cell *p) {
        assert(t != Tag::BigInt && t != Tag::String);
        return Value(t, encodeAddress(p));
    }
    static Value stringReference(String *string) { return Value(Tag::String, encodeAddress(string)); }
    static Value heapBigInt(Integer *integer) {
        return integerReference(integer, IntegerStorage::General);
    }
    // The low bits distinguish inline integers, word slots, and arbitrary precision cells.
    static constexpr int64_t inlineBigIntLimit = INT64_C(1) << 46;
    static constexpr bool canInlineBigInt(int64_t value) {
        return value >= -inlineBigIntLimit && value < inlineBigIntLimit;
    }
    static Value inlineBigInt(int64_t value) {
        assert(canInlineBigInt(value));
        constexpr uint64_t mask = 2 * uint64_t(inlineBigIntLimit) - 1;
        return Value(Tag::BigInt, ((uint64_t(value) & mask) << 1) | inlineIntegerBit);
    }
    static Value wordBigInt(WordInteger *word) {
        return integerReference(word, IntegerStorage::Word);
    }
    static Value packedBigInt(FourLimbInteger *integer) {
        return integerReference(integer, IntegerStorage::FourLimbs);
    }
    static Value packedBigInt(NineLimbInteger *integer) {
        return integerReference(integer, IntegerStorage::NineLimbs);
    }
    bool isInlineBigInt() const { return is(Tag::BigInt) && (tagPayload() & inlineIntegerBit); }
    bool isWordBigInt() const {
        return is(Tag::BigInt) && (tagPayload() & integerKindMask) == uint64_t(IntegerStorage::Word);
    }
    IntegerStorage integerStorage() const {
        assert(is(Tag::BigInt) && !isInlineBigInt());
        return IntegerStorage(tagPayload() & integerKindMask);
    }
    WordInteger *wordInteger() const {
        return storedInteger<WordInteger>(IntegerStorage::Word);
    }
    Integer *integer() const {
        return storedInteger<Integer>(IntegerStorage::General);
    }
    FourLimbInteger *fourLimbInteger() const {
        return storedInteger<FourLimbInteger>(IntegerStorage::FourLimbs);
    }
    NineLimbInteger *nineLimbInteger() const {
        return storedInteger<NineLimbInteger>(IntegerStorage::NineLimbs);
    }
    uint64_t bigIntRepresentation() const {
        assert(is(Tag::BigInt));
        return tagPayload();
    }
    // Stored NaNs have heap payloads. Small BigInts have reference tags
    // but carry their entire value inline.
    bool needsTracing() const { return Storage::hasReferenceTag() && !isInlineBigInt(); }
    int64_t asInlineBigInt() const {
        return int64_t((tagPayload() >> 1) ^ uint64_t(inlineBigIntLimit)) - inlineBigIntLimit;
    }
    Cell *cell() const {
        assert(!is(Tag::BigInt) && !is(Tag::String));
        return Storage::cell();
    }
    BigIntView big() const;
    Object *object() const;
    String *stringCell() const {
        assert(is(Tag::String));
        return reinterpret_cast<String *>(uintptr_t(tagPayload()));
    }
    std::u16string_view string() const;
    bool nullish() const {
        return is(Tag::Undefined) || is(Tag::Null);
    }
};
} // namespace rockjs
