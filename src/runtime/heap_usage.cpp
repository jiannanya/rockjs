#include "runtime/object_payload.hpp"
#include "runtime/value.hpp"
#include <unordered_set>

namespace rockjs {
HeapUsage Heap::memoryUsage() const {
    HeapUsage usage{};
    auto countElements = [&](const Object &object) { usage.denseElements += object.elements.ownedBytes(); };
    usage.objects = objects.memoryUsage(countElements);
    for (auto arena : {views.memoryUsage(countElements), regexpMatches.memoryUsage(countElements),
                       detailedRegExpMatches.memoryUsage(countElements)}) {
        usage.objects.cells += arena.cells;
        usage.objects.bytes += arena.bytes;
    }
    usage.regexps = regexps.memoryUsage(countElements);
    usage.functions = functions.memoryUsage(countElements);
    usage.dates = dates.memoryUsage(countElements);
    usage.strings = strings.memoryUsage([&](const String &string) {
        usage.stringBacking += string.ownedBackingBytes();
    });
    usage.integers = integers.memoryUsage([&](const Integer &integer) {
        usage.integerBacking += integer.value.ownedBytes();
    });
    for (auto arena : {integerWords.memoryUsage(), integerFourLimbs.memoryUsage(), integerNineLimbs.memoryUsage()}) {
        usage.integers.cells += arena.cells;
        usage.integers.bytes += arena.bytes;
    }
    usage.symbols = symbols.memoryUsage();
    usage.pairedEnvironments = pairedEnvironments.memoryUsage();
    usage.fourSlotEnvironments = fourSlotEnvironments.memoryUsage();
    usage.otherCells = cells.size();
    std::unordered_set<const void *> countedBuffers;
    for (const auto &cell : cells) {
        usage.literalElements += cell->literalBytes();
        if (const auto *object = cell->objectForMemoryReport()) {
            countElements(*object);
            if (object->flavor == Flavor::Buffer) {
                const auto &buffer = static_cast<const BufferObject *>(object)->data;
                if (!buffer.shared()) {
                    const auto *owner = buffer.local().allocationIdentity();
                    if (!owner || countedBuffers.insert(owner).second)
                        usage.localBuffers += buffer.local().physicalCapacity();
                } else if (countedBuffers.insert(buffer.sharedBacking().get()).second)
                    usage.sharedBuffers += buffer.capacity();
            } else if (object->flavor == Flavor::Collection) {
                usage.collectionBacking += static_cast<const CollectionObject *>(object)->data.ownedBytes();
            }
        }
    }
    return usage;
}
} // namespace rockjs
