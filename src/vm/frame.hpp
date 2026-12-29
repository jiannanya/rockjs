#pragma once
#include "compiler/bytecode.hpp"
#include "runtime/value.hpp"
#include <algorithm>

namespace rockjs {
enum class Transfer { Return, Throw, Jump };
struct Completion {
    Transfer kind = Transfer::Return;
    Value result;
    int line = 0, ip = 0, limit = 0;
    Env *dest = nullptr;
};
struct Handler {
    Op op;
    int ip;
    Env *env;
    size_t height;
    Completion saved;
    Value prior;
};
struct Frame {
    Value function, receiver;
    Env *env;
    Env *reusableBlock = nullptr;
    int code = -1, line = 1;
    std::vector<Value> stack;
    size_t fixedStackSize = SIZE_MAX;
    Value *const *operandTop = nullptr;
    uint8_t windowCallSlots = 0;
    Value completion;
    std::span<const Value> callRoots;
    std::vector<Handler> handlers;

    std::span<Value> prepareFixedStack(size_t count) {
        fixedStackSize = count;
        if (stack.size() < count)
            stack.resize(count);
        return {stack.data(), count};
    }
    std::span<const Value> stackRoots() {
        // After collection, widening a window must initialize slots that
        // were outside the smaller frame's traced range.
        if (fixedStackSize < stack.size())
            stack.resize(fixedStackSize);
        if ((!operandTop && !windowCallSlots) || stack.empty())
            return stack;
        auto *top = operandTop ? *operandTop : stack.data() + windowCallSlots;
        std::fill(top, stack.data() + stack.size(), Value{});
        return {stack.data(), size_t(top - stack.data())};
    }
    void resetStack() {
        fixedStackSize = SIZE_MAX;
        stack.clear();
    }
};

} // namespace rockjs
