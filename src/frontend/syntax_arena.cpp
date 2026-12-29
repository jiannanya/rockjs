#include "frontend/syntax_arena.hpp"

namespace rockjs {
void *SyntaxArena::grow(size_t bytes, size_t alignment) {
    const size_t slack = alignment - 1;
    if (slack > SIZE_MAX - sizeof(Block) || bytes > SIZE_MAX - sizeof(Block) - slack)
        throw std::bad_alloc();
    const size_t capacity = std::max(nextBlockSize, sizeof(Block) + slack + bytes);
    auto *block = static_cast<Block *>(upstream->allocate(capacity, alignof(Block)));
    blocks = std::construct_at(block, Block{blocks, capacity});
    nextBlockSize = std::min(nextBlockSize * 2, size_t(256 * 1024));
    position = block + 1;
    remaining = capacity - sizeof(Block);
    return take(bytes, alignment);
}

void SyntaxArena::release() {
    while (blocks) {
        auto *dead = blocks;
        blocks = dead->previous;
        upstream->deallocate(dead, dead->bytes, alignof(Block));
    }
    position = initial;
    remaining = initialSize;
    nextBlockSize = firstBlockSize;
}
} // namespace rockjs
