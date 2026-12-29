#pragma once
#include "frontend/syntax_arena.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
namespace rockjs {
enum class FunctionKind : uint8_t {
    Ordinary,
    Method,
    BaseConstructor,
    DerivedConstructor,
    DefaultDerived,
    Field,
    StaticBlock
};
enum class ResourceKind : uint8_t { None, Sync, Async };
enum class Kind : uint8_t {
    Class,
    PrivateName,
    Super,
    NewTarget,
    Yield,
    Await,
    Script,
    Block,
    Empty,
    Expr,
    Let,
    Const,
    Var,
    Binding,
    Function,
    Return,
    If,
    With,
    While,
    Do,
    For,
    Break,
    Continue,
    Throw,
    Name,
    This,
    Number,
    BigInt,
    Regex,
    String,
    Bool,
    Null,
    Array,
    NumericElements,
    Hole,
    Object,
    Property,
    Unary,
    Binary,
    Assign,
    Update,
    Conditional,
    Member,
    Call,
    Construct,
    OptionalChain,
    Sequence,
    Try,
    Template,
    TaggedTemplate,
    Switch,
    Case,
    ForEach,
    Spread,
    ImportMeta,
    ImportCall
};
struct Node;
struct DestroyNode {
    void operator()(Node *) const noexcept;
};
using Tree = std::unique_ptr<Node, DestroyNode>;

// Most expression nodes have at most two children. Store those edges in the
// node itself and use the syntax arena for wider lists.
class NodeChildren {
    static constexpr size_t inlineCapacity = 2;
    static constexpr uintptr_t externalTag = 3, lengthMask = 3;
    static_assert(alignof(std::pmr::memory_resource) > lengthMask);
    using InlineChildren = std::array<Tree, inlineCapacity>;
    struct ExternalChildren {
        Tree *data;
        uint32_t length, capacity;
    };
    union {
        InlineChildren local;
        ExternalChildren external;
    };
    // The arena's alignment leaves enough bits for inline length or the external tag.
    uintptr_t storage;
    size_t inlineLength() const { return storage & lengthMask; }
    bool hasExternalChildren() const { return inlineLength() == externalTag; }
    void setInlineLength(size_t length) { storage = (storage & ~lengthMask) | length; }

  public:
    explicit NodeChildren(std::pmr::memory_resource *arena)
        : local{}, storage(reinterpret_cast<uintptr_t>(arena)) {}
    NodeChildren(const NodeChildren &) = delete;
    NodeChildren &operator=(const NodeChildren &) = delete;
    ~NodeChildren() {
        if (hasExternalChildren()) {
            std::destroy_n(external.data, external.length);
            std::pmr::polymorphic_allocator<Tree>(resource()).deallocate(external.data, external.capacity);
        } else {
            std::destroy_at(&local);
        }
    }
    std::pmr::memory_resource *resource() const {
        return reinterpret_cast<std::pmr::memory_resource *>(storage & ~lengthMask);
    }
    size_t size() const { return hasExternalChildren() ? external.length : inlineLength(); }
    bool empty() const { return inlineLength() == 0; }
    const Tree *begin() const { return hasExternalChildren() ? external.data : local.data(); }
    Tree *begin() { return hasExternalChildren() ? external.data : local.data(); }
    const Tree *end() const { return begin() + size(); }
    Tree *end() { return begin() + size(); }
    const Tree &operator[](size_t i) const { return begin()[i]; }
    Tree &operator[](size_t i) { return begin()[i]; }
    const Tree &front() const { return *begin(); }
    Tree &front() { return *begin(); }
    const Tree &back() const { return end()[-1]; }
    Tree &back() { return end()[-1]; }

