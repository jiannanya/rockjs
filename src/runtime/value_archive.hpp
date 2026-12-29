#pragma once

#include "runtime/tagged_value.hpp"
#include <cstddef>
#include <span>

namespace rockjs {
class Machine;
Value readValueArchive(Machine &, std::span<const std::byte>);
} // namespace rockjs
