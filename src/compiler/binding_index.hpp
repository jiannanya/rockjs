#pragma once
#include "compiler/bytecode.hpp"
#include "platform/transient_memory.hpp"
#include <array>
#include <bit>
#include <limits>
#include <new>
#include <unordered_map>

namespace rockjs {
// Only emission uses this index. Bytecode retains its compact slot order.
class BindingIndex {
    struct ScopeIndex {
        struct Run {
            uint32_t firstName, firstSlot, length;
        };
        std::array<Run, 4> runs{};
        std::pmr::vector<int> slots{transientMemory()};
        size_t indexed = 0;
        size_t runCount = 0;

        size_t lookup(const Layout &layout, int name) const {
            const uint32_t hash = uint32_t(name) * UINT32_C(0x9e3779b9);
            const auto mask = slots.size() - 1;
            auto position = size_t(hash ^ (hash >> 16)) & mask;
            while (slots[position] >= 0 && layout.nameAt(slots[position]) != name)
                position = (position + 1) & mask;
            return position;
        }
        bool extendRuns(const Layout &layout, size_t count) {
            // New names tend to receive consecutive identifiers. Track these
            // ranges directly before allocating an index for scattered names.
            for (; indexed < count; ++indexed) {
                const auto name = uint32_t(layout.nameAt(int(indexed)));
                if (runCount && name - runs[runCount - 1].firstName == runs[runCount - 1].length) {
                    ++runs[runCount - 1].length;
                    continue;
                }
                if (runCount == runs.size())
                    return false;
                runs[runCount++] = {name, uint32_t(indexed), 1};
            }
            return true;
        }
        int find(const Layout &layout, int name) {
            const auto count = layout.bindingCount();
            if (slots.empty() && extendRuns(layout, count)) {
                for (size_t i = 0; i < runCount; ++i) {
                    const auto run = runs[i];
                    const auto offset = uint32_t(name) - run.firstName;
                    if (offset < run.length)
                        return int(run.firstSlot + offset);
                }
                return -1;
            }
            if (count > slots.size() / 2) {
                if (count > std::bit_floor(std::numeric_limits<size_t>::max()) / 2)
                    throw std::bad_array_new_length();
                std::pmr::vector<int> expanded(std::bit_ceil(count * 2), -1, transientMemory());
                slots.swap(expanded);
                indexed = 0;
            }
            // Emission can append slots to an outer scope while compiling a
            // nested function, so index its new slots on the next lookup.
            for (; indexed < count; ++indexed) {
                auto &entry = slots[lookup(layout, layout.nameAt(int(indexed)))];
                if (entry < 0)
                    entry = int(indexed);
            }
            return slots[lookup(layout, name)];
        }
    };
    using Indexes = std::pmr::unordered_map<int, ScopeIndex>;
    std::unique_ptr<Indexes> indexes;

  public:
    int find(const Layout &layout, int index, int name) {
        if (layout.bindingCount() < 64)
            return layout.find(name);
        if (!indexes)
            indexes = std::make_unique<Indexes>(transientMemory());
        return (*indexes)[index].find(layout, name);
    }
};
} // namespace rockjs
