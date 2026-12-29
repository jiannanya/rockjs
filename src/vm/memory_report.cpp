#include "vm/machine.hpp"

namespace rockjs {
MemoryUsage Machine::memoryUsage() const {
    MemoryUsage usage{heap.memoryUsage(), program.functions.size(), program.strings.size(), program.modules.size()};
    const auto &budget = heap.allocationBudget();
    if (auto *account = budget.account())
        account->report(usage);
    usage.gcThreshold = budget.gcThreshold();
    usage.gcCount = budget.gcCount();
    return usage;
}

void Machine::dumpMemory() const {
    const auto snapshot = memoryUsage();
    const auto &usage = snapshot.heap;
    std::string report = "rockjs memory usage\n";
    auto count = [&](std::string_view label, size_t amount) {
        report += label;
        report += ' ';
        report += std::to_string(amount);
        report += '\n';
    };
    count("Objects in arenas", usage.objects.cells);
    count("Strings in arenas", usage.strings.cells);
    count("BigInt objects in arenas", usage.integers.cells);
    count("RegExp objects in arenas", usage.regexps.cells);
    count("Script functions in arenas", usage.functions.cells);
    count("Dates in arenas", usage.dates.cells);
    count("Symbols in arenas", usage.symbols.cells);
    count("Two-slot environments in arenas", usage.pairedEnvironments.cells);
    count("Three- and four-slot environments in arenas", usage.fourSlotEnvironments.cells);
    count("Other heap cells", usage.otherCells);
    count("Object arena bytes", usage.objects.bytes);
    count("String arena bytes", usage.strings.bytes);
    count("BigInt arena bytes", usage.integers.bytes);
    count("RegExp arena bytes", usage.regexps.bytes);
    count("Script function arena bytes", usage.functions.bytes);
    count("Date arena bytes", usage.dates.bytes);
    count("Symbol arena bytes", usage.symbols.bytes);
    count("Two-slot environment arena bytes", usage.pairedEnvironments.bytes);
    count("Three- and four-slot environment arena bytes", usage.fourSlotEnvironments.bytes);
    count("Dense element backing bytes", usage.denseElements);
    count("Shared literal element backing bytes", usage.literalElements);
    count("String backing bytes", usage.stringBacking);
    count("BigInt limb backing bytes", usage.integerBacking);
    count("ArrayBuffer backing bytes", usage.localBuffers);
    count("SharedArrayBuffer backing bytes", usage.sharedBuffers);
    count("Collection backing bytes", usage.collectionBacking);
    count("Bytecode functions", snapshot.bytecodeFunctions);
    count("Program strings", snapshot.programStrings);
    count("Program modules", snapshot.programModules);
    output(report);
}
} // namespace rockjs
