#include "compiler/instruction_scratch.hpp"
#include "compiler/deferred_function.hpp"
#include "compiler/eval_outline.hpp"
#include "rockjs/engine.hpp"
#include "compiler/arguments.hpp"
#include "compiler/bigint_width_call.hpp"
#include "compiler/binding_index.hpp"
#include "compiler/block_functions.hpp"
#include "compiler/numeric_leaf.hpp"
#include "compiler/program_append.hpp"
#include "compiler/static_binding.hpp"
#include "compiler/string_index.hpp"
#include "runtime/property_access.hpp"
#include "frontend/diagnostics.hpp"
#include "frontend/lexer.hpp"
#include "frontend/module_syntax.hpp"
#include "frontend/parser.hpp"
#include "runtime/bigint.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
namespace rockjs {
namespace {
using K = Kind;
struct Address {
    int depth, slot;
    int importDepth = -1, importSlot = -1;
};
struct Scope {
    int layout, owner;
    int resourceSlot = -1;
};
struct Loop {
    size_t scopes;
    int handlers;
    std::vector<int> breaks, continues;
    bool switchOnly = false, labelOnly = false;
    std::span<const std::string> labels;
    int continueHandlers = -1;
};
enum class DeclarationMode { Eager, Deferred, CheckOnly };
struct ScriptEntry {
    bool completion = false, strict = false;
    ScriptMode mode = ScriptMode::Standard;
    DeclarationMode declarations = DeclarationMode::Eager;
};
struct BodyOptions {
    bool isEval = false;
    ModuleSyntax *module = nullptr;
    bool scriptCompletion = false;
    const EvalOutline *evalOutline = nullptr;
    const BodyReader *reader = nullptr;
};
struct Unit {
    Program &program;
    std::string_view input, file;
    int module;
    int origin;
    bool generatedSource = false;
    size_t evalOuterScopes = 0;
    unsigned withDepth = 0;
    int sourceLine = 0, firstLine = 1;
    uint32_t initialIndent = 0;
    size_t sourceOffset = 0;
    uint32_t previousColumn = 0;
    SourceText *retainedInput = nullptr;
    const FunctionSource *replaying = nullptr;
    std::pmr::vector<SourceText::Range> sourceRanges{transientMemory()};
    std::array<unsigned, 64> integerLiterals{};
    StringIndex localIds;
    StringIndex &ids;
    BindingIndex bindings;
    std::unique_ptr<InstructionScratch> instructionScratch;
    explicit Unit(Program &p, std::string_view source, std::string_view name, int sourceOrigin = rootSourceOrigin)
        : program(p), input(source),
          file(name.empty() ? std::string_view(p.file) : name), module(sourceOrigin >= 0 ? sourceOrigin : -1),
          origin(sourceOrigin), ids(selectStringIndex()) {
        ids.prepare(program.strings);
    }
    StringIndex &selectStringIndex() {
        if (program.strings.size() < 128)
            return localIds;
        if (!program.stringIndex)
            program.stringIndex = std::make_unique<StringIndex>();
        return *program.stringIndex;
    }
    std::pmr::memory_resource *instructionMemory() {
        if (!instructionScratch)
            instructionScratch = std::make_unique<InstructionScratch>();
        return instructionScratch.get();
    }
    uint32_t columnAt(size_t offset, int line) {
        auto character = [](unsigned char byte) { return (byte & 0xc0) != 0x80; };
        uint32_t column = 1;
        if (line == sourceLine && offset >= sourceOffset) {
            column = previousColumn;
            for (size_t i = sourceOffset; i < offset; ++i)
                column += character(input[i]);
        } else if (line == sourceLine && sourceOffset - offset < previousColumn / 2) {
            column = previousColumn;
            for (size_t i = offset; i < sourceOffset; ++i)
                column -= character(input[i]);
        } else {
            column = uint32_t(sourceColumn(input, offset, program.quickJSCompatibility)) +
                     (line == firstLine ? initialIndent : 0);
        }
        sourceLine = line;
        sourceOffset = offset;
        previousColumn = column;
        return column;
    }
    FunctionSource retainSource(std::string_view range, int line, bool useEnd = false) {
        if (range.empty() || input.empty())
            return {};
        const auto offset = size_t(range.data() - input.data());
        FunctionSource source;
        if (replaying && replaying->size != UINT32_MAX && offset <= UINT32_MAX - replaying->offset) {
            // Inner functions share the original archive. Their spelling
            // must not refer to the temporary decompression buffer.
            source = {replaying->text, uint32_t(replaying->offset + offset), uint32_t(range.size())};
        } else if (program.keepSource) {
            if (!retainedInput)
                retainedInput = &program.sources.emplace_back();
            const auto end = offset + range.size();
            // A function's source range is recorded after any nested
            // functions. Its bytes already cover those inner ranges.
            while (!sourceRanges.empty() && sourceRanges.back().begin >= offset && sourceRanges.back().end <= end)
                sourceRanges.pop_back();
            sourceRanges.push_back({offset, end});
            source = retainedInput->reference(offset, range.size());
        }
        if (program.keepSourceLocations && line > 0) {
            source.line = uint32_t(line) | (generatedSource ? FunctionSource::generatedName : 0);
            source.column = columnAt(offset + (useEnd ? range.size() - 1 : 0), line);
        }
        return source;
    }
    void finishSource(std::pmr::string *owned = nullptr) {
        if (retainedInput)
            retainedInput->store(input, owned, sourceRanges);
    }
    int intern(std::string_view name) { return ids.intern(program.strings, name); }
    int internPattern(std::u16string source, const std::string &flags) {
        // Literal evaluation creates a new object with its own lastIndex.
        // Only the immutable matching program is shared. Bound the scan
        // for scripts containing many distinct expressions.
        auto &patterns = program.patterns;
        constexpr size_t lookback = 8;
        const size_t first = patterns.size() - std::min(patterns.size(), lookback);
        for (size_t i = patterns.size(); i > first; --i) {
            const auto &entry = patterns[i - 1];
            if (entry.code ? entry.code->samePattern(source, flags)
                           : entry.pattern == source && entry.flags == flags)
                return int(i - 1);
        }
        if (!replaying)
            Regex::validate(source, flags, program.quickJSCompatibility);
        patterns.push_back({std::move(source), flags, {}});
        return int(patterns.size() - 1);
    }
    int findString(std::string_view name) const { return ids.find(program.strings, name); }
    int findBinding(int layout, int name) { return bindings.find(program.layouts[layout], layout, name); }
    int internNumber(double value) {
        if (value >= 0 && value < double(integerLiterals.size())) {
            const auto integer = unsigned(value);
            if (value == integer && !std::signbit(value)) {
                auto &entry = integerLiterals[integer];
                if (entry)
                    return int(entry - 1);
                const auto index = program.numbers.size();
                program.numbers.push_back(value);
                entry = unsigned(index + 1);
                return int(index);
            }
        }
        const auto index = program.numbers.size();
        program.numbers.push_back(value);
        return int(index);
    }
};
Operator operation(std::string_view op) {
    static constexpr std::pair<std::string_view, Operator> table[] = {
        {"!", Operator::Not},          {"!=", Operator::Ne},        {"!==", Operator::StrictNe},
        {"%", Operator::Mod},          {"&", Operator::And},        {"*", Operator::Times},
        {"**", Operator::Power},       {"+", Operator::Plus},       {"-", Operator::Minus},
        {"/", Operator::Divide},       {"<", Operator::Lt},         {"<<", Operator::Shl},
        {"<=", Operator::Le},          {"==", Operator::Eq},        {"===", Operator::StrictEq},
        {">", Operator::Gt},           {">=", Operator::Ge},        {">>", Operator::Shr},
        {">>>", Operator::Ushr},       {"^", Operator::Xor},        {"in", Operator::In},
        {"instanceof", Operator::Instance}, {"typeof", Operator::Typeof}, {"void", Operator::Void},
        {"|", Operator::Or},           {"~", Operator::Invert}
    };
    auto found = std::lower_bound(std::begin(table), std::end(table), op,
                                 [](const auto &entry, std::string_view name) { return entry.first < name; });
    if (found == std::end(table) || found->first != op)
        throw std::logic_error("unknown operator");
    return found->second;
}
class Emitter {
    using Names = std::pmr::unordered_set<std::string_view>;

