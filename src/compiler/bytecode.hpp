#pragma once
#include "compiler/binding_slots.hpp"
#include "compiler/module_record.hpp"
#include "compiler/collection_loop.hpp"
#include "compiler/generator_range.hpp"
#include "compiler/indexed_loop.hpp"
#include "compiler/indexed_read.hpp"
#include "compiler/indexed_presence.hpp"
#include "compiler/ordered_scan.hpp"
#include "compiler/source_text.hpp"
#include "compiler/string_index.hpp"
#include "compiler/window.hpp"
#include "runtime/regexp.hpp"
#include "platform/transient_memory.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>
namespace rockjs {
// Operand b of ResolveBinding. Only a global reference can be lowered
// to the specialized global lookup used by the two fast dispatch loops.
enum class BindingResolution { Dynamic, Global, WithWrite };

enum class Op : uint8_t {
    Undefined,
    Null,
    Boolean,
    Number,
    BigInt,
    Regex,
    String,
    Load,
    Store,
    Init,
    Global,
    PutGlobal,
    TypeGlobal,
    Pop,
    Dup,
    Dup2,
    Swap,
    Enter,
    Leave,
    CloneScope,
    EnterWith,
    ResolveBinding,
    ReadBinding,
    MethodBinding,
    TypeBinding,
    WriteBinding,
    UpdateBinding,
    DeleteBinding,
    Function,
    ImportLoad,
    ImportMeta,
    ImportCall,
    Object,
    Array,
    Append,
    Hole,
    LocalGetNamed,
    LocalGetMethod,
    GetNamed,
    GetMethodNamed,
    SetNamed,
    Get,
    Set,
    Define,
    DefineNamed,
    GeneratorStart,
    Yield,
    Await,
    Delegate,
    AsyncNext,
    IteratorResult,
    CloseIterator,
    CheckIterResult,
    RethrowClose,
    ClassStart,
    ClassMember,
    ClassFinish,
    PrivateSymbol,
    SuperBase,
    SuperGet,
    SuperSet,
    SuperUpdate,
    SuperConstructor,
    SuperConstruct,
    LiteralPrototype,
    Delete,
    GetMethod,
    BigIntWidthNumber,
    DateRoundTrip,
    Call,
    New,
    Return,
    Throw,
    Handler,
    EndHandler,
    Jump,
    False,
    True,
    NotNull,
    Unary,
    Binary,
    Add,
    Subtract,
    Multiply,
    Divide,
    IndexLocals,
    CallDrop,
    SetDrop,
    SetNamedDrop,
    UpdateLocal,
    UpdateGlobal,
    UpdateMember,
    UpdateNamed,
    UpdateNamedDrop,
    Key,
    Slide,
    Bump,
    ToString,
    Iterate,
    Next,
    EvalCall,
    DeclareEval,
    InitializeEvalFunction,
    DeclareAnnexVar,
    StoreAnnexVar,
    Completion,
    ResetCompletion,
    TailCall,
    RangeSum,
    StringRepeatLoop,
    NumericLoop,
    CountLoop,
    EnumerableSum,
    GeneratorSum,
    NextValue,
    RestValues,
    ArraySpread,
    ObjectSpread,
    Rotate,
    Defined,
    RequireObject,
    Finally,
    Resume,
    JumpOut,
    CompareLocalsFalse,
    BinaryLocal,
    BinaryConstant,
    StoreDrop,
    InitDrop,
    PutGlobalDrop,
    UpdateLocalDrop,
    Pattern,
    IteratorGuard,
    FinishIterator,
    IndexedLoop,
    Register,
    PackedArray,
    ConstantArray,
    TemplateObject,
    ShapedLiteral,
    RestObject,
    CollectionLoop,
    OptionalGuard,
    CallList,
    StackLocalNullBranch,
    StackFieldNullBranch,
    StackFieldReturn,
    StackFields,
    AddResource,
    DisposeResources,
    DisposeNext,
    DisposalError,
    OrderedScan,
    DeleteNamed,
    DeleteNamedDrop,
    DeleteDrop,
    InitializeFields,
    BigIntBitSlice,
    StackCompareBranch,
    StackCompareLocalBranch,
    StackCompareConstantBranch,
    StackFieldMethod,
    StackFieldGlobal,
    StackUndefinedReturn,
    IndexedPresence,
    StackUndefinedGlobal,
    StackFieldStore,
    StackCopyFields,
    StackInvoke,
    StackInvokeNested,
    StackInvokeLocal,
    StackUpdateJump,
    StackLoadCall,
    StackClear,
    StackBooleanBranch,
    StackGlobalFieldCall,
    StackLoadPair,
    StackFieldArithmetic
};
enum class ScopeEntry { Lexical, Variable, ReusableBlock };
enum class Operator : uint8_t {
    Plus,
    Minus,
    Times,
    Divide,
    Mod,
    Power,
    And,
    Or,
    Xor,
    Shl,
    Shr,
    Ushr,
    Eq,
    Ne,
    StrictEq,
    StrictNe,
    Lt,
    Le,
    Gt,
    Ge,
    In,
    Instance,
    Pos,
    Neg,
    Not,
    Invert,
    Typeof,
    Void
};
constexpr int importArgumentMask = 3;
constexpr int deferredImportFlag = 4;
constexpr int sourceImportFlag = 8;
struct Instruction {
    Op op;
    uint16_t site = UINT16_MAX;
    int a, b, line;
    Instruction() = default;
    constexpr Instruction(Op operation, int first = 0, int second = 0, int sourceLine = 0)
        : op(operation), a(first), b(second), line(sourceLine) {}
};
enum class SourceKind : uint8_t {
    Local,
    Field,
    Global,
    Stack,
    Number,
    String,
    Undefined,
    Null,
    Boolean
};
struct Operand {
    SourceKind kind = SourceKind::Undefined;
    int slot = 0, depth = 0;
};
enum class RegisterOp : uint8_t {
    Move,
    Binary,
    GetNamed,
    GetMethod,
    SetNamed,
    GetIndex,
    SetIndex,
    Call,
    MethodCall,
    CopyField,
    IncrementField,
    DecrementField
};
enum class ResultKind : uint8_t { Push, Discard, Store, Init, IfTrue, IfFalse, Return, Tail };
enum class RegisterPath {
    General,
    NullTest,
    FieldStore,
    TruthTest,
    InstanceTest,
    NumericFieldTest,
    WriteField
};
struct Shape;
// A site has one constant property key. Only immutable layouts and slot numbers are cached.
struct FieldSite {
    mutable const Shape *shape = nullptr;
    mutable int offset = -1;
};
// Register lowering can fall back to stack bytecode for larger environment
// indices. Operand slots still cover the full atom and constant index range.
struct RegisterOperand {
    int slot = 0;
    uint16_t depth = 0;
    SourceKind kind = SourceKind::Undefined;

