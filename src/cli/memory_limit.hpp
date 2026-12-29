#pragma once

#include <cstddef>

namespace rockjs {
// Parse the CLI's size argument, with an optional unit after the number.
bool parseMemoryLimit(const char *argument, size_t &bytes) noexcept;
void setProcessMemoryLimit(size_t bytes);
} // namespace rockjs
