#include "runtime/cell_arena.hpp"
#include <cstdint>

namespace {
struct Cell;

// Force the same instantiation order as Heap: both arenas are members
// before the compiler can inspect the size or alignment of their cells.
struct Owner {
    rockjs::CellArena<Cell> ordinary;
    rockjs::CellArena<Cell, true> compact;
    Owner();
    ~Owner();
};
static_assert(sizeof(Owner) > 0);

struct alignas(32) Cell {
    static inline unsigned live{};
    bool marked{};
    Cell() { ++live; }
    ~Cell() { --live; }
};

Owner::Owner() = default;
Owner::~Owner() = default;

template<bool Compact> bool exercise(rockjs::CellArena<Cell, Compact> &arena) {
    constexpr unsigned count = 768;
    for (unsigned i = 0; i < count; ++i) {
        auto *cell = arena.make();
        if (reinterpret_cast<std::uintptr_t>(cell) % alignof(Cell))
            return false;
        if (i % 3 == 0) {
            if constexpr (Compact) {
                if (!arena.mark(cell) || arena.mark(cell) || !arena.isMarked(cell))
                    return false;
            } else {
                cell->marked = true;
            }
        }
    }
    if (Cell::live != count || arena.memoryUsage().cells != count)
        return false;
    if (arena.sweep(false) != count / 3 || Cell::live != count / 3)
        return false;
    if (arena.sweep(true) != 0 || Cell::live || arena.memoryUsage().bytes)
        return false;
    return reinterpret_cast<std::uintptr_t>(arena.make()) % alignof(Cell) == 0;
}
} // namespace

int main() {
    {
        Owner owner;
        if (!exercise(owner.ordinary))
            return 1;
    }
    if (Cell::live)
        return 2;
    {
        Owner owner;
        if (!exercise(owner.compact))
            return 3;
    }
    return Cell::live ? 4 : 0;
}
