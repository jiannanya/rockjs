#pragma once
#include <cstdint>
#include <vector>

namespace rockjs {
struct Code;
struct Program;
struct Shape;
struct Object;
struct Property;
// The first four slots hold undefined, null, false and true. Function bindings
// and temporary values follow in the same register file.
enum class WindowOp : uint8_t {
    Move,
    Number,
    String,
    Global,
    PutGlobal,
    ResolveGlobal,
    ReadBinding,
    WriteBinding,
    Capture,
    GetField,
    GetFieldPair,
    SetField,
    Key,
    GetIndex,
    SetIndex,
    Unary,
    Binary,
    Jump,
    IfTrue,
    IfFalse,
    IfNotNull,
    Call,
    Tail,
    Construct,
    Return,
    UpdateField,
    UpdateLocal,
    UpdateGlobal,
    CompareTrue,
    CompareFalse,
    CopyFields,
    ReadInvoke,
    PairInvoke,
    ReadBranch
};
struct WindowInstruction {
    WindowOp op;
    uint8_t out, x, y, z;
    uint8_t traceSlots = 0;
    uint16_t site = UINT16_MAX;
    // Branches use argument for the destination, and comparisons use z for
    // the operator. No instruction needs a separate full-width jump field.
    int argument, line;
    WindowInstruction() = default;
    constexpr WindowInstruction(WindowOp operation, uint8_t output, uint8_t first, uint8_t second, uint8_t third,
                                int operand, int sourceLine)
        : op(operation), out(output), x(first), y(second), z(third), argument(operand), line(sourceLine) {}
};
static_assert(sizeof(WindowInstruction) == 16);
struct WindowSite {
    // Nonnegative offsets identify an own slot, -1 is a miss and lower
    // offsets encode inherited slots. Both guards share the same space.
    struct Dictionary {
        const Object *owner;
        const Property *property;
    };
    struct Path {
        const Shape *first;
        const Shape *second;
    };
    static constexpr int16_t typedPath = INT16_MIN;
    union {
        mutable const Shape *receiver = nullptr;
        mutable const Object *typedPrototype;
    };
    union {
        mutable Dictionary dictionary{};
        mutable Path path;
    };
    mutable int16_t offset = -1;
    // A dictionary stamp is compared with full-width VM counters.
    mutable uint16_t epoch = 0;
    mutable uint32_t revision = 0;

    bool inherited() const { return offset < -1; }
    bool typed() const { return offset == typedPath; }
    const Shape *layout() const { return typed() ? nullptr : receiver; }
    void rememberTyped(const Object *first, const Object *second, const Property *property,
                       uint16_t generation, uint16_t firstRevision, uint16_t secondRevision) const {
        typedPrototype = first;
        dictionary = {second, property};
        epoch = generation;
        revision = uint32_t(firstRevision) << 16 | secondRevision;
        offset = typedPath;
    }
    int inheritedSlot() const { return -2 - offset; }
    void rememberPath(const Shape *first, const Shape *second, int slot) const {
        path = {first, second};
        offset = int16_t(-2 - slot);
    }
    void forgetPath() const {
        if (inherited()) {
            if (typed())
                receiver = nullptr;
            dictionary = {};
            offset = -1;
        }
    }
    void rememberReceiver(const Shape *shape, int slot) const {
        forgetPath();
        receiver = shape;
        offset = int16_t(slot);
    }
};
struct Instruction;
struct StackFramePlan {
    std::vector<Instruction> instructions;
    unsigned slots = 0;
    uint16_t locals = 0;
    bool clearLocals = false;
    std::vector<WindowSite> sites;
};
struct WindowCode {
    static constexpr unsigned limit = 64;
    unsigned slots = 0;
    uint16_t locals = 0;
    bool clearLocals = false;
    std::vector<WindowInstruction> instructions;
    std::vector<WindowSite> sites;
};
void compileWindow(Code &, const Program &);
} // namespace rockjs