    Unit &u;
    int id, line = 1, handlers = 0;
    std::pmr::vector<Instruction> draft;
    std::pmr::vector<Instruction> &instructions;
    bool eval = false;
    bool trackCompletion = false;
    bool deferExpressions = false;
    CompiledModule *module = nullptr;
    std::pmr::vector<Scope> scopes;
    std::pmr::vector<Loop> loops;
    struct BlockAlias {
        int level, slot;
        bool runtime;
    };
    std::pmr::unordered_map<std::string_view, BlockAlias> aliases;
    std::pmr::unordered_map<const Node *, int> blockDeclarations;
    std::pmr::memory_resource *temporaryMemory() const {
        return draft.get_allocator().resource();
    }
    Code &code() {
        return u.program.functions[id];
    }
    [[noreturn]] void fail(std::string_view message) {
        raiseSyntaxError(u.file, line, message);
    }
    enum class DiagnosticPoint { Start, FollowingToken };
    [[noreturn]] void failAt(const Node &node, std::string_view message,
                             DiagnosticPoint point = DiagnosticPoint::Start) {
        if (!u.program.quickJSCompatibility || node.sourceOffset == UINT32_MAX ||
            node.sourceOffset >= u.input.size())
            fail(message);
        size_t offset = node.sourceOffset;
        int sourceLine = node.line;
        if (point == DiagnosticPoint::FollowingToken) {
            // Duplicate names and invalid jumps are diagnosed at the next
            // token. Only walk the identifier and trivia on an error path.
            Lexer lexer(u.input.substr(offset), u.file, false, true);
            const auto token = lexer.next(nullptr, nullptr);
            const auto next = lexer.next(&token, nullptr);
            offset += next.begin;
            sourceLine += next.line - 1;
        }
        raiseSyntaxError(u.file, {sourceLine, u.columnAt(offset, sourceLine)}, message);
    }
    int pc() {
        return int(instructions.size());
    }
    int emit(Op op, int a = 0, int b = 0) {
        int here = pc();
        instructions.push_back({op, a, b, line});
        return here;
    }
    void markLocation(int first, const Node &node) {
        if (!u.program.keepSourceLocations || node.sourceOffset == UINT32_MAX)
            return;
        auto location = u.program.recordLocation({node.line, u.columnAt(node.sourceOffset, node.line)});
        for (auto i = first; i < pc(); ++i)
            instructions[i].line = location;
    }
    void locateLast(const Node &node) { markLocation(pc() - 1, node); }
    void patch(int ip, int dest) {
        instructions[ip].a = dest;
    }
    int layout() {
        u.program.layouts.emplace_back();
        u.program.layouts.back().owner = id;
        return int(u.program.layouts.size() - 1);
    }
    void push(int l) {
        scopes.push_back({l, id});
    }
    int find(int l, std::string_view name) {
        auto key = u.findString(name);
        return key < 0 ? -1 : u.findBinding(l, key);
    }
    int declare(std::string_view name, bool constant = false, bool reuse = false,
                const Node *binding = nullptr) {
        auto &scope = u.program.layouts[scopes.back().layout];
        const int key = u.intern(name);
        const int existing = u.findBinding(scopes.back().layout, key);
        if (existing >= 0) {
            if (!reuse) {
                const auto message = u.program.quickJSCompatibility ? "invalid redefinition of lexical identifier"
                                                                    : "duplicate binding '" + std::string(name) + "'";
                if (binding)
                    failAt(*binding, message, DiagnosticPoint::FollowingToken);
                fail(message);
            }
            return existing;
        }
        return scope.add(key, constant);
    }
    int declareLexical(std::string_view name, bool constant = false, const Node *binding = nullptr) {
        auto slot = declare(name, constant, false, binding);
        u.program.layouts[scopes.back().layout].addLexicalDeclaration(slot);
        return slot;
    }
    static constexpr int dynamicDepth = -2;
    Address address(std::string_view name) {
        const int key = u.intern(name);
        int depth = 0;
        bool dynamic = false, hideImplicitArguments = false;
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it, ++depth) {
            const auto &layout = u.program.layouts[it->layout];
            if (layout.kind == Layout::Kind::With && !name.starts_with('#'))
                dynamic = true;
            int slot = u.findBinding(it->layout, key);
            if (slot >= 0) {
                if (it->owner >= 0) {
                    auto &owner = u.program.functions[it->owner];
                    if (u.program.quickJSCompatibility && scopes.size() - depth <= u.evalOuterScopes &&
                        owner.layout == it->layout)
                        slot = arguments::firstFormal(layout, owner, slot);
                    if (layout.kind == Layout::Kind::FormalArguments && name == "arguments" &&
                        scopes.size() - depth > u.evalOuterScopes) {
                        // Direct source references use the arguments object.
                        // Eval source sees the actual named formal instead.
                        owner.needsArguments = true;
                        if (!dynamic)
                            return {depth + int(owner.layout != it->layout), owner.argumentsSlot};
                    }
                    if (layout.kind == Layout::Kind::ImplicitArguments && name == "arguments" &&
                        scopes.size() - depth <= u.evalOuterScopes)
                        dynamic = true;
                    if (owner.argumentsSlot == slot && owner.layout == it->layout) {
                        // In QuickJS a strict parameter initializer does not
                        // expose the implicit arguments binding to eval.
                        if (u.program.quickJSCompatibility && owner.parameterDefaults && owner.strict &&
                            scopes.size() - depth <= u.evalOuterScopes &&
                            (!depth || (it - 1)->owner != it->owner))
                            hideImplicitArguments = true;
                        if (hideImplicitArguments)
                            continue;
                        owner.needsArguments = true;
                    }
                }
                const auto moduleId = layout.module;
                if (!dynamic && moduleId >= 0)
                    for (const auto &binding : u.program.modules[moduleId].imports)
                        if (!binding.namespaceImport && binding.slot == slot)
                            return {dynamicDepth, key, depth, slot};
                return dynamic ? Address{dynamicDepth, key} : Address{depth, slot};
            }
            if (layout.evalBindings && !name.starts_with('#')) {
                // The name of a named expression remains statically bound
                // in its own body, while a separate eval sees the var it
                // introduced in the function environment.
                if (u.program.quickJSCompatibility && it->owner >= 0 && scopes.size() - depth > u.evalOuterScopes) {
                    const int self = u.program.functions[it->owner].nameLayout;
                    if (self >= 0 && u.findBinding(self, key) >= 0)
                        continue;
                }
                dynamic = true;
            }
        }
        return {dynamic ? dynamicDepth : -1, key};
    }
    // QuickJS resolves assignment references inside a with statement before
    // the RHS (even for a logical assignment). This includes nested functions
    // but a separately compiled eval starts a fresh lexical context.
    Address assignmentAddress(std::string_view name) {
        auto loc = address(name);
        if (u.withDepth && u.program.quickJSCompatibility && loc.depth >= 0) {
            const auto &layout = u.program.layouts[scopes[scopes.size() - 1 - loc.depth].layout];
            if (layout.isConstant(loc.slot) && (code().strict || loc.slot != layout.functionName))
                return {dynamicDepth, layout.nameAt(loc.slot)};
        }
        return loc;
    }
    void prepareWrite(Address loc) {
        auto mode = BindingResolution::Global;
        if (loc.depth == dynamicDepth)
            mode = u.withDepth && u.program.quickJSCompatibility ? BindingResolution::WithWrite
                                                                 : BindingResolution::Dynamic;
        emit(Op::ResolveBinding, loc.slot, int(mode));
    }
    // In a class or a separately compiled eval, an outer object environment
    // is still visible, but QuickJS resolves its writes at the store. An RHS
    // can therefore change which binding receives a compound assignment.
    bool lateWrite(Address loc) const {
        if (loc.depth != dynamicDepth || u.withDepth || !u.program.quickJSCompatibility)
            return false;
        return std::ranges::any_of(scopes, [&](const Scope &scope) {
            return u.program.layouts[scope.layout].kind == Layout::Kind::With;
        });
    }
    void access(Address loc, bool write) {
        int depth = loc.depth, slot = loc.slot;
        if (!write && loc.importDepth >= 0)
            emit(Op::ImportLoad, loc.importDepth, loc.importSlot);
        else if (depth == dynamicDepth) {
            emit(Op::ResolveBinding, slot);
            if (write)
                emit(Op::Swap);
            emit(write ? Op::WriteBinding : Op::ReadBinding);
        } else if (depth < 0)
            emit(write ? Op::PutGlobal : Op::Global, slot);
        else
            emit(write ? Op::Store : Op::Load, depth, slot);
    }
    void access(std::string_view name, bool write) { access(address(name), write); }
    void locateBindingRead(int first, Address binding, const Node &node) {
        if (!u.program.keepSourceLocations)
            return;
        if (binding.depth >= 0) {
            const auto &scope = scopes[scopes.size() - 1 - binding.depth];
            if (scope.owner >= 0) {
                const auto &owner = u.program.functions[scope.owner];
                // These slots have values before body execution. Other local
                // bindings may still be in their temporal dead zone.
                if (scope.layout == owner.layout &&
                    (binding.slot == owner.restSlot ||
                     (binding.slot == owner.argumentsSlot && !owner.parameterDefaults) ||
                     std::find(owner.parameterSlots.begin(), owner.parameterSlots.end(), binding.slot) !=
                         owner.parameterSlots.end() ||
                     std::find(owner.varSlots.begin(), owner.varSlots.end(), binding.slot) != owner.varSlots.end()))
                    return;
            }
        }
        markLocation(first, node);
    }
    template <class F> void names(const Node &n, const F &fn) {
        // A binding pattern cannot introduce a parenthesized identifier.
        // Assignment patterns have their own reference and target checks.
        if (n.parenthesized)
            fail("parenthesized binding target");
        if (n.kind == K::Binding) {
            if (n.details().pattern)
                names(*n.details().pattern, fn);
            else
                fn(n.text);
        } else if (n.kind == K::Name)
            fn(n.text);
        else if (n.kind == K::Array || n.kind == K::Object) {
            for (auto &c : n.children)
                names(*c, fn);
        } else if (n.kind == K::Property)
            names(*n.children[1], fn);
        else if (n.kind == K::Assign || n.kind == K::Spread) {
            if (n.kind == K::Spread && n.children[0]->kind == K::Assign)
                fail("rest binding cannot have a default");
            names(*n.children[0], fn);
        } else if (n.kind != K::Hole)
            fail("invalid binding pattern");
    }
    template <class F> void lexicalNames(const Node &binding, const F &visit) {
        names(binding, [&](std::string_view name) {
            if (name == "let")
                fail("lexical declaration cannot bind let");
            visit(name);
        });
    }
    template <class F> void visitVars(const Node &n, const F &visit) {
        auto child = [&](size_t index) { visitVars(*n.children[index], visit); };
        switch (n.kind) {
        case K::Var:
            for (auto &b : n.children)
                names(*b, [&](std::string_view name) { visit(name, *b); });
            break;
        case K::Script:
        case K::Block:
        case K::Try:
            for (const auto &statement : n.children)
                visitVars(*statement, visit);
            break;
        case K::If:
        case K::While:
        case K::With:
        case K::Switch:
        case K::Case:
            for (size_t i = 1; i < n.children.size(); ++i)
                child(i);
            break;
        case K::For:
        case K::ForEach:
            if (n.children.front()->kind == K::Var)
                child(0);
            child(n.children.size() - 1);
            break;
        case K::Do:
            child(0);
            break;
        default:
            break; // Expressions and nested functions cannot introduce variables in this scope.
        }
    }
    void vars(const Node &n, Names &out) {
        visitVars(n, [&](std::string_view name, const Node &) { out.insert(name); });
    }
    void scriptVariable(std::string_view name, Names &seen) {
        if (seen.insert(name).second)
            code().script->variables.push_back(u.intern(name));
    }
    void finalizeScriptDeclarations() {
        auto &script = *code().script;
        const auto &layout = u.program.layouts[code().layout];
        if (layout.needsLexicalSearchOrder()) {
            const auto &slots = layout.lexicalDeclarations;
            auto order = std::make_unique_for_overwrite<int[]>(slots.size());
            std::copy(slots.begin(), slots.end(), order.get());
            std::sort(order.get(), order.get() + slots.size(),
                      [&](int left, int right) { return layout.nameAt(left) < layout.nameAt(right); });
            script.lexicalSearchOrder = std::move(order);
        }
        std::pmr::unordered_set<int> functions(temporaryMemory());
        std::reverse(script.functions.begin(), script.functions.end());
        std::erase_if(script.functions, [&](const auto &fn) { return !functions.insert(fn.name).second; });
        std::reverse(script.functions.begin(), script.functions.end());
        std::erase_if(script.variables, [&](int name) { return functions.contains(name); });
        functions.insert(script.variables.begin(), script.variables.end());
        for (auto &legacy : script.legacy)
            legacy.define = !functions.contains(legacy.name);
    }
    void blockFunctions(const Node &n, std::vector<const Node *> &found, bool root = false) {
        auto bindings = [this](const Node &pattern, const auto &visit) { names(pattern, visit); };
        collectBlockFunctions(n, found, root, bindings, u.program.quickJSCompatibility);
    }
    void prepareAlias(std::string_view name, bool local) {
        if (aliases.contains(name))
            return;
        int slot;
        if (local) {
            slot = declare(name, false, true);
            if (code().parameterDefaults) {
                emit(Op::Undefined);
                emit(Op::InitDrop, 0, slot);
            } else
                code().varSlots.push_back(slot);
        } else {
            slot = declare("#annex:" + std::string(name));
            int nameId = u.intern(name);
            if (code().script)
                code().script->legacy.push_back({nameId, slot, false});
            else {
                emit(Op::DeclareAnnexVar, nameId);
                emit(Op::InitDrop, 0, slot);
            }
        }
        // Script aliases cross the arena reset between statements.
        aliases.emplace(u.program.strings[u.intern(name)], BlockAlias{int(scopes.size()), slot, !local});
    }
    void updateAlias(const Node &fn) {
        auto declaration = blockDeclarations.find(&fn);
        if (declaration == blockDeclarations.end())
            return;
        const auto &target = aliases.at(fn.text);
        int depth = int(scopes.size()) - target.level;
        int skip = -1;
        if (target.runtime) {
            emit(Op::Load, depth, target.slot);
            skip = emit(Op::False);
        }
        // QuickJS creates a second closure for the outer var at the
        // declaration site, even if the block binding has been reassigned.
        if (u.program.quickJSCompatibility)
            emit(Op::Function, declaration->second);
        else
            emit(Op::Load, 0, find(scopes.back().layout, fn.text));
        if (target.runtime) {
            emit(Op::StoreAnnexVar, u.intern(fn.text), depth);
            patch(skip, pc());
        } else
            emit(Op::StoreDrop, depth, target.slot);
    }
    int compileClosure(const Node &n, std::string_view inferred = {}) {
        // Replay reconstructs just the enclosing script scope. Do not defer
        // inside a lexical block, catch, with or parameter environment.
        if (deferExpressions && scopes.size() == 1 && !n.declaration && n.text.empty() && canDefer(n))
            return deferFunction(n, inferred.empty() ? -1 : u.intern(inferred));
        int child = int(u.program.functions.size());
        u.program.functions.emplace_back();
        Emitter nested(u, child, scopes, u.instructionMemory());
        nested.body(*n.children[0], &n, code().strict);
        u.program.functions[child].source = u.retainSource(n.details().sourceText, n.details().sourceLine);
        if (n.text.empty() && !inferred.empty())
            u.program.functions[child].nameAtom = u.intern(inferred);
        return child;
    }
    void closure(const Node &n, std::string_view inferred = {}) {
        emit(Op::Function, compileClosure(n, inferred));
    }
    void namedExpression(const Node &n, std::string_view name) {
        if (n.kind == K::Class)
            classValue(n, name);
        else if (n.kind == K::Function)
            closure(n, name);
        else
            expr(n);
    }
    static bool ctorKind(FunctionKind k) {
        return k == FunctionKind::BaseConstructor || k == FunctionKind::DerivedConstructor ||
               k == FunctionKind::DefaultDerived;
    }
    Code &methodOwner() {
        for (auto i = scopes.rbegin(); i != scopes.rend(); ++i) {
            if (i->owner < 0)
                continue;
            auto &c = u.program.functions[i->owner];
            if (!c.arrow && !c.evalCode)
                return c;
        }
        // Indirect eval in the global realm inherits the script context.
        return u.program.functions.front();
    }
    void prepareNewTarget(Code &owner) {
        if (owner.newTargetSlot >= 0 || owner.script)
            return;
        owner.newTargetSlot = u.program.layouts[owner.layout].add(u.intern("#newTarget"), true);
    }
    void classValue(const Node &n, std::string_view inferred = {}, bool usePropertyName = false) {
        const auto outerWith = std::exchange(u.withDepth, 0);
        int scope = layout();
        push(scope);
        emit(Op::Enter, scope);
        int nameSlot = n.text.empty() ? -1 : declare(n.text, true);
        bool strict = code().strict;
        code().strict = true;
        if (!strict)
            checkStrictSyntax(n);
        bool derived = n.children[0]->kind != K::Empty;
        if (derived)
            expr(*n.children[0]);
        else
            emit(Op::Undefined);
        for (size_t i = 1; i < n.children.size(); ++i) {
            const auto &element = *n.children[i];
            const auto &key = *element.children[0];
            if (key.kind != K::PrivateName)
                continue;
            auto binding = "#private:" + std::string(key.text);
            if (find(scope, binding) >= 0) {
                bool pair = false;
                for (size_t j = 1; j < i; ++j) {
                    const auto &prior = *n.children[j];
                    const auto &pk = *prior.children[0];
                    if (pk.kind != K::PrivateName || pk.text != key.text)
                        continue;
                    if (prior.isStatic != element.isStatic ||
                        !((prior.text == "get" && element.text == "set") ||
                          (prior.text == "set" && element.text == "get")))
                        fail("duplicate private name");
                    pair = true;
                }
                if (pair)
                    continue;
            }
            int slot = declare(binding, true);
            emit(Op::PrivateSymbol, u.intern(key.text));
            emit(Op::InitDrop, 0, slot);
        }
        const Node *constructor = nullptr;
        for (size_t i = 1; i < n.children.size(); ++i)
            if (n.children[i]->text == "constructor")
                constructor = n.children[i]->children[1].get();
        int constructorId;
        if (constructor)
            constructorId = compileClosure(*constructor);
        else {
            alignas(Node) std::byte buffer[sizeof(Node)];
            SyntaxArena arena(buffer, sizeof(buffer), transientMemory());
            Node fn(K::Function, n.line);
            fn.functionKind = derived ? FunctionKind::DefaultDerived : FunctionKind::BaseConstructor;
            fn.add(makeNode(K::Block, n.line, {}, &arena));
            constructorId = compileClosure(fn);
        }
        auto &constructorSource = u.program.functions[constructorId].source;
        auto source = u.retainSource(n.details().sourceText, constructor ? 0 : n.details().sourceLine, true);
        if (constructor) {
            source.line = constructorSource.line;
            source.column = constructorSource.column;
        }
        constructorSource = source;
        emit(Op::Function, constructorId);
        int constructorName = usePropertyName ? -1 : u.intern(n.text.empty() ? inferred : n.text);
        emit(Op::ClassStart, derived, constructorName);
        for (size_t i = 1; i < n.children.size(); ++i) {
            const auto &el = *n.children[i];
            if (el.text == "constructor")
                continue;
            if (el.text == "block")
                emit(Op::Undefined);
            else {
                expr(*el.children[0]);
                emit(Op::Key);
            }
            closure(*el.children[1]);
            auto kind = el.text == "block"   ? ClassMemberKind::Block
                        : el.text == "field" ? ClassMemberKind::Field
                        : el.text == "get"   ? ClassMemberKind::Getter
                        : el.text == "set"   ? ClassMemberKind::Setter
                                             : ClassMemberKind::Method;
            emit(Op::ClassMember, int(kind), el.isStatic);
        }
        if (nameSlot >= 0)
            emit(Op::Init, 0, nameSlot);
        emit(Op::ClassFinish);
        emit(Op::Leave);
        scopes.pop_back();
        code().strict = strict;
        u.withDepth = outerWith;
    }
    // A repeated var can reuse a binding introduced before its block.
    // QuickJS then checks only lexicals preceding that var. The ordinary
    // ECMAScript path rejects any conflict in the entire block.
    struct VariableOffsets {
        uint32_t first = UINT32_MAX;
        uint32_t lastVar = 0;
    };
    using VariableMap = std::unordered_map<int, VariableOffsets>;
    std::unique_ptr<VariableMap> variableOffsets;
    void noteVariable(int key, uint32_t offset, bool var = false) {
        if (!u.program.quickJSCompatibility)
            return;
        if (!variableOffsets)
            variableOffsets = std::make_unique<VariableMap>();
        auto &positions = (*variableOffsets)[key];
        positions.first = std::min(positions.first, offset);
        if (var)
            positions.lastVar = std::max(positions.lastVar, offset);
    }
    bool varConflict(const Node &block, const Node &lexical, std::string_view name) {
        if (!variableOffsets || block.sourceOffset == UINT32_MAX)
            return true;
        auto found = variableOffsets->find(u.findString(name));
        if (found == variableOffsets->end() || found->second.first >= block.sourceOffset)
            return true;
        bool later = false;
        visitVars(block, [&](std::string_view key, const Node &binding) {
            later |= name == key && binding.sourceOffset > lexical.sourceOffset;
        });
        return later;
    }
    void declareBlockFunction(const Node &block, const Node &fn, const Names &hoisted, Names &ordinary) {
        if (hoisted.contains(fn.text) && varConflict(block, fn, fn.text))
            fail(u.program.quickJSCompatibility ? "invalid redefinition of lexical identifier" : "lexical binding conflicts with var");
        if (!code().strict && !fn.async && !fn.generator && !ordinary.insert(fn.text).second)
            return;
        declareLexical(fn.text);
    }
    [[noreturn]] void conflictingBinding(const Node &block, const Node &lexical, std::string_view name,
                                         std::string_view message) {
        if (!u.program.quickJSCompatibility)
            fail(message);
        // Hoisting visits var declarations before lexical declarations, even
        // when the conflicting var is later in the source.
        const Node *conflict = &lexical;
        visitVars(block, [&](std::string_view other, const Node &binding) {
            if (name == other && binding.sourceOffset > lexical.sourceOffset && conflict == &lexical)
                conflict = &binding;
        });
        failAt(*conflict, message, DiagnosticPoint::FollowingToken);
    }
    void collect(const Node &block, bool top) {
        Names hoisted(temporaryMemory());
        Names ordinary(temporaryMemory());
        for (const auto &item : block.children)
            if (item->kind == K::Let || item->kind == K::Const || (!top && item->kind == K::Function)) {
                vars(block, hoisted);
                break;
            }
        for (auto &s : block.children) {
            if (s->kind == K::Let || s->kind == K::Const)
                for (auto &b : s->children)
                    lexicalNames(*b, [&](auto &name) {
                        if (hoisted.contains(name) && (top || varConflict(block, *b, name)))
                            conflictingBinding(block, *b, name, u.program.quickJSCompatibility ? "invalid redefinition of lexical identifier" : "lexical binding conflicts with var");
                        declareLexical(name, s->kind == K::Const, b.get());
                    });
            if (s->kind == K::Function && !top)
                declareBlockFunction(block, *s, hoisted, ordinary);
        }
    }
    static ResourceKind resourcesIn(const Node &block) {
        auto kind = ResourceKind::None;
        for (const auto &statement : block.children) {
            kind = std::max(kind, statement->resource);
            if (kind == ResourceKind::Async)
                break;
        }
        return kind;
    }
    struct DisposalScope {
        int handler = -1;
        int slot = -1;
        bool async = false;
    };
    DisposalScope beginDisposalScope(ResourceKind kind, int stackEntries = 0) {
        if (kind == ResourceKind::None)
            return {};
        int slot = declare("#resources");
        scopes.back().resourceSlot = slot;
        int handler = emit(Op::Finally, 0, stackEntries);
        ++handlers;
        if (module && kind == ResourceKind::Async)
            module->topLevelAwait = true;
        return {handler, slot, kind == ResourceKind::Async};
    }
    void endDisposalScope(DisposalScope scope) {
        if (scope.handler < 0)
            return;
        const int end = jumpOut({scopes.size(), handlers - 1, {}, {}});
        patch(scope.handler, pc());
        if (scope.async) {
            const int head = pc(), done = emit(Op::DisposeNext, 0, scope.slot);
            const int rejected = emit(Op::Handler, 0, 1);
            ++handlers;
            emit(Op::Await);
            emit(Op::Pop);
            emit(Op::EndHandler);
            --handlers;
            emit(Op::Jump, head);
            patch(rejected, pc());
            emit(Op::DisposalError);
            emit(Op::Jump, head);
            patch(done, pc());
        } else {
            emit(Op::DisposeResources, scope.slot);
        }
        emit(Op::Resume);
        --handlers;
        patch(end, pc());
    }
    static const Node *namedFieldWrite(const Node &stmt) {
        if (stmt.kind != K::Expr || !stmt.details().labels.empty())
            return nullptr;
        const auto &assignment = *stmt.children[0];
        if (assignment.kind != K::Assign || assignment.text != "=")
            return nullptr;
        const auto &target = *assignment.children[0];
        if (target.kind != K::Member || target.children[0]->kind != K::Name ||
            target.children[1]->kind != K::String)
            return nullptr;
        return &assignment;
    }
    std::optional<FieldInitialization::Input> fieldInitializationInput(const Node &value) {
        switch (value.kind) {
        case K::Number:
        case K::String:
        case K::Bool:
        case K::Null:
            return FieldInitialization::Input{};
        default:
            break;
        }
        auto *binding = &value;
        FieldInitialization::Input input;
        if (value.kind == K::Binary && (value.text == "+" || value.text == "-") &&
            value.children[1]->kind == K::Number) {
            binding = value.children[0].get();
            input.operation = value.text == "+" ? Operator::Plus : Operator::Minus;
            input.adjustment = value.children[1]->number();
        }
        if (binding->kind != K::Name)
            return {};
        const auto loc = address(binding->text);
        if (loc.depth < 0)
            return {};
        input.operand = {SourceKind::Local, loc.slot, loc.depth};
        return input;
    }
    std::optional<FieldInitialization::Factory> nullRecordFactory(const Node &declaration,
                                                                 std::string_view receiver) {
        if (declaration.resource != ResourceKind::None || declaration.children.size() != 1)
            return {};
        const auto &binding = *declaration.children.front();
        if (binding.text != receiver || binding.details().pattern || binding.children.size() != 1)
            return {};
        const auto &call = *binding.children.front();
        if (call.kind != K::Call || call.children.size() != 2 || call.children[1]->kind != K::Null)
            return {};
        const auto &member = *call.children.front();
        if (member.kind != K::Member || member.children[0]->kind != K::Name ||
            member.children[1]->kind != K::String || member.children[1]->text != "create")
            return {};
        const auto location = address(member.children[0]->text);
        if (location.depth == dynamicDepth)
            return {};
        return FieldInitialization::Factory{{location.depth, location.slot}, u.intern("create")};
    }
    size_t initializeFields(std::span<const Tree> statements) {
        constexpr size_t minimum = 3;
        if (trackCompletion || statements.size() < minimum)
            return 0;
        const auto &initial = *statements.front();
        const bool createsReceiver = initial.kind == K::Let || initial.kind == K::Const;
        const auto assignments = statements.subspan(createsReceiver ? 1 : 0);
        if (assignments.size() < minimum)
            return 0;
        const auto *first = namedFieldWrite(*assignments.front());
        if (!first)
            return 0;
        const auto &receiver = first->children[0]->children[0]->text;
        const auto factory = createsReceiver ? nullRecordFactory(initial, receiver) : std::nullopt;
        if (createsReceiver && !factory)
            return 0;
        std::array<std::string_view, FieldInitialization::limit> names;
        std::array<FieldInitialization::Input, FieldInitialization::limit> inputs;
        size_t count = 0;
        for (const auto &statement : assignments.first(std::min(assignments.size(), names.size()))) {
            const auto *assignment = namedFieldWrite(*statement);
            if (!assignment || assignment->children[0]->children[0]->text != receiver)
                break;
            const auto &name = assignment->children[0]->children[1]->text;
            if (std::find(names.begin(), names.begin() + count, name) != names.begin() + count)
                break;
            auto input = fieldInitializationInput(*assignment->children[1]);
            if (!input)
                break;
            inputs[count] = *input;
            names[count++] = name;
        }
        if (count < minimum)
            return 0;
        const auto loc = address(receiver);
        if (loc.depth < 0)
            return 0;
        FieldInitialization plan{{loc.depth, loc.slot}, int(u.program.objectLiterals.size()), {}};
        plan.factory = factory;
        std::vector<int> keys;
        keys.reserve(count);
        plan.values.reserve(count);
        line = initial.line;
        const int guard = emit(Op::InitializeFields, 0, int(u.program.fieldInitializations.size()));
        if (factory)
            stmt(initial);
        for (size_t i = 0; i < count; ++i) {
            const auto &statement = assignments[i];
            const auto &assignment = *statement->children[0];
            const auto &target = *assignment.children[0];
            int key = u.intern(target.children[1]->text);
            keys.push_back(key);
            expr(*target.children[0]);
            expr(*assignment.children[1]);
            // Reuse the literal index emitted in the fallback assignment.
            auto input = inputs[i];
            if (input.operand.kind == SourceKind::Local) {
                plan.shared = false;
            } else {
                auto constant = instructions.back();
                SourceKind kind = SourceKind::Number;
                if (constant.op == Op::String)
                    kind = SourceKind::String;
                else if (constant.op == Op::Boolean)
                    kind = SourceKind::Boolean;
                else if (constant.op == Op::Null)
                    kind = SourceKind::Null;
                input.operand = {kind, constant.a};
            }
            plan.values.push_back(input);
            emit(Op::SetNamed, key);
            emit(Op::Pop);
        }
        u.program.fieldInitializations.push_back(std::move(plan));
        u.program.objectLiterals.push_back(std::move(keys));
        patch(guard, pc());
        return count + createsReceiver;
    }
    void functionDeclaration(const Node &fn, bool top) {
        if (top && code().script) {
            code().script->functions.push_back({u.intern(fn.text), compileClosure(fn)});
            return;
        }
        const int function = compileClosure(fn);
        emit(Op::Function, function);
        if (top && eval && !code().strict) {
            // In QuickJS a subsequent var declaration reinitializes a
            // dynamic binding, but leaves static slots and globals alone.
            const int name = u.intern(fn.text);
            const bool laterVar = variableOffsets && variableOffsets->at(name).lastVar > fn.sourceOffset;
            emit(Op::InitializeEvalFunction, name, laterVar);
        } else if (top && fn.text == "arguments" &&
                   u.program.layouts[scopes.back().layout].kind == Layout::Kind::FormalArguments)
            emit(Op::Store, 0, find(scopes.back().layout, fn.text));
        else if (top)
            access(fn.text, true);
        else {
            if (auto binding = blockDeclarations.find(&fn); binding != blockDeclarations.end())
                binding->second = function;
            auto a = address(fn.text);
            emit(Op::Init, a.depth, a.slot);
        }
        emit(Op::Pop);
    }
    void statements(const Node &block, bool top) {
        auto resources = beginDisposalScope(resourcesIn(block));
        for (auto &s : block.children)
            if (s->kind == K::Function)
                functionDeclaration(*s, top);
        auto remaining = std::span(block.children.begin(), block.children.end());
        while (!remaining.empty()) {
            if (auto count = initializeFields(remaining)) {
                remaining = remaining.subspan(count);
                continue;
            }
            const auto &s = remaining.front();
            if (s->kind != K::Function)
                stmt(*s);
            else if (!top)
                updateAlias(*s);
            remaining = remaining.subspan(1);
        }
        endDisposalScope(resources);
    }
    void checkStrictTarget(const Node &n) {
        if (n.kind == K::Name && (n.text == "eval" || n.text == "arguments")) {
            line = n.line;
            fail("invalid strict assignment target '" + std::string(n.text) + "'");
        } else if (n.kind == K::Array || n.kind == K::Object) {
            for (auto &entry : n.children)
                checkStrictTarget(*entry);
        } else if (n.kind == K::Property)
            checkStrictTarget(*n.children[1]);
        else if (n.kind == K::Assign || n.kind == K::Spread)
            checkStrictTarget(*n.children[0]);
    }
    void checkClassInitializer(const Node &n, bool block, bool nestedArrow = false) {
        if (block && !nestedArrow && n.text == "await" &&
            (n.kind == K::Class || n.kind == K::Try || (n.kind == K::Function && n.declaration)))
            fail("invalid await binding in static block");
        if (n.kind == K::Function && !n.arrow)
            return;
        for (const auto &param : n.details().defaults)
            if (param)
                checkClassInitializer(*param, block, nestedArrow);
        nestedArrow |= n.kind == K::Function;
        if (n.kind == K::Name && n.text == "arguments")
            fail("arguments is unavailable in class initializers");
        if (block && !nestedArrow &&
            ((n.kind == K::Return) ||
             ((n.kind == K::Name || n.kind == K::Binding) && n.text == "await") ||
             std::find(n.details().labels.begin(), n.details().labels.end(), "await") != n.details().labels.end()))
            fail("invalid static block syntax");
        if (block && n.arrow && std::find(n.details().params.begin(), n.details().params.end(), "await") != n.details().params.end())
            fail("invalid arrow parameter");
        if (n.details().pattern)
            checkClassInitializer(*n.details().pattern, block, nestedArrow);
        for (const auto &child : n.children)
            checkClassInitializer(*child, block, nestedArrow);
    }
    static bool strictReserved(std::string_view name) {
        switch (name.size()) {
        case 3: return name == "let";
        case 5: return name == "yield";
        case 6: return name == "public" || name == "static";
        case 7: return name == "package" || name == "private";
        case 9: return name == "interface" || name == "protected";
        case 10: return name == "implements";
        default: return false;
        }
    }
    void checkStrictSyntax(const Node &n) {
        const auto &details = n.details();
        if (n.implicitIfBlock)
            fail("conditional function declaration in strict code");
        if (n.kind == K::Function && n.declaration && !details.labels.empty())
            fail("labelled function declaration in strict code");
        if (n.kind == K::With)
            failAt(n, u.program.quickJSCompatibility ? "invalid keyword: with" : "with statement in strict code");
        if (std::any_of(details.labels.begin(), details.labels.end(), strictReserved) ||
            ((n.kind == K::Break || n.kind == K::Continue) && strictReserved(n.text)))
            fail("reserved strict label");
        if ((n.kind == K::Name || n.kind == K::Binding || n.kind == K::Class) && strictReserved(n.text))
            fail("reserved strict identifier");
        if (n.kind == K::Assign || n.kind == K::Update || n.kind == K::ForEach)
            checkStrictTarget(*n.children[0]);
        if (n.kind == K::Binding) {
            if (details.pattern)
                checkStrictTarget(*details.pattern);
            // A class declaration introduces a lexical binding, but the
            // compatibility exception does not extend to let or const.
            else if ((n.text == "eval" || n.text == "arguments") &&
                     !(n.declaration && u.program.quickJSCompatibility))
                fail("invalid strict binding '" + std::string(n.text) + "'");
        }
        if (n.legacyNumber) {
            line = n.line;
            fail("leading-zero number in strict mode");
        }
        if (n.legacyEscape) {
            line = n.line;
            fail("legacy string escape in strict mode");
        }
        if (details.pattern)
            checkStrictSyntax(*details.pattern);
        for (const auto &child : n.children)
            checkStrictSyntax(*child);
    }
    static bool mayCapture(const Node &n) {
        if (n.kind == K::Function || n.kind == K::Class || (n.kind == K::Name && n.text == "eval"))
            return true;
        if (n.kind == K::Binding || n.kind == K::Try) {
            const auto &pattern = n.details().pattern;
            if (pattern && mayCapture(*pattern))
                return true;
        }
        return std::any_of(n.children.begin(), n.children.end(),
                           [](auto &child) { return mayCapture(*child); });
    }
    bool hasDynamicEnvironment() const {
        return std::any_of(scopes.begin(), scopes.end(), [&](const Scope &s) {
            const auto &layout = u.program.layouts[s.layout];
            return layout.kind == Layout::Kind::With || layout.evalBindings;
        });
    }
    bool reusableScope(const Node &n) {
        return !code().async && !code().generator && !code().evalCode && !hasDynamicEnvironment() &&
               !mayCapture(n);
    }
    int emptyLoop(const Node &n) {
        if (trackCompletion)
            return -1;
        bool counted = n.kind == K::For, post = n.kind == K::Do;
        auto &body = *n.children[counted ? 3 : post ? 0 : 1];
        const Node *truncate = nullptr;
        const Node *discarded = nullptr;
        if (body.kind != K::Empty && (body.kind != K::Block || !body.children.empty())) {
            auto *stmt = &body;
            if (stmt->kind == K::Block && stmt->children.size() == 1)
                stmt = stmt->children.front().get();
            if (!counted || stmt->kind != K::Expr)
                return -1;
            const auto &expression = *stmt->children[0];
            if (expression.kind == K::Call && expression.children.size() == 1) {
                const auto &method = *expression.children[0];
                if (method.kind != K::Member || method.children[0]->kind != K::Name ||
                    method.children[1]->kind != K::String)
                    return -1;
                discarded = &method;
            } else {
                if (expression.kind != K::Assign || expression.text != "=")
                    return -1;
                auto &lhs = *expression.children[0];
                if (lhs.kind != K::Member || lhs.children[0]->kind != K::Name ||
                    lhs.children[1]->kind != K::String || lhs.children[1]->text != "length")
                    return -1;
                truncate = &expression;
            }
        }
        auto &test = *n.children[counted || post ? 1 : 0];
        if (test.kind != K::Binary)
            return -1;
        int direction = test.text == "<" || test.text == "<="   ? 1
                        : test.text == ">" || test.text == ">=" ? -1
                                                                : 0;
        if (!direction)
            return -1;
        auto &limit = *test.children[1];
        auto *index = test.children[0].get();
        const Node *step = nullptr;
        bool stepInTest = index->kind == K::Update;
        if (stepInTest) {
            if (counted && n.children[2]->kind != K::Empty)
                return -1;
            step = index;
            index = index->children[0].get();
        } else {
            if (!counted)
                return -1;
            step = n.children[2].get();
        }
        if (step->kind != K::Update || step->text != (direction > 0 ? "++" : "--") ||
            index->kind != K::Name || step->children[0]->kind != K::Name ||
            step->children[0]->text != index->text)
            return -1;
        if ((limit.kind != K::Number && limit.kind != K::Name) ||
            (limit.kind == K::Name && limit.text == index->text))
            return -1;
        auto x = address(index->text),
             bound = limit.kind == K::Number ? Address{-1, 0} : address(limit.text);
        if (x.depth < 0 || (limit.kind == K::Name && bound.depth < 0) ||
            u.program.layouts[scopes[scopes.size() - 1 - x.depth].layout].isConstant(x.slot))
            return -1;
        Location array{-1, -1};
        if (truncate) {
            auto &rhs = *truncate->children[1];
            if (!stepInTest || !step->postfix || direction != -1 || rhs.kind != K::Name ||
                rhs.text != index->text)
                return -1;
            auto loc = address(truncate->children[0]->children[0]->text);
            if (loc.depth == dynamicDepth)
                return -1;
            array = {loc.depth, loc.slot};
        }
        Location receiver{-1, -1};
        int method = -1;
        if (discarded) {
            if (stepInTest)
                return -1;
            auto loc = address(discarded->children[0]->text);
            if (loc.depth == dynamicDepth)
                return -1;
            receiver = {loc.depth, loc.slot};
            method = u.intern(discarded->children[1]->text);
        }
        int plan = int(u.program.counts.size());
        u.program.counts.push_back({{x.depth, x.slot},
                                    {bound.depth, bound.slot},
                                    limit.kind == K::Number ? limit.number() : 0,
                                    direction,
                                    test.text.size() == 2,
                                    stepInTest,
                                    step->postfix,
                                    array,
                                    receiver,
                                    method});
        return emit(Op::CountLoop, 0, plan);
    }
    int reduction(const Node &n) {
        const Node &test = *n.children[1], &step = *n.children[2];
        auto *body = n.children[3].get();
        if (trackCompletion || test.kind != K::Binary || (test.text != "<" && test.text != "<=") ||
            step.kind != K::Update || step.text != "++")
            return -1;
        auto &iterator = *test.children[0];
        auto &limit = *test.children[1];
        auto &increment = *step.children[0];
        if (iterator.kind != K::Name || increment.kind != K::Name || iterator.text != increment.text ||
            (limit.kind != K::Number && limit.kind != K::Name))
            return -1;
        const Node *save = nullptr;
        if (body->kind == K::Block && body->children.size() == 2) {
            const auto &first = *body->children.front();
            if (first.kind != K::Expr)
                return -1;
            save = first.children.front().get();
            if (save->kind != K::Assign || save->text != "=" || save->children[0]->kind != K::Name ||
                save->children[1]->kind != K::Name)
                return -1;
            body = body->children.back().get();
        } else if (body->kind == K::Block && body->children.size() == 1)
            body = body->children[0].get();
        if (body->kind != K::Expr)
            return -1;
        auto &sum = *body->children[0];
        if (sum.kind != K::Assign || sum.children[0]->kind != K::Name)
            return -1;
        auto &total = sum.children[0]->text;
        const Node *piece = sum.children[1].get();
        bool prepend = false;
        if (sum.text == "=") {
            if (piece->kind != K::Binary || piece->text != "+")
                return -1;
            auto &a = *piece->children[0];
            auto &b = *piece->children[1];
            if (a.kind == K::Name && a.text == total)
                piece = &b;
            else if (b.kind == K::Name && b.text == total) {
                piece = &a;
                prepend = true;
            } else
                return -1;
        } else if (sum.text != "+=")
            return -1;
        if ((piece->kind != K::Name && piece->kind != K::String) ||
            (piece->kind == K::Name && piece->text == total))
            return -1;
        if (total == iterator.text ||
            (limit.kind == K::Name && (total == limit.text || iterator.text == limit.text)))
            return -1;
        auto x = address(iterator.text), y = address(total),
             bound = limit.kind == K::Name ? address(limit.text) : Address{-1, 0};
        if (x.depth < 0 || y.depth < 0 || (limit.kind == K::Name && bound.depth < 0))
            return -1;
        for (auto loc : {x, y})
            if (u.program.layouts[scopes[scopes.size() - 1 - loc.depth].layout].isConstant(loc.slot))
                return -1;
        Location previous{-1, -1};
        if (save) {
            auto &name = save->children[0]->text;
            if (save->children[1]->text != total || name == total || name == iterator.text ||
                (limit.kind == K::Name && limit.text == name) ||
                (piece->kind == K::Name && (piece->text == name || piece->text == iterator.text)))
                return -1;
            auto loc = address(name);
            if (loc.depth < 0 ||
                u.program.layouts[scopes[scopes.size() - 1 - loc.depth].layout].isConstant(loc.slot))
                return -1;
            previous = {loc.depth, loc.slot};
        }
        auto plan = int(u.program.reductions.size());
        u.program.reductions.push_back({{x.depth, x.slot},
                                        {y.depth, y.slot},
                                        {bound.depth, bound.slot},
                                        limit.kind == K::Number ? limit.number() : 0,
                                        test.text == "<="});
        if (piece->kind == K::Name && piece->text == iterator.text)
            return emit(Op::RangeSum, 0, plan);
        auto location =
            piece->kind == K::Name ? address(piece->text) : Address{-1, u.intern(piece->text)};
        if (piece->kind == K::Name && location.depth < 0) {
            u.program.reductions.pop_back();
            return -1;
        }
        auto &reduction = u.program.reductions.back();
        reduction.piece = {location.depth, location.slot};
        reduction.prepend = prepend;
        reduction.previous = previous;
        return emit(Op::StringRepeatLoop, 0, plan);
    }
    void declareLoopBindings(const Node &declaration, const Node &body) {
        Names varNames(temporaryMemory());
        vars(body, varNames);
        for (const auto &binding : declaration.children)
            lexicalNames(*binding, [&](std::string_view name) {
                if (varNames.contains(name))
                    fail("loop binding conflicts with var");
                declareLexical(name, declaration.kind == K::Const);
            });
    }
    void loop(const Node &n) {
        bool counted = n.kind == K::For, post = n.kind == K::Do;
        bool scope = counted && (n.children[0]->kind == K::Let || n.children[0]->kind == K::Const);
        auto resourceKind = scope ? n.children[0]->resource : ResourceKind::None;
        bool clone = scope && resourceKind == ResourceKind::None && mayCapture(n);
        DisposalScope resources;
        if (scope) {
            int l = layout();
            push(l);
            declareLoopBindings(*n.children[0], *n.children[3]);
            emit(Op::Enter, l);
            resources = beginDisposalScope(resourceKind);
        }
        if (counted) {
            auto &initial = *n.children[0];
            if (initial.kind == K::Var || scope)
                stmt(initial);
            else if (initial.kind != K::Empty) {
                expr(initial);
                emit(Op::Pop);
            }
            if (clone)
                emit(Op::CloneScope);
        }
        bool staticScope = resourceKind == ResourceKind::None && !hasDynamicEnvironment();
        int fast = staticScope ? emptyLoop(n) : -1;
        if (staticScope && fast < 0 && counted)
            fast = reduction(n);
        // These loop plans use untagged double temporaries. The dialect
        // exposes intermediate number kinds to Array.prototype.sort.
        if (!u.program.quickJSCompatibility && resourceKind == ResourceKind::None && fast < 0 &&
            (counted || n.kind == K::While) && !clone && !trackCompletion) {
            auto resolve = [&](std::string_view name, bool write) -> std::optional<Location> {
                auto loc = address(name);
                if (loc.depth == dynamicDepth)
                    return {};
                if (write && loc.depth >= 0 &&
                    u.program.layouts[scopes[scopes.size() - 1 - loc.depth].layout].isConstant(loc.slot))
                    return {};
                return Location{loc.depth, loc.slot};
            };
            auto plan = compileNumericLoop(n, resolve);
            if (plan) {
                if (plan->nullRecord)
                    plan->nullRecord->createKey = u.intern("create");
                if (!plan->fieldNames.empty()) {
                    std::vector<int> keys;
                    for (const auto &name : plan->fieldNames)
                        keys.push_back(u.intern(name));
                    plan->objectLayout = int(u.program.objectLiterals.size());
                    u.program.objectLiterals.push_back(std::move(keys));
                    plan->fieldNames.clear();
                }
                int id = int(u.program.numericLoops.size());
                u.program.numericLoops.push_back(std::move(*plan));
                fast = emit(Op::NumericLoop, 0, id);
            } else {
                if (auto indexed = compileIndexedLoop(n, resolve)) {
                    int id = int(u.program.indexedLoops.size());
                    u.program.indexedLoops.push_back(std::move(*indexed));
                    fast = emit(Op::IndexedLoop, 0, id);
                } else if (auto ordered = compileOrderedScan(n, resolve)) {
                    int id = int(u.program.orderedScans.size());
                    u.program.orderedScans.push_back(*ordered);
                    fast = emit(Op::OrderedScan, 0, id);
                } else if (counted) {
                    if (auto presence = compileIndexedPresence(n, resolve)) {
                        int id = int(u.program.indexedPresence.size());
                        u.program.indexedPresence.push_back(*presence);
                        fast = emit(Op::IndexedPresence, 0, id);
                    } else if (auto collection = compileCollectionLoop(n, resolve)) {
                        int id = int(u.program.collectionLoops.size());
                        u.program.collectionLoops.push_back(*collection);
                        fast = emit(Op::CollectionLoop, 0, id);
                    }
                }
            }
        }
        int head = pc(), exit = -1;
        auto &test = *n.children[counted || post ? 1 : 0];
        if (!post && test.kind != K::Empty) {
            expr(test);
            exit = emit(Op::False);
        }
        loops.push_back({scopes.size(), handlers, {}, {}, false, false, n.details().labels});
        stmt(*n.children[counted ? 3 : post ? 0 : 1]);
        int step = pc();
        if (clone)
            emit(Op::CloneScope);
        if (counted && n.children[2]->kind != K::Empty) {
            expr(*n.children[2]);
            emit(Op::Pop);
        }
        if (post) {
            expr(test);
            emit(Op::True, head);
        } else
            emit(Op::Jump, head);
        if (fast >= 0)
            patch(fast, pc());
        if (exit >= 0)
            patch(exit, pc());
        for (int p : loops.back().breaks)
            patch(p, pc());
        for (int p : loops.back().continues)
            patch(p, step);
        loops.pop_back();
        endDisposalScope(resources);
        if (scope) {
            emit(Op::Leave);
            scopes.pop_back();
        }
    }
    void tail(const Node &n) {
        if (code().generator || code().async) {
            expr(n);
            emit(Op::Return);
            return;
        }
        if (n.kind == K::Conditional) {
            expr(*n.children[0]);
            int branch = emit(Op::False);
            tail(*n.children[1]);
            patch(branch, pc());
            tail(*n.children[2]);
            return;
        }
        if (n.kind == K::Binary && (n.text == "&&" || n.text == "||" || n.text == "??")) {
            expr(*n.children[0]);
            int skip = shortCircuit(n.text);
            emit(Op::Pop);
            tail(*n.children[1]);
            patch(skip, pc());
            emit(Op::Return);
            return;
        }
        if (n.kind == K::Sequence) {
            expr(*n.children[0]);
            emit(Op::Pop);
            tail(*n.children[1]);
            return;
        }
        expr(n);
        if ((n.kind == K::Call || n.kind == K::TaggedTemplate) && instructions.back().op == Op::Call)
            instructions.back().op = Op::TailCall;
        else if (n.kind == K::Call && instructions.back().op == Op::BigIntWidthNumber)
            instructions.back().a = 1;
        else if (n.kind == K::Call && instructions.back().op == Op::DateRoundTrip)
            instructions.back().b = 1;
        else if (n.kind == K::Call && instructions.back().op == Op::CallList &&
                 Op(instructions.back().a) == Op::Call)
            instructions.back().a = int(Op::TailCall);
        else {
            // Resolve eval at runtime. A shadowing function can tail-call,
            // while direct eval still needs this frame's lexical environment.
            auto &last = instructions.back();
            if (n.kind == K::Call &&
                (last.op == Op::EvalCall || (last.op == Op::CallList && Op(last.a) == Op::EvalCall)))
                last.b = 1;
            emit(Op::Return);
        }
    }
    void locateReturnedCall(const Node &statement) {
        if (handlers || code().async || code().generator || statement.sourceOffset == UINT32_MAX)
            return;
        const auto operation = instructions.back().op;
        if (operation != Op::Call && operation != Op::TailCall && operation != Op::DateRoundTrip)
            return;
        auto *result = statement.children[0].get();
        while (result->kind == K::Sequence)
            result = result->children.back().get();
        if (result->kind == K::Call || result->kind == K::TaggedTemplate)
            locateLast(statement);
    }
    int jumpOut(const Loop &target, bool continuing = false) {
        int limit =
            continuing && target.continueHandlers >= 0 ? target.continueHandlers : target.handlers;
        int depth = int(scopes.size() - target.scopes);
        if (handlers == limit) {
            for (int i = 0; i < depth; i++)
                emit(Op::Leave);
            return emit(Op::Jump);
        }
        u.program.exits.push_back({depth, limit});
        return emit(Op::JumpOut, 0, int(u.program.exits.size() - 1));
    }
    void stmt(const Node &n) {
        for (size_t j = 0; j < n.details().labels.size(); ++j) {
            auto &label = n.details().labels[j];
            if (std::find(n.details().labels.begin(), n.details().labels.begin() + j, label) != n.details().labels.begin() + j)
                fail("duplicate label");
            for (auto &target : loops)
                if (std::find(target.labels.begin(), target.labels.end(), label) != target.labels.end())
                    fail("duplicate label");
        }
        bool plain = !n.details().labels.empty() && n.kind != K::For && n.kind != K::While && n.kind != K::Do &&
                     n.kind != K::ForEach && n.kind != K::Switch;
        if (plain)
            loops.push_back({scopes.size(), handlers, {}, {}, true, true, n.details().labels});
        statement(n);
        if (plain) {
            for (int p : loops.back().breaks)
                patch(p, pc());
            loops.pop_back();
        }
    }
    void resetCompletion() {
        if (trackCompletion)
            emit(Op::ResetCompletion);
    }
    void statement(const Node &n) {
        if (!n.continuedDeclaration)
            line = n.line;
        switch (n.kind) {
        case K::With: {
            expr(*n.children[0]);
            int l = layout();
            u.program.layouts[l].kind = Layout::Kind::With;
            emit(Op::EnterWith, l);
            push(l);
            resetCompletion();
            ++u.withDepth;
            stmt(*n.children[1]);
            --u.withDepth;
            scopes.pop_back();
            emit(Op::Leave);
            break;
        }
        case K::Block: {
            int l = layout();
            push(l);
            collect(n, false);
            if (u.program.layouts[l].bindingCount() == 0) {
                if (size_t(l + 1) == u.program.layouts.size())
                    u.program.layouts.pop_back();
                scopes.pop_back();
                statements(n, false);
            } else {
                const auto simple = [](const Tree &item) {
                    if (item->kind == K::Expr)
                        return true;
                    return (item->kind == K::Let || item->kind == K::Const) &&
                           item->resource == ResourceKind::None &&
                           std::ranges::none_of(item->children, [](const Tree &binding) {
                               return bool(binding->details().pattern);
                           });
                };
                const bool reuse = u.program.layouts[l].bindingCount() <= 4 &&
                                   std::ranges::all_of(n.children, simple) && reusableScope(n);
                emit(Op::Enter, l, int(reuse ? ScopeEntry::ReusableBlock : ScopeEntry::Lexical));
                statements(n, false);
                emit(Op::Leave, int(reuse));
                scopes.pop_back();
            }
            break;
        }
        case K::Var:
        case K::Let:
        case K::Const:
            for (auto &b : n.children) {
                bool dynamic = n.kind == K::Var && !b->details().pattern && !b->children.empty() &&
                               address(b->text).depth == dynamicDepth;
                if (dynamic)
                    emit(Op::ResolveBinding, u.intern(b->text));
                if (b->children.empty()) {
                    if (n.kind == K::Var)
                        continue;
                    emit(Op::Undefined);
                } else
                    namedExpression(*b->children[0], b->text);
                if (n.resource != ResourceKind::None)
                    emit(Op::AddResource, scopes.back().resourceSlot, n.resource == ResourceKind::Async);
                if (b->details().pattern) {
                    bind(*b->details().pattern, n.kind != K::Var);
                    continue;
                }
                if (dynamic)
                    emit(Op::WriteBinding);
                else if (n.kind == K::Var)
                    access(b->text, true);
                else {
                    auto loc = address(b->text);
                    emit(Op::Init, loc.depth, loc.slot);
                }
                emit(Op::Pop);
            }
            break;
        case K::Empty:
            break;
        case K::Expr:
            expr(*n.children[0]);
            emit(trackCompletion ? Op::Completion : Op::Pop);
            break;
        case K::If: {
            resetCompletion();
            expr(*n.children[0]);
            int jump = emit(Op::False);
            stmt(*n.children[1]);
            if (n.children.size() == 3) {
                int end = emit(Op::Jump);
                patch(jump, pc());
                stmt(*n.children[2]);
                patch(end, pc());
            } else
                patch(jump, pc());
            break;
        }
        case K::For:
        case K::While:
        case K::Do:
            resetCompletion();
            loop(n);
            break;
        case K::Switch: {
            resetCompletion();
            expr(*n.children[0]);
            int l = layout();
            push(l);
            emit(Op::Enter, l);
            int test = declare("#switch");
            emit(Op::Init, 0, test);
            emit(Op::Pop);
            Names varNames(temporaryMemory());
            Names ordinary(temporaryMemory());
            vars(n, varNames);
            std::vector<int> targets(n.children.size(), -1);
            size_t def = 0;
            for (size_t i = 1; i < n.children.size(); i++)
                for (size_t j = 1; j < n.children[i]->children.size(); j++) {
                    auto &item = *n.children[i]->children[j];
                    if (item.kind == K::Let || item.kind == K::Const)
                        for (auto &v : item.children)
                            lexicalNames(*v, [&](auto &name) {
                                if (varNames.contains(name) && varConflict(n, *v, name))
                                    fail(u.program.quickJSCompatibility ? "invalid redefinition of lexical identifier" : "lexical binding conflicts with var");
                                declareLexical(name, item.kind == K::Const);
                            });
                    if (item.kind == K::Function)
                        declareBlockFunction(n, item, varNames, ordinary);
                }
            for (size_t i = 1; i < n.children.size(); i++)
                for (size_t j = 1; j < n.children[i]->children.size(); j++) {
                    auto &item = *n.children[i]->children[j];
                    if (item.kind == K::Function)
                        functionDeclaration(item, false);
                }
            for (size_t i = 1; i < n.children.size(); i++) {
                auto &label = *n.children[i]->children[0];
                if (label.kind == K::Empty) {
                    def = i;
                    continue;
                }
                emit(Op::Load, 0, test);
                expr(label);
                emit(Op::Binary, int(Operator::StrictEq));
                targets[i] = emit(Op::True);
            }
            int none = emit(Op::Jump);
            loops.push_back({scopes.size(), handlers, {}, {}, true, false, n.details().labels});
            for (size_t i = 1; i < n.children.size(); i++) {
                patch(i == def ? none : targets[i], pc());
                auto &part = n.children[i]->children;
                for (size_t j = 1; j < part.size(); j++)
                    if (part[j]->kind != K::Function)
                        stmt(*part[j]);
                    else
                        updateAlias(*part[j]);
            }
            if (!def)
                patch(none, pc());
            for (int jump : loops.back().breaks)
                patch(jump, pc());
            loops.pop_back();
            emit(Op::Leave);
            scopes.pop_back();
            break;
        }
        case K::ForEach: {
            resetCompletion();
            if (module && n.text == "await")
                module->topLevelAwait = true;
            auto &left = *n.children[0];
            bool lexical = left.kind == K::Const || left.kind == K::Let;
            bool declaration = lexical || left.kind == K::Var;
            if (declaration && left.children.size() != 1)
                failAt(n, "invalid iteration declaration");
            if (declaration && !left.children[0]->children.empty()) {
                if (code().strict || lexical || n.text != "in" || left.children[0]->details().pattern)
                    failAt(n, !u.program.quickJSCompatibility ? "invalid iteration initializer"
                               : n.text == "in" ? "a declaration in the head of a for-in loop can't have an initializer"
                                                : "a declaration in the head of a for-of loop can't have an initializer");
                stmt(left);
            }
            bool pattern = left.kind == K::Array || left.kind == K::Object;
            if (!declaration && left.kind != K::Name && left.kind != K::Member && !pattern)
                fail("invalid iteration target");
            int l = layout();
            push(l);
            // On the next execution of this loop, a finished environment
            // can supply fresh empty slots. The head is evaluated in that
            // environment so a lexical binding still starts uninitialized.
            const bool reuse = n.text != "await" && left.resource == ResourceKind::None &&
                               (!declaration || !left.children[0]->details().pattern) && !pattern &&
                               reusableScope(n);
            emit(Op::Enter, l, int(reuse ? ScopeEntry::ReusableBlock : ScopeEntry::Lexical));
            int iter = declare("#iterator");
            if (lexical)
                declareLoopBindings(left, *n.children[2]);
            expr(*n.children[1]);
            int fast = -1;
            const bool simpleTarget = left.resource == ResourceKind::None &&
                                      (left.kind == K::Name || (declaration && !left.children[0]->details().pattern));
            // Async iteration must perform every await, including the
            // final one. No synchronous reduction can replace it.
            if (simpleTarget && (n.text == "of" || n.text == "in"))
                fast = enumerableSum(n, declaration ? left.children[0]->text : left.text, false, lexical);
            emit(Op::Iterate, n.text == "await" ? 2 : n.text == "of");
            int generatorFast = -1;
            if (simpleTarget && n.text == "of")
                generatorFast =
                    enumerableSum(n, declaration ? left.children[0]->text : left.text, true, lexical);
            emit(Op::Init, 0, iter);
            emit(Op::Pop);
            int head = pc();
            emit(Op::Load, 0, iter);
            if (n.text == "await") {
                emit(Op::AsyncNext);
                emit(Op::Await);
            }
            int end = emit(n.text == "await" ? Op::IteratorResult : Op::Next);
            int outer = handlers, close = -1;
            if (n.text != "in") {
                close = emit(Op::Finally, 0, 1);
                ++handlers;
            }
            int iterationHandlers = handlers;
            DisposalScope resources;
            if (declaration && left.children[0]->details().pattern) {
                if (lexical)
                    emit(Op::CloneScope);
                emit(Op::Dup);
                bind(*left.children[0]->details().pattern, lexical);
            } else if (pattern) {
                emit(Op::Dup);
                bind(left, false);
            } else if (lexical) {
                emit(Op::CloneScope);
                resources = beginDisposalScope(left.resource, 1);
                if (resources.handler >= 0)
                    emit(Op::AddResource, resources.slot, resources.async);
                emit(Op::Init, 0, find(l, left.children[0]->text));
            } else if (left.kind == K::Member) {
                int temp = declare("#item");
                emit(Op::Init, 0, temp);
                emit(Op::Pop);
                if (superMember(left))
                    superReference(left);
                else
                    ref(left);
                emit(Op::Load, 0, temp);
                emit(superMember(left) ? Op::SuperSet : Op::Set);
            } else
                access(declaration ? left.children[0]->text : left.text, true);
            emit(Op::Pop);
            loops.push_back({scopes.size(), outer, {}, {}, false, false, n.details().labels, iterationHandlers});
            stmt(*n.children[2]);
            endDisposalScope(resources);
            int next = pc();
            if (close >= 0)
                emit(Op::EndHandler);
            emit(Op::Jump, head);
            // QuickJS closes a for-await iterator synchronously, even
            // after normal exhaustion. A break must skip the second site.
            const bool synchronousClose = n.text == "await" && u.program.quickJSCompatibility;
            auto closeIterator = [&] {
                emit(Op::Load, 0, iter);
                if (n.text != "await") {
                    emit(Op::FinishIterator);
                    return;
                }
                int skip = emit(Op::CloseIterator);
                if (!synchronousClose)
                    emit(Op::Await);
                emit(Op::CheckIterResult);
                patch(skip, pc());
            };
            if (close >= 0) {
                patch(close, pc());
                int caught = emit(Op::Handler);
                closeIterator();
                emit(Op::EndHandler);
                int finished = emit(Op::Jump);
                patch(caught, pc());
                emit(Op::RethrowClose);
                patch(finished, pc());
                emit(Op::Resume);
                --handlers;
            }
            if (fast >= 0)
                patch(fast, pc());
            patch(end, pc());
            if (synchronousClose)
                closeIterator();
            if (generatorFast >= 0)
                patch(generatorFast, pc());
            for (int jump : loops.back().breaks)
                patch(jump, pc());
            for (int jump : loops.back().continues)
                patch(jump, next);
            loops.pop_back();
            emit(Op::Leave, int(reuse));
            scopes.pop_back();
            break;
        }
        case K::Break:
        case K::Continue: {
            if (loops.empty())
                failAt(n, !u.program.quickJSCompatibility ? "loop control outside loop"
                           : n.kind == K::Break ? "break must be inside loop or switch" : "continue must be inside loop",
                       DiagnosticPoint::FollowingToken);
            auto it = loops.rbegin();
            for (; it != loops.rend(); ++it) {
                if (!n.text.empty()) {
                    if (std::find(it->labels.begin(), it->labels.end(), n.text) == it->labels.end())
                        continue;
                } else if (it->labelOnly)
                    continue;
                if (n.kind == K::Continue && it->switchOnly) {
                    if (!n.text.empty())
                        failAt(n, "continue target is not a loop", DiagnosticPoint::FollowingToken);
                    continue;
                }
                break;
            }
            if (it == loops.rend())
                failAt(n, "unknown control target", DiagnosticPoint::FollowingToken);
            auto &target = *it;
            (n.kind == K::Break ? target.breaks : target.continues)
                .push_back(jumpOut(target, n.kind == K::Continue));
            break;
        }
        case K::Return:
            if (code().script || eval || module)
                failAt(n, u.program.quickJSCompatibility ? "return not in a function" : "return outside function");
            if (code().functionKind == FunctionKind::Field && !code().parameterSlots.empty()) {
                access("#fieldKey", false);
                const auto &value = *n.children[0];
                if (value.kind == K::Class) {
                    classValue(value, {}, true);
                    emit(Op::Slide, 1);
                } else
                    emit(Op::Function, compileClosure(value), 1);
                emit(Op::Return);
                break;
            }
            if (!n.text.empty()) {
                namedExpression(*n.children[0], n.text);
                emit(Op::Return);
                break;
            }
            if (code().async && code().generator && !n.children.empty()) {
                expr(*n.children[0]);
                emit(Op::Await);
                emit(Op::Return);
                break;
            }
            if (code().strict && !handlers && !n.children.empty()) {
                tail(*n.children[0]);
                locateReturnedCall(n);
                break;
            }
            if (n.children.empty())
                emit(Op::Undefined);
            else {
                expr(*n.children[0]);
                locateReturnedCall(n);
            }
            emit(Op::Return);
            break;
        case K::Throw:
            expr(*n.children[0]);
            emit(Op::Throw);
            break;
        case K::Try: {
            resetCompletion();
            bool final = n.children.size() == 3, caught = n.children[1]->kind != K::Empty;
            int outer = handlers, fin = final ? emit(Op::Finally) : -1;
            if (final)
                ++handlers;
            int target = caught ? emit(Op::Handler) : -1;
            if (caught)
                ++handlers;
            stmt(*n.children[0]);
            if (caught) {
                --handlers;
                emit(Op::EndHandler);
                int end = emit(Op::Jump);
                patch(target, pc());
                resetCompletion();
                int l = layout();
                push(l);
                emit(Op::Enter, l);
                if (n.details().pattern || !n.text.empty()) {
                    Names conflicts(temporaryMemory());
                    const auto &body = *n.children[1];
                    if (n.details().pattern)
                        vars(body, conflicts);
                    // In the QuickJS dialect only an identifier catch
                    // parameter blocks a lexical of the same name.
                    if (!n.details().pattern || !u.program.quickJSCompatibility)
                        for (auto &statement : body.children) {
                            if (statement->kind == K::Function)
                                conflicts.insert(statement->text);
                            if (statement->kind == K::Let || statement->kind == K::Const)
                                for (auto &binding : statement->children)
                                    names(*binding, [&](const auto &name) { conflicts.insert(name); });
                        }
                    auto checkName = [&](std::string_view name) {
                        if (conflicts.contains(name) ||
                            (code().strict &&
                             (name == "eval" || name == "arguments" || strictReserved(name))))
                            fail("invalid catch binding '" + std::string(name) + "'");
                    };
                    if (n.details().pattern) {
                        names(*n.details().pattern, [&](const auto &name) {
                            checkName(name);
                            declareLexical(name);
                        });
                        bind(*n.details().pattern, true);
                    } else {
                        checkName(n.text);
                        if (u.program.quickJSCompatibility)
                            u.program.layouts[l].kind = Layout::Kind::SimpleCatch;
                        emit(Op::InitDrop, 0, declare(n.text));
                    }
                } else
                    emit(Op::Pop);
                stmt(*n.children[1]);
                emit(Op::Leave);
                scopes.pop_back();
                patch(end, pc());
            }
            if (final) {
                int end = jumpOut({scopes.size(), outer, {}, {}});
                patch(fin, pc());
                resetCompletion();
                stmt(*n.children[2]);
                emit(Op::Resume);
                --handlers;
                patch(end, pc());
            }
            break;
        }
        default:
            fail("invalid statement");
        }
    }
    // A for-of reduction may compute a column and then sum that same
    // column. Leave the original loop intact for every failed runtime guard.
    int recordSum(const Node &body, std::string_view item) {
        const Node *term = &body;
        const Node *store = nullptr;
        if (body.kind == K::Block) {
            if (body.children.size() != 2)
                return -1;
            store = body.children[0].get();
            term = body.children[1].get();
            if (store->kind != K::Expr)
                return -1;
            store = store->children[0].get();
            if (store->kind != K::Assign || store->text != "=")
                return -1;
        }
        if (term->kind != K::Expr)
            return -1;
        const auto &add = *term->children[0];
        if (add.kind != K::Assign || add.text != "+=" || add.children[0]->kind != K::Name ||
            add.children[0]->text == item)
            return -1;
        const auto &rhs = *add.children[1];
        if (rhs.kind != K::Member && rhs.kind != K::Binary)
            return -1;

        auto field = [&](const Node &member, RecordSum::Field &out) {
            if (member.kind != K::Member || member.optional || member.children[0]->kind != K::Name ||
                member.children[0]->text != item)
                return false;
            auto *key = member.children[1].get();
            if (key->kind == K::String) {
                out.name = u.intern(key->text);
                return true;
            }
            if (key->kind == K::Member && !key->optional && key->children[1]->kind == K::Number) {
                const auto index = key->children[1]->number();
                if (!(index >= 0 && index <= INT32_MAX) || std::trunc(index) != index)
                    return false;
                out.index = int(index);
                key = key->children[0].get();
            }
            if (key->kind != K::Name || key->text == item || key->text == add.children[0]->text)
                return false;
            auto loc = address(key->text);
            if (loc.depth < -1)
                return false;
            out.binding = {loc.depth, loc.slot};
            return true;
        };
        RecordSum plan;
        if (store) {
            RecordSum::Field read;
            auto &dest = plan.store.emplace();
            if (!field(*store->children[0], dest) || !field(rhs, read) || read.name != dest.name ||
                read.index != dest.index || read.binding.depth != dest.binding.depth ||
                read.binding.slot != dest.binding.slot)
                return -1;
        }
        const auto &value = store ? *store->children[1] : rhs;
        if (value.kind == K::Binary) {
            if (value.text == "+")
                plan.op = RecordSum::Op::Add;
            else if (value.text == "-")
                plan.op = RecordSum::Op::Subtract;
            else if (value.text == "*")
                plan.op = RecordSum::Op::Multiply;
            else if (value.text == "/")
                plan.op = RecordSum::Op::Divide;
            else
                return -1;
            if (!field(*value.children[0], plan.left) || !field(*value.children[1], plan.right))
                return -1;
        } else if (!field(value, plan.left))
            return -1;
        const auto total = address(add.children[0]->text);
        if (total.depth < 0 ||
            u.program.layouts[scopes[scopes.size() - 1 - total.depth].layout].isConstant(total.slot))
            return -1;
        const auto id = int(u.program.enumerableSums.size());
        u.program.enumerableSums.push_back({{-1, -1},
                                            {-1, -1},
                                            {total.depth, total.slot},
                                            false,
                                            true,
                                            std::make_unique<RecordSum>(plan)});
        return emit(Op::EnumerableSum, 0, id);
    }
    int enumerableSum(const Node &n, std::string_view item, bool generator = false,
                      bool lexical = false) {
        const bool keys = n.text == "in";
        if (trackCompletion || hasDynamicEnvironment() || (keys && n.children[1]->kind != K::Name))
            return -1;
        auto &iterable = n.children[1]->text;
        const Node *body = n.children[2].get();
        while (body->kind == K::Block && body->children.size() == 1)
            body = body->children[0].get();
        if (lexical && !keys && !generator && !u.program.quickJSCompatibility) {
            if (int fast = recordSum(*body, item); fast >= 0)
                return fast;
        }
        if (body->kind != K::Expr)
            return -1;
        auto &expr = *body->children[0];
        if (expr.kind != K::Assign || expr.text != "+=" || expr.children[0]->kind != K::Name)
            return -1;
        auto &total = expr.children[0]->text;
        auto &rhs = *expr.children[1];
        if (total == item || (keys && (total == iterable || item == iterable)))
            return -1;
        if (keys) {
            if (rhs.kind != K::Member || rhs.children[0]->kind != K::Name ||
                rhs.children[0]->text != iterable || rhs.children[1]->kind != K::Name ||
                rhs.children[1]->text != item)
                return -1;
        } else if (rhs.kind != K::Name || rhs.text != item)
            return -1;
        auto dest = address(item), acc = address(total);
        for (auto loc : {dest, acc})
            if (loc.depth >= 0 && !(lexical && loc.depth == dest.depth && loc.slot == dest.slot) &&
                u.program.layouts[scopes[scopes.size() - 1 - loc.depth].layout].isConstant(loc.slot))
                return -1;
        int id = int(u.program.enumerableSums.size());
        auto src = keys ? address(iterable) : Address{-1, -1};
        u.program.enumerableSums.push_back(
            {{src.depth, src.slot}, {dest.depth, dest.slot}, {acc.depth, acc.slot}, keys, lexical, {}});
        return emit(generator ? Op::GeneratorSum : Op::EnumerableSum, 0, id);
    }
    void appendElement(const Node &item) {
        if (item.kind == K::Spread) {
            expr(*item.children[0]);
            // Mark spread separately from for-of and destructuring. The
            // compatibility dialect probes @@iterator before acquiring it.
            emit(Op::Iterate, 1, u.program.quickJSCompatibility);
            emit(Op::ArraySpread);
        } else {
            expr(item);
            emit(Op::Append);
        }
    }
    void emitCall(const Node &n, Op operation) {
        auto begin = n.children.begin() + 1;
        bool spread = std::any_of(begin, n.children.end(),
                                  [](const auto &item) { return item->kind == K::Spread; });
        if (spread)
            emit(Op::Array);
        for (auto i = begin; i != n.children.end(); ++i) {
            if (spread)
                appendElement(**i);
            else
                expr(**i);
        }
        if (spread)
            emit(Op::CallList, int(operation));
        else
            emit(operation, int(n.children.size() - 1));
        locateLast(n);
    }
    enum class ChainResult { Value, Method, Delete };
    bool bigIntWidthNumber(const Node &call) {
        auto matched = matchBigIntWidthCall(call);
        if (!matched)
            return false;
        chainPart(matched->number, ChainResult::Method, nullptr);
        chainPart(*call.children[1]->children[0], ChainResult::Method, nullptr);
        expr(matched->width);
        expr(matched->input);
        emit(Op::BigIntWidthNumber);
        return true;
    }
    bool dateRoundTrip(const Node &call) {
        if (call.optional || call.children.size() != 2)
            return false;
        const auto &parser = *call.children[0];
        const auto &conversion = *call.children[1];
        if (parser.kind != K::Member || parser.optional || parser.children[0]->kind != K::Name ||
            parser.children[0]->text != "Date" || parser.children[1]->kind != K::String ||
            parser.children[1]->text != "parse" || conversion.kind != K::Call || conversion.optional ||
            conversion.children.size() != 1)
            return false;
        const auto &formatter = *conversion.children[0];
        if (formatter.kind != K::Member || formatter.optional || formatter.children[1]->kind != K::String)
            return false;
        const auto &method = formatter.children[1]->text;
        if (method != "toISOString" && method != "toUTCString" && method != "toGMTString" && method != "toString")
            return false;
        chainPart(parser, ChainResult::Method, nullptr);
        chainPart(formatter, ChainResult::Method, nullptr);
        int innerPosition = line;
        if (u.program.keepSourceLocations && conversion.sourceOffset != UINT32_MAX)
            innerPosition = u.program.recordLocation(
                {conversion.line, u.columnAt(conversion.sourceOffset, conversion.line)});
        emit(Op::DateRoundTrip, innerPosition);
        locateLast(call);
        return true;
    }
    void chainPart(const Node &n, ChainResult result, std::vector<int> *exits, int receivers = 0) {
        line = n.line;
        if (n.kind == K::OptionalChain) {
            std::vector<int> shortCircuit;
            chainPart(*n.children[0], result, &shortCircuit);
            int end = emit(Op::Jump);
            for (int jump : shortCircuit)
                patch(jump, pc());
            if (result == ChainResult::Method)
                emit(Op::Undefined);
            if (result == ChainResult::Delete)
                emit(Op::Boolean, 1);
            else
                emit(Op::Undefined);
            patch(end, pc());
            return;
        }
        if (n.kind == K::Member) {
            if (superMember(n)) {
                superReference(n);
                emit(Op::SuperGet, int(result == ChainResult::Method),
                     int(result == ChainResult::Delete));
                locateLast(n);
                return;
            }
            if (result == ChainResult::Delete && n.children[1]->kind == K::PrivateName)
                fail("cannot delete private element");
            chainPart(*n.children[0], ChainResult::Value, exits, receivers);
            if (n.optional)
                exits->push_back(emit(Op::OptionalGuard, 0, 1 + receivers));
            auto &key = *n.children[1];
            // A literal in brackets still reports an indexed read in compatibility mode.
            if (usesNamedRead(n)) {
                if (result == ChainResult::Delete) {
                    line = key.line;
                    emit(Op::DeleteNamed, u.intern(key.text));
                } else
                    emit(result == ChainResult::Method ? Op::GetMethodNamed : Op::GetNamed,
                         u.intern(key.text));
            } else {
                expr(key);
                int first = pc();
                // In QuickJS mode a computed delete converts its key before
                // rejecting a nullish base. Reads still check the base first.
                const bool defer = result == ChainResult::Delete && u.program.quickJSCompatibility;
                emit(Op::Key, int(defer ? KeyAccess::Convert : KeyAccess::Read));
                emit(result == ChainResult::Delete   ? Op::Delete
                     : result == ChainResult::Method ? Op::GetMethod
                                                     : Op::Get);
                markLocation(first, n);
                return;
            }
            locateLast(n);
            return;
        }
        if (result == ChainResult::Method && n.kind == K::Name) {
            auto loc = address(n.text);
            if (loc.importDepth >= 0) {
                emit(Op::Undefined);
                emit(Op::ImportLoad, loc.importDepth, loc.importSlot);
                return;
            }
            if (loc.depth == dynamicDepth) {
                int first = pc();
                emit(Op::ResolveBinding, loc.slot);
                emit(Op::MethodBinding);
                markLocation(first, n);
                return;
            }
            emit(Op::Undefined);
            access(loc, false);
            locateBindingRead(pc() - 1, loc, n);
            return;
        }
        if (result == ChainResult::Method)
            emit(Op::Undefined);
        if (n.kind == K::Call) {
            if (result != ChainResult::Delete && (bigIntWidthNumber(n) || dateRoundTrip(n)))
                return;
            auto &callee = *n.children[0];
            if (callee.kind == K::Super) {
                if (methodOwner().functionKind != FunctionKind::DerivedConstructor || n.optional)
                    fail("invalid super call");
                access("#callee", false);
                emit(Op::Dup);
                emit(Op::SuperConstructor);
                access("#newTarget", false);
                emit(Op::Array);
                for (size_t i = 1; i < n.children.size(); ++i)
                    appendElement(*n.children[i]);
                auto loc = address("#this");
                emit(Op::SuperConstruct, loc.depth, loc.slot);
                locateLast(n);
                return;
            }
            int active = receivers + int(result == ChainResult::Method);
            chainPart(callee, ChainResult::Method, exits, active);
            if (n.optional)
                exits->push_back(emit(Op::OptionalGuard, 0, 2 + active));
            bool direct = n.isDirectEvalCall();
            if (direct)
                prepareNewTarget(methodOwner());
            if (direct)
                for (auto &scope : scopes)
                    if (scope.owner >= 0)
                        u.program.functions[scope.owner].needsArguments = true;
            emitCall(n, direct ? Op::EvalCall : Op::Call);
        } else
            expr(n);
        if (result == ChainResult::Delete) {
            emit(Op::Pop);
            emit(Op::Boolean, 1);
        }
    }
    bool usesNamedRead(const Node &member) const {
        return member.children[1]->kind == K::String &&
               !(member.computedMember && u.program.quickJSCompatibility);
    }
    void ref(const Node &n, bool prepareKey = false) {
        if (n.kind != K::Member)
            fail("invalid assignment target");
        expr(*n.children[0]);
        expr(*n.children[1]);
        if (prepareKey) {
            const bool computed = n.computedMember && u.program.quickJSCompatibility;
            emit(Op::Key, int(computed ? KeyAccess::Update : KeyAccess::Read));
            locateLast(n);
        }
    }
    static bool superMember(const Node &lhs) {
        return lhs.kind == K::Member && lhs.children[0]->kind == K::Super;
    }
    void superReference(const Node &member) {
        if (methodOwner().functionKind == FunctionKind::Ordinary || member.optional ||
            member.children[1]->kind == K::PrivateName)
            fail("invalid super property");
        access("#this", false);
        access("#home", false);
        expr(*member.children[1]);
        emit(Op::SuperBase);
        locateLast(member);
    }
    int shortCircuit(std::string_view op) {
        emit(Op::Dup);
        return emit(op == "&&" ? Op::False : op == "||" ? Op::True : Op::NotNull);
    }
    int bindingPattern(const Node &n, bool init) {
        if (n.children.empty() || n.children.size() > BindingPattern::maxEntries)
            return -1;
        BindingPattern pattern{n.kind == K::Array, init, {}};
        for (size_t i = 0; i < n.children.size(); ++i) {
            auto element = staticBindingElement(n, i);
            if (!element)
                return -1;
            using Element = StaticBindingElement::Kind;
            if (element->kind == Element::Hole) {
                pattern.entries.push_back({{-1, -1}, BindingPattern::Skip});
                continue;
            }
            const int key = element->kind == Element::Named ? u.intern(element->key) :
                            element->kind == Element::Rest ? BindingPattern::Rest : int(i);
            auto loc = address(element->target->text);
            if (loc.depth == dynamicDepth)
                return -1;
            if (loc.depth >= 0 && !init &&
                u.program.layouts[scopes[scopes.size() - 1 - loc.depth].layout].isConstant(loc.slot))
                return -1;
            pattern.entries.push_back({{loc.depth, loc.slot}, key});
        }
        int id = int(u.program.bindingPatterns.size());
        u.program.bindingPatterns.push_back(std::move(pattern));
        return emit(Op::Pattern, 0, id);
    }
    void initializeDefault(const Node &assignment) {
        if (assignment.text != "=" || assignment.parenthesized)
            fail("invalid pattern initializer");
        emit(Op::Dup);
        int skip = emit(Op::Defined);
        emit(Op::Pop);
        if (assignment.children[0]->kind == K::Name)
            namedExpression(*assignment.children[1], assignment.children[0]->text);
        else
            expr(*assignment.children[1]);
        patch(skip, pc());
    }
    struct PatternReference {
        enum Kind { None, Binding, Property, Super } kind = None;
        int name = -1;
        int width() const { return int(kind); }
    };
    PatternReference preparePatternReference(const Node &target, bool init) {
        if (init)
            return {};
        const auto &lhs = target.kind == K::Assign ? *target.children[0] : target;
        if (superMember(lhs)) {
            superReference(lhs);
            return {PatternReference::Super};
        }
        if (lhs.kind == K::Member) {
            ref(lhs);
            return {PatternReference::Property};
        }
        if (lhs.kind == K::Name) {
            auto location = assignmentAddress(lhs.text);
            if (location.depth < 0 && !lateWrite(location)) {
                prepareWrite(location);
                return {PatternReference::Binding, location.slot};
            }
        }
        return {};
    }
    void storePatternValue(const Node &target, bool init, PatternReference reference) {
        if (reference.kind == PatternReference::None) {
            if (target.kind == K::Hole)
                emit(Op::Pop);
            else
                bind(target, init);
            return;
        }
        if (target.kind == K::Assign)
            initializeDefault(target);
        if (reference.kind == PatternReference::Binding)
            emit(Op::WriteBinding, reference.name);
        else
            emit(reference.kind == PatternReference::Super ? Op::SuperSet : Op::Set);
        emit(Op::Pop);
    }
    void bind(const Node &n, bool init) {
        if (n.parenthesized && (n.kind == K::Array || n.kind == K::Object))
            fail("parenthesized destructuring pattern");
        switch (n.kind) {
        case K::Name: {
            if (init) {
                auto a = address(n.text);
                emit(Op::Init, a.depth, a.slot);
            } else
                access(n.text, true);
            emit(Op::Pop);
            return;
        }
        case K::Member:
            if (init)
                fail("invalid declaration target");
            ref(n);
            emit(Op::Rotate);
            emit(Op::Set);
            emit(Op::Pop);
            return;
        case K::Assign: {
            initializeDefault(n);
            bind(*n.children[0], init);
            return;
        }
        case K::Array: {
            int fast = bindingPattern(n, init);
            emit(Op::Iterate, 1);
            emit(Op::IteratorGuard);
            ++handlers;
            for (size_t i = 0; i < n.children.size(); i++) {
                auto &item = *n.children[i];
                bool rest = item.kind == K::Spread;
                if (rest && (i + 1 != n.children.size() || n.trailingComma ||
                             item.children[0]->kind == K::Assign))
                    fail("rest element must be last");
                auto &target = rest ? *item.children[0] : item;
                auto reference = preparePatternReference(target, init);
                emit(Op::Dup, reference.width());
                emit(rest ? Op::RestValues : Op::NextValue);
                storePatternValue(target, init, reference);
            }
            --handlers;
            emit(Op::EndHandler);
            emit(Op::FinishIterator);
            if (fast >= 0)
                patch(fast, pc());
            return;
        }
        case K::Object: {
            int fast = bindingPattern(n, init);
            emit(Op::RequireObject);
            bool hasRest = !n.children.empty() && n.children.back()->kind == K::Spread;
            int excluded = 0;
            for (auto &p : n.children) {
                bool rest = p->kind == K::Spread;
                if (rest && (p.get() != n.children.back().get() || p->trailingComma))
                    fail("rest property must be last");
                if (!rest && (p->kind != K::Property ||
                              (!p->text.empty() && p->text != "proto" && p->text != "bindingDefault")))
                    fail("invalid object pattern");
                auto &target = *p->children[rest ? 0 : 1];
                if (rest && target.kind != K::Name && (init || target.kind != K::Member))
                    fail("invalid object rest target");
                int named = !rest && !hasRest && p->children[0]->kind == K::String
                                ? u.intern(p->children[0]->text)
                                : -1;
                if (!rest && named < 0) {
                    expr(*p->children[0]);
                    emit(Op::Key);
                    ++excluded;
                }
                auto reference = preparePatternReference(target, init);
                int referenceSlots = reference.width();
                if (rest)
                    emit(Op::RestObject, excluded, referenceSlots);
                else if (named >= 0) {
                    emit(Op::Dup, referenceSlots);
                    emit(Op::GetNamed, named);
                } else {
                    emit(Op::Dup, excluded + referenceSlots);
                    emit(Op::Dup, referenceSlots + 1);
                    emit(Op::Get);
                }
                storePatternValue(target, init, reference);
                if (!rest && !hasRest && named < 0) {
                    emit(Op::Pop);
                    --excluded;
                }
            }
            for (int i = 0; i <= excluded; ++i)
                emit(Op::Pop);
            if (fast >= 0)
                patch(fast, pc());
            return;
        }
        default:
            fail("invalid binding target");
        }
    }
    bool readsDirectAssignmentValue(const Node &node) {
        switch (node.kind) {
        case K::Number:
        case K::BigInt:
        case K::String:
        case K::Bool:
        case K::Null:
            return true;
        case K::Name:
            return address(node.text).depth >= 0;
        default:
            return false;
        }
    }
    void assign(const Node &n) {
        auto &lhs = *n.children[0];
        bool local = lhs.kind == K::Name;
        bool compound = n.text != "=";
        if (lhs.kind == K::Array || lhs.kind == K::Object) {
            if (lhs.parenthesized || compound)
                fail("invalid assignment target");
            expr(*n.children[1]);
            emit(Op::Dup);
            bind(lhs, false);
            return;
        }
        int named = -1;
        if (lhs.kind == K::Member && !superMember(lhs) &&
            (compound ? usesNamedRead(lhs) : lhs.children[1]->kind == K::String))
            named = u.intern(lhs.children[1]->text);
        auto op = n.text.substr(0, n.text.size() - 1);
        bool logical = op == "&&" || op == "||" || op == "??";
        bool super = superMember(lhs);
        const auto binding = local ? assignmentAddress(lhs.text) : Address{-1, -1};
        const bool dynamic = binding.depth == dynamicDepth;
        const bool globalReference = local && binding.depth < 0 && !dynamic &&
                                     (compound || !readsDirectAssignmentValue(*n.children[1]));
        const bool prepared = (dynamic && !lateWrite(binding)) || globalReference;
        if (prepared) {
            int first = pc();
            prepareWrite(binding);
            if (compound) {
                emit(Op::Dup);
                emit(Op::ReadBinding, binding.slot);
            }
            markLocation(first, lhs);
        } else if (super) {
            superReference(lhs);
            if (compound)
                emit(Op::SuperGet, 0, 2);
            if (compound)
                locateLast(lhs);
        } else if (named >= 0) {
            expr(*lhs.children[0]);
            if (compound) {
                emit(Op::Dup);
                emit(Op::GetNamed, named);
                locateLast(lhs);
            }
        } else if (!local) {
            ref(lhs, compound);
            if (compound) {
                emit(Op::Dup2);
                emit(Op::Get);
                locateLast(lhs);
            }
        } else if (compound) {
            access(binding, false);
            locateLast(lhs);
        }
        int skip = -1;
        if (logical) {
            skip = shortCircuit(op);
            emit(Op::Pop);
        }
        if (local && !lhs.parenthesized && (!compound || logical))
            namedExpression(*n.children[1], lhs.text);
        else
            expr(*n.children[1]);
        if (compound && !logical) {
            emit(Op::Binary, int(operation(op)));
            locateLast(n);
        }
        if (prepared)
            emit(Op::WriteBinding, binding.slot);
        else if (local)
            access(binding, true);
        else if (super)
            emit(Op::SuperSet);
        else if (named >= 0)
            emit(Op::SetNamed, named);
        else
            emit(Op::Set);
        locateLast(lhs);
        if (logical) {
            if (local && !prepared)
                patch(skip, pc());
            else {
                int end = emit(Op::Jump);
                patch(skip, pc());
                emit(Op::Slide, super ? 3 : (named >= 0 || prepared) ? 1 : 2);
                patch(end, pc());
            }
        }
    }
    void expr(const Node &n) {
        line = n.line;
        auto &c = n.children;
        switch (n.kind) {
        case K::Regex: {
            try {
                emit(Op::Regex, u.internPattern(utf16(n.text), n.details().params[0]));
            } catch (const std::invalid_argument &e) {
                if (n.sourceOffset != UINT32_MAX) {
                    const auto column = sourceColumn(u.input, n.sourceOffset, u.program.quickJSCompatibility);
                    raiseSyntaxError(u.file, {line, column, true}, e.what());
                }
                fail(e.what());
            }
            break;
        }
        case K::BigInt:
            emit(Op::BigInt, u.intern(n.text));
            break;
        case K::String:
            emit(Op::String, u.intern(n.text));
            break;
        case K::Number:
            emit(Op::Number, u.internNumber(n.number()));
            break;
        case K::Null:
            emit(Op::Null);
            break;
        case K::Bool:
            emit(Op::Boolean, n.text == "true");
            break;
        case K::Name: {
            int first = pc();
            const auto location = address(n.text);
            access(location, false);
            locateBindingRead(first, location, n);
            break;
        }
        case K::Super:
            fail("invalid super reference");
        case K::PrivateName: {
            auto loc = address("#private:" + std::string(n.text));
            if (loc.depth < 0)
                fail("undeclared private name " + std::string(n.text));
            emit(Op::Load, loc.depth, loc.slot);
            break;
        }
        case K::NewTarget: {
            auto &owner = methodOwner();
            if (owner.thisSlot < 0 || owner.script || (owner.functionKind == FunctionKind::Ordinary &&
                                                       owner.layout == u.program.functions[0].layout))
                fail("invalid new.target");
            prepareNewTarget(owner);
            access("#newTarget", false);
            break;
        }
        case K::Yield:
            if (!code().generator)
                fail("yield outside generator");
            if (c.empty())
                emit(Op::Undefined);
            else
                expr(*c[0]);
            if (n.text == "*")
                emit(Op::Delegate);
            else {
                if (code().async)
                    emit(Op::Await);
                emit(Op::Yield);
            }
            break;
        case K::Await:
            if (module)
                module->topLevelAwait = true;
            if (!code().async)
                fail("await outside async function");
            expr(*c[0]);
            emit(Op::Await);
            break;
        case K::Class:
            classValue(n);
            break;
        case K::ImportMeta:
            emit(Op::ImportMeta);
            break;
        case K::ImportCall: {
            for (const auto &argument : c)
                expr(*argument);
            emit(Op::ImportCall, int(c.size()) | (n.text == "defer" ? deferredImportFlag
                                                : n.text == "source" ? sourceImportFlag : 0), u.origin);
            break;
        }
        case K::This:
            access("#this", false);
            break;
        case K::Function:
            closure(n);
            break;
        case K::Array:
            if (c.size() == 1 && c.front()->kind == K::NumericElements) {
                const auto &values = c.front()->numericElements();
                std::vector<Operand> constants;
                constants.reserve(values.size());
                for (double value : values)
                    constants.push_back({SourceKind::Number, u.internNumber(value)});
                emit(Op::ConstantArray, int(u.program.arrayLiterals.size()));
                u.program.arrayLiterals.push_back(std::move(constants));
                break;
            }
            if (!c.empty()) {
                const bool constant = std::all_of(c.begin(), c.end(), [](const auto &item) {
                    auto k = item->kind;
                    return k == K::Number || k == K::String || k == K::Null || k == K::Bool;
                });
                if (constant) {
                    std::vector<Operand> constants;
                    constants.reserve(c.size());
                    for (const auto &v : c) {
                        if (v->kind == K::Number) {
                            constants.push_back({SourceKind::Number, u.internNumber(v->number())});
                        } else if (v->kind == K::String)
                            constants.push_back({SourceKind::String, u.intern(v->text)});
                        else if (v->kind == K::Null)
                            constants.push_back({SourceKind::Null});
                        else
                            constants.push_back({SourceKind::Boolean, v->text == "true"});
                    }
                    emit(Op::ConstantArray, int(u.program.arrayLiterals.size()));
                    u.program.arrayLiterals.push_back(std::move(constants));
                    break;
                }
                if (c.size() <= 256 && std::none_of(c.begin(), c.end(), [](const auto &item) {
                        return item->kind == K::Spread || item->kind == K::Hole;
                    })) {
                    for (const auto &v : c)
                        expr(*v);
                    emit(Op::PackedArray, int(c.size()));
                    break;
                }
            }
            emit(Op::Array);
            for (auto &item : c)
                if (item->kind == K::Hole)
                    emit(Op::Hole);
                else
                    appendElement(*item);
            break;
        case K::Object: {
            if (!c.empty() && c.size() <= 32) {
                std::vector<int> keys;
                for (const auto &p : c) {
                    if (p->kind != K::Property || !p->text.empty() ||
                        p->children[0]->kind != K::String ||
                        p->children[1]->functionKind == FunctionKind::Method)
                        break;
                    int key = u.intern(p->children[0]->text);
                    if (std::find(keys.begin(), keys.end(), key) != keys.end())
                        break;
                    keys.push_back(key);
                }
                if (keys.size() == c.size()) {
                    for (const auto &p : c)
                        namedExpression(*p->children[1], p->children[0]->text);
                    emit(Op::ShapedLiteral, int(u.program.objectLiterals.size()), int(c.size()));
                    u.program.objectLiterals.push_back(std::move(keys));
                    break;
                }
            }
            bool hasPrototype = false;
            emit(Op::Object);
            for (auto &p : c) {
                if (p->kind == K::Spread) {
                    expr(*p->children[0]);
                    emit(Op::ObjectSpread);
                    continue;
                }
                if (p->text == "bindingDefault")
                    fail("shorthand initializer requires a binding pattern");
                if (p->text == "proto") {
                    if (hasPrototype)
                        fail("duplicate __proto__ property");
                    hasPrototype = true;
                    expr(*p->children[1]);
                    emit(Op::LiteralPrototype);
                    continue;
                }
                if (p->text.empty() && p->children[0]->kind == K::String &&
                    p->children[1]->functionKind != FunctionKind::Method) {
                    namedExpression(*p->children[1], p->children[0]->text);
                    emit(Op::DefineNamed, u.intern(p->children[0]->text));
                    continue;
                }
                const auto &key = *p->children[0];
                const auto &value = *p->children[1];
                const bool method = value.functionKind == FunctionKind::Method;
                const bool inferName = !method && p->text.empty() && value.text.empty();
                expr(key);
                emit(Op::Key);
                if (inferName && value.kind == K::Class)
                    classValue(value, {}, true);
                else
                    expr(value);
                auto function = ObjectLiteralFunction::None;
                if (method)
                    function = ObjectLiteralFunction::Method;
                else if (inferName && value.kind == K::Function)
                    function = ObjectLiteralFunction::InferName;
                emit(Op::Define,
                     p->text == "get"   ? 1
                     : p->text == "set" ? 2
                                        : 0,
                     int(function));
            }
            break;
        }
        case K::OptionalChain:
        case K::Member:
        case K::Call:
            chainPart(n, ChainResult::Value, nullptr);
            break;
        case K::Construct:
            emit(Op::Undefined);
            expr(*c[0]);
            emitCall(n, Op::New);
            break;
        case K::Assign:
            assign(n);
            break;
        case K::Update: {
            auto &lhs = *c[0];
            int flags = (n.text == "--" ? 1 : 0) | (n.postfix ? 2 : 0);
            if (lhs.kind == K::Name) {
                auto a = assignmentAddress(lhs.text);
                if (a.depth == dynamicDepth) {
                    prepareWrite(a);
                    emit(Op::UpdateBinding, flags, lateWrite(a));
                } else if (a.depth < 0)
                    emit(Op::UpdateGlobal, a.slot, flags);
                else {
                    emit(Op::UpdateLocal, a.depth, 4 * a.slot + flags);
                }
            } else if (superMember(lhs)) {
                superReference(lhs);
                emit(Op::SuperUpdate, flags);
            } else if (lhs.kind == K::Member && usesNamedRead(lhs)) {
                expr(*lhs.children[0]);
                emit(Op::UpdateNamed, u.intern(lhs.children[1]->text), flags);
            } else {
                ref(lhs, true);
                emit(Op::UpdateMember, flags);
            }
            locateLast(n);
            break;
        }
        case K::TaggedTemplate: {
            chainPart(*c[0], ChainResult::Method, nullptr);
            const auto &segments = c[1]->children;
            std::vector<TemplateElement> recipe;
            recipe.reserve(segments.size() / 2 + 1);
            for (size_t i = 0; i < segments.size(); i += 2) {
                auto &segment = *segments[i];
                recipe.push_back({segment.kind == K::Empty ? -1 : u.intern(segment.text),
                                  u.intern(segment.children[0]->text)});
            }
            auto site = u.program.templates.size();
            u.program.templates.push_back(std::move(recipe));
            emit(Op::TemplateObject, int(site));
            for (size_t i = 1; i < segments.size(); i += 2)
                expr(*segments[i]);
            emit(Op::Call, int(segments.size() / 2 + 1));
            locateLast(n);
            break;
        }
        case K::Template:
            expr(*c[0]);
            for (size_t i = 1; i < c.size(); ++i) {
                expr(*c[i]);
                if (i % 2)
                    emit(Op::ToString);
                emit(Op::Binary, int(Operator::Plus));
            }
            break;
        case K::Sequence:
            expr(*c[0]);
            emit(Op::Pop);
            expr(*c[1]);
            break;
        case K::Unary: {
            if (n.text == "delete") {
                if (c[0]->kind == K::OptionalChain)
                    chainPart(*c[0], ChainResult::Delete, nullptr);
                else if (c[0]->kind == K::Member)
                    chainPart(*c[0], ChainResult::Delete, nullptr);
                else if (c[0]->kind == K::Name) {
                    if (code().strict)
                        failAt(*c[0], u.program.quickJSCompatibility ? "cannot delete a direct reference in strict mode"
                                                                     : "delete of identifier",
                               DiagnosticPoint::FollowingToken);
                    auto loc = address(c[0]->text);
                    if (loc.depth < 0) {
                        emit(Op::ResolveBinding, loc.slot);
                        emit(Op::DeleteBinding);
                    } else
                        emit(Op::Boolean, false);
                } else {
                    expr(*c[0]);
                    emit(Op::Pop);
                    emit(Op::Boolean, true);
                }
                break;
            }
            if (n.text == "typeof" && c[0]->kind == K::Name) {
                auto a = address(c[0]->text);
                if (a.depth == dynamicDepth) {
                    emit(Op::ResolveBinding, a.slot);
                    emit(Op::TypeBinding);
                    break;
                }
                if (a.depth < 0) {
                    emit(Op::TypeGlobal, a.slot);
                    break;
                }
            }
            expr(*c[0]);
            emit(Op::Unary, int(n.text == "+"   ? Operator::Pos
                                : n.text == "-" ? Operator::Neg
                                                : operation(n.text)));
            locateLast(n);
            break;
        }
        case K::Binary: {
            if (n.text == "&" && c[0]->kind == K::Binary && c[0]->text == ">>") {
                const auto &shift = *c[0];
                auto wordLiteral = [](const Node &operand) -> std::optional<uint32_t> {
                    if (operand.kind != K::BigInt || operand.text.size() > 40)
                        return {};
                    const auto integer = BigInt::parse(operand.text);
                    return integer ? integer->asUint32() : std::nullopt;
                };
                const auto offset = wordLiteral(*shift.children[1]);
                const auto mask = wordLiteral(*c[1]);
                if (offset && *offset < (UINT32_C(1) << 30) && mask) {
                    expr(*shift.children[0]);
                    emit(Op::BigIntBitSlice, int(*offset), std::bit_cast<int32_t>(*mask));
                    locateLast(shift);
                    break;
                }
            }
            expr(*c[0]);
            if (n.text == "&&" || n.text == "||" || n.text == "??") {
                int jump = shortCircuit(n.text);
                emit(Op::Pop);
                expr(*c[1]);
                patch(jump, pc());
            } else {
                expr(*c[1]);
                emit(Op::Binary, int(operation(n.text)));
                locateLast(n);
            }
            break;
        }
        case K::Conditional: {
            expr(*c[0]);
            int alt = emit(Op::False);
            expr(*c[1]);
            int end = emit(Op::Jump);
            patch(alt, pc());
            expr(*c[2]);
            patch(end, pc());
            break;
        }
        default:
            fail("invalid expression");
        }
    }

