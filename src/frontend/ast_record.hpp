#pragma once
#include "frontend/parser.hpp"
#include <atomic>
#include <deque>
#include <memory_resource>

namespace rockjs::ast::detail {
// Only the source-preserving parser instantiates Records. The VM's parser
// still owns its usual 64-byte nodes and releases streamed statements early.
struct Range {
    size_t start = 0, end = 0;
};
struct Parameter {
    Range name;
    size_t start;
    Parameter *next;
};
struct Wrapper {
    Range inner, label;
    Wrapper *next;
};
struct Record : Range {
    Range id;
    Parameter *params = nullptr;
    Wrapper *wrappers = nullptr;
    size_t bodyStart = 0;
    bool computed = false, shorthand = false, word = false;
};
enum class Goal { Script, Expression, Assignment, Block };
struct Records {
    // In this specialization the VM never consumes the tree. The otherwise
    // unused diagnostic slot indexes stable, arena-backed source records.
    std::pmr::deque<Record> positions;
    const std::atomic<bool> *interrupt;
    explicit Records(SyntaxArena &arena, const std::atomic<bool> *flag)
        : positions(&arena), interrupt(flag) {}
    Record &operator[](const Node &node) {
        return positions.at(node.sourceOffset);
    }
};
struct NoRecords {};
} // namespace rockjs::ast::detail
