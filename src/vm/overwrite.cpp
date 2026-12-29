#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
namespace rockjs {
namespace {
enum class Type { Number, String, EmptyString, ReplacementText, Regex, Object, Result };
struct Range {
    Type type = Type::Number;
    double low = 0, high = 0;
    Object *object = nullptr;
};
Range unknown() {
    return {Type::Number, -INFINITY, INFINITY};
}
bool stringType(Type type) {
    return type == Type::String || type == Type::EmptyString || type == Type::ReplacementText;
}
bool method(Object *global, Object *o, const char *key, Native expected) {
    for (; o; o = o->prototype) {
        if (o == global)
            return false; // A loop assignment may change a global property.
        if (o->shape()) {
            auto *slot = o->shapedField(key);
            if (!slot)
                continue;
            return slot->is(Tag::Object) && slot->object()->flavor == Flavor::Native &&
                   slot->object()->functionIndex() == int(expected);
        }
        const auto *p = o->findProperty(key);
        if (!p)
            continue;
        return !p->isAccessor() && p->data().is(Tag::Object) && p->data().object()->flavor == Flavor::Native &&
               p->data().object()->functionIndex() == int(expected);
    }
    return false;
}
} // namespace
bool Machine::canSkipOverwrites(const OverwritePlan &plan, Env *env, Value *index, double first,
                                double last) {
    using Op = OverwritePlan::Op;
    for (auto l : plan.targets) {
        auto *target = loopBinding(env, l, true);
        if (!target || target->is(Tag::Empty))
            return false;
    }
    for (const auto &pattern : plan.patterns) {
        auto *input = loopBinding(env, pattern.source);
        if (!input || !input->is(Tag::Object))
            return false;
        auto *object = input->object();
        if (pattern.array) {
            if (object->flavor != Flavor::Array || object->length != object->elements.size() ||
                (pattern.rest && object->length > 4096) || !canReadArrayPattern(object, true))
                return false;
            auto elements = object->elements.view();
            if (!pattern.rest)
                elements = elements.first(std::min(elements.size(), pattern.entries));
            if (std::any_of(elements.begin(), elements.end(), [](Value value) { return value.is(Tag::Empty); }))
                return false;
        } else {
            if (object->flavor != Flavor::Plain || !object->shape() || object->stringBox())
                return false;
            for (const auto &key : pattern.keys) {
                const auto *value = object->readShapedField(key);
                if (!value || value->is(Tag::Empty))
                    return false;
            }
        }
    }
    std::array<Range, 64> range;
    for (size_t i = 0; i < plan.expressions.size(); ++i) {
        auto &e = plan.expressions[i];
        auto &out = range[i];
        if (e.op == Op::Binding) {
            auto *v = loopBinding(env, e.local);
            if (!v)
                return false;
            if (v == index)
                out = {Type::Number, first, last};
            else if (v->is(Tag::Number))
                out = {Type::Number, v->asNumber(), v->asNumber()};
            else if (v->is(Tag::String))
                out = {Type::String, 0, double(v->stringCell()->length)};
            else if (v->is(Tag::Object))
                out = {Type::Object, 0, 0, v->object()};
            else
                return false;
            continue;
        }
        if (e.op == Op::Number) {
            out = {Type::Number, e.number, e.number};
            continue;
        }
        if (e.op == Op::EmptyString) {
            out = {Type::EmptyString};
            continue;
        }
        if (e.op == Op::ReplacementText) {
            out = {Type::ReplacementText, 0, e.number};
            continue;
        }
        if (e.op == Op::LiteralRegex) {
            // The first literal can occur inside this loop. Install the
            // prototype before checking its methods, just as literal creation
            // would. Earlier successful matches may be observable via statics.
            if (!regexpProto)
                globalInitializers.load(IntrinsicFamily::RegExp);
            if (legacyRegExp)
                return false;
            out = {Type::Regex};
            continue;
        }
        auto a = e.left < 0 ? Range{} : range[e.left], b = e.right < 0 ? Range{} : range[e.right];
        if (e.receiver >= 0) {
            auto r = range[e.receiver];
            if (e.op == Op::RegExec) {
                if (r.type != Type::Regex || !stringType(a.type) || !hasStandardRegExpExec())
                    return false;
                out = {Type::Result};
                continue;
            }
            if (e.op == Op::RegReplace) {
                // The loop creates a fresh literal regex on each iteration. Its
                // nonempty exact matches and literal replacement bound the result.
                const auto length = r.high * (1 + b.high);
                if (!stringType(r.type) || a.type != Type::Regex ||
                    (b.type != Type::EmptyString && b.type != Type::ReplacementText) ||
                    length > String::maxLength || !canSkipLiteralReplacement())
                    return false;
                out = {Type::String, 0, length};
                continue;
            }
            if (e.op == Op::Min || e.op == Op::Max) {
                bool min = e.op == Op::Min;
                if (r.type != Type::Object || r.object->flavor != Flavor::Plain ||
                    a.type != Type::Number || b.type != Type::Number ||
                    !method(global, r.object, min ? "min" : "max", min ? Native::Min : Native::Max))
                    return false;
                out = unknown();
                continue;
            }
            if (r.type != Type::Number || a.type != Type::Number)
                return false;
            if (e.op == Op::NumberText) {
                if (!method(global, primitivePrototype(Tag::Number), "toString", Native::NumberText))
                    return false;
            } else {
                bool fixed = e.op == Op::Fixed, prec = e.op == Op::Precision;
                if (!method(global, primitivePrototype(Tag::Number),
                            fixed  ? "toFixed"
                            : prec ? "toPrecision"
                                   : "toExponential",
                            fixed  ? Native::ToFixed
                            : prec ? Native::ToPrecision
                                   : Native::ToExponential))
                    return false;
                if (e.left >= 0 && !(a.low >= (prec ? 1 : 0) && a.high <= 100))
                    return false;
            }
            out = {Type::String, 0, double(String::maxLength)};
            continue;
        }
        if (e.op == Op::Add && ((a.type == Type::EmptyString && b.type == Type::Number) ||
                                (b.type == Type::EmptyString && a.type == Type::Number))) {
            out = {Type::String, 0, double(String::maxLength)};
            continue;
        }
        if (a.type != Type::Number || b.type != Type::Number)
            return false;
        out = unknown();
        if (!(std::isfinite(a.low) && std::isfinite(a.high) && std::isfinite(b.low) &&
              std::isfinite(b.high)))
            continue;
        if (e.op == Op::Add)
            out = {Type::Number, a.low + b.low, a.high + b.high};
        else if (e.op == Op::Subtract)
            out = {Type::Number, a.low - b.high, a.high - b.low};
        else if (e.op == Op::Multiply) {
            auto products = {a.low * b.low, a.low * b.high, a.high * b.low, a.high * b.high};
            out = {Type::Number, std::min(products), std::max(products)};
        } else if (e.op == Op::Mod && b.low == b.high && b.low != 0)
            out = {Type::Number, a.low < 0 ? -std::abs(b.low) : 0, a.high > 0 ? std::abs(b.low) : 0};
    }
    return true;
}
} // namespace rockjs