    static bool validStrictHeader(const Node &fn) {
        const auto restricted = [](std::string_view name) {
            return name == "eval" || name == "arguments" || strictReserved(name);
        };
        const auto &params = fn.details().params;
        if (restricted(fn.text) || params.size() > 32)
            return false;
        for (auto p = params.begin(); p != params.end(); ++p)
            if (restricted(*p) || std::find(params.begin(), p, *p) != p)
                return false;
        return true;
    }
    bool canDefer(const Node &fn) {
        if (!deferred::eligible(fn, true, u.program.quickJSCompatibility))
            return false;
        // The strict walk covers every body. Validate the names and formals
        // of all declarations whose instantiation would otherwise be delayed.
        if (!code().strict)
            return true;
        if (!validStrictHeader(fn))
            return false;
        for (const auto &statement : fn.children[0]->children)
            if (statement->kind == K::Function && !validStrictHeader(*statement))
                return false;
        return true;
    }
    void scriptFunction(const Node &fn, DeclarationMode mode) {
        const int name = u.intern(fn.text);
        if (mode == DeclarationMode::Eager || !canDefer(fn)) {
            if (fn.details().streamedBody)
                throw std::logic_error("streamed declaration cannot be eager");
            code().script->functions.push_back({name, compileClosure(fn)});
            return;
        }
        // The first script pass has already accounted for this global name.
        // A syntax-only check won't instantiate the declaration.
        if (mode == DeclarationMode::CheckOnly)
            return;
        const int index = deferFunction(fn, name);
        code().script->functions.push_back({name, index});
    }
    int deferFunction(const Node &fn, int name) {
        const int index = int(u.program.functions.size());
        auto &out = u.program.functions.emplace_back();
        const auto &info = fn.details();
        out.strict = code().strict;
        out.layout = code().layout; // Enclosing global layout until the first call.
        out.origin = u.origin;
        out.nameAtom = name;
        out.params = int(info.params.size());
        out.source = u.retainSource(info.sourceText, info.sourceLine);
        using D = Code::Deferred;
        out.needsLowering = true;
        out.deferred = !fn.declaration ? D::Expression : info.streamedBody ? D::Streamed : D::Declaration;
        return index;
    }

