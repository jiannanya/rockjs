#include "compiler/numeric_loop.hpp"
#include "compiler/bigint_width_call.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
namespace rockjs {
namespace {
using S = NumericLoop::Source;
using Op = NumericLoop::Op;
using K = Kind;
class Builder {
    const ResolveLocal &resolve;
    NumericLoop plan{};
    int operand(NumericLoop::Operand input, bool write) {
        for (size_t i = 0; i < plan.operands.size(); ++i) {
            auto &p = plan.operands[i];
            if (p.source == input.source && p.local.depth == input.local.depth &&
                p.local.slot == input.local.slot && p.key == input.key && p.index == input.index &&
                std::bit_cast<uint64_t>(p.number) == std::bit_cast<uint64_t>(input.number)) {
                p.read |= !write;
                p.written |= write;
                return int(i);
            }
        }
        if (plan.operands.size() >= NumericLoop::maxRegisters)
            return -1;
        input.read = !write;
        input.written = write;
        plan.operands.push_back(std::move(input));
        return int(plan.operands.size() - 1);
    }
    int place(const Node &node, bool write = false) {
        if (node.kind == K::Number && !write) {
            NumericLoop::Operand p{S::Constant};
            p.number = node.number();
            return operand(std::move(p), false);
        }
        if (node.kind == K::Name) {
            auto loc = resolve(node.text, write);
            return loc ? operand({S::Local, *loc}, write) : -1;
        }
        if (node.kind != K::Member || node.children[0]->kind != K::Name)
            return -1;
        auto loc = resolve(node.children[0]->text, false);
        if (!loc)
            return -1;
        auto &key = *node.children[1];
        if (key.kind == K::String)
            return operand({S::Property, *loc, std::string(key.text)}, write);
        if (key.kind == K::Number && key.number() >= 0 && key.number() < UINT32_MAX &&
            std::trunc(key.number()) == key.number())
            return operand({S::Element, *loc, {}, uint32_t(key.number())}, write);
        return -1;
    }
    static std::optional<Op> operation(std::string_view s) {
        if (s == "+")
            return Op::Add;
        if (s == "-")
            return Op::Subtract;
        if (s == "*")
            return Op::Multiply;
        if (s == "/")
            return Op::Divide;
        if (s == "%")
            return Op::Remainder;
        if (s == "&")
            return Op::BitAnd;
        if (s == "|")
            return Op::BitOr;
        if (s == "^")
            return Op::BitXor;
        return {};
    }
    bool closureUpdates(const Node &body, std::string_view index) {
        const Node *first = nullptr;
        auto accept = [&](const Node &stmt) {
            if (stmt.kind != K::Expr)
                return false;
            auto &e = *stmt.children[0];
            if (e.kind != K::Call || e.children[0]->kind != K::Name || e.children[0]->text == "eval")
                return false;
            if (first && first->text != e.children[0]->text)
                return false;
            first = e.children[0].get();
            for (size_t i = 1; i < e.children.size(); ++i) {
                const auto &arg = *e.children[i];
                if (arg.kind != K::Number && arg.kind != K::Bool && arg.kind != K::Null &&
                    arg.kind != K::String && (arg.kind != K::Name || arg.text != index))
                    return false;
            }
            return true;
        };
        if (body.kind == K::Block) {
            if (body.children.empty() || body.children.size() > 32 ||
                !std::all_of(body.children.begin(), body.children.end(),
                             [&](auto &s) { return accept(*s); }))
                return false;
            plan.callsPerIteration = unsigned(body.children.size());
        } else {
            if (!accept(body))
                return false;
            plan.callsPerIteration = 1;
        }
        plan.base = place(*first);
        if (plan.base < 0)
            return false;
        plan.stream = NumericLoop::Stream::ClosureUpdates;
        return true;
    }
    static const Node *methodReceiver(const Node &call, std::string_view name) {
        if (call.kind != K::Call || call.optional || call.children.size() != 2)
            return nullptr;
        const auto &member = *call.children.front();
        if (member.kind != K::Member || member.optional || member.children[0]->kind != K::Name ||
            member.children[1]->kind != K::String || member.children[1]->text != name)
            return nullptr;
        return member.children[0].get();
    }
    bool nullRecordStream(const Node &body) {
        const auto &statements = body.children;
        if (statements.size() < 4 || statements.size() > 10)
            return false;
        const auto &declaration = *statements.front();
        if ((declaration.kind != K::Const && declaration.kind != K::Let) ||
            declaration.resource != ResourceKind::None || declaration.children.size() != 1)
            return false;
        const auto &binding = *declaration.children.front();
        if (binding.details().pattern || binding.children.size() != 1)
            return false;
        const auto &create = *binding.children.front();
        const auto *factory = methodReceiver(create, "create");
        if (!factory || factory->text == binding.text || create.children[1]->kind != K::Null)
            return false;
        auto factoryBinding = resolve(factory->text, false);
        if (!factoryBinding)
            return false;
        const auto &last = *statements.back();
        if (last.kind != K::Expr || !last.details().labels.empty())
            return false;
        const auto &push = *last.children.front();
        const auto *target = methodReceiver(push, "push");
        if (!target || target->text == binding.text || push.children[1]->kind != K::Name ||
            push.children[1]->text != binding.text)
            return false;
        const int base = place(*target);
        if (base < 0 || base == plan.index)
            return false;
        auto record = std::make_shared<NumericLoop::NullRecord>();
        record->factory = *factoryBinding;
        for (size_t i = 1; i + 1 < statements.size(); ++i) {
            const auto &statement = *statements[i];
            if (statement.kind != K::Expr || !statement.details().labels.empty())
                return false;
            const auto &assign = *statement.children.front();
            if (assign.kind != K::Assign || assign.text != "=")
                return false;
            const auto &field = *assign.children[0];
            if (field.kind != K::Member || field.children[0]->kind != K::Name ||
                field.children[0]->text != binding.text || field.children[1]->kind != K::String)
                return false;
            const auto &name = field.children[1]->text;
            if (std::find(plan.fieldNames.begin(), plan.fieldNames.end(), name) != plan.fieldNames.end())
                return false;
            auto *value = assign.children[1].get();
            NumericLoop::NullRecord::Field adjustment;
            if (value->kind == K::Binary && (value->text == "+" || value->text == "-") &&
                value->children[1]->kind == K::Number) {
                adjustment = {value->text == "+" ? Op::Add : Op::Subtract, value->children[1]->number()};
                value = value->children[0].get();
            }
            if (value->kind != K::Number && (value->kind != K::Name || value->text == binding.text))
                return false;
            const int operand = place(*value);
            if (operand < 0)
                return false;
            plan.fieldNames.emplace_back(name);
            plan.fieldOperands.push_back(operand);
            record->fields.push_back(adjustment);
        }
        plan.base = base;
        plan.value = plan.index;
        plan.stream = NumericLoop::Stream::Push;
        plan.fill = NumericLoop::Fill::Object;
        plan.nullRecord = std::move(record);
        return true;
    }
    bool bigIntSequence(const Node &value, std::string_view index, int &offset) {
        auto inductionCall = [&](const Node &n) {
            return n.kind == K::Call && !n.optional && n.children.size() == 2 &&
                   n.children[0]->kind == K::Name && n.children[0]->text != "eval" &&
                   n.children[1]->kind == K::Name && n.children[1]->text == index;
        };
        const Node *conversion = &value;
        if (value.kind == K::Binary && value.text == "+") {
            const Node *fixed = value.children[0].get();
            conversion = value.children[1].get();
            if (inductionCall(*fixed))
                std::swap(fixed, conversion);
            if (fixed->kind != K::Name || fixed->text == index)
                return false;
            offset = place(*fixed);
            if (offset < 0)
                return false;
        }
        if (!inductionCall(*conversion))
            return false;
        plan.sequenceConverter = place(*conversion->children[0]);
        if (plan.sequenceConverter < 0)
            return false;
        plan.fill = NumericLoop::Fill::BigIntSequence;
        return true;
    }
    bool indexExpression(const Node &value, std::string_view index) {
        NumericLoop::IndexExpression projection;
        const Node *input = &value;
        if (value.kind == K::Binary && value.text != "%") {
            auto op = operation(value.text);
            const auto &argument = *value.children[1];
            if (!op || NumericLoop::bitwise(*op) || argument.kind != K::Number)
                return false;
            projection.operation = *op;
            projection.argument = argument.number();
            input = value.children[0].get();
        }
        if (input->kind == K::Binary && input->text == "%") {
            const auto &divisor = *input->children[1];
            if (divisor.kind != K::Number)
                return false;
            const double number = divisor.number();
            if (!(number >= 1 && number <= UINT32_MAX && number == std::trunc(number)))
                return false;
            projection.period = uint32_t(number);
            input = input->children[0].get();
        }
        if (input->kind != K::Name || input->text != index)
            return false;
        plan.indexFill = projection;
        plan.fill = NumericLoop::Fill::IndexExpression;
        return true;
    }
    // Leave non-cyclic gathers to the indexed loop compiler. For a short
    // cycle we can validate the selected data once and replay the additions.
    bool gatherSum(const Node &expression, std::string_view index) {
        if (expression.kind != K::Member || expression.optional ||
            expression.children[0]->kind != K::Name)
            return false;
        const auto &keys = *expression.children[1];
        if (keys.kind != K::Member || keys.optional || keys.children[0]->kind != K::Name)
            return false;
        const auto &cursor = *keys.children[1];
        if (cursor.kind != K::Binary || cursor.text != "%" || cursor.children[0]->kind != K::Name ||
            cursor.children[0]->text != index)
            return false;
        const auto &period = *cursor.children[1];
        if (period.kind != K::Number ||
            !(period.number() >= 1 && period.number() <= NumericLoop::maxRegisters) ||
            period.number() != std::trunc(period.number()))
            return false;
        plan.indexFill.period = uint32_t(period.number());
        const int input = place(*keys.children[0]);
        if (input < 0)
            return false;
        plan.fieldOperands.push_back(input);
        return true;
    }
    // A counted loop with one ordered array operation can run directly over dense storage.
    bool stream(const Node &body, std::string_view index) {
        const Node *stmt = &body;
        while (stmt->kind == K::Block && stmt->children.size() == 1)
            stmt = stmt->children[0].get();
        if (stmt->kind == K::Block)
            return plan.stride == 1 && nullRecordStream(*stmt);
        if (stmt->kind != K::Expr)
            return false;
        auto &expr = *stmt->children[0];
        auto indexed = [&](const Node &n) {
            return n.kind == K::Member && n.children[0]->kind == K::Name &&
                   n.children[1]->kind == K::Name && n.children[1]->text == index;
        };
        auto method = [](const Node &n, const char *name, size_t arity) {
            if (n.kind != K::Call || n.optional || n.children.size() != arity + 1)
                return false;
            auto &fn = *n.children[0];
            return fn.kind == K::Member && !fn.optional && fn.children[0]->kind == K::Name &&
                   fn.children[1]->kind == K::String && fn.children[1]->text == name;
        };
        using Stream = NumericLoop::Stream;
        const Node *base = nullptr;
        const Node *value = nullptr;
        Stream op = Stream::None;
        if (method(expr, "push", 1)) {
            op = Stream::Push;
            base = expr.children[0]->children[0].get();
            value = expr.children[1].get();
            if (method(*value, "shift", 0) && value->children[0]->children[0]->text == base->text) {
                plan.base = place(*base);
                plan.stream = Stream::Rotate;
                return plan.base >= 0;
            }
        } else if (expr.kind == K::Assign) {
            auto &l = *expr.children[0];
            auto &r = *expr.children[1];
            if (expr.text == "=" && indexed(l)) {
                op = Stream::Store;
                base = l.children[0].get();
                value = &r;
            } else if (expr.text == "+=" && l.kind == K::Name) {
                if (indexed(r)) {
                    op = Stream::Sum;
                    base = r.children[0].get();
                } else if (gatherSum(r, index)) {
                    op = Stream::GatherSum;
                    base = r.children[0].get();
                } else if (method(r, "pop", 0)) {
                    op = Stream::PopSum;
                    base = r.children[0]->children[0].get();
                }
                value = &l;
            }
        }
        if (!base || !value)
            return false;
        bool sum = op == Stream::Sum || op == Stream::PopSum || op == Stream::GatherSum;
        int v = plan.index, b = place(*base);
        if (value->kind == K::Number || value->kind == K::Name)
            v = place(*value, sum);
        else if (!sum && value->kind == K::Null)
            plan.fill = NumericLoop::Fill::Null;
        else if (!sum && value->kind == K::Bool) {
            plan.fill = NumericLoop::Fill::Boolean;
            plan.boolean = value->text == "true";
        } else if (!sum && value->kind == K::Object && !value->children.empty() &&
                   value->children.size() <= 8) {
            for (const auto &p : value->children) {
                if (p->kind != K::Property || !p->text.empty() || p->children[0]->kind != K::String)
                    return false;
                auto &name = p->children[0]->text;
                auto &rhs = *p->children[1];
                if ((rhs.kind != K::Name && rhs.kind != K::Number) ||
                    std::find(plan.fieldNames.begin(), plan.fieldNames.end(), name) !=
                        plan.fieldNames.end())
                    return false;
                int input = place(rhs);
                if (input < 0)
                    return false;
                plan.fieldNames.emplace_back(name);
                plan.fieldOperands.push_back(input);
            }
            plan.fill = NumericLoop::Fill::Object;
        } else {
            if (plan.stride != 1 || (op != Stream::Store && op != Stream::Push))
                return false;
            if (!indexExpression(*value, index) &&
                (op != Stream::Push || !bigIntSequence(*value, index, v)))
                return false;
        }
        if (v < 0 || b < 0 || (sum && (v == plan.index || v == plan.limit)))
            return false;
        plan.base = b;
        plan.value = v;
        plan.stream = op;
        return true;
    }
    std::vector<int> reusableCalls;
    int widthConversion(const BigIntWidthCall &call) {
        auto bounded = [](const Node &value, double maximum) {
            return value.kind == K::Number && value.number() >= 0 && value.number() <= maximum;
        };
        const auto &width = call.width;
        const bool masked = width.kind == K::Binary && width.text == "&" &&
                            (bounded(*width.children[0], 63) || bounded(*width.children[1], 63));
        if ((!bounded(width, 64) && !masked) || call.input.kind != K::Name)
            return -1;
        auto number = resolve(call.number.text, false);
        auto receiver = resolve(call.receiver.text, false);
        auto input = resolve(call.input.text, false);
        if (!number || !receiver || !input)
            return -1;
        int count = expression(width);
        if (count < 0 || plan.operands.size() >= NumericLoop::maxRegisters)
            return -1;
        int out = int(plan.operands.size());
        int id = int(plan.conversions.size());
        plan.operands.push_back({S::Temporary});
        plan.conversions.push_back({*number, *receiver, *input, call.signedResult});
        plan.steps.push_back({Op::BigIntWidth, out, count, id});
        return out;
    }
    int expression(const Node &n) {
        if (auto conversion = matchBigIntWidthCall(n))
            return widthConversion(*conversion);
        if (n.kind == K::Call)
            return callExpression(n);
        if (n.kind == K::Member && n.children[0]->kind == K::Name && n.children[1]->kind == K::Name) {
            auto base = resolve(n.children[0]->text, false);
            auto key = resolve(n.children[1]->text, false);
            if (!base || !key || key->depth < 0 || key->depth != base->depth || key->slot < 0)
                return -1;
            const auto &index = plan.operands[plan.index].local;
            if (key->depth == index.depth && key->slot == index.slot)
                return -1;
            return operand({S::Computed, *base, {}, uint32_t(key->slot)}, false);
        }
        if (n.kind != K::Binary)
            return place(n);
        auto op = operation(n.text);
        if (!op)
            return -1;
        auto a = expression(*n.children[0]);
        auto b = expression(*n.children[1]);
        if (a < 0 || b < 0 || plan.operands.size() >= NumericLoop::maxRegisters)
            return -1;
        const auto &right = plan.operands[b];
        if (*op == Op::Remainder && a == plan.index && right.source == S::Constant &&
            right.number != 0 && std::abs(right.number) <= 0x1p52 && std::trunc(right.number) == right.number)
            op = Op::IndexRemainder;
        int dest = int(plan.operands.size());
        plan.operands.push_back({S::Temporary});
        plan.steps.push_back({*op, dest, a, b});
        return dest;
    }
    int callExpression(const Node &n) {
        auto *target = n.children[0].get();
        std::optional<BasicMath> math;
        if (target->kind == K::Member && target->children[1]->kind == K::String) {
            auto name = std::find(basicMathNames.begin(), basicMathNames.end(), target->children[1]->text);
            if (name == basicMathNames.end())
                return -1;
            math = BasicMath(name - basicMathNames.begin());
            if (n.children.size() != (*math <= BasicMath::Sqrt ? 2 : 3))
                return -1;
            target = target->children[0].get();
        }
        if (target->kind != K::Name || (!math && target->text == "eval"))
            return -1;
        auto callee = resolve(target->text, false);
        if (!callee)
            return -1;
        std::vector<int> args;
        for (size_t i = 1; i < n.children.size(); ++i) {
            int a = expression(*n.children[i]);
            if (a < 0)
                return -1;
            args.push_back(a);
        }
        for (int id : reusableCalls) {
            auto &c = plan.calls[id];
            if (c.callee.depth == callee->depth && c.callee.slot == callee->slot &&
                c.math == math && c.arguments == args)
                return c.result;
        }
        if (plan.operands.size() >= NumericLoop::maxRegisters)
            return -1;
        int dest = int(plan.operands.size()), id = int(plan.calls.size());
        plan.operands.push_back({S::Temporary});
        plan.calls.push_back({*callee, std::move(args), dest, math});
        reusableCalls.push_back(id);
        plan.steps.push_back({Op::Call, dest, id, 0});
        return dest;
    }
    bool statement(const Node &n) {
        if (n.kind == K::Block)
            return std::all_of(n.children.begin(), n.children.end(),
                               [&](auto &child) { return statement(*child); });
        if (n.kind != K::Expr || n.children[0]->kind != K::Assign)
            return false;
        auto &assign = *n.children[0];
        int dest = place(*assign.children[0], true);
        if (dest < 0 || dest == plan.index || dest == plan.limit)
            return false;
        int rhs = expression(*assign.children[1]);
        if (rhs < 0)
            return false;
        std::erase_if(reusableCalls, [&](int id) {
            auto &args = plan.calls[id].arguments;
            return std::find(args.begin(), args.end(), dest) != args.end();
        });
        if (assign.text == "=") {
            plan.steps.push_back({Op::Copy, dest, rhs, rhs});
            return true;
        }
        auto op = operation(std::string_view(assign.text).substr(0, assign.text.size() - 1));
        if (!op)
            return false;
        plan.operands[dest].read = true;
        plan.steps.push_back({*op, dest, dest, rhs});
        return true;
    }
    bool writesBinding(Location binding) const {
        return std::any_of(plan.operands.begin(), plan.operands.end(), [&](const auto &operand) {
            return operand.source == S::Local && operand.written &&
                   operand.local.depth == binding.depth && operand.local.slot == binding.slot;
        });
    }