    void push_back(Tree child) {
        const auto inlineSize = inlineLength();
        if (inlineSize < inlineCapacity) {
            local[inlineSize] = std::move(child);
            setInlineLength(inlineSize + 1);
            return;
        }
        std::pmr::polymorphic_allocator<Tree> allocator(resource());
        if (inlineSize == inlineCapacity) {
            constexpr uint32_t capacity = inlineCapacity * 2;
            auto *list = allocator.allocate(capacity);
            std::uninitialized_move(local.begin(), local.end(), list);
            std::destroy_at(&local);
            std::construct_at(&external, ExternalChildren{list, inlineCapacity, capacity});
            setInlineLength(externalTag);
        } else if (external.length == external.capacity) {
            constexpr auto maximum = std::min<uint64_t>(UINT32_MAX, SIZE_MAX / sizeof(Tree));
            const auto capacity = uint32_t(std::min(maximum, 2 * uint64_t(external.capacity)));
            if (capacity == external.capacity)
                throw std::bad_array_new_length();
            auto *list = allocator.allocate(capacity);
            std::uninitialized_move_n(external.data, external.length, list);
            std::destroy_n(external.data, external.length);
            allocator.deallocate(external.data, external.capacity);
            external = {list, external.length, capacity};
        }
        std::construct_at(external.data + external.length, std::move(child));
        ++external.length;
    }
};

struct NodeMetadata {
    Tree pattern;
    std::pmr::vector<std::string> params, labels;
    std::pmr::vector<Tree> defaults, parameterPatterns;
    std::string_view sourceText;
    int sourceLine = 0;
    bool exportedBindings = false, deeplyNested = false, streamedBody = false;
    explicit NodeMetadata(std::pmr::memory_resource *storage = std::pmr::get_default_resource())
        : params(storage), labels(storage), defaults(storage), parameterPatterns(storage) {}
};
struct Node {
    // Text belongs to the compilation input or the syntax arena. The
    // emitter interns any name or literal retained in bytecode.
    std::string_view text;
    NodeChildren children;
  private:
    union {
        double numeric = 0;
        NodeMetadata *metadata;
        std::vector<double> *numbers;
    };

  public:
    int line;
    uint16_t height = 1;
    Kind kind;
    FunctionKind functionKind = FunctionKind::Ordinary;
    ResourceKind resource = ResourceKind::None;
    bool legacyNumber : 1 = false, optional : 1 = false, trailingComma : 1 = false;
    bool generator : 1 = false, async : 1 = false, isStatic : 1 = false, parenthesized : 1 = false;
    bool declaration : 1 = false, arrow : 1 = false, rest : 1 = false;
    bool directive : 1 = false, rawStrict : 1 = false, implicitIfBlock : 1 = false, legacyEscape : 1 = false;
    bool postfix : 1 = false, containsDirectEval : 1 = false, continuedDeclaration : 1 = false;
    bool computedMember : 1 = false;

  private:
    bool hasMetadata : 1 = false;

  public:
    uint32_t sourceOffset = UINT32_MAX;
    Node(Kind k, int l, std::string_view t = {},
         std::pmr::memory_resource *resource = std::pmr::get_default_resource())
        : text(t), children(resource), line(l), kind(k) {}
    // A run of numeric literals has the same lifetime as its enclosing
    // array. Only this node owns the contiguous element buffer.
    Node(SyntaxArena &arena, int l, std::vector<double> values)
        : children(&arena), numbers(arena.create<std::vector<double>>(std::move(values))),
          line(l), kind(Kind::NumericElements) {}
    Node(const Node &) = delete;
    Node &operator=(const Node &) = delete;
    ~Node() {
        if (hasMetadata) {
            std::pmr::polymorphic_allocator<NodeMetadata> allocator(children.resource());
            allocator.delete_object(metadata);
        } else if (kind == Kind::NumericElements)
            std::destroy_at(numbers);
    }
    const NodeMetadata &details() const {
        static const NodeMetadata empty;
        return hasMetadata ? *metadata : empty;
    }
    NodeMetadata &ensureDetails() {
        assert(kind != Kind::Number && kind != Kind::NumericElements);
        if (!hasMetadata) {
            auto *storage = children.resource();
            std::pmr::polymorphic_allocator<NodeMetadata> allocator(storage);
            metadata = allocator.new_object<NodeMetadata>(storage);
            hasMetadata = true;
        }
        return *metadata;
    }
    const std::vector<double> &numericElements() const {
        assert(kind == Kind::NumericElements);
        return *numbers;
    }
    double number() const { assert(kind == Kind::Number); return numeric; }
    void setNumber(double value) { assert(kind == Kind::Number); numeric = value; }
    bool isDirectEvalCall() const {
        return kind == Kind::Call && !optional && children[0]->kind == Kind::Name &&
               children[0]->text == "eval";
    }
    void setPattern(Tree pattern) {
        if (pattern->containsDirectEval)
            containsDirectEval = true;
        ensureDetails().pattern = std::move(pattern);
    }
    void add(Tree child) {
        if (child->height >= 512)
            throw std::length_error("expression nesting limit");
        height = std::max(height, uint16_t(child->height + 1));
        if (child->containsDirectEval && child->kind != Kind::Function)
            containsDirectEval = true;
        children.push_back(std::move(child));
    }
};
// Tree owns destruction, including metadata and children. Its enclosing arena
// owns the allocation and always outlives all trees allocated from it.
inline void DestroyNode::operator()(Node *node) const noexcept { std::destroy_at(node); }
inline Tree makeNode(Kind kind, int line, std::string_view text, SyntaxArena *resource) {
    return Tree(resource->create<Node>(kind, line, text, resource));
}
} // namespace rockjs
