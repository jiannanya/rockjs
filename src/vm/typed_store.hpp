#pragma once
#include "compiler/indexed_loop.hpp"
#include "runtime/typed_array.hpp"

namespace rockjs {
// Initialized only after every operand and the final store have been
// validated. No conversion can call user code once the batch starts.
struct TypedStore {
    ElementType type;
    std::byte *data;
    uint32_t length;
    int64_t first, stride;
    void write(int64_t offset, std::span<const double> values, std::span<const double> indices) const;
};
bool validStoreInputs(const IndexedLoop &, const double *, int64_t, bool big);
bool runTypedStore(Heap &, const IndexedLoop &, double *, Value *const *, int64_t, bool convertsToBigInt);
} // namespace rockjs
