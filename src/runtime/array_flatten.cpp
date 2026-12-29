#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>

namespace rockjs {
Value Machine::arrayOf(Value constructor, std::span<const Value> values) {
    auto length = Value::number(values.size());
    bool intrinsic = !constructible(constructor) || equal(constructor, arrayConstructor);
    auto result = intrinsic ? array(values) : call(constructor, {}, {&length, 1}, true);
    if (!intrinsic) {
        for (size_t i = 0; i < values.size(); ++i)
            createElement(result, i, values[i], false);
        set(result, "length", length, true);
    }
    return result;
}

Value Machine::flattenArray(Native method, Value self, std::span<const Value> args) {
    auto source = obj(toObject(self));
    auto sourceLength = arrayLikeLength(source);
    double depth = 1;
    Value mapper, mapperThis;
    if (method == Native::ArrayFlatMap) {
        mapper = args.empty() ? Value{} : args.front();
        if (!mapper.is(Tag::Object) || !mapper.object()->callable())
            error("TypeError", "expected callable mapper");
        if (args.size() >= 2)
            mapperThis = args[1];
    } else if (!args.empty() && !args.front().is(Tag::Undefined)) {
        double d = number(args.front());
        depth = std::isnan(d) ? 0. : std::max(0., std::trunc(d));
    }
    auto [result, fresh] = speciesArray(source, 0);
    struct Level {
        Value source;
        uint64_t next, length;
        double depth;
    };
    std::vector<Level> levels{{source, 0, sourceLength, depth}};
    uint64_t output = 0;
    while (!levels.empty()) {
        auto &level = levels.back();
        if (level.next == level.length) {
            levels.pop_back();
            continue;
        }
        auto index = level.next++;
        auto name = std::to_string(index);
        if (!has(level.source.object(), name))
            continue;
        auto value = get(level.source, name);
        if (!mapper.is(Tag::Undefined) && levels.size() == 1) {
            Value actual[] = {value, Value::number(index), source};
            value = call(mapper, mapperThis, actual);
        }
        if (level.depth > 0 && isArray(value)) {
            if (levels.size() == 4096)
                error("RangeError", "array nesting limit exceeded");
            levels.push_back({value, 0, arrayLikeLength(value), level.depth - 1});
            continue;
        }
        if (output >= maxArrayLikeLength)
            error("TypeError", "flattened array is too large");
        createElement(result, output++, value, fresh);
    }
    return result;
}
} // namespace rockjs
