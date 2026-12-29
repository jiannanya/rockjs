#include "runtime/value.hpp"
#include "runtime/numeric_remainder.hpp"
#include "runtime/ordered_arithmetic.hpp"
#include "vm/indexed_bits.hpp"
#include "vm/indexed_kernels.hpp"
#include "vm/typed_store.hpp"
#include "vm/data_view_batch.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>

namespace rockjs {
using Op = IndexedLoop::Op;
void runConditionalScan(const IndexedLoop::ConditionalScan &scan, double *regs,
                        const IndexedCursor *addresses, int64_t count) {
    auto input = addresses[scan.source];
    double acc = regs[scan.accumulator], extreme = scan.extreme >= 0 ? regs[scan.extreme] : 0;
    const double bound = regs[scan.threshold], step = regs[scan.increment], reset = regs[scan.reset];
    auto run = [&](auto test) {
        for (int64_t i = 0; i < count; ++i) {
            acc = test(input.first[i * input.stride].asNumber(), bound) ? acc + step : reset;
            if (scan.maximum ? acc > extreme : acc < extreme)
                extreme = acc;
        }
    };
    switch (scan.predicate) {
    case Op::Lt:
        run(std::less<>{});
        break;
    case Op::Le:
        run(std::less_equal<>{});
        break;
    case Op::Gt:
        run(std::greater<>{});
        break;
    default:
        run(std::greater_equal<>{});
        break;
    }
    regs[scan.accumulator] = acc;
    if (scan.extreme >= 0)
        regs[scan.extreme] = extreme;
}

int64_t runBatchedLoop(Heap &heap, const IndexedLoop &plan, double *regs, const IndexedCursor *addresses,
                       const IndexedBuffer *buffers, int64_t count, const TypedStore *typed,
                       const DataViewBatch *view) {
    constexpr int lanes = 32;
    std::array<std::array<double, lanes>, IndexedLoop::capacity> values;
    using Role = IndexedLoop::Role;
    using Batch = IndexedLoop::Batch;
    const auto &batch = *plan.batch;
    const bool reduction = batch.kind == Batch::Sum || batch.kind == Batch::Product;
    const bool partial = plan.indirect && !reduction && !typed && !view;
    const auto &finish = plan.steps.back();
    static_assert(IndexedLoop::capacity <= 64);
    uint64_t outputs = 0;
    for (size_t r = 0; r < plan.regs.size(); ++r) {
        const auto &binding = plan.regs[r];
        if (binding.role == Role::Literal || (binding.role == Role::Array && binding.needsInput) ||
            (binding.role == Role::Scalar && !binding.written))
            values[r].fill(regs[r]);
        else if (binding.role == Role::Scalar && binding.written && !(reduction && int(r) == finish.out))
            outputs |= uint64_t(1) << r;
    }
    auto saveScalars = [&](int lane) {
        for (auto mask = outputs; mask; mask &= mask - 1) {
            const auto r = std::countr_zero(mask);
            regs[r] = values[r][lane];
        }
    };
    auto body = std::span(plan.steps).subspan(batch.first, batch.end - batch.first);
    auto truth = [](double v) { return v != 0 && !std::isnan(v); };
    for (int64_t offset = 0; offset < count; offset += lanes) {
        int n = int(std::min<int64_t>(lanes, count - offset));
        for (const auto &s : body) {
            auto &out = values[s.out];
            auto apply = [&](auto operation) {
                for (int j = 0; j < n; ++j)
                    out[j] = operation(values[s.a][j], values[s.b][j]);
            };
            auto applyWord = [&]<Op operation>() {
                apply([](double left, double right) {
                    return indexedBitOperation<operation>(uint32(left), uint32(right));
                });
            };
            auto applyImmediateWord = [&]<Op operation>() {
                for (int j = 0; j < n; ++j)
                    out[j] = indexedBitOperation<operation>(uint32(values[s.a][j]), uint32_t(s.c));
            };
            switch (s.op) {
            case Op::Load: {
                auto input = addresses[s.a];
                for (int j = 0; j < n; ++j)
                    out[j] = input.first[(offset + j) * input.stride].asNumber();
                break;
            }
            case Op::AddElement:
            case Op::SubElement:
            case Op::MulElement: {
                auto input = addresses[s.b];
                auto apply = [&](auto op) {
                    for (int j = 0; j < n; ++j)
                        out[j] = op(values[s.a][j], input.first[(offset + j) * input.stride].asNumber());
                };
                if (s.op == Op::AddElement)
                    apply(std::plus<>{});
                else if (s.op == Op::SubElement)
                    apply(std::minus<>{});
                else
                    apply(std::multiplies<>{});
                break;
            }
            case Op::PlusProduct:
                for (int j = 0; j < n; ++j)
                    out[j] = orderedAdd(values[s.c][j], orderedMultiply(values[s.a][j], values[s.b][j]));
                break;
            case Op::ProductPlus:
                for (int j = 0; j < n; ++j)
                    out[j] = orderedAdd(orderedMultiply(values[s.a][j], values[s.b][j]), values[s.c][j]);
                break;
            case Op::TimesSum:
                for (int j = 0; j < n; ++j)
                    out[j] = orderedMultiply(values[s.c][j], orderedAdd(values[s.a][j], values[s.b][j]));
                break;
            case Op::SumTimes:
                for (int j = 0; j < n; ++j)
                    out[j] = orderedMultiply(orderedAdd(values[s.a][j], values[s.b][j]), values[s.c][j]);
                break;
            case Op::Gather: {
                auto table = buffers[s.a].values;
                auto &indices = values[s.b];
                for (int j = 0; j < n; ++j) {
                    double k = indices[j];
                    if (!(k >= 0 && k < double(table.size()) && k == std::trunc(k)))
                        return offset;
                    out[j] = table[size_t(k)].asNumber();
                }
                break;
            }
            case Op::Index:
                for (int j = 0; j < n; ++j)
                    out[j] = regs[s.a] + double(offset + j) * plan.regs[s.a].stride;
                break;
            case Op::Neg:
                for (int j = 0; j < n; ++j)
                    out[j] = -values[s.a][j];
                break;
            case Op::AndImm:
                applyImmediateWord.operator()<Op::And>();
                break;
            case Op::OrImm:
                applyImmediateWord.operator()<Op::Or>();
                break;
            case Op::XorImm:
                applyImmediateWord.operator()<Op::Xor>();
                break;
            case Op::ShlImm:
                applyImmediateWord.operator()<Op::Shl>();
                break;
            case Op::ShrImm:
                applyImmediateWord.operator()<Op::Shr>();
                break;
            case Op::UshrImm:
                applyImmediateWord.operator()<Op::Ushr>();
                break;
            case Op::And:
                applyWord.operator()<Op::And>();
                break;
            case Op::Or:
                applyWord.operator()<Op::Or>();
                break;
            case Op::Xor:
                applyWord.operator()<Op::Xor>();
                break;
            case Op::Shl:
                applyWord.operator()<Op::Shl>();
                break;
            case Op::Shr:
                applyWord.operator()<Op::Shr>();
                break;
            case Op::Ushr:
                applyWord.operator()<Op::Ushr>();
                break;
            case Op::Pick:
                for (int j = 0; j < n; ++j)
                    out[j] = truth(values[s.a][j]) ? values[s.b][j] : values[s.c][j];
                break;
            case Op::Copy:
                if (s.out != s.a)
                    std::copy_n(values[s.a].begin(), n, out.begin());
                break;
            case Op::Add:
                apply(std::plus<>{});
                break;
            case Op::Sub:
                apply(std::minus<>{});
                break;
            case Op::Mul:
                apply(std::multiplies<>{});
                break;
            case Op::Div:
                apply(std::divides<>{});
                break;
            case Op::Mod:
                apply(numericRemainder);
                break;
            case Op::Lt:
                apply(std::less<>{});
                break;
            case Op::Le:
                apply(std::less_equal<>{});
                break;
            case Op::Gt:
                apply(std::greater<>{});
                break;
            case Op::Ge:
                apply(std::greater_equal<>{});
                break;
            case Op::Eq:
                apply(std::equal_to<>{});
                break;
            case Op::Ne:
                apply(std::not_equal_to<>{});
                break;
            case Op::Both:
                apply([&](double a, double b) { return truth(a) && truth(b); });
                break;
            case Op::Either:
                apply([&](double a, double b) { return truth(a) || truth(b); });
                break;
            default:
                return offset;
            }
        }
        if (view) {
            const auto &first = plan.steps[batch.end];
            auto lane = [&](int reg) { return std::span<const double>(values[reg].data(), n); };
            std::span<const double> writes, data, reads;
            if (batch.writesView()) {
                writes = lane(first.b);
                data = lane(first.a);
            }
            if (batch.readsView())
                reads = lane(finish.b);
            if (!view->apply(writes, data, reads, regs[finish.out]))
                return offset;
            continue;
        }
        if (reduction) {
            double sum = regs[finish.out];
            for (int j = 0; j < n; ++j) {
                if (batch.condition >= 0 && !truth(values[batch.condition][j]))
                    continue;
                if (batch.kind == Batch::Product) {
                    const double product = orderedMultiply(values[finish.a][j], values[finish.b][j]);
                    sum = finish.op == Op::PlusProduct ? orderedAdd(sum, product) : orderedAdd(product, sum);
                } else
                    sum = orderedAdd(sum, values[finish.b][j]);
            }
            regs[finish.out] = sum;
        } else if (typed) {
            const auto indices = batch.kind == Batch::Scatter
                                     ? std::span<const double>(values[finish.b].data(), n)
                                     : std::span<const double>{};
            typed->write(offset, {values[finish.a].data(), size_t(n)}, indices);
        } else if (batch.kind == Batch::Store) {
            auto dest = addresses[finish.out];
            for (int j = 0; j < n; ++j)
                dest.store(offset + j, Value::number(values[finish.a][j], heap));
        } else {
            auto dest = buffers[finish.out];
            for (int j = 0; j < n; ++j) {
                double k = values[finish.b][j];
                if (!(k >= 0 && k < double(dest.values.size()) && k == std::trunc(k))) {
                    // A scatter can fail in the middle of writing a group.
                    // A failed gather above has not written any of this group.
                    if (j)
                        saveScalars(j - 1);
                    return offset + j;
                }
                dest.store(size_t(k), Value::number(values[finish.a][j], heap));
            }
        }
        if (partial || offset + n == count)
            saveScalars(n - 1);
    }
    return count;
}
} // namespace rockjs
