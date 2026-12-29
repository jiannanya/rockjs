#pragma once
#include "frontend/syntax.hpp"
#include "platform/transient_memory.hpp"
#include <array>
#include <cstddef>
#include <functional>
#include <memory_resource>
#include <string>
#include <string_view>
#include <vector>
namespace rockjs {
enum class StatementPass { Declarations, Complete };
enum class ScriptMode { Standard, Async };
struct ParseOptions {
    ScriptMode mode = ScriptMode::Standard;
    bool quickJSCompatibility = false;
    bool strict = false;
};
// The declaration pass records sorted source offsets. Pure expression
// blocks need no local scope. A function must also pass the compiler's
// per-statement checks before the parser can discard its complete tree.
using BodyVisitor = std::function<bool(Node &)>;
struct ScriptPlan {
    static constexpr size_t minimumBodySize = 8192;
    std::pmr::vector<size_t> functions, expressionBlocks;
    BodyVisitor acceptStatement;
    explicit ScriptPlan(std::pmr::memory_resource *memory) : functions(memory), expressionBlocks(memory) {}
};
struct BodyReader {
    // Declare the entire prefix before compiling any of its closures.
    std::vector<std::string> declarations;
    std::function<void(const BodyVisitor &)> read;
};
using DeclarationReader = std::function<void(Node &, const BodyReader &)>;
void parseStreamedFunction(std::string_view source, std::string_view filename, ParseOptions, const DeclarationReader &);
void parseStatements(std::string_view source, std::string_view filename, StatementPass, ParseOptions,
                     const std::function<void(const Node &)> &visit, ScriptPlan * = nullptr);
// The input buffer must outlive the tree. Only escaped or synthesized text
// needs separate storage in its arena.
struct SyntaxTree {
  private:
    struct Arena {
        alignas(std::max_align_t) std::array<std::byte, 4096> initial;
        SyntaxArena nodes;
        Arena() : nodes(initial.data(), initial.size(), transientMemory()) {}
    };
    std::unique_ptr<Arena> storage;

  public:
    Tree root;
    SyntaxTree() : storage(std::make_unique<Arena>()) {}
    SyntaxTree(SyntaxTree &&) noexcept = default;
    SyntaxTree &operator=(SyntaxTree &&) = delete;
    SyntaxArena &memory() { return storage->nodes; }
    Node *operator->() const {
        return root.get();
    }
    Node &operator*() const {
        return *root;
    }
};
SyntaxTree parse(std::string_view source, std::string_view filename, ParseOptions = {});
SyntaxTree parseFunctionSource(std::string_view source, std::string_view filename, bool declaration, ParseOptions);
struct DynamicFunctionBoundaries {
    size_t parametersClose, bodyClose;
};
SyntaxTree parseDynamicFunction(std::string_view source, std::string_view filename, DynamicFunctionBoundaries,
                                ParseOptions = {});
bool scriptNeedsMoreInput(std::string_view source, std::string_view filename, ParseOptions = {});
} // namespace rockjs
