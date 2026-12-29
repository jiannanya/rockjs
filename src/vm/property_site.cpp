#include "vm/property_site.hpp"

namespace rockjs {
static_assert(Shape::maxFields + 2 < INT16_MAX);
namespace {
Value typedProperty(Object &object, const Property &property) {
    if (!property.isAccessor())
        return property.data();
    const auto getter = property.getter();
    if (getter.is(Tag::Object) && getter.object()->flavor == Flavor::Native &&
        getter.object()->functionIndex() == int(Native::ViewLength))
        return Value::number(payload<ViewObject>(&object).length());
    return Value::empty();
}

// A typed array with no own named properties normally resolves length and
// methods through two dictionary prototypes. Stamp both and re-read the
// descriptor on each hit so in-place replacement remains observable.
Value cachedTypedProperty(Object &receiver, const WindowSite &site, uint64_t generation) {
    const auto *first = receiver.prototype;
    if (receiver.flavor != Flavor::Typed || receiver.dictionary() || receiver.shape() ||
        generation != site.epoch || first != site.typedPrototype || first->shape() ||
        first->propertyRevision() != (site.revision >> 16))
        return Value::empty();
    const auto *second = first->prototype;
    if (second != site.dictionary.owner || second->shape() ||
        second->propertyRevision() != (site.revision & UINT16_MAX))
        return Value::empty();
    return typedProperty(receiver, *site.dictionary.property);
}

Value cacheTypedProperty(Object &receiver, const std::string &key, const WindowSite &site,
                         uint64_t generation) {
    if (receiver.dictionary() || receiver.shape() || key.empty() || generation > UINT16_MAX ||
        (key.front() >= '0' && key.front() <= '9') || key.front() == '-' || key == "NaN" ||
        key == "Infinity" || uint8_t(key.front()) == 255)
        return Value::empty();
    auto ordinary = [](const Object *object) {
        return object && object->flavor == Flavor::Plain && !object->shape() &&
               !object->primitiveWrapper && object->propertyRevision() <= UINT16_MAX;
    };
    auto *first = receiver.prototype;
    if (!ordinary(first) || first->findProperty(key))
        return Value::empty();
    auto *second = first->prototype;
    if (!ordinary(second))
        return Value::empty();
    auto *field = second->findProperty(key);
    if (!field)
        return Value::empty();
    auto result = typedProperty(receiver, *field);
    if (!result.is(Tag::Empty))
        site.rememberTyped(first, second, field, uint16_t(generation), uint16_t(first->propertyRevision()),
                           uint16_t(second->propertyRevision()));
    return result;
}
} // namespace
// Consecutive deletes may share a single compaction. Look through plain
// lexical loads only, stopping before any effect, uninitialized binding,
// different receiver or observable deletion result.
int Machine::eraseFieldRun(Value base, int key, const Code &code, int next, Env *env) {
    if (!base.is(Tag::Object))
        return 0;
    auto *object = base.object();
    auto *shape = object->shape();
    if (!shape || object->flavor != Flavor::Plain || object->primitiveWrapper || shape->nonConfigurable)
        return 0;
    uint32_t fields = 0;
    int end = next;
    int depth = -1, slot = -1;
    for (;;) {
        if (const int offset = shapedOffset(shape, key); offset >= 0)
            fields |= uint32_t(1) << offset;
        if (end - next >= int(Shape::maxFields * 2 - 2) || size_t(end + 1) >= code.instructions.size())
            break;
        const auto &load = code.instructions[end], &remove = code.instructions[end + 1];
        if (load.op != Op::Load || remove.op != Op::DeleteNamedDrop)
            break;
        if (depth != load.a || slot != load.b) {
            auto *scope = env;
            for (int i = 0; i < load.a; ++i)
                scope = scope->parent;
            const auto receiver = scope->slots[load.b];
            if (!receiver.is(Tag::Object) || receiver.object() != object)
                break;
            depth = load.a;
            slot = load.b;
        }
        key = remove.a;
        end += 2;
    }
    if (end == next || (fields && !object->eraseShapedFields(fields)))
        return 0;
    return end - next;
}
Value Machine::readTypedField(Object &object, int key, const WindowSite &site) {
    if (site.typed()) {
        if (auto result = cachedTypedProperty(object, site, collectionEpoch); !result.is(Tag::Empty))
            return result;
        site.forgetPath();
    }
    return cacheTypedProperty(object, program.strings[key], site, collectionEpoch);
}
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
Value Machine::siteGetSlow(Value base, int key, const WindowSite &site, std::optional<Signal> *escape) {
    if (base.is(Tag::Object)) {
        auto *object = base.object();
        if (object->flavor == Flavor::Typed && !hasNativeStackLimit() &&
            frames.size() < stackProbeDepth && protectedDepth < int(stackProbeDepth)) {
            if (auto result = readTypedField(*object, key, site); !result.is(Tag::Empty))
                return result;
        } else if (site.typed())
            site.forgetPath();
        if (site.inherited()) {
            // Compare shapes but always load through the current prototype chain.
            auto *first = object->prototype;
            if (object->shape() == site.layout() && first && first->shape() == site.path.first) {
                auto *holder = site.path.second ? first->prototype : first;
                if (holder && (!site.path.second || holder->shape() == site.path.second))
                    return holder->elements[site.inheritedSlot()];
            }
            site.forgetPath();
        }
        if (auto *shape = object->shape()) {
            if (site.layout() != shape)
                site.rememberReceiver(shape, shapedOffset(shape, key));
            if (site.offset >= 0)
                return object->elements[site.offset];
            object = object->prototype;
            // The receiver shape has already proved absence. Start at its prototype.
            if (object && object->shape()) {
                auto *first = object->shape();
                int slot = shapedOffset(first, key);
                if (slot >= 0) {
                    site.rememberPath(first, nullptr, slot);
                    return object->elements[slot];
                }
                auto *parent = object->prototype;
                if (parent && parent->shape()) {
                    slot = shapedOffset(parent->shape(), key);
                    if (slot >= 0) {
                        site.rememberPath(first, parent->shape(), slot);
                        return parent->elements[slot];
                    }
                    parent = parent->prototype;
                }
                if (auto *value = ordinaryDataField(parent, key))
                    return *value;
            }
        }
        if (object && !object->shape() && (object->flavor == Flavor::Plain || object->callable())) {
            auto &cached = site.dictionary;
            if (cached.owner != object || site.epoch != collectionEpoch ||
                site.revision != object->propertyRevision()) {
                cached.property = object->findProperty(program.strings[key]);
                cached.owner = object;
                site.epoch = uint16_t(collectionEpoch);
                site.revision = uint32_t(object->propertyRevision());
            }
            if (cached.property && !cached.property->isAccessor())
                return cached.property->data();
            // The dictionary stamp guards absence on this object. Resume
            // there instead of looking up the same receiver shape again.
            // The prototype can be replaced without changing the stamp.
            if (!cached.property && object->flavor == Flavor::Plain && !object->primitiveWrapper) {
                auto *parent = object->prototype;
                if (!parent)
                    return {};
                if (auto *inherited = ordinaryDataField(parent, key))
                    return *inherited;
            }
        }
    }
    return getNamed(base, key, escape);
}
} // namespace rockjs
