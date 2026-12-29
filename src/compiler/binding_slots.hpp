#pragma once
#include "platform/small_vector.hpp"

namespace rockjs {
template<class T = int, uint32_t inlineCapacity = 2>
using BindingSlots = SmallVector<T, inlineCapacity>;
} // namespace rockjs
