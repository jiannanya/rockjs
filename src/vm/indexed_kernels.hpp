#pragma once
#include "compiler/indexed_loop.hpp"
#include "runtime/tagged_value.hpp"
#include <cassert>
#include <span>

namespace rockjs {
struct TypedStore;
struct DataViewBatch;
struct IndexedBuffer {
    std::span<const Value> values;
    Value *destination;

    void store(size_t index, Value value) const {
        assert(destination && index < values.size());
        destination[index] = value;
    }
};
struct IndexedCursor {
    const Value *first;
    Value *destination;
    int stride;

    double load(int64_t i) const { return first[i * stride].asNumber(); }
    void storeNumber(Heap &heap, int64_t i, double n) const { store(i, Value::number(n, heap)); }
    void store(int64_t iteration, Value value) const {
        assert(destination);
        destination[iteration * stride] = value;
    }
};
bool copyScatteredValues(Heap &, const IndexedLoop &, const double *, Value *const *, int64_t);
void runConditionalScan(const IndexedLoop::ConditionalScan &, double *, const IndexedCursor *, int64_t);
// Return the completed prefix. Only independent ordinary array stores may
// publish partial progress. Other callers require the entire batch.
int64_t runBatchedLoop(Heap &, const IndexedLoop &, double *, const IndexedCursor *, const IndexedBuffer *,
                       int64_t, const TypedStore * = nullptr, const DataViewBatch * = nullptr);
double runNumericScan(Heap &, const IndexedLoop::NumericScan &, double, const IndexedCursor *, int64_t);
bool runIndexedSum(const IndexedLoop &, double *, Value *const *, int64_t);
bool runDenseSteps(Heap &, const IndexedLoop &, double *, const IndexedCursor *, const IndexedBuffer *, int64_t);
bool runTypedSteps(Heap &, const IndexedLoop &, double *, Value *const *, int64_t);
bool runTypedScan(const IndexedLoop &, double *, Value *const *, int64_t);
void runElementMap(Heap &, const IndexedLoop::ElementMap &, const IndexedCursor *, int64_t);
bool runWordMap(const IndexedLoop &, double *, const IndexedCursor *, Value *const *, int64_t);
bool runWordReduction(const IndexedLoop &, double *, const IndexedCursor *, int64_t);
} // namespace rockjs
