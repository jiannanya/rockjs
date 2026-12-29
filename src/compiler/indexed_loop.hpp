#pragma once
#include "compiler/numeric_loop.hpp"
namespace rockjs {
// Affine accesses share a numeric index binding plus a per-iteration offset.
// Each address has a statically known stride once the full loop body is lowered.
struct IndexedLoop {
    enum class Role { Scalar, Array, Cursor, Literal, Temporary, Converter, DataView, Number };
    enum class Op {
        Copy,
        Add,
        Sub,
        Mul,
        Div,
        And,
        Or,
        Xor,
        Shl,
        Shr,
        Ushr,
        Load,
        Store,
        AddElement,
        SubElement,
        MulElement,
        ProductPlus,
        Mod,
        Neg,
        Lt,
        Gt,
        Le,
        Ge,
        Eq,
        Ne,
        Both,
        Either,
        Pick,
        Unless,
        Index,
        Gather,
        Scatter,
        BitMix,
        AndImm,
        OrImm,
        XorImm,
        ShlImm,
        ShrImm,
        UshrImm,
        SumTimes,
        SplitWord,
        PlusProduct,
        TimesSum
    };
    struct Register {
        Role role;
        Location location{-1, -1};
        double literal = 0;
        int stride = 0;
        bool written = false, needsInput = false, storesElements = false;
    };
    struct Address {
        int array, cursor, offset;
    };
    struct Step {
        Op op;
        int out, a, b, c = 0;
    };
    static constexpr unsigned capacity = 64;
    struct BitPiece {
        uint32_t mask = UINT32_MAX;
        int shift = 0;
        uint32_t apply(uint32_t value) const {
            return (shift < 0 ? value >> -shift : value << shift) & mask;
        }
    };
    struct BitMix {
        BitPiece left, right;
    };
    struct BitSplit {
        uint32_t mask;
        unsigned shift;
        int reloaded;
        bool arithmetic;
    };
    struct ElementMap {
        Op combine;
        Op transform;
        int left, right, destination, immediate;
        double scale;
    };
    struct ConditionalScan {
        Op predicate;
        int source, threshold, accumulator, increment, reset, extreme;
        bool maximum;
    };
    struct NumericScan {
        int accumulator, firstAddress, secondAddress, destination;
        Op first, second;
        double scale;
        Op finish;
        int immediate;
    };
    struct IndirectUpdate {
        int keys, destination, operand;
        Op operation;
    };
    std::optional<IndirectUpdate> indirectUpdate;
    struct WordMap {
        struct Result {
            int reg;
            int rawLoad;
            bool unsignedWord;
        };
        std::vector<Result> bindings;
        bool unsignedStore;
    };
    std::optional<WordMap> wordMap;
    std::optional<NumericScan> scan;
    std::optional<ConditionalScan> conditionalScan;
    struct Batch {
        enum Kind {
            Store, Scatter, Sum, Product, MaskedSum, NumberSum,
            BigEndianStore, LittleEndianStore, BigEndianSum, LittleEndianSum,
            BigEndianUpdate, LittleEndianUpdate
        };
        Kind kind;
        size_t first, end;
        int condition = -1;
        bool writesView() const {
            return kind == BigEndianStore || kind == LittleEndianStore ||
                   kind == BigEndianUpdate || kind == LittleEndianUpdate;
        }
        bool readsView() const {
            return kind == BigEndianSum || kind == LittleEndianSum ||
                   kind == BigEndianUpdate || kind == LittleEndianUpdate;
        }
        bool littleEndian() const {
            return kind == LittleEndianStore || kind == LittleEndianSum || kind == LittleEndianUpdate;
        }
    };
    std::optional<Batch> batch;
    std::optional<ElementMap> elementMap;
    std::vector<BitMix> bitMixes;
    std::vector<BitSplit> bitSplits;
    std::vector<Register> regs;
    std::vector<Address> addresses;
    std::vector<Step> steps;
    int index, bound;
    bool inclusive, descending, conditional = false, indirect = false, wordReduction = false;
};
std::optional<IndexedLoop> compileIndexedLoop(const Node &, const ResolveLocal &);
} // namespace rockjs
