#pragma once
#include "frontend/syntax.hpp"
#include "runtime/basic_math.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
namespace rockjs {
struct Location {
    int depth, slot;
};
struct OverwritePlan {
    enum class Op {
        Number,
        EmptyString,
        ReplacementText,
        Binding,
        LiteralRegex,
        Add,
        Subtract,
        Multiply,
        Divide,
        Mod,
        NumberText,
        Fixed,
        Precision,
        Exponential,
        Min,
        Max,
        RegExec,
        RegReplace
    };
    struct Expr {
        Op op;
        Location local{-1, -1};
        double number = 0;
        int receiver = -1, left = -1, right = -1;
    };
    struct Pattern {
        Location source;
        std::vector<std::string> keys;
        size_t entries;
        bool array, rest = false;
    };
    std::vector<Expr> expressions;
    std::vector<Location> targets;
    std::vector<Pattern> patterns;
};
struct NumericLoop {
    OverwritePlan overwrite;
    enum class Source { Local, Property, Element, Constant, Temporary, Computed };
    enum class Op {
        Copy, Add, Subtract, Multiply, Divide, Remainder, IndexRemainder, BitAnd, BitOr, BitXor, Call, BigIntWidth,
        MathAbs, MathFloor, MathCeil, MathTrunc, MathRound, MathSqrt, MathMin, MathMax,
        CheckedInteger
    };
    static bool bitwise(Op op) { return op == Op::BitAnd || op == Op::BitOr || op == Op::BitXor; }
    struct Operand {
        Source source;
        Location local{-1, -1};
        std::string key;
        // Element index, or the Computed key's slot in the base's scope.
        uint32_t index = 0;
        double number = 0;
        bool read = false, written = false;
    };
    struct Step {
        Op op;
        int out, left, right;
    };
    static constexpr size_t maxRegisters = 64;
    struct Call {
        Location callee;
        std::vector<int> arguments;
        int result;
        std::optional<BasicMath> math;
    };
    enum class Stream {
        None,
        Store,
        Push,
        Sum,
        PopSum,
        ClosureUpdates,
        TrimBack,
        TrimFront,
        GatherSum,
        Rotate
    };
    enum class Fill { Operand, Null, Boolean, Object, BigIntSequence, IndexExpression };
    Fill fill = Fill::Operand;
    struct IndexExpression {
        double argument = 0;
        uint32_t period = 0;
        Op operation = Op::Copy;
    };
    IndexExpression indexFill;
    bool boolean = false;
    int objectLayout = -1;
    std::vector<std::string> fieldNames;
    std::vector<int> fieldOperands;
    struct NullRecord {
        struct Field {
            Op operation = Op::Copy;
            double number = 0;
        };
        Location factory;
        int createKey = -1;
        std::vector<Field> fields;
    };
    std::shared_ptr<NullRecord> nullRecord;
    unsigned callsPerIteration = 0;
    uint32_t stride = 1;
    Stream stream = Stream::None;
    int base = -1, value = -1, sequenceConverter = -1;
    unsigned polynomialDegree = 0;
    struct WidthConversion {
        Location number, receiver, input;
        bool signedResult;
    };
    std::vector<WidthConversion> conversions;
    std::vector<Call> calls;
    std::vector<Operand> operands;
    std::vector<Step> steps;
    int index, limit;
    bool inclusive, lastOnly;
    bool repeatedAddition = false;
    bool arithmeticRecurrence = false;
    bool squareAccumulation = false;
    bool integerAccumulation = false;
};
unsigned bigIntPolynomialDegree(const NumericLoop &);
using ResolveLocal = std::function<std::optional<Location>(std::string_view, bool write)>;
std::optional<OverwritePlan> compileOverwrites(const Node &, const ResolveLocal &, Location index,
                                               std::optional<Location> limit);
std::optional<NumericLoop> compileNumericLoop(const Node &node, const ResolveLocal &resolve);
} // namespace rockjs
