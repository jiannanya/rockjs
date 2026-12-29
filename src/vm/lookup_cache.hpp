#pragma once
#include <array>
#include <cstddef>
#include <memory>
#include <span>

namespace rockjs {
// A cache belongs to one realm and is allocated on its first lookup. Entries
// can be cleared without allocating or changing the address of a table in use.
template <class Entry, size_t capacity> class LookupCache {
    using Table = std::array<Entry, capacity>;
    std::unique_ptr<Table> table;

  public:
    Entry &operator[](size_t hash) {
        if (!table) [[unlikely]]
            table = std::make_unique<Table>();
        return (*table)[hash % capacity];
    }
    std::span<Entry> entries() {
        return table ? std::span<Entry>(*table) : std::span<Entry>{};
    }
    void clear() {
        if (table)
            table->fill({});
    }
};
} // namespace rockjs
