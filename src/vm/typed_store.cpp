#include "vm/typed_store.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_encoding.hpp"
#include "vm/indexed_kernels.hpp"
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace rockjs {
using Op = IndexedLoop::Op;
using Role = IndexedLoop::Role;

// A typed output is written in place. Exclude loads (including aliases),
// conditional effects and non-numeric operations before committing a byte.
// For BigInt additionally prove that every conversion will succeed and fit
// a signed word. An unknown bound never suffices for a BigInt conversion.
bool validStoreInputs(const IndexedLoop &plan, const double *regs, int64_t count, bool big) {
    constexpr double unknown = std::numeric_limits<double>::infinity();
    std::array<double, IndexedLoop::capacity> magnitude;
    if (big) {
        for (size_t i = 0; i < plan.regs.size(); ++i) {
            const auto &reg = plan.regs[i];
            if (reg.role == Role::Cursor)
                magnitude[i] = std::abs(regs[i]) + double(count) * std::abs(double(reg.stride));
            else
                magnitude[i] = std::trunc(regs[i]) == regs[i] ? std::abs(regs[i]) : unknown;
        }
    }
    for (const auto &s : std::span(plan.steps).first(plan.batch->end)) {
        if (plan.regs[s.out].role != Role::Temporary)
            return false;
        auto limit = [&](int operand) { return big ? magnitude[operand] : 0.; };
        double bound;
        switch (s.op) {
        case Op::Index:
        case Op::Copy:
        case Op::Neg:
            bound = limit(s.a);
            break;
        case Op::Add:
        case Op::Sub:
            bound = limit(s.a) + limit(s.b);
            break;
        case Op::Mul:
            bound = limit(s.a) * limit(s.b);
            break;
        case Op::Mod: {
            const auto divisor = plan.regs[s.b].role;
            const bool invariant = divisor == Role::Literal || divisor == Role::Scalar;
            bound = invariant && std::isfinite(limit(s.a)) && limit(s.b) > 0 ? limit(s.b) : unknown;
            break;
        }
        case Op::Div:
            bound = unknown;
            break;
        case Op::And:
        case Op::Or:
        case Op::Xor:
        case Op::Shl:
        case Op::Shr:
        case Op::Ushr:
        case Op::AndImm:
        case Op::OrImm:
        case Op::XorImm:
        case Op::ShlImm:
        case Op::ShrImm:
        case Op::UshrImm:
            bound = UINT32_MAX;
            break;
        default:
            return false;
        }
        if (big)
            magnitude[s.out] = bound;
    }
    return !big || magnitude[plan.steps[plan.batch->end].a] < 0x1p63;
}

void TypedStore::write(int64_t offset, std::span<const double> values, std::span<const double> indices) const {
    auto store = [&](auto encode) {
        for (size_t j = 0; j < values.size(); ++j) {
            // Non-integral and out-of-bounds numeric keys on a real typed
            // array ignore stores. They never create ordinary properties.
            const double key = indices.empty() ? double(first + (offset + int64_t(j)) * stride) : indices[j];
            if (!(key >= 0 && key < length && key == std::trunc(key)))
                continue;
            const auto value = encode(values[j]);
            std::memcpy(data + size_t(key) * sizeof(value), &value, sizeof(value));
        }
    };
    if (type == ElementType::BigI64 || type == ElementType::BigU64)
        store([](double value) { return uint64_t(int64_t(value)); });
    else
        withNumericEncoder(type, store);
}

bool runTypedStore(Heap &heap, const IndexedLoop &plan, double *regs, Value *const *bindings, int64_t count,
                   bool convertsToBigInt) {
    const auto &finish = plan.steps.back();
    const auto *address = finish.op == Op::Store ? &plan.addresses[finish.out] : nullptr;
    auto *object = bindings[address ? address->array : finish.out]->object();
    const auto *view = payloadIf<ViewObject>(object);
    if (!view || view->bigElements() != convertsToBigInt || !validStoreInputs(plan, regs, count, convertsToBigInt))
        return false;
    auto &buffer = payload<BufferObject>(view->buffer);
    const auto length = view->length();
    if (!length || buffer.shared() || buffer.isImmutable())
        return false;
    const auto first = address ? int64_t(regs[address->cursor]) + address->offset : 0;
    const auto stride = address ? plan.regs[address->cursor].stride : 0;
    bool ok = false;
    buffer.editRange(view->offset, size_t(length) * elementSize(view->type), [&](auto bytes) {
        const TypedStore output{view->type, bytes.data(), length, first, stride};
        ok = runBatchedLoop(heap, plan, regs, nullptr, nullptr, count, &output) == count;
    });
    return ok;
}
} // namespace rockjs
