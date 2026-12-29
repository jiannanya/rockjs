#pragma once
#include "platform/transient_memory.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rockjs {
namespace bundle { class SourceTable; }
class SourceText;
struct FunctionSource {
    const SourceText *text = nullptr;
    uint32_t offset = 0, size = 0;
    static constexpr uint32_t generatedName = UINT32_C(1) << 31;
    uint32_t line = 0, column = 0;
};

class SourceText {
    friend class bundle::SourceTable;
    static constexpr size_t blockSize = 16384;
    struct Block {
        size_t index;
        size_t offset;
        bool compressed;
    };
    std::pmr::string bytes{transientMemory()};
    std::vector<Block> blocks;
    size_t rawOrigin = 0;
    std::string_view slice(size_t offset, size_t size, std::string &scratch) const;

  public:
    struct Range {
        size_t begin, end;
    };
  private:
    std::unique_ptr<std::vector<Range>> wideRanges;
  public:
    void store(std::string_view source, std::pmr::string *owned, std::span<Range> ranges);
    FunctionSource reference(size_t begin, size_t size);
    std::string_view slice(const FunctionSource &, std::string &scratch) const;
};
} // namespace rockjs
