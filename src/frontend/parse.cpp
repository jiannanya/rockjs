#include "frontend/parser_impl.hpp"

namespace rockjs {
namespace {
// Statement arenas reset after each top-level node. Reuse a small set of
// recently returned blocks until the pass has finished.
class StatementPages final : public std::pmr::memory_resource {
    struct Block {
        void *address = nullptr;
        size_t bytes = 0, alignment = 0;
    };
    std::array<Block, 4> blocks;
    size_t remaining = 64 * 1024;
    std::pmr::memory_resource *upstream = transientMemory();

    void *do_allocate(size_t bytes, size_t alignment) override {
        for (auto &block : blocks) {
            if (!block.address || block.bytes != bytes || block.alignment != alignment)
                continue;
            remaining += bytes;
            return std::exchange(block.address, nullptr);
        }
        return upstream->allocate(bytes, alignment);
    }
    void do_deallocate(void *address, size_t bytes, size_t alignment) override {
        if (bytes <= remaining) {
            for (auto &block : blocks) {
                if (!block.address) {
                    block = {address, bytes, alignment};
                    remaining -= bytes;
                    return;
                }
            }
        }
        upstream->deallocate(address, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }

  public:
    ~StatementPages() override {
        for (const auto &block : blocks)
            if (block.address)
                upstream->deallocate(block.address, block.bytes, block.alignment);
    }
};
} // namespace
void parseStreamedFunction(std::string_view source, std::string_view file, ParseOptions options,
                           const DeclarationReader &consume) {
    SyntaxTree storage;
    Parser(source, file, storage.memory(), options).readDeclaration(consume);
}
void parseStatements(std::string_view source, std::string_view file, StatementPass pass, ParseOptions options,
                     const std::function<void(const Node &)> &visit, ScriptPlan *plan) {
    try {
        alignas(Node) std::byte buffer[8192];
        StatementPages pages;
        SyntaxArena storage(buffer, sizeof(buffer), &pages);
        Parser(source, file, storage, options).visitScript(pass, visit, plan);
    } catch (const std::length_error &e) {
        raiseSyntaxError(file, 1, e.what());
    }
}
SyntaxTree parse(std::string_view source, std::string_view file, ParseOptions options) {
    try {
        SyntaxTree result;
        result.root = Parser(source, file, result.memory(), options).script();
        return result;
    } catch (const std::length_error &e) {
        raiseSyntaxError(file, 1, e.what());
    }
}
SyntaxTree parseFunctionSource(std::string_view source, std::string_view file, bool declaration, ParseOptions options) {
    try {
        SyntaxTree result;
        result.root = Parser(source, file, result.memory(), options).standaloneFunction(declaration);
        return result;
    } catch (const std::length_error &e) {
        raiseSyntaxError(file, 1, e.what());
    }
}
SyntaxTree parseDynamicFunction(std::string_view source, std::string_view file, DynamicFunctionBoundaries boundaries,
                                ParseOptions options) {
    try {
        SyntaxTree result;
        result.root = Parser(source, file, result.memory(), options).dynamicFunction(boundaries);
        return result;
    } catch (const std::length_error &e) {
        raiseSyntaxError(file, 1, e.what());
    }
}
bool scriptNeedsMoreInput(std::string_view source, std::string_view file, ParseOptions options) {
    alignas(Node) std::byte buffer[4096];
    SyntaxArena storage(buffer, sizeof(buffer), transientMemory());
    try {
        options.mode = ScriptMode::Async;
        Parser(source, file, storage, options, false, true)
            .visitScript(StatementPass::Complete, [](const Node &) {});
    } catch (const IncompleteSource &) {
        return true;
    } catch (const MemoryLimitExceeded &) {
        throw;
    } catch (const Error &) {
    } catch (const std::length_error &) {
    }
    return false;
}
ModuleSyntax parseModule(std::string_view source, std::string_view file, ParseOptions options) {
    try {
        ModuleSyntax result;
        Parser(source, file, result.tree.memory(), options, true).module(result);
        return result;
    } catch (const std::length_error &e) {
        raiseSyntaxError(file, 1, e.what());
    }
}
} // namespace rockjs
