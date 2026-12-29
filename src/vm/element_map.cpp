#include "runtime/object_payload.hpp"
#include "runtime/ordered_arithmetic.hpp"
#include "vm/indexed_kernels.hpp"
#include "vm/view_cursor.hpp"
#include "vm/indexed_sum.hpp"
#include <bit>
#include <cmath>
#include <exception>
#include <functional>

namespace rockjs {
namespace {
using Op = IndexedLoop::Op;

struct MapRange {
    Heap &heap;
    IndexedCursor left, right, destination;
    int64_t count;

    template <class Transform> void apply(Transform transform) const {
        for (int64_t i = 0; i < count; ++i) {
            double a = left.first[i * left.stride].asNumber();
            double b = right.first[i * right.stride].asNumber();
            destination.store(i, Value::number(transform(a, b), heap));
        }
    }
};
struct DenseScanCursor {
    Heap &heap;
    IndexedCursor cells;
    explicit operator bool() const { return cells.first != nullptr; }
    double load(int64_t i) const { return cells.first[i * cells.stride].asNumber(); }
    void store(int64_t i, double value) const { cells.store(i, Value::number(value, heap)); }
};

template <class Cursor>
double scanValues(const IndexedLoop::NumericScan &plan, double acc, Cursor first, Cursor second, Cursor output,
                  int64_t count) {
    for (int64_t i = 0; i < count; ++i) {
        double x = first.load(i);
        acc = plan.first == Op::AddElement ? orderedAdd(acc, x) : acc - x;
        if (second) {
            double y = second.load(i);
            acc = plan.second == Op::AddElement ? orderedAdd(acc, y) : acc - y;
        }
        switch (plan.finish) {
        case Op::Mul:
            acc *= plan.scale;
            break;
        case Op::AndImm:
            acc = std::bit_cast<int32_t>(uint32(acc) & uint32_t(plan.immediate));
            break;
        case Op::OrImm:
            acc = std::bit_cast<int32_t>(uint32(acc) | uint32_t(plan.immediate));
            break;
        case Op::XorImm:
            acc = std::bit_cast<int32_t>(uint32(acc) ^ uint32_t(plan.immediate));
            break;
        default:
            break;
        }
        if (output)
            output.store(i, acc);
    }
    return acc;
}

} // namespace

double runNumericScan(Heap &heap, const IndexedLoop::NumericScan &plan, double acc, const IndexedCursor *addresses,
                      int64_t count) {
    auto cursor = [&](int id) { return DenseScanCursor{heap, id < 0 ? IndexedCursor{} : addresses[id]}; };
    return scanValues(plan, acc, cursor(plan.firstAddress), cursor(plan.secondAddress), cursor(plan.destination), count);
}

bool runIndexedSum(const IndexedLoop &plan, double *regs, Value *const *bindings, int64_t count) {
    const auto &batch = *plan.batch;
    const bool converts = batch.kind == IndexedLoop::Batch::NumberSum;
    const auto &load = plan.steps[batch.end - 1];
    const auto *address = load.op == Op::Load ? &plan.addresses[load.a] : nullptr;
    auto *array = bindings[address ? address->array : load.a]->object();
    const auto index = address ? address->cursor : plan.steps[batch.first].a;
    const int stride = plan.regs[index].stride;
    const double start = regs[index];
    double multiplier = 1, offset = address ? address->offset : 0;
    if (batch.end - batch.first == 4) {
        const auto &math = plan.steps[batch.first + 1];
        const auto value = regs[math.b];
        if (!(value >= INT32_MIN && value <= INT32_MAX && value == std::trunc(value)))
            return false;
        if (math.op == Op::Mul)
            multiplier = value;
        else
            offset = math.op == Op::Sub ? -value : value;
    }
    // The extrema of a linear sequence are at its endpoints. Keep the
    // complete sequence exact before applying a mask or signed remainder.
    const double last = start + double(count - 1) * stride;
    if (std::max(std::abs(start), std::abs(last)) * std::abs(multiplier) + std::abs(offset) > 0x1p52)
        return false;
    auto position = int64_t(start * multiplier + offset);
    const auto step = int64_t(stride) * int64_t(multiplier);
    uint64_t mask = UINT64_MAX;
    int64_t divisor = 0;
    if (!address) {
        const auto &reduce = plan.steps[batch.end - 2];
        if (reduce.op == Op::Mod) {
            const double n = std::abs(regs[reduce.b]);
            if (!(n >= 1 && n <= UINT32_MAX && n == std::trunc(n)))
                return false;
            divisor = int64_t(n);
        } else
            mask = uint32_t(reduce.c);
    }
    const auto output = plan.steps.back().out;
    const auto key = [&]() -> uint64_t {
        const auto current = position;
        position += step;
        return divisor ? uint64_t(current % divisor) : uint64_t(current) & mask;
    };
    // A projection follows the validated load, before the accumulation.
    // Keep both roundings and the original order of noncommutative operands.
    const auto run = [&](auto project) {
        return sumIndexedElements(array, converts, regs[output], count, key, project);
    };
    std::optional<double> total;
    if (batch.end + 1 == plan.steps.size()) {
        total = run([](double value) { return value; });
    } else {
        const auto &op = plan.steps[batch.end];
        const bool left = op.a == load.out;
        const auto operand = regs[left ? op.b : op.a];
        total = run([=](double x) {
            const double a = left ? x : operand, b = left ? operand : x;
            switch (op.op) {
            case Op::Add: return a + b;
            case Op::Sub: return a - b;
            case Op::Mul: return a * b;
            case Op::Div: return a / b;
            default: std::terminate();
            }
        });
    }
    if (!total)
        return false;
    regs[output] = *total;
    return true;
}

bool runTypedScan(const IndexedLoop &loop, double *regs, Value *const *bindings, int64_t count) {
    const auto &scan = *loop.scan;
    ViewCursor first, second, output;
    if (!first.prepare(loop, regs, bindings, scan.firstAddress, count) ||
        !second.prepare(loop, regs, bindings, scan.secondAddress, count) ||
        !output.prepare(loop, regs, bindings, scan.destination, count))
        return false;
    // Preserve JS evaluation order for overlapping views and round stores
    // separately from the double-precision accumulator.
    regs[scan.accumulator] = scanValues(scan, regs[scan.accumulator], first, second, output, count);
    return true;
}

void runElementMap(Heap &heap, const IndexedLoop::ElementMap &plan, const IndexedCursor *addresses, int64_t count) {
    MapRange range{heap, addresses[plan.left], addresses[plan.right], addresses[plan.destination], count};
    auto arithmetic = [&](auto combine) {
        if (plan.transform == Op::Div)
            range.apply([&](double a, double b) { return combine(a, b) / plan.scale; });
        else if (plan.transform == Op::Mul)
            range.apply([&](double a, double b) { return combine(a, b) * plan.scale; });
        else
            range.apply(combine);
    };
    auto bitwise = [&](auto combine) {
        unsigned shift = unsigned(plan.immediate) & 31;
        auto apply = [&](auto shiftWord) {
            range.apply([&](double a, double b) {
                return std::bit_cast<int32_t>(combine(uint32(a), shiftWord(uint32(b))));
            });
        };
        if (plan.transform == Op::ShlImm)
            apply([&](uint32_t b) { return b << shift; });
        else if (plan.transform == Op::ShrImm)
            apply([&](uint32_t b) { return uint32_t(std::bit_cast<int32_t>(b) >> shift); });
        else
            apply([&](uint32_t b) { return b >> shift; });
    };
    switch (plan.combine) {
    case Op::AddElement:
        arithmetic(std::plus<>{});
        break;
    case Op::SubElement:
        arithmetic(std::minus<>{});
        break;
    case Op::MulElement:
        arithmetic(std::multiplies<>{});
        break;
    case Op::And:
        bitwise(std::bit_and<>{});
        break;
    case Op::Or:
        bitwise(std::bit_or<>{});
        break;
    case Op::Xor:
        bitwise(std::bit_xor<>{});
        break;
    default:
        std::terminate();
    }
}
} // namespace rockjs