    static bool fits(Operand operand) { return unsigned(operand.depth) <= UINT16_MAX; }
    RegisterOperand() = default;
    RegisterOperand(SourceKind kind, int slot, uint16_t depth = 0) : slot(slot), depth(depth), kind(kind) {}
    explicit RegisterOperand(Operand operand)
        : RegisterOperand(operand.kind, operand.slot, uint16_t(operand.depth)) {
        assert(fits(operand));
    }
};
static_assert(sizeof(RegisterOperand) == 8);
struct RegisterInstruction {
    static constexpr int maxInputs = 6;
    RegisterOp op = RegisterOp::Move;
    ResultKind result = ResultKind::Push;
    uint8_t argc = 0, consumed = 0, misses = 0;
    uint16_t destinationDepth = 0;
    // A branch and a local write are mutually exclusive results.
    int argument = 0, next = 0, resultIndex = 0;
    FieldSite field;
    Instruction original{};
    RegisterOperand inputs[maxInputs];

    RegisterOperand destination() const { return {SourceKind::Local, resultIndex, destinationDepth}; }
};
struct Layout {
  private:
    bool lexicalAtomsOrdered = true;

  public:
    // A body that exposes arguments to eval can have two distinct
    // bindings for the same spelling in the QuickJS dialect.
    enum class Kind : uint8_t { Ordinary, With, SimpleCatch, ImplicitArguments, FormalArguments };
    Kind kind = Kind::Ordinary;
    bool evalBindings = false;
    int owner = -1, functionName = -1, module = -1;
    BindingSlots<> lexicalDeclarations;