    // The result of shift/pop can be discarded or added to a local.
    // Resolve both occurrences of the array in the same environment.
    std::optional<NumericLoop> trimLoop(const Node &n) {
        const auto *test = n.children[0].get();
        const Node *bound = nullptr;
        if (test->kind == K::Binary && (test->text == ">" || test->text == ">=")) {
            plan.inclusive = test->text == ">=";
            bound = test->children[1].get();
            if (bound->kind != K::Number && bound->kind != K::Name)
                return {};
            test = test->children[0].get();
        }
        if (test->kind != K::Member || test->optional || test->children[0]->kind != K::Name ||
            test->children[1]->kind != K::String || test->children[1]->text != "length")
            return {};
        const auto *body = n.children[1].get();
        while (body->kind == K::Block && body->children.size() == 1)
            body = body->children[0].get();
        if (body->kind != K::Expr)
            return {};
        auto *call = body->children[0].get();
        if (call->kind == K::Assign && call->text == "+=" && call->children[0]->kind == K::Name) {
            plan.value = place(*call->children[0], true);
            if (plan.value < 0 || plan.operands[plan.value].local.depth < 0)
                return {};
            call = call->children[1].get();
        }
        if (call->kind != K::Call || call->optional || call->children.size() != 1)
            return {};
        const auto &method = *call->children[0];
        if (method.kind != K::Member || method.optional || method.children[0]->kind != K::Name ||
            method.children[0]->text != test->children[0]->text || method.children[1]->kind != K::String)
            return {};
        const auto name = method.children[1]->text;
        if (name != "shift" && name != "pop")
            return {};
        plan.base = place(*test->children[0]);
        plan.limit = bound ? place(*bound) : operand({S::Constant}, false);
        if (plan.base < 0 || plan.limit < 0 || plan.base == plan.limit || plan.value == plan.base ||
            plan.value == plan.limit)
            return {};
        plan.stream = name == "shift" ? NumericLoop::Stream::TrimFront : NumericLoop::Stream::TrimBack;
        return std::move(plan);
    }

