#pragma once
#include "compiler/bytecode.hpp"
#include "runtime/value.hpp"
namespace rockjs {
void compileNumericLeaf(Code &, const Program &, std::span<const Instruction>, std::pmr::memory_resource *);
std::optional<double> runNumericLeaf(const Code &, std::span<const Value>);
} // namespace rockjs