  private:
    // Program string indexes use the nonnegative range of int.
    static constexpr uint32_t constantBit = UINT32_C(1) << 31;
    BindingSlots<uint32_t, 4> bindings;

  public:
    size_t bindingCount() const { return bindings.size(); }
    bool isConstant(int slot) const { return bindings[slot] & constantBit; }
    int nameAt(int slot) const { return int(bindings[slot] & ~constantBit); }
    bool needsLexicalSearchOrder() const {
        return !lexicalAtomsOrdered && lexicalDeclarations.size() >= 64;
    }
    void addLexicalDeclaration(int slot) {
        if (lexicalAtomsOrdered && !lexicalDeclarations.empty() &&
            nameAt(lexicalDeclarations.back()) >= nameAt(slot))
            lexicalAtomsOrdered = false;
        lexicalDeclarations.push_back(slot);
    }
    int findLexical(int name, std::span<const int> searchOrder = {}) const {
        const auto slots = searchOrder.empty()
                               ? std::span(lexicalDeclarations.begin(), lexicalDeclarations.size())
                               : searchOrder;
        if (slots.size() < 16 || (!lexicalAtomsOrdered && searchOrder.empty())) {
            const auto found = std::find_if(slots.begin(), slots.end(), [&](int slot) { return nameAt(slot) == name; });
            return found == slots.end() ? -1 : *found;
        }
        const int first = nameAt(slots[0]), last = nameAt(slots.back());
        if (name < first || name > last)
            return -1;
        // Strictly increasing atom IDs with this span fill the entire range.
        if (size_t(last - first) + 1 == slots.size())
            return slots[size_t(name - first)];
        const auto found = std::lower_bound(slots.begin(), slots.end(), name,
                                           [&](int slot, int key) { return nameAt(slot) < key; });
        return nameAt(*found) == name ? *found : -1;
    }
    int find(int name) const {
        auto found = std::find_if(bindings.begin(), bindings.end(), [name](uint32_t entry) {
            return (entry & ~constantBit) == uint32_t(name);
        });
        return found == bindings.end() ? -1 : int(found - bindings.begin());
    }
    int add(int name, bool constant) {
        bindings.push_back(uint32_t(name) | (constant ? constantBit : 0));
        return int(bindings.size() - 1);
    }
};
enum class NumericOp { Argument, Constant, Add, Subtract, Multiply, Divide };
struct NumericStep {
    NumericOp op;
    int index;
    double constant;
};
struct FieldChoice {
    // Each arm reads one property of the receiver or of a formal parameter.
    Instruction condition{}, right{}, arms[2]{};
    int rightKey = -1;
    Operator comparison = Operator::Void;
    FieldSite conditionSite, rightSite, nestedSite, armSites[2];
};
struct NumericFieldExpression {
    struct Step {
        Operator operation;
        SourceKind source;
        int index;
    };
    FieldSite site;
    int key;
    bool store = false;
    bool stopOnTrue = false;
    uint8_t count = 0, branch = 0;
    std::array<Step, 4> steps{};
};
struct LeafCode {
    std::unique_ptr<NumericFieldExpression> numericField;
    std::unique_ptr<FieldChoice> choice;
    bool freshTrees = false, pureRead = false, methodCalls = false;
    bool terminalCall = false, fieldUpdatesOnly = false, fieldStore = false;
    uint8_t fieldProducts = 0;
    unsigned failedCalls = 0;
    // Nonnegative operands select a formal parameter. Lower negative values
    // select fixed local slots in a verified terminal-call body.
    static constexpr int receiver = -1, invalidBinding = -2, firstLocal = -3;
    static constexpr int maxLocals = 4;
    static constexpr int maxStack = 12, maxWrites = 4;
    std::vector<Instruction> instructions;
};
struct EntryBranches {
    int counterKey = -1;
    bool decrement = false;
    enum class NullComparison : uint8_t { None, Nullish, Null, Undefined };
    struct Node {
        int pc;
        Operand left, right{};
        std::optional<Operator> test{};
        NullComparison nullComparison = NullComparison::None;
        // Negative edges encode a normal VM continuation as the complement of its bytecode offset.
        int yes = -1, no = -1;
        FieldSite leftSite, rightSite;
    };
    std::vector<Node> nodes;
};
enum class ClassMemberKind { Method, Getter, Setter, Field, Block };
enum class ObjectLiteralFunction { None, Method, InferName };
struct ScriptDeclarations {
    struct Function { int name, code; };
    struct LegacyBinding { int name, slot; bool define; };
    std::vector<Function> functions;
    std::vector<int> variables;
    std::vector<LegacyBinding> legacy;
    // Most scripts already intern lexical names in declaration order.
    std::unique_ptr<int[]> lexicalSearchOrder;
};
// Nonnegative origins identify modules. Additional script paths are interned below these sentinels.
inline constexpr int rootSourceOrigin = -1;
inline constexpr int indirectEvalOrigin = -2;
inline constexpr int dynamicFunctionOrigin = -3;
inline constexpr int firstPathOrigin = -4;

struct Program;
struct Code {
    std::unique_ptr<GeneratorRangePlan> generatorRange;
    std::unique_ptr<ScriptDeclarations> script;
    int homeSlot = -1, constructorSlot = -1, newTargetSlot = -1, origin = rootSourceOrigin;
    std::unique_ptr<StackFramePlan> stackFrame;
    std::unique_ptr<WindowCode> window;
    std::unique_ptr<EntryBranches> entryBranches;
    std::unique_ptr<LeafCode> leaf;
    struct LocalTest {
        int left, right;
        bool constant;
        Operator op;
    };
    std::unique_ptr<RegisterInstruction[]> registers;
    std::unique_ptr<LocalTest[]> localTests;
    struct FusedReadPositions {
        int instruction;
        std::array<int, 2> operands;
    };
    std::unique_ptr<std::vector<FusedReadPositions>> fusedReadPositions;
    int fusedReadPosition(int instruction, unsigned operand, int fallback) const;
    struct CapturedUpdate {
        Location binding{-1, -1};
        bool decrement = false, postfix = false, returnsValue = false;
    };
    struct PropertyComparison {
        int key = -1;
        bool ascending = true;
    };
    // Most functions have no specialization. Keep rarely used operands
    // together and allocate them only once a recognizer has succeeded.
    struct CallPlan {
        std::unique_ptr<NumericStep[]> steps;
        std::unique_ptr<IndexedRead> indexed;
        uint32_t stepCount = 0;
        CapturedUpdate update;
        PropertyComparison comparison;
        int forwardedMethod = -1, applyKey = -1;

