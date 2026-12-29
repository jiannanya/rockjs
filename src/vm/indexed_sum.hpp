#pragma once
#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include <cstdint>
#include <optional>

namespace rockjs {
// One guarded source, with potentially different index generation in an
// inline expression and in a separately compiled reader function.
template <class Next, class Project>
std::optional<double> sumIndexedElements(Object *array, bool converts, double total, int64_t count,
                                         Next next, Project project) {
    if (const auto *view = payloadIf<ViewObject>(array)) {
        const auto length = view->length();
        const auto big = view->bigElements();
        if (big && !converts)
            return {};
        for (int64_t i = 0; i < count; ++i) {
            const auto at = next();
            if (at >= length)
                return {};
            total += project(big ? readBigAsNumber(*view, uint32_t(at)) : readElement(*view, uint32_t(at)));
        }
    } else {
        const auto values = array->elements.view();
        for (int64_t i = 0; i < count; ++i) {
            const auto at = next();
            if (at >= values.size())
                return {};
            const auto value = values[size_t(at)];
            if (value.is(Tag::Number))
                total += project(value.asNumber());
            else if (converts && value.is(Tag::BigInt))
                total += project(value.big().toDouble());
            else
                return {};
        }
    }
    return total;
}
} // namespace rockjs
