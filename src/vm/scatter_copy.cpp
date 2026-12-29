#include "vm/indexed_kernels.hpp"
#include "runtime/value.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <optional>

namespace rockjs {
namespace {
using Role = IndexedLoop::Role;
using Op = IndexedLoop::Op;

struct Endpoints {
    double first, last;
    bool exact() const {
        auto integer = [](double x) { return std::abs(x) <= 0x1p52 && x == std::trunc(x); };
        return integer(first) && integer(last);
    }
};

// A linear index is bounded by its endpoints. Restrict each intermediate
// to exactly representable integers so reassociation cannot change a key.
std::optional<Endpoints> linearKey(const IndexedLoop &plan, std::span<const IndexedLoop::Step> steps,
                                   const double *regs, int key, int64_t count) {
    std::array<Endpoints, IndexedLoop::capacity> ranges;
    std::array<bool, IndexedLoop::capacity> valid{};
    for (size_t i = 0; i < plan.regs.size(); ++i) {
        const auto &r = plan.regs[i];
        if (r.role == Role::Literal || (r.role == Role::Scalar && !r.written)) {
            ranges[i] = {regs[i], regs[i]};
            valid[i] = ranges[i].exact();
        }
    }
    for (auto &s : steps) {
        if (s.op != Op::Index && s.op != Op::Add && s.op != Op::Sub && s.op != Op::Mul)
            return {};
        if (plan.regs[s.out].role != Role::Temporary)
            return {};
        auto &result = ranges[s.out];
        if (s.op == Op::Index) {
            result = {regs[s.a], regs[s.a] + double(count - 1) * plan.regs[s.a].stride};
        } else {
            if (!valid[s.a] || !valid[s.b])
                return {};
            auto a = ranges[s.a], b = ranges[s.b];
            if (s.op == Op::Add)
                result = {a.first + b.first, a.last + b.last};
            else if (s.op == Op::Sub)
                result = {a.first - b.first, a.last - b.last};
            else {
                if (a.first != a.last && b.first != b.last)
                    return {};
                result = {a.first * b.first, a.last * b.last};
            }
        }
        if (!result.exact())
            return {};
        valid[s.out] = true;
    }
    if (!valid[key])
        return {};
    return ranges[key];
}

std::optional<IndexedCursor> readCursor(const IndexedLoop &plan, int address, Value *const *bindings,
                                        const double *regs, int64_t count, Object *output) {
    const auto &a = plan.addresses[address];
    const auto *object = bindings[a.array]->object();
    const auto first = int64_t(regs[a.cursor]) + a.offset;
    const auto stride = plan.regs[a.cursor].stride;
    const auto last = first + (count - 1) * stride;
    if (object == output || std::min(first, last) < 0 ||
        uint64_t(std::max(first, last)) >= object->elements.size())
        return {};
    return IndexedCursor{object->elements.begin() + first, nullptr, stride};
}
} // namespace

// Copy into existing dense data slots without staging a second array.
// Unsupported expressions, holes, aliases and uncertain bounds retain
// the normal staged loop and its ability to retry with JS property access.
bool copyScatteredValues(Heap &heap, const IndexedLoop &plan, const double *regs,
                         Value *const *bindings, int64_t count) {
    if (plan.conditional || plan.steps.size() < 3 || count < 2)
        return false;
    auto prefix = std::span(plan.steps);
    const auto &save = prefix[prefix.size() - 3], &load = prefix[prefix.size() - 2], &store = prefix.back();
    if (store.op != Op::Scatter || load.op != Op::Load || save.op != Op::Copy ||
        store.a != load.out || store.b != save.out || plan.regs[load.out].role != Role::Temporary ||
        plan.regs[save.out].role != Role::Temporary)
        return false;
    auto *output = bindings[store.out]->object();
    const auto dest = output->elements.view();
    if (!output->extensible || output->indexedFields || dest.empty() || dest.size() > size_t(count) * 8 + 64 ||
        (output->dictionary() && !output->dictionary()->sparseElements().empty()))
        return false;
    auto input = readCursor(plan, load.a, bindings, regs, count, output);
    if (!input)
        return false;
    for (int64_t i = 0; i < count; ++i)
        if (input->first[i * input->stride].is(Tag::Empty))
            return false;
    if (std::ranges::any_of(dest, [](Value v) { return v.is(Tag::Empty); }))
        return false;

    auto copy = [&](auto index) {
        auto target = output->elements.edit(heap.allocationBudget());
        for (int64_t i = 0; i < count; ++i)
            target[index(i)] = input->first[i * input->stride];
        return true;
    };
    prefix = prefix.first(prefix.size() - 3);
    int key = save.a;
    if (prefix.size() == 1 && prefix[0].op == Op::Load && prefix[0].out == key &&
        plan.regs[key].role == Role::Temporary) {
        auto keys = readCursor(plan, prefix[0].a, bindings, regs, count, output);
        if (!keys)
            return false;
        for (int64_t i = 0; i < count; ++i) {
            auto value = keys->first[i * keys->stride];
            if (!value.is(Tag::Number))
                return false;
            double n = value.asNumber();
            if (!(n >= 0 && n < double(dest.size()) && n == std::trunc(n)))
                return false;
        }
        return copy([&](int64_t i) { return size_t(keys->first[i * keys->stride].asNumber()); });
    }

    const IndexedLoop::Step *bits = nullptr;
    if (!prefix.empty() && (prefix.back().op == Op::AndImm || prefix.back().op == Op::BitMix)) {
        bits = &prefix.back();
        if (bits->out != key || plan.regs[key].role != Role::Temporary)
            return false;
        key = bits->a;
        prefix = prefix.first(prefix.size() - 1);
    }
    auto bounds = linearKey(plan, prefix, regs, key, count);
    if (!bounds)
        return false;
    const auto first = int64_t(bounds->first), last = int64_t(bounds->last);
    const auto stride = (last - first) / (count - 1);
    const auto [lo, hi] = std::minmax(first, last);
    auto at = [=](int64_t i) { return first + stride * i; };
    if (!bits) {
        if (lo < 0 || uint64_t(hi) >= dest.size())
            return false;
        return copy(at);
    }
    // Every possible input bit is contained in this mask. Shifts, AND
    // and OR preserve the subset relation, even for overlapping fields.
    const auto mask = lo >= 0 && hi <= UINT32_MAX ? uint32_t(std::bit_ceil(uint64_t(hi) + 1) - 1) : UINT32_MAX;
    auto packed = [&](auto transform) {
        const auto limit = transform(mask);
        if (limit > INT32_MAX || limit >= dest.size())
            return false;
        return copy([&](int64_t i) { return transform(uint32_t(at(i))); });
    };
    if (bits->op == Op::AndImm)
        return packed([&](uint32_t x) { return x & uint32_t(bits->c); });
    const auto &mix = plan.bitMixes[bits->c];
    return packed([&](uint32_t x) { return mix.left.apply(x) | mix.right.apply(x); });
}
} // namespace rockjs
