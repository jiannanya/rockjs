#pragma once
#include "vm/machine.hpp"

namespace rockjs {
inline bool hasViewMethod(Object *receiver, Object *prototype, unsigned format, bool writing) {
    if (format >= dataFormats.size() || !prototype || receiver->flavor != Flavor::DataView ||
        receiver->prototype != prototype || receiver->shape() || prototype->shape())
        return false;
    auto name = std::string(writing ? "set" : "get") + dataFormats[format].name;
    if (receiver->findProperty(name))
        return false;
    const auto *method = prototype->findProperty(name);
    if (!method || method->isAccessor())
        return false;
    const auto id = int(writing ? Native::DataSetFirst : Native::DataGetFirst) + int(format);
    if (method->nativeMethod)
        return method->nativeMethod == id + 1;
    const auto fn = method->data();
    return fn.is(Tag::Object) && fn.object()->flavor == Flavor::Native && fn.object()->functionIndex() == id;
}

inline bool hasViewLength(Object *receiver, Object *prototype) {
    // Integer-indexed access bypasses named properties. The length getter
    // does not, so validate the entire path before caching its result.
    if (!prototype || receiver->prototype != prototype || receiver->shape() || prototype->shape() ||
        receiver->findProperty("length") || prototype->findProperty("length"))
        return false;
    auto *base = prototype->prototype;
    if (!base || base->flavor != Flavor::Plain || base->shape())
        return false;
    auto *property = base->findProperty("length");
    if (!property || !property->isAccessor())
        return false;
    const auto getter = property->getter();
    return getter.is(Tag::Object) && getter.object()->flavor == Flavor::Native &&
           getter.object()->functionIndex() == int(Native::ViewLength);
}
} // namespace rockjs
