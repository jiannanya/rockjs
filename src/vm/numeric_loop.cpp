#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include "vm/machine.hpp"
#include "vm/typed_guards.hpp"
#include "runtime/numeric_remainder.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <exception>
#include <functional>
namespace rockjs {
namespace {
int32_t bitwiseInteger(NumericLoop::Op op, double a, double b) {
    const auto left = uint32(a), right = uint32(b);
    using Op = NumericLoop::Op;
    const auto bits = op == Op::BitAnd ? left & right : op == Op::BitOr ? left | right : left ^ right;
    return std::bit_cast<int32_t>(bits);
}
double repeatArithmetic(NumericLoop::Op op, double total, double term, int64_t count) {
    auto run = [&](auto operation) {
        for (; count; --count)
            total = operation(total, term);
        return total;
    };
    using Op = NumericLoop::Op;
    switch (op) {
    case Op::Subtract: return run(std::minus<double>{});
    case Op::Multiply: return run(std::multiplies<double>{});
    case Op::Divide: return run(std::divides<double>{});
    case Op::Remainder:
        // The first remainder already has magnitude below the invariant divisor.
        return count > 0 ? numericRemainder(total, term) : total;
    default: std::terminate();
    }
}
double repeatAddition(double total, double term, int64_t iterations, size_t perIteration = 1) {
    if (term == 0 || !std::isfinite(term) || !std::isfinite(total))
        return total + term;
    const auto delta = term * (double(iterations) * double(perIteration));
    // Within these bounds every intermediate integer sum is exact in binary64.
    if (std::abs(total) <= 0x1p52 && std::trunc(total) == total && std::trunc(term) == term &&
        std::abs(delta) <= 0x1p52)
        return total + delta;
    for (; iterations; --iterations)
        for (size_t i = 0; i < perIteration; ++i)
            total += term;
    return total;
}
} // namespace
Value *Machine::loopBinding(Env *env, Location loc, bool write) {
    if (loc.depth < 0) {
        if (hasDynamicGlobals)
            return nullptr;
        auto *field = cachedGlobal(loc.slot);
        if (!field || field->isAccessor() || (write && !field->writable))
            return nullptr;
        return &field->data();
    }
    auto *scope = env;
    for (int d = 0; d < loc.depth; ++d)
        scope = scope->parent;
    return &scope->slots[loc.slot];
}
bool Machine::runNumericLoop(const NumericLoop &plan, Env *env) {
    if (plan.stream == NumericLoop::Stream::TrimFront || plan.stream == NumericLoop::Stream::TrimBack)
        return trimArrayLoop(plan, env);
    using S = NumericLoop::Source;
    using Op = NumericLoop::Op;
    auto slot = [&](Location loc, bool write = false) { return loopBinding(env, loc, write); };
    auto *index = slot(plan.operands[plan.index].local, true);
    auto &limit = plan.operands[plan.limit];
    auto *boundCell = limit.source == S::Constant ? nullptr : slot(limit.local);
    if (!index || (!boundCell && limit.source != S::Constant))
        return false;
    Value bound = boundCell ? *boundCell : Value::constant(limit.number);
    if (!index->is(Tag::Number) || !bound.is(Tag::Number))
        return false;
    const double first = index->asNumber(), end = plan.inclusive ? std::floor(bound.asNumber()) + 1 : std::ceil(bound.asNumber());
    if (!(std::abs(first) <= 0x1p52 && std::abs(bound.asNumber()) <= 0x1p52) || first != std::trunc(first))
        return false;
    if (first >= end)
        return true;
    if (end - first < 8)
        return false;
    if (!plan.overwrite.targets.empty()) {
        if (canSkipOverwrites(plan.overwrite, env, index, first, end - 1))
            *index = Value::constant(end - 1);
        return false; // Execute the final iteration normally, including its assignments.
    }
    if (plan.stream == NumericLoop::Stream::ClosureUpdates) {
        auto *fn = slot(plan.operands[plan.base].local);
        if (!fn || frames.size() > 256 || protectedDepth > 256 || end - first > 0x1p26)
            return false;
        const auto *callee = loopCallee(*fn, program.numericLoops);
        if (!callee || !callee->updatesCapture())
            return false;
        const auto &update = callee->callPlan->update;
        auto *scope = functionEnvironment(fn->object());
        for (int d = 0; d < update.binding.depth; ++d)
            scope = scope->parent;
        auto *cell = &scope->slots[update.binding.slot];
        if (cell == index || cell == boundCell || !cell->is(Tag::Number) ||
            program.layouts[scope->layout].isConstant(update.binding.slot))
            return false;
        // Retain the rounding of every JS increment, including fractional values and signed zero.
        auto count = uint64_t(end - first) * plan.callsPerIteration;
        double result = cell->asNumber(), step = update.decrement ? -1 : 1;
        for (uint64_t i = 0; i < count; ++i)
            result += step;
        *cell = Value::number(result, heap);
        *index = Value::constant(end == 0 ? 0 : end);
        return true;
    }
    if (plan.stream != NumericLoop::Stream::None) {
        if (!runStream(plan, env, first, end))
            return false;
        const auto exit = plan.stride == 1 ? end : first + std::ceil((end - first) / plan.stride) * plan.stride;
        *index = Value::constant(exit == 0 ? 0 : exit);
        return true;
    }
    std::array<double, NumericLoop::maxRegisters> registers{};
    std::array<Value *, NumericLoop::maxRegisters> cells{};
    std::array<TypedView *, NumericLoop::maxRegisters> views{};
    TypedView *activeView = nullptr;
    // Resolve every operand before writing. A failed guard must leave the original loop untouched.
    for (size_t i = 0; i < plan.operands.size(); ++i) {
        auto &p = plan.operands[i];
        if (p.source == S::Temporary)
            continue;
        if (p.source == S::Constant) {
            registers[i] = p.number;
            continue;
        }
        Value *cell = slot(p.local, p.source == S::Local && p.written);
        if (!cell)
            return false;
        if (p.source == S::Property && p.key == "length" && !p.written) {
            if (cell->is(Tag::String)) {
                registers[i] = cell->stringCell()->length;
                continue;
            }
            if (cell->is(Tag::Object) && cell->object()->flavor == Flavor::Typed) {
                auto *object = cell->object();
                const auto &view = payload<ViewObject>(object);
                // The plan cannot run arbitrary JS, but another agent can
                // grow a shared buffer while this loop is executing.
                if (hasNativeStackLimit() || frames.size() >= stackProbeDepth ||
                    protectedDepth >= int(stackProbeDepth) ||
                    (view.tracksLength && payload<BufferObject>(view.buffer).shared()) ||
                    !hasViewLength(object, typedProtos[size_t(view.type)]))
                    return false;
                registers[i] = view.length();
                continue;
            }
            if (cell->is(Tag::Object) && cell->object()->flavor == Flavor::Array) {
                registers[i] = cell->object()->length;
                continue;
            }
        }
        if (p.source != S::Local) {
            if (!cell->is(Tag::Object))
                return false;
            auto *object = cell->object();
            if (p.source == S::Property || p.source == S::Computed) {
                if (object->flavor == Flavor::Proxy) {
                    // Other writes could replace a trap or Reflect.get.
                    // A read-modify-write needs two independent trap proofs.
                    if ((p.read && p.written) || !plan.calls.empty() || !plan.conversions.empty())
                        return false;
                    for (const auto &other : plan.operands) {
                        if (&other != &p && other.written &&
                            (other.source != S::Local || other.local.depth < 0))
                            return false;
                    }
                    object = forwardingProxyTarget(object, p.written);
                    if (!object || object->flavor != Flavor::Plain || object->primitiveWrapper ||
                        !object->shape())
                        return false;
                }
                if (object->flavor != Flavor::Plain || object->stringBox())
                    return false;
                if (p.source == S::Computed) {
                    const auto *key = slot({p.local.depth, int(p.index)});
                    if (!key || !key->is(Tag::String) || !object->shape() || p.written)
                        return false;
                    const auto offset = computedOffset(object->shape(), key->stringCell());
                    if (offset < 0)
                        return false;
                    cell = &object->elements.edit(heap.allocationBudget())[offset];
                } else if (object->shape()) {
                    cell = object->shapedField(p.key, p.written);
                    if (!cell)
                        return false;
                } else {
                    auto *field = object->findProperty(p.key);
                    if (!field || field->isAccessor() || (p.written && !field->writable))
                        return false;
                    cell = &field->data();
                }
            } else if (object->flavor == Flavor::Array) {
                if (p.index >= object->elements.size())
                    return false;
                cell = &object->elements.edit(heap.allocationBudget())[p.index];
            } else if (object->flavor == Flavor::Typed) {
                auto *view = payloadIf<ViewObject>(object);
                // Every read or write on shared storage is observable by
                // other agents and must occur on its original iteration.
                if (view->bigElements() || payload<BufferObject>(view->buffer).shared() ||
                    p.index >= view->length() || (p.written && (p.read || view->immutable())) ||
                    (activeView && activeView != view))
                    return false;
                for (size_t j = 0; j < i; ++j)
                    if (views[j] == view && plan.operands[j].index == p.index)
                        return false;
                activeView = views[i] = view;
                registers[i] = readElement(*view, p.index);
                continue;
            } else
                return false;
        }
        // Empty marks a hole or an uninitialized binding, where a simple
        // slot update cannot reproduce an assignment. An initialized target
        // that is only overwritten does not participate in numeric coercion.
        if (cell->is(Tag::Empty))
            return false;
        if (p.read || !p.written) {
            if (p.source == S::Local && cell->is(Tag::Object) && !plan.calls.empty()) {
                if (!sumIndexedCalls(plan, env, first, end))
                    return false;
                *index = Value::constant(end);
                return true;
            }
            if (cell->is(Tag::BigInt) && plan.polynomialDegree && end - first >= 16 &&
                runBigPolynomial(plan, env, uint64_t(end - first))) {
                *index = Value::constant(end == 0 ? 0 : end);
                return true;
            }
            if (cell->is(Tag::Number)) {
                registers[i] = cell->asNumber();
            } else if ((plan.integerAccumulation || plan.arithmeticRecurrence) && !cell->is(Tag::Object) &&
                       !cell->is(Tag::BigInt) && !cell->is(Tag::Symbol) &&
                       (int(i) == plan.steps[0].left || int(i) == plan.steps[0].right)) {
                // These operations always coerce their inputs to numbers.
                // Primitive conversions cannot invoke user code.
                registers[i] = number(*cell);
            } else {
                return false;
            }
        }
        for (size_t j = 0; j < i; ++j)
            if (cells[j] == cell)
                return false;
        cells[i] = cell;
    }
    std::array<uint64_t, NumericLoop::maxRegisters> bigintInputs;
    auto native = [](const Value *value, Native id) {
        return value && value->is(Tag::Object) && value->object()->flavor == Flavor::Native &&
               value->object()->functionIndex() == int(id);
    };
    for (size_t i = 0; i < plan.conversions.size(); ++i) {
        const auto &conversion = plan.conversions[i];
        auto *number = slot(conversion.number);
        auto *receiver = slot(conversion.receiver);
        auto *input = slot(conversion.input);
        if (!input || !input->is(Tag::BigInt) || !native(number, Native::Number) ||
            !native(receiver, Native::BigIntFn))
            return false;
        auto *method = receiver->object()->findProperty(conversion.signedResult ? "asIntN" : "asUintN");
        if (!method || method->isAccessor() ||
            !native(&method->data(), conversion.signedResult ? Native::BigIntAsIntN : Native::BigIntAsUintN))
            return false;
        bigintInputs[i] = input->big().low64();
    }
    std::vector<NumericLoop::Step> expanded;
    std::span<const NumericLoop::Step> steps = plan.steps;
    bool lastOnly = plan.lastOnly;
    if (!plan.calls.empty()) {
        // A BigInt temporary can stay in a numeric register only when every
        // use goes straight into Number(). Guarded identity and numeric leaf
        // calls can still take arbitrary, previously validated expressions.
        std::array<bool, NumericLoop::maxRegisters> bigint{};
        expanded.reserve(steps.size());
        int next = int(plan.operands.size());
        for (auto &step : steps) {
            if (step.op != Op::Call) {
                if (bigint[step.left] || (step.op != Op::BigIntWidth && bigint[step.right]))
                    return false;
                expanded.push_back(step);
                continue;
            }
            auto &call = plan.calls[step.left];
            auto *target = slot(call.callee);
            const bool convert = !call.math && call.arguments.size() == 1 && native(target, Native::Number);
            if (!convert && std::ranges::any_of(call.arguments, [&](int arg) { return bigint[arg]; }))
                return false;
            if (call.math) {
                if (hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth) ||
                    !target || !target->is(Tag::Object) || target->object()->flavor != Flavor::Plain)
                    return false;
                const auto name = std::string(basicMathNames[size_t(*call.math)]);
                auto *method = target->object()->findProperty(name);
                if (!method || method->isAccessor() || !native(&method->data(), basicMathNative(*call.math)))
                    return false;
                const auto op = Op(int(Op::MathAbs) + int(*call.math));
                expanded.push_back({op, step.out, call.arguments.front(), call.arguments.back()});
                continue;
            }
            if (convert || (call.arguments.size() == 1 && native(target, Native::BigIntFn))) {
                if (hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth) ||
                    !usesCurrentRealm(target->object()))
                    return false;
                const int argument = call.arguments.front();
                if (!convert) {
                    bigint[step.out] = true;
                    lastOnly = false; // An earlier argument could be non-integral.
                }
                expanded.push_back({convert ? Op::Copy : Op::CheckedInteger, step.out, argument, argument});
                continue;
            }
            const auto *callee = target ? loopCallee(*target, program.numericLoops) : nullptr;
            if (!callee)
                return false;
            const auto leaf = callee->numericLeaf();
            if (leaf.empty())
                return false;
            std::array<int, 32> stack;
            int top = 0;
            for (auto instruction : leaf) {
                if (instruction.op == NumericOp::Argument) {
                    if (size_t(instruction.index) >= call.arguments.size())
                        return false;
                    stack[top++] = call.arguments[instruction.index];
                } else if (instruction.op == NumericOp::Constant) {
                    if (next == int(registers.size()))
                        return false;
                    registers[next] = instruction.constant;
                    stack[top++] = next++;
                } else {
                    if (next == int(registers.size()))
                        return false;
                    int b = stack[--top], a = stack[--top];
                    Op op = instruction.op == NumericOp::Add        ? Op::Add
                            : instruction.op == NumericOp::Subtract ? Op::Subtract
                            : instruction.op == NumericOp::Multiply ? Op::Multiply
                                                                    : Op::Divide;
                    expanded.push_back({op, next, a, b});
                    stack[top++] = next++;
                }
            }
            expanded.push_back({Op::Copy, step.out, stack[0], stack[0]});
        }
        steps = expanded;
    }
    if (plan.repeatedAddition) {
        const auto &step = steps.front();
        registers[step.out] = repeatAddition(registers[step.left], registers[step.right],
                                             int64_t(end) - int64_t(first), steps.size());
    } else if (plan.arithmeticRecurrence) {
        const auto &step = steps.front();
        registers[step.out] = repeatArithmetic(step.op, registers[step.left], registers[step.right],
                                               int64_t(end) - int64_t(first));
    } else if (plan.integerAccumulation) {
        const auto &operation = steps[0];
        const auto term = bitwiseInteger(operation.op, registers[operation.left], registers[operation.right]);
        auto &total = registers[steps[1].out];
        total = repeatAddition(total, term, int64_t(end) - int64_t(first));
    } else if (plan.squareAccumulation) {
        const auto &accumulate = steps[1];
        const auto &increment = steps[2];
        double total = registers[accumulate.out], term = registers[increment.out];
        const double delta = registers[increment.right];
        // Keep the separate multiply and additions, with one rounding per JS operation.
        for (auto remaining = int64_t(end) - int64_t(first); remaining; --remaining) {
            const double square = term * term;
            total += square;
            term += delta;
        }
        registers[accumulate.out] = total;
        registers[increment.out] = term;
    } else {
        for (double i = lastOnly ? end - 1 : first; i < end; ++i) {
            registers[plan.index] = i;
            for (auto &s : steps) {
                const double a = registers[s.left], b = registers[s.right];
                auto &value = registers[s.out];
                switch (s.op) {
                case Op::Call:
                    std::terminate();
                case Op::CheckedInteger:
                    if (!std::isfinite(a) || std::trunc(a) != a)
                        return false;
                    value = a == 0 ? 0 : a; // BigInt has no negative zero.
                    break;
                case Op::Copy:
                    value = a;
                    break;
                case Op::Add:
                    value = a + b;
                    break;
                case Op::Subtract:
                    value = a - b;
                    break;
                case Op::Multiply:
                    value = a * b;
                    break;
                case Op::Divide:
                    value = a / b;
                    break;
                case Op::Remainder:
                    value = numericRemainder(a, b);
                    break;
                case Op::IndexRemainder: {
                    // Both operands are exact integers. A zero keeps the dividend's sign.
                    const auto remainder = int64_t(a) % int64_t(b);
                    value = remainder ? double(remainder) : std::copysign(0., a);
                    break;
                }
                case Op::BitAnd:
                case Op::BitOr:
                case Op::BitXor:
                    value = bitwiseInteger(s.op, a, b);
                    break;
                case Op::BigIntWidth:
                    value = narrowBigIntWord(bigintInputs[s.right], unsigned(a),
                                            plan.conversions[s.right].signedResult);
                    break;
                case Op::MathAbs:
                case Op::MathFloor:
                case Op::MathCeil:
                case Op::MathTrunc:
                case Op::MathRound:
                case Op::MathSqrt:
                case Op::MathMin:
                case Op::MathMax:
                    value = evaluateBasicMath(BasicMath(int(s.op) - int(Op::MathAbs)), a, b);
                    break;
                }
            }
        }
    }
    for (size_t i = 0; i < plan.operands.size(); ++i)
        if (plan.operands[i].written) {
            if (views[i])
                writeElement(*views[i], plan.operands[i].index, registers[i]);
            else
                *cells[i] = Value::number(registers[i], heap);
        }
    *index = Value::constant(end == 0 ? 0 : end);
    return true;
}
} // namespace rockjs
