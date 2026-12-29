#pragma once
#include "runtime/repeated_bytes.hpp"
#include "runtime/value.hpp"
#include <array>
namespace rockjs {
enum class ElementType { I8, U8, Clamped, I16, U16, I32, U32, F32, F64, F16, BigI64, BigU64 };
enum class TypedAccess { Read, Write };
inline constexpr std::array<const char *, 12> typedArrayNames{
    "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array", "Int32Array",
    "Uint32Array", "Float32Array", "Float64Array", "Float16Array", "BigInt64Array", "BigUint64Array"};
static_assert(typedArrayNames.size() == size_t(ElementType::BigU64) + 1);
inline constexpr uint64_t maxBufferBytes = INT32_MAX;
struct TypedView {
    Object *buffer;
    ElementType type;
    uint32_t offset, fixedLength, byteEnd;
    bool tracksLength = false;
    uint32_t length() const;
    bool outOfBounds() const;
    bool immutable() const;
    Value numericValue(double n, bool preserveFloat, Heap &heap) const {
        return preserveFloat && type >= ElementType::F32 && type <= ElementType::F16 ? Value::floating(n, heap)
                                                                                    : Value::number(n, heap);
    }
    bool bigElements() const {
        return type == ElementType::BigI64 || type == ElementType::BigU64;
    }
};
// One weak record per machine. Two views can use the same byte range with
// different signedness or conversion rules, so both element types matter.
class TypedCopyRecord {
    struct Key {
        const Object *source = nullptr, *destination = nullptr;
        uint32_t inputObservation = 0, outputObservation = 0;
        uint32_t from = 0, count = 0;
        ElementType inputType{}, outputType{};
        bool operator==(const Key &) const = default;
    } last;
    uint32_t target = 0;

  public:
    void transfer(const TypedView &, uint32_t offset, const TypedView &, uint32_t count, AllocationBudget &);
};
// Both views are weak. Reuse a conversion across a collection only while
// both remain live, with their original, unmodified fixed-length storage.
class TypedConversion {
    Object *source = nullptr, *result = nullptr;
    uint32_t inputObservation = 0, outputObservation = 0;

  public:
    const TypedView *previous(Object *, ElementType) const;
    void remember(Object *, Object *);
    void discardDead();
};

class TypedSearch {
    const TypedView *source = nullptr;
    double value = 0;
    uint32_t observation = 0, first = 0, limit = 0;
    int32_t found = -1;
    bool backwards = false;

  public:
    int32_t find(const TypedView &, Value needle, uint32_t begin, uint32_t end, bool reverse, bool matchNaN,
                 bool quickJSCompatibility);
};

// One weak record per machine, independent of the number of buffers.
// The caller has validated the indices and converted the fill value.
class TypedEdits {
    const Object *buffer = nullptr;
    uint32_t observation = 0;
    RepeatedBytes run;
    void remember(const TypedView &, RepeatedBytes);

  public:
    void fill(const TypedView &, uint32_t start, uint32_t count, Value, AllocationBudget &);
    void copyWithin(const TypedView &, uint32_t to, uint32_t from, uint32_t count, AllocationBudget &);
};
unsigned elementSize(ElementType);
double decodeElement(ElementType, const std::byte *);
double readElement(const TypedView &, uint32_t);
double readBigAsNumber(const TypedView &, uint32_t);
void encodeElement(ElementType type, Value converted, std::byte *output);
void writeElement(const TypedView &, uint32_t, double);
// The caller validates destination writability, content type and bounds.
bool storePrimitiveElements(const TypedView &, uint32_t offset, std::span<const Value>);
enum class TypedCopyOrder { Snapshot, Forward };
void copyTypedElements(const TypedView &, uint32_t offset, const TypedView &source, uint32_t count,
                       TypedCopyOrder = TypedCopyOrder::Snapshot);
void fillElements(const TypedView &, uint32_t first, uint32_t count, uint32_t stride, double);
void fillBigElements(const TypedView &, uint32_t first, uint32_t count, uint64_t bits);
void reverseElements(const TypedView &, uint32_t count);
void copyReversedElements(const TypedView &, uint32_t count, std::span<std::byte> output);
bool numericIndex(std::string_view, uint32_t &);
} // namespace rockjs
