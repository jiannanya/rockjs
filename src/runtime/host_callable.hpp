#pragma once
#include "runtime/value.hpp"

namespace rockjs {
class Machine;

struct HostCallable : Cell {
    virtual Value invoke(Machine &, Value receiver, std::span<const Value> arguments) = 0;
};
} // namespace rockjs
