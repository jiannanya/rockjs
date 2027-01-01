#pragma once
#include "platform/transient_memory.hpp"
#include "rockjs/engine.hpp"
#include "runtime/cell_page_pool.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace rockjs {
// Nonmoving, fixed-size, traced cells. Small leaf values can keep mark bits in the page header.
template<class T, bool markInPage = false> class CellArena {
    static constexpr size_t compactPageAlignment = 4096;
    static constexpr size_t smallPagesPerArena = 4;
    struct NoPageMarks {};
    // Heap declares arenas for forward-declared cell types. An alignment
    // specifier on Page itself forces MSVC to inspect T at that point.
    // Align the first field instead so only instantiating the page layout
    // needs a complete T, with the same header size and slot alignment.
    struct Page {
        static constexpr size_t usualAlignment = std::max({alignof(T), alignof(uint64_t), alignof(void *)});
        static_assert(!markInPage || usualAlignment <= compactPageAlignment);
        static constexpr size_t blockBytes = 16 * 1024;
        static constexpr size_t headerSpace = 64;
        static constexpr bool packBlock = sizeof(T) >= 64 && sizeof(T) <= 256;
        // Two bitmaps plus the resource, storage and counters. Size the
        // bitmap allowance for this cell type rather than the smallest one.
        static constexpr size_t bitmapWords = (compactPageAlignment / sizeof(T) + 63) / 64;
        static constexpr size_t compactHeader =
            2 * sizeof(void *) + 8 + 2 * bitmapWords * sizeof(uint64_t);
        static constexpr size_t maxSlots = markInPage
                                               ? (compactPageAlignment - compactHeader) / sizeof(T)
                                           : packBlock ? (blockBytes - headerSpace) / sizeof(T)
                                                       : 128;
        static constexpr size_t maxGroups = (maxSlots + 63) / 64;
        static constexpr size_t allocationAlignment = markInPage ? compactPageAlignment : usualAlignment;

        alignas(usualAlignment) std::array<uint64_t, maxGroups> occupied{};
        [[no_unique_address]] std::conditional_t<markInPage, std::array<uint64_t, maxGroups>, NoPageMarks> marked{};
        std::pmr::memory_resource *resource;
        std::byte *storage;
        const uint16_t slotCount, groups;
        uint16_t first = 0;

        static constexpr size_t allocationSize(size_t capacity) {
            return markInPage ? compactPageAlignment : sizeof(Page) + capacity * sizeof(T);
        }
        static constexpr size_t capacityFor(bool smallPage) {
            if constexpr (markInPage)
                return maxSlots;
            // A lightly used arena needs only a small initial allocation.
            constexpr auto initial = std::min(maxSlots, std::max<size_t>(4, (4096 - sizeof(Page)) / sizeof(T)));
            return smallPage ? initial : maxSlots;
        }
        uint64_t unavailable() const { return ~(UINT64_MAX >> (groups * 64 - slotCount)); }
        bool full() const { return first == groups; }
        T *slot(size_t index) { return reinterpret_cast<T *>(storage + index * sizeof(T)); }
        const T *slot(size_t index) const { return reinterpret_cast<const T *>(storage + index * sizeof(T)); }

        // Occupancy controls the lifetime of each slot.
        explicit Page(std::pmr::memory_resource *allocation, std::byte *cells, size_t capacity) noexcept
            : resource(allocation), storage(cells), slotCount(uint16_t(capacity)), groups(uint16_t((capacity + 63) / 64)) {
            occupied[groups - 1] = unavailable();
        }
        template<class... Args> T *make(Args &&...args) {
            auto &word = occupied[first];
            unsigned bit = std::countr_zero(~word);
            auto *o = std::construct_at(slot(first * 64 + bit), std::forward<Args>(args)...);
            word |= UINT64_C(1) << bit;
            while (first < groups && occupied[first] == UINT64_MAX)
                ++first;
            return o;
        }
        template <typename Self, typename F> static void visit(Self &page, F f) {
            for (size_t group = 0; group < page.groups; ++group) {
                uint64_t pending = page.occupied[group];
                if (group + 1 == page.groups)
                    pending &= ~page.unavailable();
                while (pending) {
                    unsigned bit = std::countr_zero(pending);
                    f(*std::launder(page.slot(group * 64 + bit)), page.occupied[group], UINT64_C(1) << bit);
                    pending &= pending - 1;
                }
            }
        }
        size_t sweep() {
            size_t live = 0;
            if constexpr (markInPage) {
                for (size_t group = 0; group < groups; ++group) {
                    const auto survivors = std::exchange(marked[group], 0);
                    if constexpr (!std::is_trivially_destructible_v<T>) {
                        auto dead = occupied[group] & ~survivors;
                        if (group + 1 == groups)
                            dead &= ~unavailable();
                        while (dead) {
                            const auto index = group * 64 + std::countr_zero(dead);
                            std::destroy_at(std::launder(slot(index)));
                            dead &= dead - 1;
                        }
                    }
                    live += std::popcount(survivors);
                    occupied[group] = survivors;
                }
                occupied[groups - 1] |= unavailable();
            } else {
                // A full word is common on retained heaps. Walk its slots
                // sequentially instead of repeatedly decoding the next bit.
                for (size_t group = 0; group < groups; ++group) {
                    auto &bits = occupied[group];
                    auto sweepSlot = [&](size_t i) {
                        auto *cell = std::launder(slot(group * 64 + i));
                        if (std::exchange(cell->marked, false))
                            ++live;
                        else {
                            std::destroy_at(cell);
                            bits &= ~(UINT64_C(1) << i);
                        }
                    };
                    if (bits == UINT64_MAX) {
                        const auto count = std::min<size_t>(64, slotCount - group * 64);
                        for (size_t i = 0; i < count; ++i)
                            sweepSlot(i);
                    } else {
                        uint64_t pending = bits;
                        if (group + 1 == groups)
                            pending &= ~unavailable();
                        while (pending) {
                            sweepSlot(std::countr_zero(pending));
                            pending &= pending - 1;
                        }
                    }
                }
            }
            first = 0;
            while (first < groups && occupied[first] == UINT64_MAX)
                ++first;
            return live;
        }
        ~Page() {
            visit(*this, [](T &o, uint64_t &, uint64_t) { std::destroy_at(&o); });
        }
    };

    struct DeletePage {
        void operator()(Page *page) const noexcept {
            auto *resource = page->resource;
            const auto bytes = Page::allocationSize(page->slotCount);
            std::destroy_at(page);
            resource->deallocate(page, bytes, Page::allocationAlignment);
        }
    };
    using PagePtr = std::unique_ptr<Page, DeletePage>;
    std::vector<PagePtr> pages;
    std::vector<Page *> available;
    CellPagePool *firstPages;

    static std::pair<Page *, size_t> markedSlot(const T *cell) requires (markInPage) {
        const auto address = reinterpret_cast<uintptr_t>(cell);
        auto *page = reinterpret_cast<Page *>(address & ~(uintptr_t(compactPageAlignment) - 1));
        // Compact pages always place their first cell immediately after
        // the header. Resolve the bitmap word without loading page->storage.
        const auto offset = address & (compactPageAlignment - 1);
        assert(offset >= sizeof(Page) && (offset - sizeof(Page)) % sizeof(T) == 0);
        const auto index = (offset - sizeof(Page)) / sizeof(T);
        assert(index < page->slotCount && page->occupied[index / 64] & (UINT64_C(1) << (index & 63)));
        return {page, index};
    }

    bool reusePartialPage() {
        if constexpr (Page::packBlock) {
            for (auto &page : pages) {
                if (!page->full()) {
                    available.push_back(page.get());
                    return true;
                }
            }
        }
        return false;
    }
    void grow() {
        available.reserve(1);
        // Small heaps benefit from returning transient pages as soon as
        // they empty. For larger arenas use the system allocator's page cache.
        // Share small allocations during startup and switch to full pages
        // once the arena has filled several of them.
        const bool smallPage = pages.empty() || (firstPages && pages.size() < smallPagesPerArena);
        const auto capacity = Page::capacityFor(smallPage);
        const auto bytes = Page::allocationSize(capacity);
        auto *resource = pages.size() < 32 ? transientMemory() : std::pmr::new_delete_resource();
        if (firstPages) {
            if (smallPage && CellPagePool::accepts(bytes, Page::allocationAlignment))
                resource = firstPages;
            else if (auto *configured = firstPages->configuredResource())
                resource = configured;
        }
        // If the allocator cannot provide a full page, fall back to
        // any unused slots left aside by the last automatic sweep.
        void *block;
        try {
            block = resource->allocate(bytes, Page::allocationAlignment);
        } catch (const MemoryLimitExceeded &) {
            if (reusePartialPage())
                return;
            throw;
        } catch (const std::bad_alloc &) {
            if (reusePartialPage())
                return;
            throw;
        }
        auto *storage = ::new (block) std::byte[bytes];
        PagePtr page(std::construct_at(reinterpret_cast<Page *>(storage), resource,
                                       storage + sizeof(Page), capacity));
        pages.push_back(std::move(page));
        available.push_back(pages.back().get());
    }

  public:
    explicit CellArena(CellPagePool *pool = nullptr) noexcept : firstPages(pool) {}
    static bool mark(T *cell) requires (markInPage) {
        const auto [page, index] = markedSlot(cell);
        const auto mask = UINT64_C(1) << (index & 63);
        auto &bits = page->marked[index / 64];
        if (bits & mask)
            return false;
        bits |= mask;
        return true;
    }
    static bool isMarked(const T *cell) requires (markInPage) {
        const auto [page, index] = markedSlot(cell);
        return page->marked[index / 64] & (UINT64_C(1) << (index & 63));
    }

    ArenaUsage memoryUsage() const {
        ArenaUsage usage{};
        for (const auto &page : pages) {
            for (uint64_t bits : page->occupied)
                usage.cells += std::popcount(bits);
            usage.cells -= page->groups * 64 - page->slotCount;
            usage.bytes += Page::allocationSize(page->slotCount);
        }
        return usage;
    }
    template <typename Inspect> ArenaUsage memoryUsage(Inspect inspect) const {
        ArenaUsage usage{};
        for (const auto &page : pages) {
            usage.bytes += Page::allocationSize(page->slotCount);
            Page::visit(std::as_const(*page), [&](const T &cell, uint64_t, uint64_t) {
                inspect(cell);
                ++usage.cells;
            });
        }
        return usage;
    }
    template<class... Args> T *make(Args &&...args) {
        static_assert(alignof(Page) == Page::usualAlignment);
        static_assert(!Page::packBlock || sizeof(Page) + Page::maxSlots * sizeof(T) <= Page::blockBytes);
        static_assert(!markInPage || sizeof(Page) + Page::maxSlots * sizeof(T) <= compactPageAlignment);
        if (available.empty())
            grow();
        auto *page = available.back();
        auto *cell = page->make(std::forward<Args>(args)...);
        if (page->full())
            available.pop_back();
        return cell;
    }
    size_t sweep(bool releaseEmpty) {
        available.clear();
        size_t live = 0;
        // An automatic sweep keeps one page ready for the next allocation.
        // A host requesting memory back should not keep idle pages per arena.
        bool keptEmpty = releaseEmpty;
        Page *partial = nullptr;
        const size_t released = std::erase_if(pages, [&](auto &page) {
            size_t survivors = page->sweep();
            if (!survivors && keptEmpty)
                return true;
            keptEmpty |= !survivors;
            live += survivors;
            if (!page->full()) {
                available.push_back(page.get());
                if (survivors)
                    partial = page.get();
            }
            return false;
        });
        // When whole pages are turning over, keep the tail of the most
        // recent batch separate from the next one. Otherwise each refresh
        // leaves another mixed page that neither batch can fully release.
        if constexpr (Page::packBlock) {
            if (released && !releaseEmpty && live >= 1024 && partial)
                std::erase(available, partial);
        }
        return live;
    }
};
} // namespace rockjs