  public:
    explicit Builder(const ResolveLocal &r) : resolve(r) {}
    std::optional<NumericLoop> build(const Node &n) {
        if (n.kind == K::While)
            return trimLoop(n);
        auto &test = *n.children[1];
        auto &step = *n.children[2];
        if (test.kind != K::Binary || (test.text != "<" && test.text != "<=") ||
            test.children[0]->kind != K::Name ||
            (step.kind != K::Update && step.kind != K::Assign) ||
            step.children[0]->kind != K::Name || step.children[0]->text != test.children[0]->text)
            return {};
        if (step.kind == K::Assign && step.text == "+=" && step.children[1]->kind == K::Number) {
            const auto stride = step.children[1]->number();
            if (stride < 1 || stride > UINT32_MAX || stride != std::trunc(stride))
                return {};
            plan.stride = uint32_t(stride);
        } else if (step.kind != K::Update || step.text != "++") {
            return {};
        }
        auto &bound = *test.children[1];
        if (bound.kind != K::Number && bound.kind != K::Name)
            return {};
        if (!resolve(step.children[0]->text, true))
            return {};
        plan.index = place(*step.children[0]);
        plan.limit = place(bound);
        if (plan.index < 0 || plan.limit < 0 || plan.index == plan.limit)
            return {};
        plan.inclusive = test.text == "<=";
        if (plan.stride > 1) {
            if (!stream(*n.children[3], step.children[0]->text) ||
                plan.stream != NumericLoop::Stream::Store ||
                plan.fill != NumericLoop::Fill::Operand || plan.value == plan.index)
                return {};
            return std::move(plan);
        }
        auto header = plan;
        if (closureUpdates(*n.children[3], step.children[0]->text) ||
            stream(*n.children[3], step.children[0]->text))
            return std::move(plan);
        plan = header;
        if (!statement(*n.children[3]) || plan.steps.empty()) {
            auto limit = bound.kind == K::Name ? resolve(bound.text, false) : std::nullopt;
            auto pure =
                compileOverwrites(*n.children[3], resolve, header.operands[header.index].local, limit);
            if (!pure)
                return {};
            header.overwrite = std::move(*pure);
            return header;
        }
        plan.polynomialDegree = bigIntPolynomialDegree(plan);
        for (const auto &operand : plan.operands) {
            if ((operand.source == S::Property || operand.source == S::Element ||
                 operand.source == S::Computed) &&
                writesBinding(operand.local))
                return {};
            if (operand.source == S::Computed &&
                writesBinding({operand.local.depth, int(operand.index)}))
                return {};
        }
        for (const auto &call : plan.calls)
            if (writesBinding(call.callee))
                return {};
        // These inputs bypass the operand table. Rebinding any of them
        // invalidates the once-per-loop method and integer guards.
        for (const auto &conversion : plan.conversions)
            if (writesBinding(conversion.input) || writesBinding(conversion.number) ||
                writesBinding(conversion.receiver))
                return {};
        if (std::any_of(plan.calls.begin(), plan.calls.end(), [](const auto &call) { return call.math.has_value(); }) &&
            std::any_of(plan.operands.begin(), plan.operands.end(), [](const auto &operand) {
                return operand.written && operand.source != S::Local;
            }))
            return {}; // An object property write could replace a guarded method.
        plan.lastOnly = std::none_of(plan.operands.begin(), plan.operands.end(),
                                     [](auto &p) { return p.written && p.read; });
        auto invariant = [&](int id, bool allowProperty = false) {
            const auto &input = plan.operands[id];
            return id != plan.index && !input.written &&
                   (input.source == S::Constant || input.source == S::Local ||
                    (allowProperty && (input.source == S::Property || input.source == S::Computed)));
        };
        if (!plan.steps.empty()) {
            const auto &sum = plan.steps.front();
            plan.repeatedAddition = sum.op == Op::Add && sum.out == sum.left && invariant(sum.right, true) &&
                                    plan.operands[sum.out].source == S::Local &&
                                    std::all_of(plan.steps.begin() + 1, plan.steps.end(), [&](const auto &step) {
                                        return step.op == Op::Add && step.out == sum.out &&
                                               step.left == sum.left && step.right == sum.right;
                                    });
        }
        if (plan.steps.size() == 1) {
            const auto &step = plan.steps.front();
            plan.arithmeticRecurrence = step.op >= Op::Subtract && step.op <= Op::Remainder &&
                                        step.out == step.left && invariant(step.right) &&
                                        plan.operands[step.out].source == S::Local;
        } else if (plan.steps.size() == 2) {
            const auto &term = plan.steps[0];
            const auto &sum = plan.steps[1];
            plan.integerAccumulation = NumericLoop::bitwise(term.op) && invariant(term.left) && invariant(term.right) &&
                                       sum.op == Op::Add && sum.out == sum.left && sum.right == term.out &&
                                       plan.operands[sum.out].source == S::Local;
        } else if (plan.steps.size() == 3) {
            const auto &product = plan.steps[0];
            const auto &accumulate = plan.steps[1];
            const auto &increment = plan.steps[2];
            plan.squareAccumulation =
                product.op == Op::Multiply && product.left == product.right &&
                accumulate.op == Op::Add && accumulate.out == accumulate.left &&
                accumulate.right == product.out &&
                increment.op == Op::Add && increment.left == product.left &&
                increment.out == increment.left && increment.out != accumulate.out &&
                increment.right != increment.out && increment.right != accumulate.out &&
                increment.right != product.out && increment.right != plan.index;
        }
        return std::move(plan);
    }
};
} // namespace
std::optional<NumericLoop> compileNumericLoop(const Node &n, const ResolveLocal &resolve) {
    return Builder(resolve).build(n);
}
} // namespace rockjs
