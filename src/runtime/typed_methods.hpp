#pragma once
#include <array>

namespace rockjs {
enum class TypedMethod {
    At,
    Map,
    Filter,
    ForEach,
    Every,
    Some,
    Find,
    FindIndex,
    FindLast,
    FindLastIndex,
    Reduce,
    ReduceRight,
    Includes,
    IndexOf,
    LastIndexOf,
    Reverse,
    ToReversed,
    Fill,
    CopyWithin,
    With,
    Join,
    ToLocaleString,
    Keys,
    Values,
    Entries,
    Sort,
    ToSorted,
    Count
};
struct TypedMethodInfo {
    const char *name;
    int arity;
};
inline constexpr std::array typedMethods{
    TypedMethodInfo{"at", 1},          TypedMethodInfo{"map", 1},
    TypedMethodInfo{"filter", 1},      TypedMethodInfo{"forEach", 1},
    TypedMethodInfo{"every", 1},       TypedMethodInfo{"some", 1},
    TypedMethodInfo{"find", 1},        TypedMethodInfo{"findIndex", 1},
    TypedMethodInfo{"findLast", 1},    TypedMethodInfo{"findLastIndex", 1},
    TypedMethodInfo{"reduce", 1},      TypedMethodInfo{"reduceRight", 1},
    TypedMethodInfo{"includes", 1},    TypedMethodInfo{"indexOf", 1},
    TypedMethodInfo{"lastIndexOf", 1}, TypedMethodInfo{"reverse", 0},
    TypedMethodInfo{"toReversed", 0},  TypedMethodInfo{"fill", 1},
    TypedMethodInfo{"copyWithin", 2},  TypedMethodInfo{"with", 2},
    TypedMethodInfo{"join", 1},        TypedMethodInfo{"toLocaleString", 0},
    TypedMethodInfo{"keys", 0},        TypedMethodInfo{"values", 0},
    TypedMethodInfo{"entries", 0},     TypedMethodInfo{"sort", 1},
    TypedMethodInfo{"toSorted", 1}};
static_assert(typedMethods.size() == static_cast<unsigned>(TypedMethod::Count));
} // namespace rockjs
