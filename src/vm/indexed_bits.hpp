#pragma once
#include "compiler/indexed_loop.hpp"
#include <bit>
#include <cstdint>

namespace rockjs {
template <IndexedLoop::Op operation> double indexedBitOperation(uint32_t left, uint32_t right) {
    using Op = IndexedLoop::Op;
    if constexpr (operation == Op::And)
        return std::bit_cast<int32_t>(left & right);
    else if constexpr (operation == Op::Or)
        return std::bit_cast<int32_t>(left | right);
    else if constexpr (operation == Op::Xor)
        return std::bit_cast<int32_t>(left ^ right);
    else if constexpr (operation == Op::Shl)
        return std::bit_cast<int32_t>(left << (right & 31));
    else if constexpr (operation == Op::Shr)
        return std::bit_cast<int32_t>(left) >> (right & 31);
    else {
        static_assert(operation == Op::Ushr);
        return left >> (right & 31);
    }
}
} // namespace rockjs
