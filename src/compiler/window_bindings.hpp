#pragma once
#include "compiler/bytecode.hpp"

namespace rockjs {
inline bool windowBranch(Op op) {
    return op == Op::Jump || op == Op::True || op == Op::False || op == Op::NotNull ||
           op == Op::CompareLocalsFalse;
}

// A private copy keeps branch destinations, source positions and constructor
// fallback bytecode intact. Slots from disjoint blocks can share storage.
struct WindowBindings {
    unsigned locals = 0;
    std::vector<Instruction> instructions;
    bool prepare(const Code &, const Program &);
};
} // namespace rockjs
