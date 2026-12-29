#include "compiler/indexed_loop.hpp"
#include "runtime/data_view.hpp"
#include <array>
#include <cmath>
#include <span>
namespace rockjs {
namespace {
using K = Kind;
using Role = IndexedLoop::Role;
using Op = IndexedLoop::Op;
// Reduce an indexed read-modify-write only when its subscript is evaluated once
// and the arithmetic operand cannot be changed by the loop.
std::optional<IndexedLoop::IndirectUpdate> indirectUpdate(const IndexedLoop &plan) {
    if (!plan.indirect || plan.steps.size() != 5 || plan.addresses.size() != 1)
        return {};
    const auto &s = plan.steps;
    const auto &load = s[0], &key = s[1], &read = s[2], &math = s[3], &write = s[4];
    if (load.op != Op::Load || key.op != Op::Copy || key.a != load.out || read.op != Op::Gather ||
        read.b != key.out || (math.op != Op::Add && math.op != Op::Sub && math.op != Op::Mul) ||
        math.a != read.out || write.op != Op::Scatter || write.out != read.a || write.a != math.out ||
        write.b != key.out)
        return {};
    for (int reg : {load.out, key.out, read.out, math.out})
        if (plan.regs[reg].role != Role::Temporary)
            return {};
    const auto &operand = plan.regs[math.b];
    if (operand.role != Role::Literal && (operand.role != Role::Scalar || operand.written))
        return {};
    return IndexedLoop::IndirectUpdate{load.a, write.out, math.b, math.op};
}
// A conditional recurrence can update a second binding with its running extreme.
std::optional<IndexedLoop::ConditionalScan> conditionalScan(const IndexedLoop &plan) {
    const auto &ops = plan.steps;
    if ((ops.size() != 4 && ops.size() != 7) || ops[0].op != Op::Load ||
        (ops[1].op != Op::Lt && ops[1].op != Op::Gt && ops[1].op != Op::Le && ops[1].op != Op::Ge) ||
        ops[2].op != Op::Add || ops[3].op != Op::Pick)
        return {};
    const auto &load = ops[0], &pred = ops[1], &add = ops[2], &pick = ops[3];
    auto temporary = [&](int reg) { return plan.regs[reg].role == Role::Temporary; };
    auto invariant = [&](int reg) {
        auto r = plan.regs[reg];
        return r.role == Role::Literal || (r.role == Role::Scalar && !r.written);
    };
    if (!temporary(load.out) || !temporary(pred.out) || !temporary(add.out) || pred.a != load.out ||
        !invariant(pred.b) || pick.a != pred.out || pick.b != add.out || !invariant(pick.c) ||
        pick.out != add.a || plan.regs[pick.out].role != Role::Scalar || !invariant(add.b))
        return {};
    int extreme = -1;
    bool maximum = false;
    if (ops.size() == 7) {
        const auto &cmp = ops[4], &skip = ops[5], &copy = ops[6];
        if ((cmp.op != Op::Gt && cmp.op != Op::Lt) || !temporary(cmp.out) || cmp.a != pick.out ||
            skip.op != Op::Unless || skip.a != cmp.out || skip.b != 1 || copy.op != Op::Copy ||
            copy.a != pick.out || cmp.b != copy.out || copy.out == pick.out ||
            plan.regs[copy.out].role != Role::Scalar)
            return {};
        extreme = copy.out;
        maximum = cmp.op == Op::Gt;
    }
    return IndexedLoop::ConditionalScan{pred.op, load.a, pred.b,  pick.out,
                                        add.b,   pick.c, extreme, maximum};
}

// A periodic subscript can advance using integer arithmetic if intermediate
// JS values are exact. No temporary may escape the loop.
bool periodicSum(const IndexedLoop &plan, const IndexedLoop::Batch &batch, bool numberSum) {
    using Batch = IndexedLoop::Batch;
    if (batch.kind != Batch::Sum || batch.condition >= 0 || !plan.indirect)
        return false;
    const auto body = std::span(plan.steps).subspan(batch.first, batch.end - batch.first);
    if (body.size() < 3 || body.size() > 4 || body[0].op != Op::Index)
        return false;
    for (auto &step : body)
        if (plan.regs[step.out].role != Role::Temporary)
            return false;
    const auto &load = body.back(), &mask = body[body.size() - 2];
    if (load.op != Op::Gather || load.out != plan.steps.back().b || load.b != mask.out ||
        mask.a != body[body.size() - 3].out)
        return false;
    if (numberSum && mask.op == Op::Mod) {
        const auto &divisor = plan.regs[mask.b];
        if (divisor.role != Role::Literal && divisor.role != Role::Array &&
            (divisor.role != Role::Scalar || divisor.written))
            return false;
    } else if (mask.op != Op::AndImm || mask.c < 0)
        return false;
    if (body.size() == 3)
        return true;
    const auto &math = body[1];
    if (math.op != Op::Mul && math.op != Op::Add && math.op != Op::Sub)
        return false;
    if (math.a != body[0].out)
        return false;
    const auto &operand = plan.regs[math.b];
    return operand.role == Role::Literal || (operand.role == Role::Scalar && !operand.written);
}

// Independent iterations can share instruction dispatch. A store to a different object
// cannot change the next lane's input. Runtime alias checks enforce that condition.
std::optional<IndexedLoop::Batch> batchPlan(const IndexedLoop &plan, bool numberSum = false) {
    using Batch = IndexedLoop::Batch;
    if (plan.steps.size() < 2)
        return {};
    const auto &save = plan.steps.front(), &finish = plan.steps.back();
    Batch batch{Batch::Store, 0, plan.steps.size() - 1};
    int accumulator = -1;
    if (finish.op == Op::Scatter)
        batch.kind = Batch::Scatter;
    else if (finish.op != Op::Store) {
        if ((finish.op != Op::PlusProduct && finish.op != Op::ProductPlus && finish.op != Op::Add) ||
            plan.regs[finish.out].role != Role::Scalar)
            return {};
        batch.kind = finish.op == Op::Add ? Batch::Sum : Batch::Product;
        accumulator = finish.out;
        int previous = batch.kind == Batch::Sum ? finish.a : finish.c;
        if (previous != accumulator) {
            if (save.op != Op::Copy || save.a != accumulator || save.out != previous ||
                plan.regs[previous].role != Role::Temporary)
                return {};
            ++batch.first;
        }
        const auto &guard = plan.steps[batch.end - 1];
        if (guard.op == Op::Unless && guard.b == 1) {
            --batch.end;
            batch.condition = guard.a;
        }
    }
    std::array<bool, IndexedLoop::capacity> defined{};
    auto available = [&](int r) {
        return defined[r] || plan.regs[r].role == Role::Literal ||
               (plan.regs[r].role == Role::Array && plan.regs[r].needsInput) ||
               (plan.regs[r].role == Role::Scalar && !plan.regs[r].written);
    };
    for (size_t pc = batch.first; pc < batch.end; ++pc) {
        const auto &s = plan.steps[pc];
        if (s.out == accumulator || (batch.first && s.out == save.out))
            return {};
        switch (s.op) {
        case Op::Load:
        case Op::Index:
            break;
        case Op::Gather:
            if (!available(s.b))
                return {};
            break;
        case Op::OrImm:
        case Op::XorImm:
        case Op::ShlImm:
        case Op::ShrImm:
        case Op::UshrImm:
            if (batch.kind != Batch::Store || plan.indirect)
                return {};
            [[fallthrough]];
        case Op::Copy:
        case Op::Neg:
        case Op::AndImm:
        case Op::AddElement:
        case Op::SubElement:
        case Op::MulElement:
            if (!available(s.a))
                return {};
            break;
        case Op::And:
        case Op::Or:
        case Op::Xor:
        case Op::Shl:
        case Op::Shr:
        case Op::Ushr:
            if (batch.kind != Batch::Store || plan.indirect || !available(s.a) || !available(s.b))
                return {};
            break;
        case Op::Pick:
        case Op::TimesSum:
        case Op::PlusProduct:
        case Op::SumTimes:
        case Op::ProductPlus:
            if (!available(s.c))
                return {};
            [[fallthrough]];
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Div:
        case Op::Mod:
        case Op::Lt:
        case Op::Le:
        case Op::Gt:
        case Op::Ge:
        case Op::Eq:
        case Op::Ne:
        case Op::Both:
        case Op::Either:
            if (!available(s.a) || !available(s.b))
                return {};
            break;
        default:
            return {};
        }
        defined[s.out] = true;
    }
    if ((batch.condition >= 0 && !available(batch.condition)) ||
        (batch.kind != Batch::Sum && !available(finish.a)) ||
        (batch.kind != Batch::Store && !available(finish.b)))
        return {};
    if (periodicSum(plan, batch, numberSum))
        batch.kind = Batch::MaskedSum;
    return batch;
}

// A single store whose inputs are dense loads can run without per-element
// bytecode dispatch. Only internal temporaries may disappear from the plan.
std::optional<IndexedLoop::ElementMap> elementMap(const IndexedLoop &plan) {
    const auto &steps = plan.steps;
    if (steps.size() < 3 || steps.size() > 5 || steps.front().op != Op::Load ||
        steps.back().op != Op::Store || plan.indirect || plan.conditional)
        return {};
    for (size_t i = 0; i + 1 < steps.size(); ++i)
        if (steps[i].op == Op::Store || plan.regs[steps[i].out].role != Role::Temporary)
            return {};
    const auto &load = steps.front(), &store = steps.back(), &next = steps[1];
    if (store.a != steps[steps.size() - 2].out)
        return {};
    if (next.op == Op::AddElement || next.op == Op::SubElement || next.op == Op::MulElement) {
        if (next.a != load.out || steps.size() > 4)
            return {};
        if (steps.size() == 3)
            return IndexedLoop::ElementMap{next.op, Op::Copy, load.a, next.b, store.out, 0, 1};
        const auto &scale = steps[2];
        if ((scale.op != Op::Div && scale.op != Op::Mul) || scale.a != next.out ||
            plan.regs[scale.b].role != Role::Literal)
            return {};
        return IndexedLoop::ElementMap{
            next.op, scale.op, load.a, next.b, store.out, 0, plan.regs[scale.b].literal};
    }
    if (next.op != Op::Load || steps.size() != 5)
        return {};
    const auto &shift = steps[2], &combine = steps[3];
    if ((shift.op != Op::ShlImm && shift.op != Op::ShrImm && shift.op != Op::UshrImm) ||
        (combine.op != Op::Or && combine.op != Op::And && combine.op != Op::Xor) ||
        shift.a != next.out || combine.a != load.out || combine.b != shift.out)
        return {};
    return IndexedLoop::ElementMap{combine.op, shift.op, load.a, next.a, store.out, shift.c, 1};
}
// A scan carries a single numeric binding across iterations and can expose each
// intermediate result through an indexed store. Keep the original operation order.
std::optional<IndexedLoop::NumericScan> numericScan(const IndexedLoop &plan) {
    if (plan.indirect || plan.conditional || plan.steps.empty())
        return {};
    auto steps = std::span(plan.steps);
    int destination = -1;
    auto &first = steps.front();
    auto accumulated = [](Op op) { return op == Op::AddElement || op == Op::SubElement; };
    if (!accumulated(first.op) || plan.regs[first.a].role != Role::Scalar)
        return {};
    int accumulator = first.a;
    if (steps.back().op == Op::Store) {
        if (steps.back().a != accumulator)
            return {};
        destination = steps.back().out;
        steps = steps.first(steps.size() - 1);
    }
    if (steps.empty() || steps.back().out != accumulator)
        return {};
    IndexedLoop::NumericScan scan{accumulator, first.b,  -1, destination, first.op, Op::Copy,
                                  1.0,         Op::Copy, 0};
    auto temporary = [&](int reg) {
        return reg == accumulator || plan.regs[reg].role == Role::Temporary;
    };
    size_t next = 1;
    int value = first.out;
    if (next < steps.size() && accumulated(steps[next].op)) {
        const auto &step = steps[next++];
        if (step.a != value || !temporary(value))
            return {};
        scan.secondAddress = step.b;
        scan.second = step.op;
        value = step.out;
    }
    if (next < steps.size()) {
        const auto &step = steps[next++];
        if (!temporary(value))
            return {};
        scan.finish = step.op;
        if (step.op == Op::Mul) {
            if (step.a != value && step.b != value)
                return {};
            const auto &factor = plan.regs[step.a == value ? step.b : step.a];
            if (factor.role != Role::Literal)
                return {};
            scan.scale = factor.literal;
        } else if (step.op == Op::AndImm || step.op == Op::OrImm || step.op == Op::XorImm) {
            if (step.a != value)
                return {};
            scan.immediate = step.c;
        } else
            return {};
    }
    return next == steps.size() ? std::optional{scan} : std::nullopt;
}
// All inputs must be defined in this iteration. Preserve the signedness of every
// observable JS number, including the final value of a loop-local binding.
std::optional<IndexedLoop::WordMap> wordMap(const IndexedLoop &plan) {
    if (plan.indirect || plan.conditional || plan.steps.empty() || plan.steps.back().op != Op::Store)
        return {};
    enum Type { Unset, Number, Signed, Unsigned };
    std::array<Type, IndexedLoop::capacity> types{};
    std::array<int, IndexedLoop::capacity> loads;
    auto store = plan.steps.back();
    for (auto s : std::span(plan.steps).first(plan.steps.size() - 1)) {
        switch (s.op) {
        case Op::Load:
            types[s.out] = Number;
            loads[s.out] = s.a;
            break;
        case Op::Copy:
            if (!types[s.a])
                return {};
            types[s.out] = types[s.a];
            if (types[s.a] == Number)
                loads[s.out] = loads[s.a];
            break;
        case Op::And:
        case Op::Or:
        case Op::Xor:
            if (!types[s.b])
                return {};
            [[fallthrough]];
        case Op::AndImm:
        case Op::OrImm:
        case Op::XorImm:
        case Op::ShlImm:
        case Op::ShrImm:
        case Op::UshrImm:
        case Op::BitMix:
            if (!types[s.a])
                return {};
            types[s.out] = s.op == Op::UshrImm ? Unsigned : Signed;
            break;
        default:
            return {};
        }
    }
    if (types[store.a] < Signed)
        return {};
    IndexedLoop::WordMap map{{}, types[store.a] == Unsigned};
    for (int i = 0; i < int(plan.regs.size()); ++i)
        if (plan.regs[i].role == Role::Scalar && plan.regs[i].written) {
            if (types[i] == Unset)
                return {};
            map.bindings.push_back({i, types[i] == Number ? loads[i] : -1, types[i] == Unsigned});
        }
    return map;
}
// Combine instructions only when the intermediate temporary has one consumer.
// Stores and mutable bindings keep their position in the original evaluation order.
void simplify(IndexedLoop &plan) {
    std::vector<unsigned> uses(plan.regs.size());
    for (auto s : plan.steps) {
        if (s.op != Op::Load)
            ++uses[s.a];
        if (s.op != Op::Load && s.op != Op::Store && s.op != Op::Copy)
            ++uses[s.b];
    }
    std::vector<IndexedLoop::Step> result;
    for (auto s : plan.steps) {
        if (!result.empty()) {
            auto &p = result.back();
            if (p.op != Op::Store && plan.regs[p.out].role == Role::Temporary && uses[p.out] == 1) {
                if (s.op == Op::Copy && s.a == p.out) {
                    p.out = s.out;
                    continue;
                }
                if (s.op == Op::Add || s.op == Op::Sub || s.op == Op::Mul) {
                    if (p.op == Op::Load && s.b == p.out) {
                        p = {s.op == Op::Add   ? Op::AddElement
                             : s.op == Op::Mul ? Op::MulElement
                                               : Op::SubElement,
                             s.out, s.a, p.a};
                        // A compound assignment snapshots the old binding before
                        // evaluating the RHS. An adjacent guarded element load
                        // cannot change that binding, so consume it directly.
                        if (result.size() >= 2) {
                            auto &copy = result[result.size() - 2];
                            if (copy.op == Op::Copy && copy.out == p.a && uses[copy.out] == 1 &&
                                plan.regs[copy.out].role == Role::Temporary) {
                                copy = {p.op, p.out, copy.a, p.b};
                                result.pop_back();
                            }
                        }
                        continue;
                    }
                    if ((p.op == Op::Mul && s.op == Op::Add) || (p.op == Op::Add && s.op == Op::Mul)) {
                        if (s.a == p.out || s.b == p.out) {
                            // Preserve which operand contains the inner expression.
                            // NaN payloads can escape through a typed-array store.
                            const bool first = s.a == p.out;
                            const auto op = p.op == Op::Mul ? (first ? Op::ProductPlus : Op::PlusProduct)
                                                            : (first ? Op::SumTimes : Op::TimesSum);
                            p = {op, s.out, p.a, p.b, first ? s.b : s.a};
                            continue;
                        }
                    }
                }
            }
        }
        result.push_back(s);
    }
    plan.steps = std::move(result);
}

void combineWordSplits(IndexedLoop &plan) {
    auto &steps = plan.steps;
    size_t written = 0;
    for (size_t cursor = 0; cursor < steps.size(); ++cursor) {
        auto low = steps[cursor];
        if (low.op == Op::AndImm && cursor + 1 < steps.size()) {
            size_t highIndex = cursor + 1;
            int reloaded = -1;
            // Two consecutive reads of the same guarded dense cell observe
            // the same Number when neither operation writes array storage.
            const auto next = steps[highIndex];
            if (written && next.op == Op::Load && highIndex + 1 < steps.size()) {
                const auto &first = steps[written - 1];
                if (first.op == Op::Load && first.out == low.a && first.a == next.a) {
                    reloaded = next.out;
                    ++highIndex;
                }
            }
            const auto &high = steps[highIndex];
            const bool sameInput = reloaded >= 0 ? high.a == reloaded : high.a == low.a && low.out != low.a;
            if (sameInput && (high.op == Op::ShrImm || high.op == Op::UshrImm)) {
                const auto operation = int(plan.bitSplits.size());
                plan.bitSplits.push_back({uint32_t(low.c), unsigned(high.c) & 31, reloaded, high.op == Op::ShrImm});
                low = {Op::SplitWord, low.out, low.a, high.out, operation};
                cursor = highIndex;
            }
        }
        steps[written++] = low;
    }
    steps.resize(written);
}
class Lowering {
    IndexedLoop plan;
    const ResolveLocal &resolve;
    bool converts = false, numberSum = false;
    std::optional<IndexedLoop::Step> viewStore, viewSum, projection;
    bool littleEndian = false;
    int append(IndexedLoop::Register r) {
        if (plan.regs.size() >= IndexedLoop::capacity)
            return -1;
        plan.regs.push_back(r);
        return int(plan.regs.size()) - 1;
    }
    int binding(const Node &n, Role role, bool write = false) {
        if (n.kind != K::Name && n.kind != K::Binding)
            return -1;
        auto loc = resolve(n.text, write);
        if (!loc)
            return -1;
        for (int i = 0; i < int(plan.regs.size()); ++i) {
            auto &r = plan.regs[i];
            if (r.role != Role::Literal && r.role != Role::Temporary && r.location.depth == loc->depth &&
                r.location.slot == loc->slot)
                return r.role == role ? i : -1;
        }
        return append({role, *loc});
    }
    int number(double value) {
        return append({Role::Literal, {-1, -1}, value});
    }
    int update(const Node &n, int &offset) {
        if ((n.text != "++" && n.text != "--") || n.children[0]->kind != K::Name)
            return -1;
        int c = binding(*n.children[0], Role::Cursor, true);
        if (c < 0 || c == plan.index || c == plan.bound)
            return -1;
        auto &r = plan.regs[c];
        int before = r.stride;
        r.stride += n.text == "++" ? 1 : -1;
        r.written = true;
        offset += n.postfix ? before : r.stride;
        return c;
    }
    bool affine(const Node &member) const {
        const Node *key = member.children[1].get();
        if (key->kind == K::Binary && (key->text == "+" || key->text == "-") &&
            key->children[1]->kind == K::Number)
            key = key->children[0].get();
        if (key->kind == K::Update)
            return true;
        if (key->kind != K::Name)
            return false;
        auto loc = resolve(key->text, false);
        if (!loc)
            return false;
        for (const auto &reg : plan.regs)
            if (reg.location.depth == loc->depth && reg.location.slot == loc->slot)
                return reg.role == Role::Cursor;
        // An index whose assignment appears later in the loop cannot be
        // treated as invariant: binding() rejects a later scalar/cursor conflict.
        return true;
    }
    bool sideEffectFree(const Node &n) const {
        if (n.kind == K::Assign || n.kind == K::Update || n.kind == K::Call)
            return false;
        return std::all_of(n.children.begin(), n.children.end(),
                           [&](auto &c) { return sideEffectFree(*c); });
    }
    bool predicateNode(const Node &n) const {
        if (n.kind != K::Binary)
            return false;
        for (auto op : {"<", ">", "<=", ">=", "==", "!=", "===", "!==", "&&", "||"})
            if (n.text == op)
                return true;
        return false;
    }
    int predicate(const Node &n) {
        if (!predicateNode(n))
            return expression(n);
        const auto &a = *n.children[0], &b = *n.children[1];
        bool logical = n.text == "&&" || n.text == "||";
        if (logical) {
            int x = predicate(a), y = predicate(b);
            return step(n.text == "&&" ? Op::Both : Op::Either, x, y);
        }
        bool bools = predicateNode(a) && predicateNode(b);
        if (bools && ((a.text == "&&" || a.text == "||") || (b.text == "&&" || b.text == "||")))
            return -1;
        int x = bools ? predicate(a) : expression(a);
        int y = bools ? predicate(b) : expression(b);
        if (n.text == "<")
            return step(Op::Lt, x, y);
        if (n.text == ">")
            return step(Op::Gt, x, y);
        if (n.text == "<=")
            return step(Op::Le, x, y);
        if (n.text == ">=")
            return step(Op::Ge, x, y);
        return step(n.text == "==" || n.text == "===" ? Op::Eq : Op::Ne, x, y);
    }
    int address(const Node &n) {
        if (n.kind != K::Member)
            return -1;
        int array = binding(*n.children[0], Role::Array);
        if (array < 0)
            return -1;
        const Node *key = n.children[1].get();
        int off = 0;
        if (key->kind == K::Binary && (key->text == "+" || key->text == "-")) {
            auto &v = *key->children[1];
            if (v.kind != K::Number || !(std::abs(v.number()) <= INT32_MAX / 2) ||
                v.number() != std::trunc(v.number()))
                return -1;
            off = (key->text == "+" ? 1 : -1) * int(v.number());
            key = key->children[0].get();
        }
        int c;
        if (key->kind == K::Update)
            c = update(*key, off);
        else {
            c = binding(*key, Role::Cursor);
            if (c >= 0)
                off += plan.regs[c].stride;
        }
        if (c < 0 || plan.addresses.size() >= IndexedLoop::capacity)
            return -1;
        for (int i = 0; i < int(plan.addresses.size()); ++i) {
            auto a = plan.addresses[i];
            if (a.array == array && a.cursor == c && a.offset == off)
                return i;
        }
        plan.addresses.push_back({array, c, off});
        return int(plan.addresses.size()) - 1;
    }
    int step(Op op, int a, int b = 0) {
        if (a < 0 || b < 0)
            return -1;
        int out = append({Role::Temporary});
        if (out >= 0)
            plan.steps.push_back({op, out, a, b});
        return out;
    }
    int calc(std::string_view sign, int a, int b) {
        if (sign == "+")
            return step(Op::Add, a, b);
        if (sign == "-")
            return step(Op::Sub, a, b);
        if (sign == "*")
            return step(Op::Mul, a, b);
        if (sign == "/")
            return step(Op::Div, a, b);
        if (sign == "%")
            return step(Op::Mod, a, b);
        if (sign == "&")
            return step(Op::And, a, b);
        if (sign == "|")
            return step(Op::Or, a, b);
        if (sign == "^")
            return step(Op::Xor, a, b);
        if (sign == "<<")
            return step(Op::Shl, a, b);
        if (sign == ">>")
            return step(Op::Shr, a, b);
        if (sign == ">>>")
            return step(Op::Ushr, a, b);
        return -1;
    }
    // Collapse two shifted, masked fields of the same numeric binding.
    // Keep masks in output coordinates so truncation takes place only once.
    const Node *bitPiece(const Node &n, IndexedLoop::BitPiece &piece) {
        if (n.kind == K::Name)
            return &n;
        if (n.kind != K::Binary || (n.text != "&" && n.text != "<<" && n.text != ">>>"))
            return nullptr;
        const auto &rhs = *n.children[1];
        if (rhs.kind != K::Number || rhs.number() < 0 || rhs.number() > UINT32_MAX ||
            rhs.number() != std::trunc(rhs.number()))
            return nullptr;
        const auto *base = bitPiece(*n.children[0], piece);
        uint32_t literal = uint32_t(rhs.number());
        if (n.text == "&")
            piece.mask &= literal;
        else {
            if (piece.shift)
                return nullptr;
            int amount = int(literal & 31);
            piece.shift = n.text == "<<" ? amount : -amount;
            piece.mask = n.text == "<<" ? piece.mask << amount : piece.mask >> amount;
        }
        return base;
    }
    int expression(const Node &n) {
        if (n.kind == K::Number)
            return number(n.number());
        if (n.kind == K::Name) {
            auto loc = resolve(n.text, false);
            if (loc && loc->depth == plan.regs[plan.index].location.depth &&
                loc->slot == plan.regs[plan.index].location.slot)
                return step(Op::Index, plan.index);
            int i = binding(n, Role::Scalar);
            if (i >= 0 && !plan.regs[i].written)
                plan.regs[i].needsInput = true;
            return i;
        }
        if (n.kind == K::Conditional && sideEffectFree(n)) {
            int cond = predicate(*n.children[0]), yes = expression(*n.children[1]),
                no = expression(*n.children[2]);
            int result = step(Op::Pick, cond, yes);
            if (result < 0 || no < 0)
                return -1;
            plan.steps.back().c = no;
            plan.conditional = true;
            return result;
        }
        if (n.kind == K::Unary && n.text == "-")
            return step(Op::Neg, expression(*n.children[0]));
        if (n.kind == K::Member) {
            if (affine(n))
                return step(Op::Load, address(n));
            plan.indirect = true;
            int arr = binding(*n.children[0], Role::Array), key = expression(*n.children[1]);
            return step(Op::Gather, arr, key);
        }
        if (n.kind == K::Binary) {
            if (n.text == "|") {
                IndexedLoop::BitMix mix;
                auto *left = bitPiece(*n.children[0], mix.left);
                auto *right = bitPiece(*n.children[1], mix.right);
                if (left && right && left->text == right->text) {
                    int id = int(plan.bitMixes.size());
                    plan.bitMixes.push_back(mix);
                    int reg = step(Op::BitMix, expression(*left));
                    if (reg >= 0)
                        plan.steps.back().c = id;
                    return reg;
                }
            }
            int a = expression(*n.children[0]);
            const auto &right = *n.children[1];
            if (numberSum && n.text == "%" && right.kind == K::Member && !right.optional &&
                right.children[1]->kind == K::String && right.children[1]->text == "length") {
                int array = binding(*right.children[0], Role::Array);
                if (array < 0)
                    return -1;
                plan.regs[array].needsInput = true;
                return step(Op::Mod, a, array);
            }
            int b = expression(right);
            return calc(n.text, a, b);
        }
        return -1;
    }
    // Preserve the operand order of a numeric read combined with a loop
    // invariant. A named length is validated on the receiver in the VM.
    int projectedSum(const Node &rhs) {
        const bool left = rhs.children[0]->kind == K::Call;
        const auto &call = *rhs.children[left ? 0 : 1];
        const auto &other = *rhs.children[left ? 1 : 0];
        if (converts || call.optional || call.children.size() != 2 || call.children[1]->kind != K::Member ||
            binding(*call.children[0], Role::Converter) < 0)
            return -1;
        int input;
        if (other.kind == K::Member && !other.optional && other.children[1]->kind == K::String &&
            other.children[1]->text == "length") {
            input = binding(*other.children[0], Role::Array);
        } else
            input = other.kind == K::Number ? number(other.number()) : binding(other, Role::Scalar);
        if (input < 0)
            return -1;
        plan.regs[input].needsInput = true;
        converts = numberSum = true;
        const int value = expression(*call.children[1]);
        if (value < 0)
            return -1;
        auto op = rhs.text == "+" ? Op::Add : rhs.text == "-" ? Op::Sub : rhs.text == "*" ? Op::Mul : Op::Div;
        projection = IndexedLoop::Step{op, value, left ? value : input, left ? input : value};
        return value;
    }
    int assign(const Node &n) {
        if (n.kind != K::Assign)
            return expression(n);
        auto &lhs = *n.children[0], &rhs = *n.children[1];
        bool indexed = lhs.kind == K::Member;
        bool indirect = indexed && !affine(lhs);
        int key = -1;
        int dest = indirect  ? binding(*lhs.children[0], Role::Array)
                   : indexed ? address(lhs)
                             : binding(lhs, Role::Scalar, true);
        if (indirect) {
            plan.indirect = true;
            key = step(Op::Copy, expression(*lhs.children[1]));
            if (key < 0)
                return -1;
        }
        if (dest < 0 || (!indexed && dest == plan.bound))
            return -1;
        int previous = -1;
        if (n.text != "=") {
            if (n.text.size() != 2 || n.text[1] != '=')
                return -1;
            if (!indexed && !plan.regs[dest].written)
                plan.regs[dest].needsInput = true;
            // Guarded numeric reads cannot change a scalar on a pure RHS.
            // Keep a snapshot for nested assignments and other effects.
            if (indexed)
                previous = indirect ? step(Op::Gather, dest, key) : step(Op::Load, dest);
            else
                previous = sideEffectFree(rhs) ? dest : step(Op::Copy, dest);
            if (previous < 0)
                return -1;
        }
        int v;
        const bool call = rhs.kind == K::Call && !rhs.optional && rhs.children.size() == 2;
        const bool sum = !indexed && n.text == "+=" && call && rhs.children[1]->kind == K::Member;
        if (call && ((indexed && n.text == "=") || sum)) {
            // Only the final store or addition can consume a conversion.
            // The VM checks the callee even when called through an alias.
            if (converts || binding(*rhs.children[0], Role::Converter) < 0)
                return -1;
            converts = true;
            numberSum = sum;
            v = expression(*rhs.children[1]);
        } else if (!indexed && n.text == "+=" && rhs.kind == K::Binary &&
                   (rhs.text == "+" || rhs.text == "-" || rhs.text == "*" || rhs.text == "/") &&
                   (rhs.children[0]->kind == K::Call || rhs.children[1]->kind == K::Call))
            v = projectedSum(rhs);
        else
            v = assign(rhs);
        if (v < 0)
            return -1;
        if (previous >= 0)
            v = calc(n.text.substr(0, 1), previous, v);
        if (v < 0)
            return -1;
        if (!indexed)
            plan.regs[dest].written = true;
        plan.steps.push_back({indirect ? Op::Scatter : indexed ? Op::Store : Op::Copy, dest, v, key});
        return v;
    }
    // Evaluate pure offset and value expressions in groups. Keep the byte
    // operations at the end of the plan, in source order, so overlapping
    // writes and reads from the same view can run one iteration at a time.
    bool accessBytes(const Node &call, const Node *accumulator, const Node *convert) {
        const bool reading = accumulator != nullptr;
        const size_t arity = reading ? 2 : 3;
        if ((!viewStore && !plan.steps.empty()) || viewSum || (viewStore && !reading) ||
            call.optional || (call.children.size() != arity && call.children.size() != arity + 1))
            return false;
        const auto &method = *call.children[0];
        if (method.kind != K::Member || method.optional || method.children[1]->kind != K::String)
            return false;
        auto name = method.children[1]->text;
        if (!name.starts_with(reading ? "get" : "set"))
            return false;
        name.remove_prefix(3);
        size_t format = 0;
        while (format < dataFormats.size() && name != dataFormats[format].name)
            ++format;
        if (format == dataFormats.size())
            return false;
        bool little = false;
        if (call.children.size() > arity) {
            if (call.children[arity]->kind != K::Bool)
                return false;
            little = call.children[arity]->text == "true";
        }
        int view = binding(*method.children[0], Role::DataView);
        if (view < 0 || (viewStore && (view != viewStore->out || int(format) != viewStore->c ||
                                     little != littleEndian)))
            return false;
        littleEndian = little;
        int index = expression(*call.children[1]);
        if (index < 0)
            return false;
        if (reading) {
            if (convert && binding(*convert, Role::Number) < 0)
                return false;
            if (!convert && format >= size_t(DataFormat::BigInt64))
                return false;
            int sum = binding(*accumulator, Role::Scalar, true);
            if (sum < 0 || sum == plan.bound || plan.regs[sum].needsInput || plan.regs[sum].written)
                return false;
            plan.regs[sum].needsInput = plan.regs[sum].written = true;
            viewSum = IndexedLoop::Step{Op::Gather, sum, view, index, int(format)};
        } else {
            const auto *value = call.children[2].get();
            if (value->kind == K::Call && !value->optional && value->children.size() == 2) {
                if (binding(*value->children[0], Role::Converter) < 0)
                    return false;
                converts = true;
                value = value->children[1].get();
            }
            int data = expression(*value);
            if (data < 0)
                return false;
            viewStore = IndexedLoop::Step{Op::Scatter, view, data, index, int(format)};
        }
        return plan.addresses.empty() && !plan.indirect && !plan.conditional;
    }
    bool statement(const Node &n, bool guarded = false) {
        if (viewSum || (viewStore && n.kind != K::Expr))
            return false;
        if (n.kind == K::If && n.children.size() == 2 && sideEffectFree(*n.children[0])) {
            int cond = predicate(*n.children[0]);
            if (cond < 0)
                return false;
            plan.conditional = true;
            size_t branch = plan.steps.size();
            plan.steps.push_back({Op::Unless, 0, cond, 0});
            if (!statement(*n.children[1], true))
                return false;
            plan.steps[branch].b = int(plan.steps.size() - branch - 1);
            return true;
        }
        if (n.kind == K::Block)
            return std::all_of(n.children.begin(), n.children.end(),
                               [&](auto &c) { return statement(*c, guarded); });
        if (n.kind == K::Var) {
            for (auto &v : n.children) {
                if (v->details().pattern)
                    return false;
                if (v->children.empty())
                    continue;
                int reg = binding(*v, Role::Scalar, true);
                if (reg < 0 || reg == plan.bound)
                    return false;
                int value = expression(*v->children[0]);
                if (value < 0)
                    return false;
                plan.regs[reg].written = true;
                plan.steps.push_back({Op::Copy, reg, value, 0});
            }
            return true;
        }
        if (n.kind != K::Expr)
            return false;
        auto &e = *n.children[0];
        if (e.kind == K::Call)
            return !guarded && accessBytes(e, nullptr, nullptr);
        if (!guarded && e.kind == K::Assign && e.text == "+=" && e.children[1]->kind == K::Call) {
            auto *call = e.children[1].get();
            const Node *convert = nullptr;
            if (!call->optional && call->children.size() == 2 && call->children[1]->kind == K::Call) {
                convert = call->children[0].get();
                call = call->children[1].get();
            }
            if (call->children[0]->kind == K::Member)
                return accessBytes(*call, e.children[0].get(), convert);
        }
        if (viewStore)
            return false;
        if (e.kind == K::Update) {
            if (guarded) {
                int r = binding(*e.children[0], Role::Scalar, true);
                if (r < 0 || r == plan.bound)
                    return false;
                plan.regs[r].needsInput = plan.regs[r].written = true;
                plan.steps.push_back({e.text == "++" ? Op::Add : Op::Sub, r, r, number(1)});
                return true;
            }
            int off = 0;
            return update(e, off) >= 0;
        }
        if (e.kind != K::Assign || assign(e) < 0)
            return false;
        // The value of an expression statement is discarded. Its final
        // temporary can therefore be written directly to the assigned local.
        if (plan.steps.size() >= 2) {
            auto last = plan.steps.back();
            auto &prev = plan.steps[plan.steps.size() - 2];
            if (last.op == Op::Copy && plan.regs[last.a].role == Role::Temporary && prev.out == last.a &&
                prev.op != Op::Store && prev.op != Op::Scatter && prev.op != Op::Unless) {
                prev.out = last.out;
                plan.steps.pop_back();
            }
        }
        return true;
    }

