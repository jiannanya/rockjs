#pragma once
#include <cstddef>

namespace rockjs {
struct ArenaUsage {
    std::size_t cells = 0, bytes = 0;
};
struct HeapUsage {
    ArenaUsage objects, strings, regexps, functions, dates, symbols, pairedEnvironments, fourSlotEnvironments;
    ArenaUsage integers;
    std::size_t otherCells = 0;
    std::size_t denseElements = 0, literalElements = 0, stringBacking = 0, localBuffers = 0, sharedBuffers = 0;
    std::size_t integerBacking = 0, collectionBacking = 0;
};
struct MemoryUsage {
    HeapUsage heap;
    std::size_t bytecodeFunctions = 0, programStrings = 0, programModules = 0;
    // Budgeted storage, including Workers. The heap details above are local.
    std::size_t allocatedBytes = 0, peakAllocatedBytes = 0, memoryLimit = 0;
    std::size_t gcThreshold = 0, gcCount = 0;
};
} // namespace rockjs
