#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <unordered_set>

namespace rockjs {
namespace {
// Template objects never allow element writes. Keep the segments outside
// the ordinary mutable dense elements, even before descriptors are requested.
struct TemplateArray final : DeferredArray {
    std::unique_ptr<Value[]> parts;
    const Value raw;

    TemplateArray(Object *prototype, uint32_t count, Value raw = Value::empty())
        : DeferredArray(prototype), parts(std::make_unique<Value[]>(count)), raw(raw) {
        length = count;
        indexedFields = true;
        extensible = false;
    }
    Value readMetadata(std::string_view key) const override {
        if (key == "raw")
            return raw;
        if (key == "length")
            return Value::number(length);
        uint32_t i;
        if (indexOf(key, i) && i < length)
            return parts[i];
        return Value::empty();
    }
    void populateFields(PropertyStorage &expanded) override {
        expanded.reserve(size_t(length) + 1 + !raw.is(Tag::Empty));
        for (uint32_t i = 0; i < length; ++i)
            expanded.insert(std::to_string(i)).first = Property(parts[i], true, false, false);
        expanded.insert("length").first = Property(Value::number(length), false, false, false);
        if (!raw.is(Tag::Empty))
            expanded.insert("raw").first = Property(raw, false, false, false);
        parts.reset();
    }
    void trace(Marker &marker) override {
        Object::trace(marker);
        if (deferredArrayFields) {
            marker.markValues({parts.get(), length});
            marker.mark(raw);
        }
    }
    size_t literalBytes() const override { return parts ? length * sizeof(Value) : 0; }
};
} // namespace

Value Machine::readLiteralOperand(Operand value) {
    switch (value.kind) {
    case SourceKind::Number:
        return Value::number(program.numbers[value.slot], heap);
    case SourceKind::String:
        return literal(value.slot);
    case SourceKind::Boolean:
        return Value::boolean(value.slot);
    case SourceKind::Null:
        return Value::null();
    default:
        return {};
    }
}
LiteralValues *Machine::makeLiteralValues(std::span<const Operand> entries) {
    std::vector<Value> values;
    values.reserve(entries.size());
    for (auto entry : entries)
        values.push_back(readLiteralOperand(entry));
    if (entries.size() > retainedLiteralElements)
        heap.chargeStorage(values.capacity() * sizeof(Value));
    return heap.make<LiteralValues>(std::move(values));
}
Value Machine::makeConstantArray(int site) {
    if (constantElements.size() <= size_t(site))
        constantElements.resize(site + 1);
    auto &shared = constantElements[site];
    if (!shared)
        shared = makeLiteralValues(program.arrayLiterals[site]);
    return makeSharedArray(*shared);
}
Value Machine::makeSharedArray(LiteralValues &shared) {
    auto *result = make(Flavor::Array, arrayProto);
    result->elements.shareLiteral(shared.values, shared);
    result->length = uint32_t(shared.values.size());
    return obj(result);
}
Value Machine::templateObject(int site) {
    if (size_t(site) >= templateObjects.size())
        templateObjects.resize(site + 1);
    auto &cached = templateObjects[site];
    if (cached.is(Tag::Object))
        return cached;

    const auto &elements = program.templates[site];
    const auto count = uint32_t(elements.size());
    heap.chargeStorage(2 * elements.size() * sizeof(Value));
    auto *raw = heap.make<TemplateArray>(arrayProto, count);
    auto *cooked = heap.make<TemplateArray>(arrayProto, count, obj(raw));
    for (size_t index = 0; index < elements.size(); ++index) {
        const auto &element = elements[index];
        raw->parts[index] = literal(element.raw);
        cooked->parts[index] = element.cooked < 0 ? Value{} : literal(element.cooked);
    }
    cached = obj(cooked);
    return cached;
}
Value Machine::makeObjectLiteral(int site, std::span<const Value> values) {
    auto *o = plain(objectProto);
    fillLiteral(o, site, values);
    return obj(o);
}
Shape *Machine::literalShape(int site) {
    if (literalShapes.size() <= size_t(site))
        literalShapes.resize(site + 1);
    auto &shape = literalShapes[site].instance;
    const auto &keys = program.objectLiterals[site];
    if (!shape) {
        auto *layout = &emptyShape;
        for (int id : keys) {
            layout = layout->extend(program.strings[id]);
            if (!layout)
                break;
        }
        // The empty shape is a sentinel for layouts beyond the transition budget.
        shape = layout ? layout : &emptyShape;
    }
    return shape;
}
void Machine::fillLiteral(Object *o, int site, std::span<const Value> values) {
    auto *shape = literalShape(site);
    const auto &keys = program.objectLiterals[site];
    if (o->shape() == &emptyShape && shape != &emptyShape) {
        o->setShape(shape);
        o->indexedFields = shape->indexed;
        o->elements.assign(heap.allocationBudget(), values.begin(), values.end());
    } else {
        for (size_t i = 0; i < keys.size(); ++i)
            defineNamed(o, keys[i], values[i]);
    }
}
void Machine::copyProperties(Object *dest, Value from, std::span<const Value> excluded) {
    if (!from.is(Tag::Object) && !from.is(Tag::String))
        return;
    std::unordered_set<std::string> skip;
    for (auto key : excluded)
        skip.insert(propertyKey(key));
    if (from.is(Tag::String)) {
        for (size_t i = 0; i < from.string().size(); ++i) {
            auto name = std::to_string(i);
            if (!skip.contains(name))
                dest->define(name, string(std::u16string(from.string().substr(i, 1))));
        }
        return;
    }
    auto *source = from.object();
    if (skip.empty() && source->shape() && !source->shape()->nonEnumerable && !source->shape()->nonWritable &&
        !source->shape()->nonConfigurable && dest->shape() == &emptyShape) {
        dest->elements.assign(heap.allocationBudget(), source->elements.begin(), source->elements.end());
        dest->setShape(source->shape());
        dest->indexedFields |= source->shape()->indexed;
        return;
    }
    auto names = keys(source, false, true);
    struct Restore {
        std::vector<Value> &pins;
        size_t size;
        ~Restore() {
            pins.resize(size);
        }
    } restore{pins, pins.size()};
    for (auto &name : names)
        if (!name.empty() && uint8_t(name[0]) == 255)
            pins.push_back(symbolKeys.at(name));
    for (auto &name : names)
        if (!skip.contains(name) && enumerableOwn(source, name))
            dest->define(name, get(from, name));
}
} // namespace rockjs

