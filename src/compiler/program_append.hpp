#pragma once

#include "compiler/bytecode.hpp"
#include <array>
#include <tuple>
#include <utility>

namespace rockjs {
namespace detail {
inline auto appendedTables(Program &p) {
    return std::tie(p.sources, p.arrayLiterals, p.templates, p.objectLiterals, p.fieldInitializations,
                    p.bindingPatterns, p.indexedLoops, p.indexedPresence, p.orderedScans, p.collectionLoops, p.enumerableSums,
                    p.numericLoops, p.counts, p.reductions, p.exits, p.functions, p.modules, p.layouts,
                    p.strings, p.patterns, p.numbers, p.sourceLocations);
}
} // namespace detail

// Appended script, eval, and module records reference one another by index.
// Roll back every table together if a source fails validation or compilation.
class ProgramAppend {
    using Tables = decltype(detail::appendedTables(std::declval<Program &>()));
    Program *program;
    std::array<size_t, std::tuple_size_v<Tables>> savedSizes;

  public:
    explicit ProgramAppend(Program &target)
        : program(&target), savedSizes(std::apply([](const auto &...tables) {
              return std::array{tables.size()...};
          }, detail::appendedTables(target))) {}
    ProgramAppend(const ProgramAppend &) = delete;
    ProgramAppend &operator=(const ProgramAppend &) = delete;
    void commit() { program = nullptr; }
    ~ProgramAppend() {
        if (!program)
            return;
        const size_t stringCount = program->strings.size();
        std::apply([&](auto &...tables) {
            size_t index = 0;
            (tables.resize(savedSizes[index++]), ...);
        }, detail::appendedTables(*program));
        if (program->strings.size() != stringCount)
            program->stringIndex.reset();
    }
};
} // namespace rockjs
