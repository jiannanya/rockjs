#include "vm/indexed_bits.hpp"
#include "vm/indexed_kernels.hpp"
#include "vm/view_cursor.hpp"
#include "runtime/numeric_remainder.hpp"
#include "runtime/ordered_arithmetic.hpp"
#include <array>
#include <bit>
#include <cmath>

namespace rockjs {
namespace {
template <class Cursor>
bool runSteps(Heap &heap, const IndexedLoop &plan, double *regs, const Cursor *addresses,
              const IndexedBuffer *buffers, int64_t count) {
    using Op = IndexedLoop::Op;
    for (int64_t i = 0; i < count; ++i) {
        for (auto *ip = plan.steps.data(), *end = ip + plan.steps.size(); ip != end;) {
            const auto &s = *ip++;
            switch (s.op) {
            case Op::Unless:
                if (!regs[s.a] || std::isnan(regs[s.a]))
                    ip += s.b;
                break;
            case Op::Pick:
                regs[s.out] = (regs[s.a] && !std::isnan(regs[s.a])) ? regs[s.b] : regs[s.c];
                break;
            case Op::Lt:
                regs[s.out] = regs[s.a] < regs[s.b];
                break;
            case Op::Gt:
                regs[s.out] = regs[s.a] > regs[s.b];
                break;
            case Op::Le:
                regs[s.out] = regs[s.a] <= regs[s.b];
                break;
            case Op::Ge:
                regs[s.out] = regs[s.a] >= regs[s.b];
                break;
            case Op::Eq:
                regs[s.out] = regs[s.a] == regs[s.b];
                break;
            case Op::Ne:
                regs[s.out] = regs[s.a] != regs[s.b];
                break;
            case Op::Both:
                regs[s.out] =
                    regs[s.a] && !std::isnan(regs[s.a]) && regs[s.b] && !std::isnan(regs[s.b]);
                break;
            case Op::Either:
                regs[s.out] =
                    (regs[s.a] && !std::isnan(regs[s.a])) || (regs[s.b] && !std::isnan(regs[s.b]));
                break;
            case Op::Mod:
                regs[s.out] = numericRemainder(regs[s.a], regs[s.b]);
                break;
            case Op::BitMix: {
                uint32_t x = uint32(regs[s.a]);
                const auto &mix = plan.bitMixes[s.c];
                regs[s.out] = std::bit_cast<int32_t>(mix.left.apply(x) | mix.right.apply(x));
                break;
            }
            case Op::SplitWord: {
                const auto value = regs[s.a];
                const auto bits = uint32(value);
                const auto &split = plan.bitSplits[s.c];
                regs[s.out] = std::bit_cast<int32_t>(bits & split.mask);
                if (split.reloaded >= 0)
                    regs[split.reloaded] = value;
                regs[s.b] = split.arithmetic ? double(std::bit_cast<int32_t>(bits) >> split.shift)
                                             : double(bits >> split.shift);
                break;
            }
            case Op::Neg:
                regs[s.out] = -regs[s.a];
                break;
            case Op::Index:
                regs[s.out] = regs[s.a] + double(i) * plan.regs[s.a].stride;
                break;
            case Op::Gather:
            case Op::Scatter: {
                // Indirect accesses require the validated dense array buffers.
                assert(buffers);
                auto buf = buffers[s.op == Op::Gather ? s.a : s.out];
                double pos = regs[s.b];
                if (!(pos >= 0 && pos < double(buf.values.size()) && pos == std::trunc(pos)))
                    return false;
                if (s.op == Op::Gather)
                    regs[s.out] = buf.values[size_t(pos)].asNumber();
                else
                    buf.store(size_t(pos), Value::number(regs[s.a], heap));
                break;
            }
            case Op::Copy:
                regs[s.out] = regs[s.a];
                break;
            case Op::Add:
                regs[s.out] = orderedAdd(regs[s.a], regs[s.b]);
                break;
            case Op::Sub:
                regs[s.out] = regs[s.a] - regs[s.b];
                break;
            case Op::Mul:
                regs[s.out] = orderedMultiply(regs[s.a], regs[s.b]);
                break;
            case Op::Div:
                regs[s.out] = regs[s.a] / regs[s.b];
                break;
            case Op::AndImm:
                regs[s.out] = indexedBitOperation<Op::And>(uint32(regs[s.a]), uint32_t(s.c));
                break;
            case Op::OrImm:
                regs[s.out] = indexedBitOperation<Op::Or>(uint32(regs[s.a]), uint32_t(s.c));
                break;
            case Op::XorImm:
                regs[s.out] = indexedBitOperation<Op::Xor>(uint32(regs[s.a]), uint32_t(s.c));
                break;
            case Op::ShlImm:
                regs[s.out] = indexedBitOperation<Op::Shl>(uint32(regs[s.a]), uint32_t(s.c));
                break;
            case Op::ShrImm:
                regs[s.out] = indexedBitOperation<Op::Shr>(uint32(regs[s.a]), uint32_t(s.c));
                break;
            case Op::UshrImm:
                regs[s.out] = indexedBitOperation<Op::Ushr>(uint32(regs[s.a]), uint32_t(s.c));
                break;
            case Op::And:
                regs[s.out] = indexedBitOperation<Op::And>(uint32(regs[s.a]), uint32(regs[s.b]));
                break;
            case Op::Or:
                regs[s.out] = indexedBitOperation<Op::Or>(uint32(regs[s.a]), uint32(regs[s.b]));
                break;
            case Op::Xor:
                regs[s.out] = indexedBitOperation<Op::Xor>(uint32(regs[s.a]), uint32(regs[s.b]));
                break;
            case Op::Shl:
                regs[s.out] = indexedBitOperation<Op::Shl>(uint32(regs[s.a]), uint32(regs[s.b]));
                break;
            case Op::Shr:
                regs[s.out] = indexedBitOperation<Op::Shr>(uint32(regs[s.a]), uint32(regs[s.b]));
                break;
            case Op::Ushr:
                regs[s.out] = indexedBitOperation<Op::Ushr>(uint32(regs[s.a]), uint32(regs[s.b]));
                break;
            case Op::AddElement:
            case Op::SubElement:
            case Op::MulElement: {
                auto &a = addresses[s.b];
                double right = a.load(i);
                regs[s.out] = s.op == Op::AddElement   ? orderedAdd(regs[s.a], right)
                              : s.op == Op::SubElement ? regs[s.a] - right
                                                       : orderedMultiply(regs[s.a], right);
                break;
            }
            case Op::PlusProduct:
                regs[s.out] = orderedAdd(regs[s.c], orderedMultiply(regs[s.a], regs[s.b]));
                break;
            case Op::ProductPlus:
                regs[s.out] = orderedAdd(orderedMultiply(regs[s.a], regs[s.b]), regs[s.c]);
                break;
            case Op::TimesSum:
                regs[s.out] = orderedMultiply(regs[s.c], orderedAdd(regs[s.a], regs[s.b]));
                break;
            case Op::SumTimes:
                regs[s.out] = orderedMultiply(orderedAdd(regs[s.a], regs[s.b]), regs[s.c]);
                break;
            case Op::Load: {
                auto &a = addresses[s.a];
                regs[s.out] = a.load(i);
                break;
            }
            case Op::Store: {
                auto &a = addresses[s.out];
                a.storeNumber(heap, i, regs[s.a]);
                break;
            }
            }
        }
    }
    return true;
}
} // namespace

bool runDenseSteps(Heap &heap, const IndexedLoop &plan, double *regs, const IndexedCursor *addresses,
                   const IndexedBuffer *buffers, int64_t count) {
    return runSteps(heap, plan, regs, addresses, buffers, count);
}

bool runTypedSteps(Heap &heap, const IndexedLoop &plan, double *regs, Value *const *bindings, int64_t count) {
    // No computed address can fail after a write. Execute in source order,
    // even when two views overlap or a store narrows a later load. Keep the
    // views instead of raw byte pointers across copy-on-write detachment.
    if (plan.indirect)
        return false;
    std::array<ViewCursor, IndexedLoop::capacity> addresses;
    for (size_t i = 0; i < plan.addresses.size(); ++i)
        if (!addresses[i].prepare(plan, regs, bindings, int(i), count))
            return false;
    return runSteps(heap, plan, regs, addresses.data(), nullptr, count);
}
} // namespace rockjs