namespace rockjs {
Value Machine::forwardedTarget(const Code &c, Object *receiver) {
    auto *method = ordinaryDataField(receiver, c.callPlan->forwardedMethod);
    if (method && method->is(Tag::Object) && method->object()->callable()) {
        auto *apply = ordinaryDataField(method->object(), c.callPlan->applyKey);
        if (apply && apply->is(Tag::Object) && apply->object()->flavor == Flavor::Native &&
            apply->object()->functionIndex() == int(Native::Apply))
            return *method;
    }
    return {};
}
std::optional<Value> Machine::constructRecord(Value fn, std::span<const Value> args) {
    if (!fn.is(Tag::Object) || fn.object()->flavor != Flavor::Function || !usesCurrentRealm(fn.object()) || frames.size() >= 256 ||
        protectedDepth >= 256)
        return {};
    auto *ctor = fn.object();
    auto *target = &scriptBody(ctor);
    auto *entry = payload<FunctionObject>(ctor).prototype;
    if (target->functionKind != FunctionKind::Ordinary || target->arrow || !entry || entry->isAccessor())
        return {};
    auto *proto = entry->value().is(Tag::Object) ? entry->value().object() : objectProto;
    if (target->forwardsMethod()) {
        auto method = forwardedTarget(*target, proto);
        if (!method.is(Tag::Object) || method.object()->flavor != Flavor::Function || !usesCurrentRealm(method.object()))
            return {};
        target = &scriptBody(method.object());
    }
    if (!target->writer)
        return {};
    return runObjectLeaf(*target, obj(plain(proto)), args, true);
}
bool Machine::canInitializeFields(Object *o, std::span<const int> keys, LiteralLayout &layout) {
    if (o->shape() && o->shape()->nonWritable)
        return false;
    auto *proto = o->prototype;
    if (!proto)
        return o->flavor == Flavor::Plain && !o->primitiveWrapper;
    auto *shape =
        proto && proto->flavor == Flavor::Plain && !proto->primitiveWrapper ? proto->shape() : nullptr;
    if (shape && layout.writablePrototype == shape)
        return true;
    const bool shortChain = proto && !objectProto->prototype && !objectProto->shape() &&
                            (proto == objectProto || proto->prototype == objectProto);
    if (shortChain && proto == layout.checkedPrototype && proto->shape() == layout.checkedShape &&
        proto->propertyRevision() == layout.prototypeRevision && objectProto->propertyRevision() == layout.rootRevision)
        return true;
    bool allOnPrototype = shape != nullptr;
    bool cacheAbsence = shortChain && o->shape() == &emptyShape && proto->flavor == Flavor::Plain &&
                        !proto->primitiveWrapper;
    for (int key : keys) {
        if (shape) {
            if (const auto offset = shapedOffset(shape, key); offset >= 0) {
                if (!shape->writable(unsigned(offset)))
                    return false;
                continue;
            }
        }
        allOnPrototype = false;
        for (auto *p = o; p; p = p->prototype) {
            if (p->flavor != Flavor::Plain || p->primitiveWrapper)
                return false;
            if (p->shape()) {
                if (const auto offset = shapedOffset(p->shape(), key); offset >= 0) {
                    if (!p->shape()->writable(unsigned(offset)))
                        return false;
                    break;
                }
            } else if (auto *desc = cachedOwn(p, key)) {
                if (!desc->writable || desc->isAccessor())
                    return false;
                cacheAbsence = false;
                break;
            }
        }
    }
    if (allOnPrototype)
        layout.writablePrototype = shape;
    if (cacheAbsence) {
        layout.checkedPrototype = proto;
        layout.checkedShape = proto->shape();
        layout.prototypeRevision = proto->propertyRevision();
        layout.rootRevision = objectProto->propertyRevision();
    }
    return true;
}
bool Machine::initializeLiteralFields(const FieldInitialization &plan, Env *env) {
    auto &receiver = *loopBinding(env, plan.receiver);
    Object *object = nullptr;
    if (plan.factory) {
        const auto *provider = loopBinding(env, plan.factory->provider);
        if (hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth) ||
            !provider || !provider->is(Tag::Object) || !receiver.is(Tag::Empty))
            return false;
        const auto *method = ordinaryDataField(provider->object(), plan.factory->method);
        if (!method || !method->is(Tag::Object) || method->object()->flavor != Flavor::Native ||
            method->object()->functionIndex() != int(Native::Create) || !usesCurrentRealm(method->object()))
            return false;
    } else {
        if (!receiver.is(Tag::Object))
            return false;
        object = receiver.object();
        if (object->shape() != &emptyShape || !object->extensible)
            return false;
    }
    auto *shape = literalShape(plan.layout);
    auto &layout = literalShapes[plan.layout];
    if (shape == &emptyShape ||
        (object && !canInitializeFields(object, program.objectLiterals[plan.layout], layout)))
        return false;
    std::array<Value, FieldInitialization::limit> values;
    auto fields = std::span(values).first(plan.values.size());
    if (!layout.constants) {
        for (size_t i = 0; i < fields.size(); ++i) {
            const auto &input = plan.values[i];
            auto operand = input.operand;
            if (operand.kind != SourceKind::Local) {
                fields[i] = readLiteralOperand(operand);
                continue;
            }
            auto value = *loopBinding(env, {operand.depth, operand.slot});
            if (value.is(Tag::Empty))
                return false;
            if (input.operation != Operator::Void) {
                if (!value.is(Tag::Number))
                    return false;
                value = numberBinary(input.operation, value, Value::number(input.adjustment, heap));
            }
            fields[i] = value;
        }
        if (plan.shared)
            layout.constants = heap.make<LiteralValues>(std::vector<Value>(fields.begin(), fields.end()));
    }
    if (plan.factory)
        object = plain(nullptr);
    if (plan.shared)
        object->elements.shareLiteral(layout.constants->values, *layout.constants);
    else
        object->elements.assign(heap.allocationBudget(), fields.begin(), fields.end());
    object->indexedFields = shape->indexed;
    object->setShape(shape);
    if (plan.factory)
        receiver = obj(object);
    return true;
}
std::optional<Value> Machine::runObjectLeaf(const Code &c, Value self, std::span<const Value> args,
                                            bool construct) {
    auto arg = [&](int slot) {
        return slot < 0 ? self : size_t(slot) < args.size() ? args[slot] : Value{};
    };
    if (c.reader)
        return readFieldPath(c, self, args);
    if (!self.is(Tag::Object) || !self.object()->shape() || !self.object()->extensible)
        return {};
    auto *o = self.object();
    const auto &writer = *c.writer;
    const auto &keys = program.objectLiterals[writer.layout];
    auto *shape = literalShape(writer.layout);
    auto &layout = literalShapes[writer.layout];
    if (!canInitializeFields(o, keys, layout))
        return {};
    auto valueOf = [&](Operand src) { return src.kind == SourceKind::Local ? arg(src.slot) : readLiteralOperand(src); };
    bool initialize = o->shape() == &emptyShape && shape != &emptyShape;
    if (initialize && writer.consecutiveInputs && args.size() >= keys.size()) {
        o->elements.assign(heap.allocationBudget(), args.begin(), args.begin() + keys.size());
        o->setShape(shape);
        o->indexedFields = shape->indexed;
        return construct ? self : Value{};
    }
    auto cells = initialize ? o->elements.overwrite(heap.allocationBudget(), keys.size()) : std::span<Value>{};
    for (size_t i = 0; i < writer.inputs.size(); ++i) {
        const auto &field = writer.inputs[i];
        auto value = valueOf(field.value);
        if (field.ifFalsy && !truth(value))
            value = valueOf(*field.ifFalsy);
        if (initialize)
            cells[i] = value;
        else
            defineNamed(o, keys[i], value);
    }
    if (initialize) {
        o->setShape(shape);
        o->indexedFields = shape->indexed;
    }
    return construct ? self : Value{};
}
} // namespace rockjs