  public:
    Emitter(Unit &unit, int index, std::span<const Scope> outer = {}, std::pmr::memory_resource *scratch = nullptr)
        : u(unit), id(index), draft(scratch ? scratch : transientMemory()),
          instructions(scratch ? draft : u.program.functions[id].instructions),
          scopes(outer.begin(), outer.end(), temporaryMemory()), loops(temporaryMemory()),
          aliases(temporaryMemory()), blockDeclarations(temporaryMemory()) {}
    void script(std::string_view source, ScriptEntry options) {
        const auto [completion, forceStrict, mode, declarationsMode] = options;
        trackCompletion = completion;
        deferExpressions = declarationsMode == DeclarationMode::Deferred;
        code().strict = forceStrict;
        code().origin = u.origin;
        code().script = std::make_unique<ScriptDeclarations>();
        auto rootLayout = layout();
        push(rootLayout);
        code().layout = rootLayout;
        code().thisSlot = declare("#this");
        std::pmr::unordered_set<int> globals(temporaryMemory());
        std::pmr::vector<int> annexNames(temporaryMemory());
        ScriptPlan plan(temporaryMemory());
        const ParseOptions grammar{mode, u.program.quickJSCompatibility, forceStrict};
        bool directives = true;
        parseStatements(source, u.file, StatementPass::Declarations, grammar, [&](const Node &s) {
            if (directives && s.kind == K::Expr && s.children[0]->directive)
                code().strict |= s.children[0]->rawStrict;
            else
                directives = false;
            visitVars(s, [&](std::string_view name, const Node &binding) {
                const int key = u.intern(name);
                noteVariable(key, binding.sourceOffset);
                if (globals.insert(key).second)
                    code().script->variables.push_back(key);
            });
            if (!code().strict) {
                std::vector<const Node *> candidates;
                blockFunctions(s, candidates);
                for (auto *fn : candidates)
                    annexNames.push_back(u.intern(fn->text));
            }
            if (s.kind == K::Function) {
                const int key = u.intern(s.text);
                globals.insert(key);
                noteVariable(key, s.sourceOffset);
                const auto text = s.details().sourceText;
                if (declarationsMode != DeclarationMode::Eager && text.size() >= ScriptPlan::minimumBodySize &&
                    canDefer(s))
                    plan.functions.push_back(size_t(text.data() - source.data()));
            }
            if (s.kind == K::Let || s.kind == K::Const)
                for (const auto &binding : s.children)
                    lexicalNames(*binding, [&](std::string_view name) {
                        declareLexical(name, s.kind == K::Const, binding.get());
                    });
        }, &plan);
        const auto &declarations = u.program.layouts[rootLayout];
        for (const auto slot : declarations.lexicalDeclarations) {
            const int name = declarations.nameAt(slot);
            if (globals.contains(name))
                fail("duplicate binding '" + u.program.strings[name] + "'");
        }
        for (int name : annexNames)
            if (u.findBinding(rootLayout, name) < 0)
                prepareAlias(u.program.strings[name], false);
        plan.acceptStatement = [&](const Node &item) {
            // A leading group of ordinary declarations can be hoisted by
            // name. Other local bindings and nested scopes need the full tree.
            if (item.containsDirectEval || item.height > 30)
                return false;
            if (item.kind == K::Function) {
                if (!item.declaration || !deferred::eligible(item, false, u.program.quickJSCompatibility) ||
                    (code().strict && !validStrictHeader(item)))
                    return false;
            } else if ((item.kind != K::Expr && item.kind != K::Return && item.kind != K::Empty) ||
                       !deferred::simple(item, u.program.quickJSCompatibility))
                return false;
            if (code().strict)
                checkStrictSyntax(item);
            return true;
        };
        parseStatements(source, u.file, StatementPass::Complete, grammar, [&](const Node &s) {
            if (code().strict)
                checkStrictSyntax(s);
            if (s.kind == K::Function) {
                scriptFunction(s, declarationsMode);
            } else {
                if (!aliases.empty()) {
                    std::vector<const Node *> candidates;
                    blockFunctions(s, candidates);
                    for (auto *fn : candidates)
                        if (aliases.contains(fn->text))
                            blockDeclarations.emplace(fn, -1);
                }
                stmt(s);
                blockDeclarations.clear();
            }
        }, &plan);
        finalizeScriptDeclarations();
        if (!trackCompletion)
            emit(Op::Undefined);
        emit(Op::Return, trackCompletion);
        fuseInstructions(u.program, code(), instructions);
        if (u.program.useRegisters)
            prepareRegisters(u.program, code());
    }
    void moduleBindings(ModuleSyntax &parsed, int layout) {
        using Kind = ExportDeclaration::Kind;
        module->requests = std::move(parsed.requests);
        for (const auto &binding : parsed.imports) {
            if (binding.local == "arguments" || binding.local == "eval" || strictReserved(binding.local))
                fail("invalid import binding");
            int slot = declareLexical(binding.local, true);
            module->imports.push_back({slot, binding.request, binding.namespaceImport, binding.imported});
        }
        for (const auto &stmt : parsed.tree.root->children) {
            if (stmt->kind == K::Function)
                declareLexical(stmt->text);
            if (!stmt->details().exportedBindings)
                continue;
            auto add = [&](std::string_view name) {
                parsed.exports.push_back({Kind::Local, std::string(name), std::string(name)});
            };
            if (stmt->kind == K::Function)
                add(stmt->text);
            else
                for (const auto &binding : stmt->children)
                    names(*binding, add);
        }
        std::pmr::unordered_set<std::string> exported(temporaryMemory());
        for (auto &binding : parsed.exports) {
            auto kind = binding.kind;
            if (kind != Kind::Star && !exported.insert(binding.exported).second)
                fail("duplicate export '" + binding.exported + "'");
            int slot = kind == Kind::Local ? find(layout, binding.target) : -1;
            if (kind == Kind::Local && slot < 0)
                fail("export references undeclared binding '" + binding.target + "'");
            module->exports.push_back({kind, std::move(binding.exported), binding.request, slot,
                                       kind == Kind::Local ? std::string{} : std::move(binding.target)});
        }
        for (const auto &item : parsed.tree.root->children)
            if (item->kind == K::Function)
                module->hoisted.push_back({find(layout, item->text), compileClosure(*item)});
    }
    void copyParametersToBody(const Node &fn, int parameterLayout) {
        // QuickJS gives the body its own bindings. Named formal values
        // come from the completed argument slots, while pattern bindings
        // are copied after all parameter expressions have executed.
        auto copy = [&](std::string_view name, int from) {
            auto &body = u.program.layouts[scopes.back().layout];
            if (body.findLexical(u.intern(name)) >= 0)
                return;
            const int slot = declare(name, false, true);
            emit(Op::Load, 1, from);
            emit(Op::InitDrop, 0, slot);
        };
        const auto &header = fn.details();
        for (size_t i = 0; i < header.params.size(); ++i) {
            if (i < header.parameterPatterns.size() && header.parameterPatterns[i])
                names(*header.parameterPatterns[i], [&](std::string_view name) { copy(name, find(parameterLayout, name)); });
            else
                copy(header.params[i], find(parameterLayout, "#actual" + std::to_string(i)));
        }
    }
    void body(const Node &block, const Node *fn, bool strict, BodyOptions options = {}) {
        const auto [isEval, parsedModule, scriptCompletion, outline, reader] = options;
        module = parsedModule ? &u.program.modules[u.module] : nullptr;
        eval = isEval;
        trackCompletion = isEval || scriptCompletion;
        if (!fn && !eval && !module)
            code().script = std::make_unique<ScriptDeclarations>();
        code().origin = u.origin;
        code().async |= module != nullptr;
        code().evalCode = isEval;
        if (fn && fn->functionKind == FunctionKind::Ordinary && !fn->text.empty() && !fn->declaration) {
            int nameLayout = layout();
            push(nameLayout);
            u.program.layouts[nameLayout].functionName = declare(fn->text, true);
            code().nameLayout = nameLayout;
        }
        int l = layout();
        push(l);
        code().layout = l;
        code().strict = strict;
        if (module)
            u.program.layouts[l].module = u.module;
        for (auto &s : block.children) {
            if (s->kind != K::Expr || !s->children[0]->directive)
                break;
            if (s->children[0]->rawStrict) {
                if (fn && (fn->rest || !fn->details().defaults.empty() || !fn->details().parameterPatterns.empty()))
                    failAt(*block.children.front(), u.program.quickJSCompatibility ? "\"use strict\" not allowed in function with default or destructuring parameter" : "use strict directive with non-simple parameters");
                code().strict = true;
            }
        }
        if (code().strict) {
            checkStrictSyntax(block);
            if (fn) {
                for (const auto &pattern : fn->details().parameterPatterns)
                    if (pattern)
                        checkStrictSyntax(*pattern);
                for (const auto &value : fn->details().defaults)
                    if (value)
                        checkStrictSyntax(*value);
            }
        }
        const bool classEval = isEval && (methodOwner().functionKind == FunctionKind::Field ||
                                          methodOwner().functionKind == FunctionKind::StaticBlock);
        if (classEval)
            checkClassInitializer(block, false);
        if (fn &&
            (fn->functionKind == FunctionKind::Field || fn->functionKind == FunctionKind::StaticBlock))
            checkClassInitializer(block, fn->functionKind == FunctionKind::StaticBlock);
        int formalSlots = 0, savedArguments = -1;
        auto argumentKind = Layout::Kind::Ordinary;
        if (fn) {
            if (code().strict && fn->functionKind == FunctionKind::Ordinary &&
                (fn->text == "eval" || fn->text == "arguments" || strictReserved(fn->text)))
                fail("invalid strict function name");
            if (!fn->text.empty())
                code().nameAtom = u.intern(fn->text);
            code().arrow = fn->arrow;
            code().functionKind = fn->functionKind;
            code().generator = fn->generator;
            code().async = fn->async;
            if (fn->functionKind != FunctionKind::Ordinary) {
                code().homeSlot = declare("#home");
                if (ctorKind(fn->functionKind)) {
                    code().constructorSlot = declare("#callee");
                    code().newTargetSlot = declare("#newTarget");
                }
            }
            code().parameterDefaults = !fn->details().defaults.empty() || !fn->details().parameterPatterns.empty();
            if (!code().strict) {
                if (code().parameterDefaults) {
                    auto usesEval = [](const Tree &expression) {
                        return expression && expression->kind != K::Function && expression->containsDirectEval;
                    };
                    u.program.layouts[l].evalBindings =
                        std::any_of(fn->details().defaults.begin(), fn->details().defaults.end(), usesEval) ||
                        std::any_of(fn->details().parameterPatterns.begin(), fn->details().parameterPatterns.end(), usesEval);
                } else {
                    u.program.layouts[l].evalBindings = block.containsDirectEval;
                }
            }
            code().params = int(fn->details().params.size()) - int(fn->rest);
            // Yield and await syntax alone does not require distinct names.
            // Methods, arrows and non-simple lists still do.
            const bool simple = !code().strict && fn->functionKind == FunctionKind::Ordinary &&
                                !fn->arrow && !fn->rest && !code().parameterDefaults;
            for (size_t i = 0; i < fn->details().params.size(); ++i) {
                const auto &name = fn->details().params[i];
                if (code().strict && (name == "arguments" || name == "eval" || strictReserved(name)))
                    fail("invalid strict parameter name");
                int slot = -1;
                if (i < fn->details().parameterPatterns.size() && fn->details().parameterPatterns[i])
                    names(*fn->details().parameterPatterns[i], [&](std::string_view v) {
                        if (code().strict && (v == "arguments" || v == "eval" || strictReserved(v)))
                            fail("invalid strict parameter");
                        declareLexical(v);
                    });
                else {
                    if (!simple && u.program.quickJSCompatibility && find(l, name) >= 0) {
                        constexpr auto message = "duplicate argument names not allowed in this context";
                        if (!block.children.empty())
                            failAt(*block.children.front(), message);
                        failAt(block, message, DiagnosticPoint::FollowingToken);
                    }
                    slot = declare(name, false, simple);
                }
                if (code().parameterDefaults) {
                    if (slot >= 0)
                        u.program.layouts[l].addLexicalDeclaration(slot);
                    slot = declare("#actual" + std::to_string(i));
                    if (i < fn->details().defaults.size() && fn->details().defaults[i])
                        code().params = std::min(code().params, int(i));
                }
                if (fn->rest && i + 1 == fn->details().params.size())
                    code().restSlot = slot;
                else
                    code().parameterSlots.push_back(slot);
            }
            if (simple && u.program.quickJSCompatibility)
                arguments::splitRepeatedFormals(u.program.layouts[l], code().parameterSlots);
            if (!fn->details().params.empty())
                formalSlots = int(u.program.layouts[l].bindingCount());
            if (!fn->arrow) {
                code().thisSlot = declare("#this");
                bool argumentsBinding = find(l, "arguments") >= 0;
                if (reader)
                    argumentsBinding |= std::ranges::find(reader->declarations, "arguments") !=
                                        reader->declarations.end();
                if (!code().parameterDefaults)
                    for (const auto &item : block.children) {
                        if (item->kind == K::Function)
                            argumentsBinding |= item->text == "arguments";
                        if (item->kind == K::Let || item->kind == K::Const)
                            for (const auto &binding : item->children)
                                names(*binding, [&](std::string_view name) {
                                    argumentsBinding |= name == "arguments";
                                });
                    }
                if (u.program.quickJSCompatibility && !code().strict)
                    argumentKind = arguments::evalBinding(*fn, block, argumentsBinding,
                                                          u.program.layouts[l].evalBindings);
                if (argumentKind == Layout::Kind::FormalArguments)
                    code().argumentsSlot = declare("#argumentsObject");
                if (!argumentsBinding) {
                    code().argumentsSlot = declare("arguments");
                    if (code().parameterDefaults)
                        u.program.layouts[l].addLexicalDeclaration(code().argumentsSlot);
                }
            }
        } else if (!eval)
            code().thisSlot = declare("#this");
        if (fn && code().parameterDefaults) {
            if (argumentKind == Layout::Kind::ImplicitArguments) {
                // A parameter expression may reassign its own binding.
                // Keep the original object for the separate body environment.
                savedArguments = declare("#initialArguments");
                code().needsArguments = true;
                emit(Op::Load, 0, code().argumentsSlot);
                emit(Op::InitDrop, 0, savedArguments);
            }
            for (size_t i = 0; i < fn->details().params.size(); ++i) {
                int incoming = find(l, "#actual" + std::to_string(i));
                emit(Op::Load, 0, incoming);
                if (i < fn->details().defaults.size() && fn->details().defaults[i]) {
                    emit(Op::Dup);
                    int skip = emit(Op::Defined);
                    emit(Op::Pop);
                    namedExpression(*fn->details().defaults[i], fn->details().params[i]);
                    if (u.program.quickJSCompatibility && !fn->details().params[i].empty())
                        emit(Op::Init, 0, incoming);
                    patch(skip, pc());
                }
                if (i < fn->details().parameterPatterns.size() && fn->details().parameterPatterns[i])
                    bind(*fn->details().parameterPatterns[i], true);
                else
                    emit(Op::InitDrop, 0, find(l, fn->details().params[i]));
            }
            int bodyLayout = layout();
            u.program.layouts[bodyLayout].evalBindings = !code().strict && block.containsDirectEval;
            emit(Op::Enter, bodyLayout, int(ScopeEntry::Variable));
            push(bodyLayout);
        }
        Names hoisted(temporaryMemory()), evalFunctions(temporaryMemory());
        if (code().script)
            visitVars(block, [&](std::string_view name, const Node &) { scriptVariable(name, hoisted); });
        else
            visitVars(block, [&](std::string_view name, const Node &binding) {
                hoisted.insert(name);
                if (u.program.quickJSCompatibility)
                    noteVariable(u.intern(name), binding.sourceOffset, eval);
            });
        if (u.program.quickJSCompatibility)
            for (int slot = 0; slot < formalSlots; ++slot)
                noteVariable(u.program.layouts[l].nameAt(slot), 0);
        for (auto &s : block.children)
            if (!module && s->kind == K::Function) {
                hoisted.insert(s->text);
                if (u.program.quickJSCompatibility)
                    noteVariable(u.intern(s->text), s->sourceOffset);
                if (eval && !code().strict)
                    evalFunctions.insert(s->text);
            }
        if (reader)
            for (const auto &name : reader->declarations)
                hoisted.insert(name);
        for (auto &name : hoisted) {
            if (code().script)
                continue;
            if (fn || module || (eval && code().strict)) {
                if (u.program.quickJSCompatibility && fn && code().parameterDefaults &&
                    argumentKind == Layout::Kind::Ordinary && name == "arguments" && code().argumentsSlot >= 0)
                    continue;
                int slot = declare(name, false, true);
                if (code().parameterDefaults) {
                    int param = find(l, name);
                    if (u.program.quickJSCompatibility && param >= 0 && param < formalSlots)
                        continue;
                    if (param >= 0 && name != "arguments")
                        emit(Op::Load, 1, param);
                    else if (param == code().argumentsSlot && param >= 0) {
                        code().needsArguments = true;
                        emit(Op::Load, 1, savedArguments >= 0 ? savedArguments : param);
                    } else
                        emit(Op::Undefined);
                    emit(Op::InitDrop, 0, slot);
                } else
                    code().varSlots.push_back(slot);
            } else
                emit(Op::DeclareEval, u.intern(name), evalFunctions.contains(name));
        }
        auto isFormal = [&](std::string_view name) {
            const int slot = formalSlots ? find(l, name) : -1;
            if (slot < 0 || slot >= formalSlots)
                return false;
            // The parameter scope includes destructured names and synthetic
            // slots. QuickJS reserves just the identifier formals here.
            if (u.program.quickJSCompatibility && !fn->details().parameterPatterns.empty()) {
                const auto &params = fn->details().params;
                return std::ranges::find(params, name) != params.end();
            }
            return true;
        };
        for (auto &s : block.children)
            if (s->kind == K::Let || s->kind == K::Const)
                for (auto &b : s->children)
                    names(*b, [&](std::string_view name) {
                        if (hoisted.contains(name) || isFormal(name))
                            conflictingBinding(block, *b, name, u.program.quickJSCompatibility
                                ? "invalid redefinition of lexical identifier" : "duplicate binding '" + std::string(name) + "'");
                    });
        collect(block, true);
        if (module)
            moduleBindings(*parsedModule, l);
        if (!code().strict) {
            std::vector<const Node *> candidates;
            blockFunctions(block, candidates, true);
            for (auto *decl : candidates) {
                const auto &name = decl->text;
                if (fn && ((name == "arguments" && (!fn->arrow || !u.program.quickJSCompatibility)) || isFormal(name)))
                    continue;
                prepareAlias(name, fn != nullptr);
                blockDeclarations.emplace(decl, -1);
            }
        }
        if (fn && code().parameterDefaults && u.program.quickJSCompatibility)
            copyParametersToBody(*fn, l);
        if (argumentKind == Layout::Kind::FormalArguments)
            u.program.layouts[scopes.back().layout].kind = argumentKind;
        else if (argumentKind == Layout::Kind::ImplicitArguments && !hoisted.contains("arguments") &&
                 u.program.layouts[scopes.back().layout].findLexical(u.intern("arguments")) < 0) {
            u.program.layouts[scopes.back().layout].kind = argumentKind;
            if (savedArguments >= 0) {
                const int slot = declare("arguments", false, true);
                emit(Op::Load, 1, savedArguments);
                emit(Op::InitDrop, 0, slot);
            }
        }
        if (code().generator) {
            if (auto plan = compileGeneratorRange(block, *fn, code().parameterSlots))
                code().generatorRange = std::make_unique<GeneratorRangePlan>(*plan);
            emit(Op::GeneratorStart);
        }
        if (reader) {
            reader->read([&](Node &item) {
                deferred::rebase(item, u.firstLine - 1);
                if (item.kind == K::Function)
                    functionDeclaration(item, true);
                else
                    stmt(item);
                return true;
            });
        } else if (outline) {
            instructions.reserve(outline->instructionHint());
            const ParseOptions grammar{.quickJSCompatibility = u.program.quickJSCompatibility,
                                       .strict = code().strict};
            parseStatements(u.input, "<eval>", StatementPass::Complete, grammar, [&](const Node &s) {
                if (code().strict)
                    checkStrictSyntax(s);
                if (classEval)
                    checkClassInitializer(s, false);
                stmt(s);
            });
        } else if (module) {
            auto resources = beginDisposalScope(resourcesIn(block));
            for (const auto &item : block.children)
                if (item->kind != K::Function)
                    stmt(*item);
            endDisposalScope(resources);
        } else
            statements(block, true);
        if (code().script)
            finalizeScriptDeclarations();
        if (!trackCompletion)
            emit(Op::Undefined);
        emit(Op::Return, trackCompletion);
        if (fn && !fn->async && !fn->generator && fn->functionKind == FunctionKind::Ordinary &&
            code().newTargetSlot < 0) {
            compileNumericLeaf(code(), u.program, instructions, temporaryMemory());
            compileObjectLeaf(code(), u.program, instructions);
        }
        if (fn || isEval) {
            code().escapes =
                code().async || code().generator || code().needsArguments ||
                std::any_of(instructions.begin(), instructions.end(), [](const auto &ins) {
                    return ins.op == Op::Function || ins.op == Op::EvalCall ||
                           (ins.op == Op::CallList && Op(ins.a) == Op::EvalCall);
                });
        }
        if (fn) {
            const auto &c = code();
            std::pmr::vector<bool> initialized(u.program.layouts[l].bindingCount(), false, temporaryMemory());
            for (int slot : c.varSlots)
                initialized[slot] = true;
            for (int slot : c.parameterSlots)
                initialized[slot] = true;
            for (int slot : {c.restSlot, c.thisSlot, c.argumentsSlot})
                if (slot >= 0)
                    initialized[slot] = true;
            for (int i = 0; i < int(initialized.size()); ++i)
                if (!initialized[i])
                    code().lexicalSlots.push_back(i);
        }
        fuseInstructions(u.program, code(), instructions);
        if (fn) {
            // Persist a nested function's scratch buffer before its emitter
            // goes away. Direct emission already owns the instructions.
            if (&instructions != &code().instructions && !packInstructions(code(), instructions))
                code().instructions.assign(instructions.begin(), instructions.end());
            code().needsLowering = true;
        } else if (u.program.useRegisters)
            prepareRegisters(u.program, code());
    }
};
} // namespace
void compileDeferredFunction(Program &program, int index) {
    auto &slot = program.functions[index];
    const auto saved = slot.source;
    std::string scratch;
    const auto source = saved.text->slice(saved, scratch);
    ProgramAppend transaction(program);
    Unit unit(program, source, program.file, slot.origin);
    unit.replaying = &saved;
    unit.firstLine = int(saved.line);
    unit.initialIndent = saved.column - 1;
    // Standalone scripts own function zero. The enclosing layout and its
    // bindings are fixed before any declaration becomes visible to JS.
    Scope global{slot.layout, 0};
    // Existing closures point to this slot. Preserve its address on both
    // success and failure, including a failure to grow any program table.
    Code original = std::move(slot);
    try {
        slot = Code{};
        // Lowering immediately follows this call. Only a numeric leaf can
        // skip it and leave the fallback body in compact form.
        Emitter nested(unit, index, std::span(&global, 1));
        const ParseOptions grammar{.quickJSCompatibility = program.quickJSCompatibility,
                                   .strict = original.strict};
        if (original.deferred == Code::Deferred::Streamed) {
            parseStreamedFunction(source, program.file, grammar, [&](Node &fn, const BodyReader &reader) {
                deferred::rebase(fn, int(saved.line) - 1);
                nested.body(*fn.children[0], &fn, original.strict, {.reader = &reader});
            });
        } else {
            auto parsed = parseFunctionSource(source, program.file,
                                              original.deferred == Code::Deferred::Declaration, grammar);
            auto &fn = *parsed;
            deferred::rebase(fn, int(saved.line) - 1);
            nested.body(*fn.children[0], &fn, original.strict);
        }
        if (slot.hasNumericLeaf())
            packInstructions(slot);
        unit.finishSource();
        slot.nameAtom = original.nameAtom;
        slot.source = saved;
        transaction.commit();
    } catch (...) {
        slot = std::move(original);
        throw;
    }
}
void prepareExecution(Code &c, const Program &p) {
    if (!c.needsLowering)
        return;
    unpackInstructions(c, true);
    if (!c.async && !c.generator && c.functionKind == FunctionKind::Ordinary && c.newTargetSlot < 0) {
        compileLeafCode(c);
        compileEntryBranches(c);
        compileWindow(c, p);
        if (c.window || c.stackFrame)
            compileIndexedRead(c, p);
    }
    if (c.window || c.stackFrame) {
        // Calls use the specialized plan; keep a compact body for constructor fallback.
        packInstructions(c);
        c.genericRegistersPending = p.useRegisters;
    } else {
        // Only keep the original encoding across the first generic call
        // when decoding it a second time is cheap. Resumable frames and
        // specialized plans retain their executable representation.
        if (c.leaf || c.reader || c.writer || c.entryBranches || c.generator || c.async ||
            c.instructions.size() > 256 || c.script || c.evalCode)
            c.packedInstructions.reset();
        if (p.useRegisters)
            prepareRegisters(p, c);
    }
    c.needsLowering = false;
}
static int addScript(Program &program, std::string_view source, std::string_view file,
                     ScriptEntry options, std::pmr::string *owned = nullptr) {
    // Small scripts fit in a single syntax tree. For larger inputs release
    // each top-level statement before parsing the next one in both passes.
    Unit unit(program, source, file);
    if (file != program.file)
        unit.origin = firstPathOrigin - unit.intern(std::string(file));
    int id = int(program.functions.size());
    program.functions.emplace_back().async = options.mode == ScriptMode::Async;
    Emitter emitter(unit, id);
    if (source.size() < 16384)
        emitter.body(*parse(source, file, {options.mode, program.quickJSCompatibility, options.strict}),
                     nullptr, options.strict, {.scriptCompletion = options.completion});
    else
        emitter.script(source, options);
    unit.finishSource(owned);
    return id;
}
static Program compileSource(std::string_view source, std::string_view file, bool useRegisters,
                             ScriptOptions options, std::pmr::string *owned = nullptr) {
    Program program;
    program.useRegisters = useRegisters;
    program.keepSource = options.keepSource;
    program.keepSourceLocations = options.keepSourceLocations;
    program.quickJSCompatibility = options.quickJSCompatibility;
    program.file = file;
    ScriptEntry entry{.strict = options.strict};
    if (options.deferFunctions && options.keepSource && options.keepSourceLocations)
        entry.declarations = DeclarationMode::Deferred;
    addScript(program, source, file, entry, owned);
    return program;
}
int appendScript(Program &program, std::string_view source, std::string_view file, bool completion, bool async,
                 bool forceStrict) {
    ProgramAppend append(program);
    const int id = addScript(program, source, file,
                             {.completion = completion, .strict = forceStrict,
                              .mode = async ? ScriptMode::Async : ScriptMode::Standard});
    append.commit();
    return id;
}
int compileModule(Program &p, std::string_view source, std::string_view file) {
    auto parsed = parseModule(source, file, {.quickJSCompatibility = p.quickJSCompatibility});
    int id = int(p.functions.size()), module = int(p.modules.size());
    p.functions.emplace_back();
    auto &record = p.modules.emplace_back();
    record.file = file;
    record.code = id;
    Unit unit(p, source, record.file, module);
    Emitter(unit, id).body(*parsed.tree, nullptr, true, {.module = &parsed});
    unit.finishSource();
    return module;
}
void checkScript(std::string_view source, std::string_view file, bool useRegisters, ScriptOptions options) {
    Program program;
    program.useRegisters = useRegisters;
    program.keepSource = program.keepSourceLocations = false;
    program.file = file;
    program.quickJSCompatibility = options.quickJSCompatibility;
    addScript(program, source, file, {.strict = options.strict, .declarations = DeclarationMode::CheckOnly});
}
Program compileScript(std::string_view source, std::string_view file, bool useRegisters, ScriptOptions options) {
    return compileSource(source, file, useRegisters, options);
}
Program compileScript(std::pmr::string &&source, std::string_view file, bool useRegisters, ScriptOptions options) {
    return compileSource(source, file, useRegisters, options, &source);
}
int compileEval(Program &p, std::string_view source, std::span<const int> outer, bool strict, int origin) {
    ProgramAppend append(p);
    Unit u(p, source, p.sourceFile(origin), origin);
    u.generatedSource = true;
    u.evalOuterScopes = outer.size();
    int id = int(p.functions.size());
    p.functions.emplace_back();
    std::vector<Scope> chain;
    for (int layout : outer)
        chain.push_back({layout, p.layouts[layout].owner});
    const ParseOptions grammar{.quickJSCompatibility = p.quickJSCompatibility, .strict = strict};
    std::optional<EvalOutline> outline;
    if (source.size() >= 16384 && outline.emplace().scan(source, grammar)) {
        Emitter(u, id, chain).body(outline->declarations(), nullptr, strict || outline->strictDirective(),
                                   {.isEval = true, .evalOutline = &*outline});
    } else {
        outline.reset();
        auto parsed = parse(source, "<eval>", grammar);
        Emitter(u, id, chain).body(*parsed, nullptr, strict, {.isEval = true});
    }
    u.finishSource();
    append.commit();
    return id;
}
int compileDynamicFunction(Program &p, std::string_view source, const Node &fn, std::span<const int> outer) {
    ProgramAppend append(p);
    Unit unit(p, source, p.sourceFile(dynamicFunctionOrigin), dynamicFunctionOrigin);
    unit.generatedSource = true;
    const int id = int(p.functions.size());
    p.functions.emplace_back();
    std::vector<Scope> chain;
    chain.reserve(outer.size());
    for (int layout : outer)
        chain.push_back({layout, p.layouts[layout].owner});
    Emitter(unit, id, chain).body(*fn.children[0], &fn, false);
    packInstructions(p.functions[id]);
    p.functions[id].source = unit.retainSource(fn.details().sourceText, fn.details().sourceLine);
    unit.finishSource();
    append.commit();
    return id;
}
} // namespace rockjs
