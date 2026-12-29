#pragma once

#include "runtime/tagged_value.hpp"
#include <cstddef>
#include <span>
#include <vector>

namespace rockjs {
class Machine;
std::vector<std::byte> writeBinaryJson(Machine &, Value, bool references = true);
Value readBinaryJson(Machine &, std::span<const std::byte>, bool references = true);
} // namespace rockjs
