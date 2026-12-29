#pragma once

#include "runtime/tagged_value.hpp"
#include <functional>
#include <optional>
#include <span>
#include <string>

namespace rockjs {
class Machine;

// Read enumerable data properties and own array elements without invoking accessors.
class SerializableFields {
    Machine &machine;
    Value dataValue(Object *, const std::string &);

  public:
    explicit SerializableFields(Machine &vm) : machine(vm) {}
    void visitProperties(Object *, const std::function<void(size_t)> &,
                         const std::function<void(const std::string &, Value)> &);
    std::optional<std::span<const Value>> denseElements(Object *);
    void visitIndexedProperties(Object *, const std::function<void(uint32_t, Value)> &);
    [[noreturn]] void reject(const char *type, const char *message);
};
} // namespace rockjs
