#include "compiler/source_text.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <utility>

namespace rockjs {
namespace {
constexpr size_t matchFlag = 128;
constexpr size_t minMatch = 4;
constexpr size_t maxMatch = minMatch + matchFlag - 1;

template <class UInt> UInt unaligned(const char *input) {
    UInt value;
    std::memcpy(&value, input, sizeof(value));
    return value;
}

size_t matchLength(const char *previous, const char *current, size_t limit) {
    size_t length = minMatch;
    if constexpr (std::endian::native == std::endian::little || std::endian::native == std::endian::big) {
        while (length + sizeof(uint64_t) <= limit) {
            const auto difference = unaligned<uint64_t>(previous + length) ^ unaligned<uint64_t>(current + length);
            if (difference) {
                if constexpr (std::endian::native == std::endian::little)
                    return length + std::countr_zero(difference) / 8;
                else
                    return length + std::countl_zero(difference) / 8;
            }
            length += sizeof(uint64_t);
        }
    }
    while (length < limit && previous[length] == current[length])
        ++length;
    return length;
}

void appendLiterals(std::pmr::string &out, std::string_view input) {
    while (!input.empty()) {
        const auto length = std::min(input.size(), matchFlag);
        out.push_back(char(length - 1));
        out.append(input.substr(0, length));
        input.remove_prefix(length);
    }
}

void pack(std::pmr::string &out, std::string_view input) {
    std::array<uint16_t, 4096> offsets{};
    size_t cursor = 0, start = 0;
    while (cursor + minMatch <= input.size()) {
        const auto *current = input.data() + cursor;
        const auto word = unaligned<uint32_t>(current);
        auto &entry = offsets[(word * UINT32_C(2654435761)) >> 20];
        const auto previous = entry;
        entry = uint16_t(cursor + 1);
        if (previous) {
            const size_t at = previous - 1;
            const auto *candidate = input.data() + at;
            if (unaligned<uint32_t>(candidate) == word) {
                const auto limit = std::min(maxMatch, input.size() - cursor);
                const auto length = matchLength(candidate, current, limit);
                appendLiterals(out, input.substr(start, cursor - start));
                const auto distance = cursor - at;
                out.push_back(char(matchFlag + length - minMatch));
                out.push_back(char(distance & 255));
                out.push_back(char(distance >> 8));
                start = cursor += length;
                continue;
            }
        }
        ++cursor;
    }
    appendLiterals(out, input.substr(start));
}

void unpack(std::string_view encoded, char *output) {
    size_t at = 0;
    while (!encoded.empty()) {
        const unsigned tag = static_cast<unsigned char>(encoded.front());
        encoded.remove_prefix(1);
        if (tag < matchFlag) {
            const size_t length = tag + 1;
            std::memcpy(output + at, encoded.data(), length);
            at += length;
            encoded.remove_prefix(length);
        } else {
            const size_t distance = static_cast<unsigned char>(encoded[0]) |
                                    (unsigned(static_cast<unsigned char>(encoded[1])) << 8);
            const size_t length = tag - matchFlag + minMatch;
            if (distance >= length) {
                std::memcpy(output + at, output + at - distance, length);
                at += length;
            } else {
                const auto end = at + length;
                for (; at < end; ++at)
                    output[at] = output[at - distance];
            }
            encoded.remove_prefix(2);
        }
    }
}
} // namespace

void SourceText::store(std::string_view source, std::pmr::string *owned, std::span<Range> ranges) {
    assert(!ranges.empty());
    std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) { return a.begin < b.begin; });
    const auto first = ranges.front().begin;
    size_t last = first;
    for (const auto &range : ranges)
        last = std::max(last, range.end);
    if (last - first >= blockSize) {
        // Only functions expose their exact original source. Preserve every
        // block they span and leave unrelated top-level data out of the archive.
        size_t next = 0;
        for (const auto &range : ranges) {
            next = std::max(next, range.begin / blockSize);
            const auto end = (range.end - 1) / blockSize;
            for (; next <= end; ++next) {
                const auto input = source.substr(next * blockSize, blockSize);
                const auto begin = bytes.size();
                pack(bytes, input);
                const bool compressed = bytes.size() - begin < input.size();
                if (!compressed) {
                    bytes.resize(begin);
                    bytes.append(input);
                }
                blocks.push_back({next, begin, compressed});
            }
        }
        if (bytes.size() + blocks.size() * sizeof(Block) < last - first)
            return;
    }
    blocks.clear();
    rawOrigin = first;
    if (owned && first == 0 && last == source.size())
        bytes = std::move(*owned);
    else
        bytes.assign(source.substr(first, last - first));
}

FunctionSource SourceText::reference(size_t offset, size_t size) {
    if (offset <= UINT32_MAX && size < UINT32_MAX)
        return {this, uint32_t(offset), uint32_t(size)};
    if (!wideRanges)
        wideRanges = std::make_unique<std::vector<Range>>();
    const auto index = uint32_t(wideRanges->size());
    wideRanges->push_back({offset, offset + size});
    return {this, index, UINT32_MAX};
}

std::string_view SourceText::slice(const FunctionSource &source, std::string &scratch) const {
    if (source.size != UINT32_MAX)
        return slice(source.offset, source.size, scratch);
    const auto &range = (*wideRanges)[source.offset];
    return slice(range.begin, range.end - range.begin, scratch);
}

std::string_view SourceText::slice(size_t offset, size_t size, std::string &scratch) const {
    if (blocks.empty())
        return std::string_view(bytes).substr(offset - rawOrigin, size);
    auto block = std::lower_bound(blocks.begin(), blocks.end(), offset / blockSize,
                                  [](const Block &entry, size_t index) { return entry.index < index; });
    scratch.clear();
    scratch.reserve(size);
    std::array<char, blockSize> decoded;
    while (size) {
        assert(block != blocks.end() && block->index == offset / blockSize);
        const auto following = block + 1;
        const auto end = following != blocks.end() ? following->offset : bytes.size();
        const auto data = std::string_view(bytes).substr(block->offset, end - block->offset);
        const auto start = offset % blockSize;
        const auto length = std::min(size, blockSize - start);
        if (block->compressed) {
            unpack(data, decoded.data());
            scratch.append(decoded.data() + start, length);
        } else
            scratch.append(data.substr(start, length));
        offset += length;
        size -= length;
        block = following;
    }
    return scratch;
}
} // namespace rockjs
