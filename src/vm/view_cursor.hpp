#pragma once
#include "compiler/indexed_loop.hpp"
#include "runtime/object_payload.hpp"
#include <algorithm>

namespace rockjs {
// Views have already been checked for shared storage, detachment, writability
// and observable length getters. Prove the full affine range before use.
struct ViewCursor {
    const TypedView *view = nullptr;
    int64_t first = 0, stride = 0;
    explicit operator bool() const { return view != nullptr; }
    double load(int64_t i) const { return readElement(*view, uint32_t(first + i * stride)); }
    void store(int64_t i, double value) const { writeElement(*view, uint32_t(first + i * stride), value); }
    void storeNumber(Heap &, int64_t i, double value) const { store(i, value); }

    bool prepare(const IndexedLoop &loop, const double *regs, Value *const *bindings, int id, int64_t count) {
        if (id < 0)
            return true;
        const auto &address = loop.addresses[id];
        auto *candidate = payloadIf<ViewObject>(bindings[address.array]->object());
        if (!candidate || candidate->bigElements())
            return false;
        const auto start = int64_t(regs[address.cursor]) + address.offset;
        const auto step = loop.regs[address.cursor].stride;
        const auto last = start + (count - 1) * step;
        if (std::min(start, last) < 0 || std::max(start, last) >= candidate->length())
            return false;
        *this = {candidate, start, step};
        return true;
    }
};
} // namespace rockjs