        bool empty() const {
            return !steps && !indexed && update.binding.depth < 0 && comparison.key < 0 && forwardedMethod < 0;
        }
    };
    std::unique_ptr<CallPlan> callPlan;
    CallPlan &ensureCallPlan() {
        if (!callPlan)
            callPlan = std::make_unique<CallPlan>();
        return *callPlan;
    }
    std::span<const NumericStep> numericLeaf() const {
        if (!callPlan)
            return {};
        return {callPlan->steps.get(), callPlan->stepCount};
    }
    bool hasNumericLeaf() const { return callPlan && callPlan->steps; }
    bool updatesCapture() const { return callPlan && callPlan->update.binding.depth >= 0; }
    bool forwardsMethod() const { return callPlan && callPlan->forwardedMethod >= 0; }
    struct FieldPath {
        enum class Op { Named, Length, Index, Method };
        struct Step {
            Op op;
            int key;
            int argument;
            FieldSite field{};
        };
        int base = -1, first = -1;
        FieldSite root;
        std::vector<Step> steps;
    };
    std::unique_ptr<FieldPath> reader;
    struct FieldWriter {
        struct Input {
            Operand value;
            std::optional<Operand> ifFalsy;
        };
        int layout;
        bool consecutiveInputs;
        std::vector<Input> inputs;
    };
    std::unique_ptr<FieldWriter> writer;
    FunctionSource source;
    int layout = 0, params = 0, restSlot = -1, nameLayout = -1, thisSlot = -1, argumentsSlot = -1, nameAtom = -1;
    FunctionKind functionKind = FunctionKind::Ordinary;
    // The register planner counts down from 2 or 8. Pack the counter with
    // the flags so a block of 16 Code records still fits in 4 KiB on LP64.
    uint8_t registerWarmup : 6 = 0;
    bool strict : 1 = false;
    bool arrow : 1 = false;
    bool generator : 1 = false;
    bool async : 1 = false;
    bool evalCode : 1 = false;
    bool needsArguments : 1 = false;
    bool escapes : 1 = true;
    bool parameterDefaults : 1 = false;
    bool backtraceBarrier : 1 = false;
    bool returnsSelf : 1 = false;
    bool returnsForwardedResult : 1 = false;
    enum class Deferred : uint8_t { None, Declaration, Streamed, Expression };
    Deferred deferred : 2 = Deferred::None;
    bool needsLowering : 1 = false;
    bool genericRegistersPending : 1 = false;
    bool recyclable : 1 = false;
    bool pinned : 1 = false;
    bool referenced : 1 = false;
    BindingSlots<> parameterSlots, varSlots, lexicalSlots;
    std::pmr::vector<Instruction> instructions{transientMemory()};
    std::unique_ptr<uint8_t[]> packedInstructions;
};
void packInstructions(Code &code);
bool packInstructions(Code &, std::span<const Instruction>);
void unpackInstructions(Code &code, bool keepPacked = false);
bool hasBranchTarget(Op);
void fuseInstructions(const Program &, Code &, std::pmr::vector<Instruction> &);
void lowerRegisters(const Program &, Code &);
void prepareRegisters(const Program &, Code &);
void compileLeafCode(Code &);
void compileEntryBranches(Code &);

struct BindingPattern {
    struct Entry {
        Location target;
        int key;
        FieldSite field{};
    };
    enum { Skip = -2, Rest = -1 };
    static constexpr size_t maxEntries = 16;
    bool array, init;
    std::vector<Entry> entries;
};
struct RangeReduction {
    Location index, total, limit;
    double fixedLimit;
    bool inclusive;
    Location piece{-1, -1};
    bool prepend = false;
    Location previous{-1, -1};
};
struct CountLoop {
    Location index, limit;
    double fixedLimit;
    int direction;
    bool inclusive, stepInTest, postfix;
    Location truncateArray{-1, -1};
    Location callReceiver{-1, -1};
    int discardedMethod = -1;
};
struct RecordSum {
    // Select an own property by a literal, a stable binding, or one
    // element of a dense array of column names.
    struct Field {
        Location binding{-1, -1};
        int name = -1, index = -1;
    };
    enum class Op : uint8_t { Read, Add, Subtract, Multiply, Divide };
    Op op = Op::Read;
    Field left, right;
    std::optional<Field> store;
};
struct EnumerableSum {
    Location source, item, total;
    bool keys, lexical = false;
    std::unique_ptr<RecordSum> record;
};
struct RegExpLiteral {
    std::u16string pattern;
    std::string flags;
    std::shared_ptr<const Regex> code;
};
struct TemplateElement {
    int cooked, raw;
};
struct FieldInitialization {
    struct Input {
        Operand operand;
        Operator operation = Operator::Void;
        double adjustment = 0;
    };
    struct Factory {
        Location provider;
        int method;
    };
    Location receiver;
    int layout;
    std::vector<Input> values;
    bool shared = true;
    std::optional<Factory> factory;
    static constexpr size_t limit = 16;
};
struct BytecodeLocation {
    int line;
    uint32_t column = 0;
    bool operator==(const BytecodeLocation &) const = default;
};
struct Program {
    bool useRegisters = true;
    bool keepSource = true;
    bool keepSourceLocations = true;
    bool quickJSCompatibility = false;
    bool test262Host = false;
    // FunctionSource keeps pointers into this storage across subsequent compilations.
    std::pmr::deque<SourceText> sources{transientMemory()};
    std::vector<std::vector<Operand>> arrayLiterals;
    std::vector<std::vector<TemplateElement>> templates;
    std::vector<std::vector<int>> objectLiterals;
    std::vector<FieldInitialization> fieldInitializations;
    std::vector<BindingPattern> bindingPatterns;
    std::vector<IndexedLoop> indexedLoops;
    std::vector<IndexedPresence> indexedPresence;
    std::vector<OrderedScan> orderedScans;
    std::vector<CollectionLoop> collectionLoops;
    std::vector<EnumerableSum> enumerableSums;
    std::vector<NumericLoop> numericLoops;
    std::vector<CountLoop> counts;
    std::vector<RangeReduction> reductions;
    struct Unwind {
        int environments, handlers;
    };
    std::vector<Unwind> exits;
    std::pmr::deque<Code> functions{transientMemory()};
    std::pmr::deque<CompiledModule> modules{transientMemory()};
    std::pmr::vector<Layout> layouts{transientMemory()};
    std::pmr::deque<std::string> strings{transientMemory()};
    std::unique_ptr<StringIndex> stringIndex;
    std::vector<RegExpLiteral> patterns;
    std::vector<double> numbers;
    std::vector<BytecodeLocation> sourceLocations;
    std::string file;

