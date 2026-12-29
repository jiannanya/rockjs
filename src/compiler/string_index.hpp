#pragma once
#include "platform/transient_memory.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace rockjs {
// Bytecode keeps stable indices in the program's deque. The index stores
// hashes and indices so it can move with the program.
class StringIndex {
    struct Entry {
        uint32_t hash = 0;
        int index = -1;
    };
    std::pmr::vector<Entry> slots{transientMemory()};

    static uint32_t hashOf(std::string_view name) {
        return uint32_t(std::hash<std::string_view>{}(name));
    }
    static void insert(std::span<Entry> table, Entry entry) {
        const size_t mask = table.size() - 1;
        size_t slot = entry.hash & mask;
        while (table[slot].index >= 0)
            slot = (slot + 1) & mask;
        table[slot] = entry;
    }
    size_t findSlot(const std::pmr::deque<std::string> &strings, std::string_view name, uint32_t hash) const {
        const size_t mask = slots.size() - 1;
        size_t slot = hash & mask;
        for (;;) {
            const auto &entry = slots[slot];
            if (entry.index < 0 || (entry.hash == hash && strings[entry.index] == name))
                return slot;
            slot = (slot + 1) & mask;
        }
    }
    void grow(size_t capacity) {
        std::pmr::vector<Entry> expanded(capacity, transientMemory());
        for (auto entry : slots)
            if (entry.index >= 0)
                insert(expanded, entry);
        slots.swap(expanded);
    }

  public:
    void prepare(const std::pmr::deque<std::string> &strings) {
        if (!slots.empty() || strings.empty())
            return;
        slots.resize(std::max<size_t>(16, std::bit_ceil(strings.size() + strings.size() / 2 + 1)));
        for (size_t index = 0; index < strings.size(); ++index)
            insert(slots, {hashOf(strings[index]), int(index)});
    }
    int find(const std::pmr::deque<std::string> &strings, std::string_view name) const {
        return slots.empty() ? -1 : slots[findSlot(strings, name, hashOf(name))].index;
    }
    int intern(std::pmr::deque<std::string> &strings, std::string_view name) {
        if (slots.empty())
            grow(16);
        const auto hash = hashOf(name);
        auto slot = findSlot(strings, name, hash);
        if (slots[slot].index >= 0)
            return slots[slot].index;
        if (strings.size() >= size_t(std::numeric_limits<int>::max()))
            throw std::length_error("program contains too many strings");
        if (strings.size() + 1 > slots.size() * 2 / 3) {
            grow(slots.size() * 2);
            slot = findSlot(strings, name, hash);
        }
        const int index = int(strings.size());
        strings.emplace_back(name);
        slots[slot] = {hash, index};
        return index;
    }
};
} // namespace rockjs