  public:
    explicit Lowering(const ResolveLocal &resolve) : resolve(resolve) {}
    std::optional<IndexedLoop> build(const Node &n) {
        plan.descending = n.kind == K::While;
        auto &test = *n.children[plan.descending ? 0 : 1];
        if (test.kind != K::Binary)
            return {};
        auto &left = *test.children[0];
        if (plan.descending) {
            if ((test.text != ">" && test.text != ">=") || left.kind != K::Update || left.text != "--" ||
                left.postfix)
                return {};
            plan.index = binding(*left.children[0], Role::Cursor, true);
        } else {
            auto &inc = *n.children[2];
            if ((test.text != "<" && test.text != "<=") || left.kind != K::Name ||
                inc.kind != K::Update || inc.text != "++" || inc.children[0]->kind != K::Name ||
                inc.children[0]->text != left.text)
                return {};
            plan.index = binding(*inc.children[0], Role::Cursor, true);
        }
        auto &bound = *test.children[1];
        if (bound.kind == K::Member && !bound.optional && bound.children[1]->kind == K::String &&
            bound.children[1]->text == "length")
            plan.bound = binding(*bound.children[0], Role::Array);
        else
            plan.bound = bound.kind == K::Number ? number(bound.number()) : binding(bound, Role::Scalar);
        plan.inclusive = test.text.size() == 2;
        if (plan.index < 0 || plan.bound < 0 || !statement(*n.children[plan.descending ? 1 : 3]) ||
            (plan.addresses.empty() && !plan.indirect && !viewStore && !viewSum))
            return {};
        auto &index = plan.regs[plan.index];
        index.stride = plan.descending ? -1 : 1;
        index.written = true;
        plan.regs[plan.bound].needsInput = true;
        if (plan.conditional) {
            for (auto &r : plan.regs) {
                if (r.role == Role::Scalar && r.written)
                    r.needsInput = true;
                if (r.role == Role::Cursor && &r != &index && r.written)
                    return {};
            }
        }
        if (!plan.conditional && !plan.indirect && !numberSum && !viewStore && !viewSum)
            simplify(plan);
        bool hasBits = false;
        plan.wordReduction = std::all_of(plan.steps.begin(), plan.steps.end(),
                                         [&](auto s) {
                                             switch (s.op) {
                                             case Op::And:
                                             case Op::Or:
                                             case Op::Xor:
                                             case Op::Shl:
                                             case Op::Shr:
                                             case Op::Ushr:
                                             case Op::BitMix:
                                             case Op::Mod:
                                                 hasBits = true;
                                                 return true;
                                             case Op::Copy:
                                             case Op::Add:
                                             case Op::Sub:
                                             case Op::Load:
                                             case Op::AddElement:
                                                 return true;
                                             default:
                                                 return false;
                                             }
                                         }) &&
                             hasBits;
        for (auto &s : plan.steps) {
            if (s.op == Op::Store)
                plan.regs[plan.addresses[s.out].array].storesElements = true;
            if (s.op == Op::Scatter)
                plan.regs[s.out].storesElements = true;
            if (s.op < Op::And || s.op > Op::Ushr || plan.regs[s.b].role != Role::Literal)
                continue;
            double v = plan.regs[s.b].literal;
            if (v < INT32_MIN || v > INT32_MAX || std::trunc(v) != v)
                continue;
            s.op = Op(int(Op::AndImm) + int(s.op) - int(Op::And));
            s.c = int32_t(v);
        }
        if (viewStore || viewSum) {
            using Batch = IndexedLoop::Batch;
            auto kind = littleEndian ? Batch::LittleEndianStore : Batch::BigEndianStore;
            const auto end = plan.steps.size();
            if (viewStore)
                plan.steps.push_back(*viewStore);
            if (viewSum) {
                if (viewStore)
                    kind = littleEndian ? Batch::LittleEndianUpdate : Batch::BigEndianUpdate;
                else
                    kind = littleEndian ? Batch::LittleEndianSum : Batch::BigEndianSum;
                plan.steps.push_back(*viewSum);
            }
            plan.batch = Batch{kind, 0, end};
            return std::move(plan);
        }
        if (converts) {
            plan.batch = batchPlan(plan, numberSum);
            if (!plan.batch)
                return {};
            auto &batch = *plan.batch;
            if (numberSum) {
                using Batch = IndexedLoop::Batch;
                const bool direct = batch.kind == Batch::Sum && batch.condition < 0 && batch.end == batch.first + 1 &&
                                    plan.steps[batch.first].op == Op::Load &&
                                    plan.steps[batch.first].out == plan.steps.back().b;
                if (!direct && batch.kind != Batch::MaskedSum)
                    return {};
                if (projection) {
                    auto &op = *projection;
                    if (op.out != plan.steps.back().b || plan.regs[op.out].role != Role::Temporary ||
                        plan.regs[op.a].written || plan.regs[op.b].written)
                        return {};
                    plan.steps.insert(plan.steps.begin() + batch.end, op);
                }
                batch.kind = Batch::NumberSum;
            } else if (batch.kind != IndexedLoop::Batch::Store && batch.kind != IndexedLoop::Batch::Scatter)
                return {};
            return std::move(plan);
        }
        plan.indirectUpdate = indirectUpdate(plan);
        plan.elementMap = elementMap(plan);
        plan.scan = numericScan(plan);
        plan.conditionalScan = conditionalScan(plan);
        if (!plan.elementMap && !plan.scan)
            plan.wordMap = wordMap(plan);
        if (!plan.elementMap && !plan.scan && !plan.conditionalScan && !plan.indirectUpdate && !plan.wordMap) {
            plan.batch = batchPlan(plan);
            if (!plan.batch && !plan.conditional && !plan.indirect && !plan.wordReduction)
                combineWordSplits(plan);
        }
        return std::move(plan);
    }
};
} // namespace
std::optional<IndexedLoop> compileIndexedLoop(const Node &n, const ResolveLocal &resolve) {
    return Lowering(resolve).build(n);
}
} // namespace rockjs
