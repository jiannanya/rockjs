#include "vm/machine.hpp"
#include <cmath>

namespace rockjs {
bool Machine::runOrderedScan(const OrderedScan &plan, Env *env) {
    auto *index = loopBinding(env, plan.index, true), *source = loopBinding(env, plan.array);
    auto *current = loopBinding(env, plan.current, true), *previous = loopBinding(env, plan.previous, true);
    auto fixed = Value::constant(plan.fixedLimit);
    auto *limit = plan.limit.slot < 0 ? &fixed : loopBinding(env, plan.limit);
    if (!index || !source || !current || !previous || !limit || !index->is(Tag::Number) || !limit->is(Tag::Number) ||
        !source->is(Tag::Object) || source->object()->flavor != Flavor::Array || current->is(Tag::Empty) ||
        previous->is(Tag::Empty) || index == current || index == previous || current == previous ||
        source == current || source == previous || limit == current || limit == previous || limit == index)
        return false;

    const double start = index->asNumber(), bound = limit->asNumber();
    if (!(start >= 0 && start <= bound && bound < UINT32_MAX) || std::trunc(start) != start)
        return false;
    const auto first = size_t(start), end = size_t(plan.inclusive ? std::floor(bound) + 1 : std::ceil(bound));
    const auto values = source->object()->elements.view();
    const auto stop = std::min(end, values.size());
    if (stop <= first || stop - first < 8)
        return false;

    auto last = *previous, loaded = *current;
    size_t pos = first;
    bool finished = false;
    for (; pos < stop; ++pos) {
        if (stopAgent && !(pos % 256) && stopAgent->load(std::memory_order_relaxed))
            break;
        const auto value = values[pos];
        if (value.is(Tag::Empty))
            break;
        if (plan.stopAtUndefined && value.is(Tag::Undefined)) {
            loaded = value;
            finished = true;
            break;
        }
        std::partial_ordering order = std::partial_ordering::unordered;
        if (last.is(Tag::String) && value.is(Tag::String))
            order = last.stringCell()->compare(*value.stringCell());
        else if (last.is(Tag::Number) && value.is(Tag::Number))
            order = last.asNumber() <=> value.asNumber();
        else
            break;
        loaded = value;
        if ((plan.stop == Operator::Gt && order > 0) || (plan.stop == Operator::Lt && order < 0) ||
            (plan.stop == Operator::Ge && order >= 0) || (plan.stop == Operator::Le && order <= 0)) {
            finished = true;
            break;
        }
        last = value;
    }
    // A hole or coercion can run guest code. Resume at that iteration with
    // the bindings from the last completed iteration, before loading its item.
    if (pos > first || finished) {
        *index = Value::number(pos);
        *current = loaded;
        *previous = last;
    }
    if (stats)
        stats->indexedSteps += (pos - first + unsigned(finished)) * (plan.stopAtUndefined ? 4 : 3);
    return finished || pos == end;
}
} // namespace rockjs
