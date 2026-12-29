#include "vm/indexed_kernels.hpp"
#include "vm/machine.hpp"
#include "vm/typed_guards.hpp"
#include "vm/typed_store.hpp"
#include "vm/data_view_batch.hpp"
#include <array>
#include <cmath>
#include <functional>

namespace rockjs {
namespace {
// Batches can read ahead only when no read can observe an earlier write.
bool independentStore(const IndexedLoop &plan, Value *const *bindings) {
    using Op = IndexedLoop::Op;
    const auto &store = plan.steps.back();
    const int target = store.op == Op::Scatter ? store.out : plan.addresses[store.out].array;
    const auto *output = bindings[target]->object();
    for (const auto &step : plan.steps) {
        int input;
        switch (step.op) {
        case Op::Gather:
            input = step.a;
            break;
        case Op::Load:
            input = plan.addresses[step.a].array;
            break;
        case Op::AddElement:
        case Op::SubElement:
        case Op::MulElement:
            input = plan.addresses[step.b].array;
            break;
        default:
            continue;
        }
        if (bindings[input]->object() == output)
            return false;
    }
    return true;
}

bool updateIndirectElements(Heap &heap, const IndexedLoop &plan, const double *regs,
                            Value *const *bindings,
                            int64_t count) {
    const auto &update = *plan.indirectUpdate;
    const auto &at = plan.addresses[update.keys];
    auto *keys = bindings[at.array]->object();
    auto *destination = bindings[update.destination]->object();
    if (keys == destination)
        return false;
    auto input = keys->elements.view();
    auto output = destination->elements.view();
    auto first = int64_t(regs[at.cursor]) + at.offset;
    auto stride = plan.regs[at.cursor].stride;
    auto last = first + (count - 1) * stride;
    if (std::min(first, last) < 0 || uint64_t(std::max(first, last)) >= input.size())
        return false;
    // No user code runs between validation and the writes. Distinct receiver
    // objects cannot change each other's indices, including shared literal storage.
    for (int64_t i = 0, pos = first; i < count; ++i, pos += stride) {
        Value key = input[pos];
        if (!key.is(Tag::Number))
            return false;
        double index = key.asNumber();
        if (!(index >= 0 && index < double(output.size()) && index == std::trunc(index)) ||
            !output[size_t(index)].is(Tag::Number))
            return false;
    }
    auto writable = destination->elements.edit(heap.allocationBudget());
    auto apply = [&](auto operation) {
        for (int64_t i = 0, pos = first; i < count; ++i, pos += stride) {
            auto &cell = writable[size_t(input[pos].asNumber())];
            cell = Value::number(operation(cell.asNumber(), regs[update.operand]), heap);
        }
    };
    if (update.operation == IndexedLoop::Op::Add)
        apply(std::plus<double>{});
    else if (update.operation == IndexedLoop::Op::Sub)
        apply(std::minus<double>{});
    else
        apply(std::multiplies<double>{});
    return true;
}
} // namespace

bool Machine::copyIndexedValues(const IndexedLoop &plan, const double *regs, Value *const *bindings, int64_t count) {
    using Op = IndexedLoop::Op;
    if (plan.steps[0].op != Op::Load || plan.steps[1].op != Op::Store ||
        plan.steps[1].a != plan.steps[0].out || plan.regs[plan.steps[0].out].role != IndexedLoop::Role::Temporary)
        return false;
    const auto &from = plan.addresses[plan.steps[0].a], &to = plan.addresses[plan.steps[1].out];
    const auto inputStride = plan.regs[from.cursor].stride;
    if (plan.regs[to.cursor].stride != 1 || inputStride < -1 || inputStride > 1)
        return false;

    auto *input = bindings[from.array]->object(), *output = bindings[to.array]->object();
    const int64_t first = int64_t(regs[from.cursor]) + from.offset, last = first + (count - 1) * inputStride;
    const int64_t target = int64_t(regs[to.cursor]) + to.offset, end = target + count;
    if (input == output || std::min(first, last) < 0 || uint64_t(std::max(first, last)) >= input->elements.size() ||
        target < 0 || uint64_t(target) > output->elements.size() || end > UINT32_MAX ||
        !canCreateDenseIndex(output, uint32_t(end - 1)))
        return false;

    // This is the only indexed fast path that may grow the destination.
    // If it also supplies the loop bound, a later test must observe its new
    // length, including when two distinct parameters refer to the same array.
    if (end > output->length && plan.regs[plan.bound].role == IndexedLoop::Role::Array &&
        bindings[plan.bound]->object() == output)
        return false;

    const auto source = input->elements.view().subspan(size_t(std::min(first, last)), inputStride ? size_t(count) : 1);
    if (std::any_of(source.begin(), source.end(), [](Value value) { return value.is(Tag::Empty); }))
        return false;
    // A contiguous write extends only the dense prefix and never introduces a gap.
    const auto size = std::max(output->elements.size(), size_t(end));
    auto into = output->elements.overwrite(heap.allocationBudget(), size).begin() + target;
    if (inputStride == 1)
        std::copy(source.begin(), source.end(), into);
    else if (inputStride == -1)
        std::reverse_copy(source.begin(), source.end(), into);
    else
        std::fill_n(into, count, source.front());
    output->length = std::max(output->length, uint32_t(end));
    return true;
}

bool Machine::runIndexedLoop(const IndexedLoop &plan, Env *env) {
    using Role = IndexedLoop::Role;
    constexpr auto capacity = IndexedLoop::capacity;
    std::array<double, capacity> regs{};
    std::array<Value *, capacity> bindings{};
    std::array<IndexedCursor, capacity> addresses;
    const bool masked = plan.batch && plan.batch->kind == IndexedLoop::Batch::MaskedSum;
    const bool numberSum = plan.batch && plan.batch->kind == IndexedLoop::Batch::NumberSum;
    const bool viewStore = plan.batch && plan.batch->writesView();
    const bool viewRead = plan.batch && plan.batch->readsView();
    const bool store = plan.batch && (plan.batch->kind == IndexedLoop::Batch::Store ||
                                      plan.batch->kind == IndexedLoop::Batch::Scatter);
    bool converts = false, convertsToBigInt = false;
    bool typed = false;
    const auto canInlineNative = [&] {
        return !hasNativeStackLimit() && !heap.due() && frames.size() < stackProbeDepth &&
               protectedDepth < int(stackProbeDepth);
    };

    for (size_t i = 0; i < plan.regs.size(); ++i) {
        const auto &r = plan.regs[i];
        if (r.role == Role::Temporary)
            continue;
        if (r.role == Role::Literal) {
            regs[i] = r.literal;
            continue;
        }
        auto *slot = loopBinding(env, r.location, r.written);
        if (!slot || slot->is(Tag::Empty))
            return false;
        bindings[i] = slot;
        if (r.role == Role::DataView) {
            if ((!viewRead && !viewStore) || hasMultipleRealms || !canInlineNative() || !slot->is(Tag::Object))
                return false;
            const auto format = plan.steps.back().c;
            if ((viewStore && !hasViewMethod(slot->object(), dataViewProto, format, true)) ||
                (viewRead && !hasViewMethod(slot->object(), dataViewProto, format, false)))
                return false;
        } else if (r.role == Role::Number) {
            if (!viewRead || !slot->is(Tag::Object) || slot->object()->flavor != Flavor::Native ||
                slot->object()->functionIndex() != int(Native::Number) || !usesCurrentRealm(slot->object()))
                return false;
        } else if (r.role == Role::Converter) {
            if ((!store && !numberSum && !viewStore) || !slot->is(Tag::Object) ||
                slot->object()->flavor != Flavor::Native || !usesCurrentRealm(slot->object()) ||
                !canInlineNative())
                return false;
            const auto callee = Native(slot->object()->functionIndex());
            if (callee != Native::Number && (numberSum || callee != Native::BigIntFn))
                return false;
            converts = true;
            convertsToBigInt = callee == Native::BigIntFn;
        } else if (r.role == Role::Array) {
            if (!slot->is(Tag::Object))
                return false;
            auto *object = slot->object();
            if (object->flavor != Flavor::Array) {
                auto *view = payloadIf<ViewObject>(object);
                if ((plan.indirect && !masked && !store && !numberSum) || !view ||
                    (view->bigElements() && !store && !numberSum) ||
                    payload<BufferObject>(view->buffer).shared() ||
                    view->outOfBounds() || (r.storesElements && view->immutable()))
                    return false;
                if (r.needsInput) {
                    if (!hasViewLength(object, typedProtos[size_t(view->type)]))
                        return false;
                    regs[i] = view->length();
                }
                typed = true;
                continue;
            }
            // Array length is an own data property. The extending copy plan
            // checks the bound receiver separately before it grows any array.
            if (r.needsInput)
                regs[i] = slot->object()->length;
        } else if (r.role == Role::Cursor || r.needsInput) {
            if (!slot->is(Tag::Number))
                return false;
            regs[i] = slot->asNumber();
        }
    }
    double start = regs[plan.index], limit = regs[plan.bound];
    if (!(std::abs(limit) <= 0x1p51 && std::abs(start) <= 0x1p51) || std::trunc(start) != start)
        return false;
    double iterations;
    if (plan.descending) {
        // Both the first successful test and the final failed test decrement the binding.
        --regs[plan.index];
        double last = plan.inclusive ? std::ceil(limit) : std::floor(limit) + 1;
        iterations = start - last;
    } else {
        double end = plan.inclusive ? std::floor(limit) + 1 : std::ceil(limit);
        iterations = end - start;
    }
    if (iterations < 4 || iterations > 0x1p28)
        return false;
    int64_t count = int64_t(iterations);
    for (size_t i = 0; i < plan.regs.size(); ++i) {
        auto &r = plan.regs[i];
        if (r.role == Role::Cursor &&
            (!(std::abs(regs[i]) <= 0x1p51) || regs[i] != std::trunc(regs[i]) ||
             (regs[i] == 0 && std::signbit(regs[i])) ||
             std::abs(regs[i]) + double(count) * std::abs(double(r.stride)) > 0x1p52))
            return false;
    }
    auto commitBindings = [&] {
        for (size_t i = 0; i < plan.regs.size(); ++i)
            if (auto &r = plan.regs[i]; r.written)
                *bindings[i] =
                    Value::number(r.role == Role::Cursor ? regs[i] + double(count) * r.stride : regs[i], heap);
    };
    auto finish = [&] {
        if (stats)
            stats->indexedSteps += uint64_t(count) * plan.steps.size();
        commitBindings();
        return true;
    };
    if (viewStore || viewRead) {
        if (!runDataViewBatch(heap, plan, regs.data(), bindings.data(), count, convertsToBigInt))
            return false;
        return finish();
    }
    if (store && (typed || converts)) {
        if (!typed)
            return false;
        if (runTypedStore(heap, plan, regs.data(), bindings.data(), count, convertsToBigInt))
            return finish();
        // Conversions and computed keys require the specialized guards.
        if (converts || plan.indirect)
            return false;
    }
    if (masked || numberSum)
        return runIndexedSum(plan, regs.data(), bindings.data(), count) && finish();
    if (typed) {
        if (plan.scan)
            return runTypedScan(plan, regs.data(), bindings.data(), count) && finish();
        return runTypedSteps(heap, plan, regs.data(), bindings.data(), count) && finish();
    }
    if (plan.steps.size() == 2 && copyIndexedValues(plan, regs.data(), bindings.data(), count))
        return finish();
    if (plan.indirect && copyScatteredValues(heap, plan, regs.data(), bindings.data(), count))
        return finish();
    if (plan.indirectUpdate && updateIndirectElements(heap, plan, regs.data(), bindings.data(), count))
        return finish();
    const bool batch = plan.batch && (!store || independentStore(plan, bindings.data()));
    // A batch has only one final write and checks its sources before that
    // write. In the scalar fallback, a later operation can fail after a write
    // in the same iteration. Keep one staged buffer per distinct receiver there.
    const bool stageWrites = plan.indirect && !batch;
    std::unordered_map<Object *, std::vector<Value>> staged;
    std::array<IndexedBuffer, capacity> buffers{};
    if (plan.indirect) {
        if (stageWrites)
            for (size_t j = 0; j < plan.regs.size(); ++j)
                if (plan.regs[j].storesElements)
                    staged.try_emplace(bindings[j]->object());
        for (size_t j = 0; j < plan.regs.size(); ++j) {
            if (plan.regs[j].role != Role::Array)
                continue;
            auto *array = bindings[j]->object();
            if (array->elements.size() > 65536 || array->elements.size() > size_t(count) * 8 + 64)
                return false;
            auto it = stageWrites ? staged.find(array) : staged.end();
            for (auto v : array->elements.view())
                if (!v.is(Tag::Number))
                    return false;
            if (it != staged.end()) {
                if (it->second.empty())
                    it->second.assign(array->elements.begin(), array->elements.end());
                buffers[j] = {it->second, it->second.data()};
            } else
                buffers[j] = {array->elements.view(), nullptr};
        }
    }
    // Validate every accessed slot before the first write. Dense ordinary data
    // cannot run JS or change its storage here. Aliased arrays use the same cells.
    for (size_t i = 0; i < plan.addresses.size(); ++i) {
        auto &a = plan.addresses[i];
        auto *array = bindings[a.array]->object();
        int stride = plan.regs[a.cursor].stride;
        int64_t index = int64_t(regs[a.cursor]) + a.offset;
        int64_t last = index + (count - 1) * stride;
        if (std::min(index, last) < 0 || uint64_t(std::max(index, last)) >= array->elements.size())
            return false;
        if (plan.indirect)
            continue; // Already checked the whole array, including computed reads.
        const auto *cells = array->elements.begin();
        for (int64_t pos = index, n = 0; n < (stride ? count : 1); ++n, pos += stride)
            if (!cells[pos].is(Tag::Number))
                return false;
    }
    if (!stageWrites) {
        // Detach destinations only after the guards pass. Aliased readers
        // receive pointers after all destinations have detached.
        for (size_t j = 0; j < plan.regs.size(); ++j)
            if (plan.regs[j].storesElements) {
                auto values = bindings[j]->object()->elements.edit(heap.allocationBudget());
                buffers[j] = {values, values.data()};
            }
    }
    for (size_t i = 0; i < plan.addresses.size(); ++i) {
        const auto &a = plan.addresses[i];
        const auto &buffer = buffers[a.array];
        const auto index = int64_t(regs[a.cursor]) + a.offset;
        const auto *input = buffer.values.empty() ? bindings[a.array]->object()->elements.begin() : buffer.values.data();
        addresses[i] = {input + index, buffer.destination ? buffer.destination + index : nullptr,
                        plan.regs[a.cursor].stride};
    }
    if (batch) {
        const auto completed = runBatchedLoop(heap, plan, regs.data(), addresses.data(), buffers.data(), count);
        if (completed == count)
            return finish();
        if (store && completed > 0) {
            // The interpreter will re-evaluate the loop test. Undo the
            // speculative pre-decrement belonging to that next test.
            if (plan.descending)
                ++regs[plan.index];
            count = completed;
            finish();
        }
        return false;
    }
    if (plan.conditionalScan)
        runConditionalScan(*plan.conditionalScan, regs.data(), addresses.data(), count);
    else if (plan.elementMap)
        runElementMap(heap, *plan.elementMap, addresses.data(), count);
    else if (plan.scan)
        regs[plan.scan->accumulator] =
            runNumericScan(heap, *plan.scan, regs[plan.scan->accumulator], addresses.data(), count);
    else if (!(plan.wordMap &&
               runWordMap(plan, regs.data(), addresses.data(), bindings.data(), count)) &&
             !(plan.wordReduction && runWordReduction(plan, regs.data(), addresses.data(), count)) &&
             !runDenseSteps(heap, plan, regs.data(), addresses.data(), buffers.data(), count))
        return false;
    for (auto &[object, values] : staged)
        std::copy(values.begin(), values.end(), object->elements.edit(heap.allocationBudget()).begin());
    return finish();
}
} // namespace rockjs
