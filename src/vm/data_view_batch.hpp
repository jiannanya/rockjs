#pragma once
#include "compiler/indexed_loop.hpp"
#include "runtime/typed_array.hpp"

namespace rockjs {
// Byte offsets may be unaligned. A read after a write must observe the
// encoded bytes of that iteration, including rounding and truncation.
struct DataViewBatch {
    ElementType type;
    uint32_t length;
    bool reverse;
    const std::byte *input = nullptr;
    std::byte *output = nullptr;

    bool apply(std::span<const double> writes, std::span<const double> values,
               std::span<const double> reads, double &sum) const;
};
bool runDataViewBatch(Heap &, const IndexedLoop &, double *, Value *const *, int64_t, bool convertsToBigInt);
} // namespace rockjs
