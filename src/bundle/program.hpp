#pragma once

#include "bundle/archive.hpp"
#include "compiler/bytecode.hpp"

namespace rockjs::bundle {
void programTables(Archive &, Program &);
} // namespace rockjs::bundle
