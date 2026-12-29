#pragma once
#include <memory_resource>

namespace rockjs {
// Upstream resource for temporary source and parser buffers. Large released blocks
// can return to the OS before the realm allocates its execution heap.
std::pmr::memory_resource *transientMemory();
std::pmr::memory_resource *systemTransientMemory();
void releaseUnusedPages();
} // namespace rockjs
