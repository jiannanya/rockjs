#pragma once
#include "platform/transient_memory.hpp"
#include "runtime/value.hpp"
#include <variant>
namespace rockjs {
struct KeyHash {
    size_t operator()(Value) const;
};
struct KeyEqual {
    bool operator()(Value, Value) const;
};
struct Collection {
    using Entry = std::pair<Value, Value>;
    class Cursor {
        friend struct Collection;
        Collection *collection;
        Cursor *previous = nullptr, *nextCursor = nullptr;
        size_t position = 0;

      public:
        explicit Cursor(Collection &) noexcept;
        ~Cursor() { detach(); }
        Cursor(const Cursor &) = delete;
        Cursor &operator=(const Cursor &) = delete;
        const Entry *next();
        void detach() noexcept;
    };

    static bool weakKey(Value key) {
        return key.is(Tag::Object) ||
               (key.is(Tag::Symbol) && !static_cast<Symbol *>(key.cell())->registered);
    }
    bool weak, set;
  private:
    bool hasTraceableWeakValues = false;

  public:
    static constexpr size_t missing = SIZE_MAX;
    size_t size() const {
        return live;
    }
    int brand() const { return 2 * int(weak) + int(set); }
    size_t find(Value) const;
    Value lookup(Value key, bool presenceOnly) const {
        const auto index = find(key);
        if (presenceOnly)
            return Value::boolean(index != missing);
        return index == missing ? Value{} : entries[index].second;
    }
    void clear();
    std::pmr::vector<Entry> entries{transientMemory()};
    Collection(bool weak, bool set) : weak(weak), set(set) {}
    ~Collection();
    Collection(const Collection &) = delete;
    Collection &operator=(const Collection &) = delete;
    void trackAllocations(AllocationBudget &b) { budget = &b; }
    void reserveInitialEntries(size_t capacity);
    void put(Value, Value);
    Value getOrInsert(Value, Value);
    bool erase(Value);
    size_t ownedBytes() const { return entries.capacity() * sizeof(Entry) + slots.bytes(); }

  private:
    friend class Marker;
    template <bool Overwrite> Value store(Value, Value);
    AllocationBudget *budget = nullptr;
    void append(Value, Value);
    // Slot zero is empty. The maximum slot value is a tombstone.
    // Live slots hold an insertion-order entry index plus one.
    struct SlotIndex {
        std::variant<std::unique_ptr<uint8_t[]>, std::unique_ptr<uint16_t[]>, std::unique_ptr<uint32_t[]>,
                     std::unique_ptr<uint64_t[]>> data;
        size_t count = 0;
        void set(size_t, size_t);
        void clear();
        bool canAppend(size_t entries) const;
        size_t bytes() const;
    } slots;
    struct Probe { size_t slot, id; };
    size_t live = 0, used = 0;
    Tag denseTag = Tag::Empty;
    uint32_t denseStart = 0;
    Cursor *cursors = nullptr;
    Probe probe(Value) const;
    template <class Match> Probe probeHashed(size_t hash, Match match) const;
    size_t densePosition(Value) const;
    bool shouldCompact() const;
    bool compactDensePrefix();
    void rehash(size_t);
    void compactEntries();
    void eraseUnmarkedKeys();
    void replaceSlots(SlotIndex);
    static SlotIndex hashEntries(std::span<const Entry>, size_t count);
    template <class Slot> static SlotIndex hashSlots(std::span<const Entry>, size_t count);
};
} // namespace rockjs
