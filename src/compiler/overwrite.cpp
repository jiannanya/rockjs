#include "compiler/numeric_loop.hpp"
#include "compiler/static_binding.hpp"
#include <algorithm>
namespace rockjs {
namespace {
using O = OverwritePlan::Op;
using K = Kind;
bool same(Location a, Location b) {
    return a.depth == b.depth && a.slot == b.slot;
}
class Builder {
    const ResolveLocal &resolve;
    Location index;
    std::optional<Location> limit;
    OverwritePlan plan;
    int expr(const Node &n) {
        OverwritePlan::Expr e{};
        if (n.kind == K::Number) {
            e.op = O::Number;
            e.number = n.number();
        } else if (n.kind == K::String && n.text.empty())
            e.op = O::EmptyString;
        else if (n.kind == K::String && n.text.find('$') == std::string::npos) {
            e.op = O::ReplacementText;
            e.number = double(n.text.size());
        } else if (n.kind == K::Name) {
            auto l = resolve(n.text, false);
            if (!l)
                return -1;
            e.op = O::Binding;
            e.local = *l;
        } else if (n.kind == K::Regex && n.text.find_first_of(".^$|()[]{}*+?\\") == std::string::npos &&
                   n.details().params[0].find_first_not_of("gyd") == std::string::npos)
            e.op = O::LiteralRegex;
        else if (n.kind == K::Binary) {
            if (n.text == "+")
                e.op = O::Add;
            else if (n.text == "-")
                e.op = O::Subtract;
            else if (n.text == "*")
                e.op = O::Multiply;
            else if (n.text == "/")
                e.op = O::Divide;
            else if (n.text == "%")
                e.op = O::Mod;
            else
                return -1;
            e.left = expr(*n.children[0]);
            e.right = expr(*n.children[1]);
            if (e.left < 0 || e.right < 0)
                return -1;
        } else if (n.kind == K::Call && n.children[0]->kind == K::Member) {
            auto &member = *n.children[0];
            if (member.children[1]->kind != K::String)
                return -1;
            auto &key = member.children[1]->text;
            size_t arity = n.children.size() - 1;
            if (key == "toString" && !arity)
                e.op = O::NumberText;
            else if (key == "toFixed" && arity <= 1)
                e.op = O::Fixed;
            else if (key == "toPrecision" && arity <= 1)
                e.op = O::Precision;
            else if (key == "toExponential" && arity <= 1)
                e.op = O::Exponential;
            else if (key == "min" && arity == 2)
                e.op = O::Min;
            else if (key == "max" && arity == 2)
                e.op = O::Max;
            else if (key == "exec" && arity == 1)
                e.op = O::RegExec;
            else if (key == "replace" && arity == 2)
                e.op = O::RegReplace;
            else
                return -1;
            e.receiver = expr(*member.children[0]);
            if (e.receiver < 0)
                return -1;
            if (arity) {
                e.left = expr(*n.children[1]);
                if (e.left < 0)
                    return -1;
            }
            if (arity == 2) {
                e.right = expr(*n.children[2]);
                if (e.right < 0)
                    return -1;
            }
        } else
            return -1;
        if (plan.expressions.size() >= 64)
            return -1;
        plan.expressions.push_back(e);
        return int(plan.expressions.size() - 1);
    }
    std::optional<Location> writeTarget(const Node &node) const {
        if (node.kind != K::Name)
            return {};
        auto target = resolve(node.text, true);
        if (!target || same(*target, index) || (limit && same(*target, *limit)))
            return {};
        return target;
    }
    bool pattern(const Node &target, const Node &input) {
        if ((target.kind != K::Array && target.kind != K::Object) || target.children.empty() ||
            target.children.size() > 16 || input.kind != K::Name)
            return false;
        auto source = resolve(input.text, false);
        if (!source)
            return false;
        OverwritePlan::Pattern operation{*source, {}, target.children.size(), target.kind == K::Array};
        for (size_t i = 0; i < target.children.size(); ++i) {
            using Element = StaticBindingElement::Kind;
            auto element = staticBindingElement(target, i);
            if (!element)
                return false;
            if (element->kind == Element::Hole)
                continue;
            auto address = writeTarget(*element->target);
            if (!address)
                return false;
            plan.targets.push_back(*address);
            if (element->kind == Element::Named)
                operation.keys.emplace_back(element->key);
            if (element->kind == Element::Rest)
                operation.rest = true;
        }
        plan.patterns.push_back(std::move(operation));
        return true;
    }
    bool statement(const Node &n) {
        if (n.kind == K::Block)
            return std::all_of(n.children.begin(), n.children.end(),
                               [&](auto &c) { return statement(*c); });
        if (n.kind != K::Expr)
            return false;
        auto &a = *n.children[0];
        if (a.kind != K::Assign || a.text != "=")
            return false;
        if (a.children[0]->kind != K::Name)
            return pattern(*a.children[0], *a.children[1]);
        auto target = writeTarget(*a.children[0]);
        if (!target || expr(*a.children[1]) < 0)
            return false;
        plan.targets.push_back(*target);
        return true;
    }

  public:
    Builder(const ResolveLocal &resolve, Location index, std::optional<Location> limit)
        : resolve(resolve), index(index), limit(limit) {}
    std::optional<OverwritePlan> build(const Node &body) {
        if (!statement(body) || plan.targets.empty())
            return {};
        auto writes = [&](Location source) {
            return std::any_of(plan.targets.begin(), plan.targets.end(),
                               [=](Location target) { return same(target, source); });
        };
        for (const auto &e : plan.expressions)
            if (e.op == O::Binding && writes(e.local))
                return {};
        for (const auto &pattern : plan.patterns)
            if (writes(pattern.source))
                return {};
        return std::move(plan);
    }
};
} // namespace
std::optional<OverwritePlan> compileOverwrites(const Node &body, const ResolveLocal &resolve,
                                               Location index, std::optional<Location> limit) {
    return Builder(resolve, index, limit).build(body);
}
} // namespace rockjs