    // Keep common positions in the instruction. Only exceptionally long
    // lines or files need a side entry.
    static constexpr unsigned locationColumnBits = 11;
    static constexpr uint32_t locationColumnMask = (1u << locationColumnBits) - 1;
    static constexpr uint32_t inlineLocationLimit = 1u << 29;
    int recordLocation(BytecodeLocation location) {
        if (location.line > 0 && unsigned(location.line) < (inlineLocationLimit >> locationColumnBits) &&
            location.column > 0 && location.column <= locationColumnMask)
            return -int((unsigned(location.line) << locationColumnBits) | location.column);
        if (sourceLocations.empty() || sourceLocations.back() != location) {
            if (sourceLocations.size() == size_t(INT32_MAX) + 2 - inlineLocationLimit)
                throw std::length_error("program contains too many source positions");
            sourceLocations.push_back(location);
        }
        return INT32_MIN + int(sourceLocations.size() - 1);
    }
    BytecodeLocation locationAt(int reference) const {
        if (reference >= 0)
            return {reference};
        if (reference > -int(inlineLocationLimit)) {
            const auto bits = unsigned(-reference);
            return {int(bits >> locationColumnBits), bits & locationColumnMask};
        }
        return sourceLocations[reference - INT32_MIN];
    }
    bool sameSourceLine(int left, int right) const {
        return left == right || locationAt(left).line == locationAt(right).line;
    }
    const std::string &functionName(const Code &code) const {
        if (code.nameAtom >= 0)
            return strings[code.nameAtom];
        static const std::string empty;
        return empty;
    }
    const std::string &sourceFile(int origin) const {
        if (origin >= 0)
            return modules[origin].file;
        if (origin == rootSourceOrigin)
            return file;
        if (origin == indirectEvalOrigin) {
            static const std::string evalFile = "<eval>";
            return evalFile;
        }
        if (origin == dynamicFunctionOrigin) {
            static const std::string functionFile = "<Function>";
            return functionFile;
        }
        return strings[firstPathOrigin - origin];
    }
};
void compileObjectLeaf(Code &, Program &, std::span<const Instruction>);
int compileEval(Program &, std::string_view source, std::span<const int> outer, bool strict, int origin);
int compileDynamicFunction(Program &, std::string_view source, const Node &, std::span<const int> outer);
int appendScript(Program &, std::string_view source, std::string_view file, bool completion, bool async = false,
                 bool forceStrict = false);
void prepareExecution(Code &, const Program &);
void compileDeferredFunction(Program &, int);
int compileModule(Program &, std::string_view source, std::string_view file);
struct ScriptOptions {
    bool deferFunctions = false;
    bool strict = false;
    bool keepSource = true;
    bool keepSourceLocations = true;
    bool quickJSCompatibility = false;
};
void checkScript(std::string_view source, std::string_view file, bool useRegisters, ScriptOptions = {});
Program compileScript(std::string_view source, std::string_view file, bool useRegisters, ScriptOptions = {});
Program compileScript(std::pmr::string &&source, std::string_view file, bool useRegisters, ScriptOptions = {});
} // namespace rockjs
