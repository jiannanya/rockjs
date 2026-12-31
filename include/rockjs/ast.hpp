#pragma once
#include "rockjs/engine.hpp"
#include <iterator>

namespace rockjs::ast {
struct Options {
    bool preserveParens = false;
    const std::atomic<bool> *interrupt = nullptr;
};
struct ParseError : Error {
    size_t pos, line, column; // UTF-8 byte offset, one-based line, zero-based UTF-16 column
    ParseError(std::string_view message, size_t pos, size_t line, size_t column);
};

namespace detail {
struct Builder;
}
class Children;
// All views borrow the owning Tree. Ranges are half-open UTF-8 byte offsets
// in the original source, including the prefix passed to parseExpressionAt.
class NodeView {
    friend struct detail::Builder;
    friend class Children;
    const NodeView *next_ = nullptr, *first_ = nullptr;
    const char *type_ = "", *field_ = "";
    std::string_view text_, source_;
    size_t start_ = 0;
    bool list_ = false;

  public:
    std::string_view typeName() const {
        return type_;
    }
    std::string_view field() const {
        return field_;
    }
    std::string_view source() const {
        return source_;
    }
    size_t start() const {
        return start_;
    }
    size_t end() const {
        return start_ + source_.size();
    }
    // Decoded name, literal text, operator or declaration/property kind.
    std::string_view text() const {
        return text_;
    }
    std::string_view name() const {
        return typeName() == "Identifier" ? text_ : std::string_view{};
    }
    bool listElement() const {
        return list_;
    }
    bool computed = false, shorthand = false, method = false, optional = false;
    bool async = false, generator = false, isStatic = false, prefix = false;
    bool tail = false, invalidEscape = false;
    double number = 0;
    const NodeView *child(std::string_view field) const;
    Children children(std::string_view field = {}) const;
};
class Children {
    friend class NodeView;
    const NodeView *current;
    std::string_view filter;
    void skip();
    Children(const NodeView *node, std::string_view field) : current(node), filter(field) {
        skip();
    }

  public:
    Children begin() const {
        return *this;
    }
    std::default_sentinel_t end() const {
        return {};
    }
    bool operator==(std::default_sentinel_t) const {
        return !current;
    }
    const NodeView &operator*() const {
        return *current;
    }
    Children &operator++();
};
class Tree {
    struct Data;
    std::unique_ptr<Data> data;
    friend Tree parse(std::string_view, Options);
    friend Tree parseExpressionAt(std::string_view, size_t, Options);
    Tree(std::string_view, size_t, bool, Options);

  public:
    Tree(Tree &&) noexcept;
    Tree &operator=(Tree &&) noexcept;
    ~Tree();
    const NodeView &root() const;
};
Tree parse(std::string_view source, Options = {});
Tree parseExpressionAt(std::string_view source, size_t offset, Options = {});
// Read an expression boundary without constructing the public tree. For
// embeddings that perform contextual checks on the complete script later.
size_t expressionEnd(std::string_view source, size_t offset, Options = {});
// Read one value in a comma-delimited list, or a braced statement block.
// Both boundaries include their closing delimiter (if any), not trailing trivia.
size_t assignmentEnd(std::string_view source, size_t offset, Options = {});
size_t blockEnd(std::string_view source, size_t offset, Options = {});
void walk(const NodeView &root, const std::function<void(const NodeView &)> &visit);
// Visit each lexically unresolved identifier once, in source order. The
// boolean denotes shorthand properties requiring an explicit key on rewrite.
void freeReferences(const NodeView &root, const std::function<void(const NodeView &, bool)> &visit);
// Explicit per-context opt-in. JS offsets are UTF-16 code unit indices.
void install(Context &, const std::atomic<bool> *interrupt = nullptr);
} // namespace rockjs::ast
