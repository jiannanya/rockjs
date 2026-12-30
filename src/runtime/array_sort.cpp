#include "runtime/array_order.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <type_traits>
namespace rockjs {
namespace {
constexpr size_t minimumComparatorSize = 128;
bool stringsOnly(std::span<const Value> items) {
    return std::all_of(items.begin(), items.end(), [](Value v) { return v.is(Tag::String); });
}
bool stringLess(Value a, Value b) {
    auto *leftCell = a.stringCell(), *rightCell = b.stringCell();
    if (leftCell == rightCell)
        return false;
    if (auto left = leftCell->flatWide())
        if (auto right = rightCell->flatWide())
            return *left < *right;
    auto left = leftCell->latin1View();
    auto right = rightCell->latin1View();
    if (left && right)
        return *left < *right;
    if (!left && !right)
        return leftCell->view() < rightCell->view();
    auto codeUnit = [](unsigned char byte) { return char16_t(byte); };
    if (left)
        return std::ranges::lexicographical_compare(*left, rightCell->view(), {}, codeUnit);
    return std::ranges::lexicographical_compare(leftCell->view(), *right, {}, {}, codeUnit);
}

// Primitive strings with equal contents are indistinguishable. Moving them
// among buckets in place avoids a second backing array during the sort.
template <class View>
void sortShortStrings(std::span<Value> items, View view, size_t offset) {
    if (items.size() < 64) {
        std::sort(items.begin(), items.end(), [&](Value a, Value b) { return view(a) < view(b); });
        return;
    }
    auto bucket = [&](Value value) {
        const auto text = view(value);
        return offset == text.size() ? 0u : 1u + static_cast<uint8_t>(text[offset]);
    };
    std::array<uint32_t, 257> next{}, end{};
    for (auto item : items)
        ++end[bucket(item)];
    uint32_t cursor = 0;
    for (size_t i = 0; i < end.size(); ++i) {
        next[i] = cursor;
        cursor += end[i];
        end[i] = cursor;
    }
    for (size_t i = 0; i < end.size(); ++i) {
        while (next[i] != end[i]) {
            const auto destination = bucket(items[next[i]]);
            if (destination == i)
                ++next[i];
            else
                std::swap(items[next[i]], items[next[destination]++]);
        }
    }
    // Bucket zero contains strings that have ended. The other buckets share
    // the current code unit and can be sorted starting at the next one.
    for (size_t i = 1; i < end.size(); ++i)
        if (end[i] - end[i - 1] > 1)
            sortShortStrings(items.subspan(end[i - 1], end[i] - end[i - 1]), view, offset + 1);
}

template <class Key>
void sortStringKeys(std::span<Value> items, Key key) {
    if (items.size() >= 1024 && items.size() <= UINT32_MAX &&
        std::all_of(items.begin(), items.end(), [&](Value item) {
            const auto text = key(item);
            return text.size() <= 16 && std::all_of(text.begin(), text.end(), [](auto c) {
                return static_cast<std::make_unsigned_t<decltype(c)>>(c) <= 255;
            });
        }))
        sortShortStrings(items, key, 0);
    else
        std::sort(items.begin(), items.end(), [&](Value a, Value b) { return key(a) < key(b); });
}

template <class View>
void sortFlatStrings(std::span<Value> items, View view) {
    if (std::is_sorted(items.begin(), items.end(), [&](Value a, Value b) { return view(a) < view(b); }))
        return;

    const auto first = view(items.front());
    if (items.size() < 1024 || first.size() <= 16) {
        sortStringKeys(items, view);
        return;
    }

    // A common prefix is irrelevant to ordering. A common suffix is also
    // irrelevant when all strings have the same number of code units.
    size_t prefix = first.size(), suffix = first.size();
    constexpr size_t unitSize = sizeof(typename decltype(first)::value_type);
    for (const auto item : items.subspan(1)) {
        const auto text = view(item);
        prefix = std::min(prefix, text.size());
        if (prefix && std::memcmp(first.data(), text.data(), prefix * unitSize))
            prefix = size_t(std::mismatch(first.begin(), first.begin() + prefix, text.begin()).first - first.begin());
        if (text.size() != first.size())
            suffix = 0;
        if (suffix && std::memcmp(first.data() + first.size() - suffix,
                                  text.data() + text.size() - suffix, suffix * unitSize))
            suffix = size_t(std::mismatch(first.rbegin(), first.rbegin() + suffix, text.rbegin()).first - first.rbegin());
        if (!prefix && !suffix)
            break;
    }
    if (!prefix && !suffix) {
        sortStringKeys(items, view);
        return;
    }
    suffix = std::min(suffix, first.size() - prefix);
    sortStringKeys(items, [=](Value item) {
        auto text = view(item);
        text.remove_prefix(prefix);
        text.remove_suffix(suffix);
        return text;
    });
}

// Each numeric slot can hold a 32-bit key and a 32-bit frequency.
// Pack the keys into the first half of the buffer, count in the second
// half, then expand backwards. No script, allocation or collection can
// occur while the trivially copyable slots hold temporary bytes.
bool sortDenseIntegers(std::span<Value> items, bool ascending) {
    static_assert(sizeof(Value) >= 2 * sizeof(uint32_t) && std::is_trivially_copyable_v<Value>);
    if (items.size() < 256 || items.size() > (1u << 20))
        return false;
    int32_t low = INT32_MAX, high = INT32_MIN;
    for (auto item : items) {
        const auto number = item.asNumber();
        if (!Value::fitsInt32(number))
            return false; // also excludes negative zero
        low = std::min(low, int32_t(number));
        high = std::max(high, int32_t(number));
        if (uint32_t(high) - uint32_t(low) >= items.size())
            return false;
    }
    auto bytes = std::as_writable_bytes(items);
    auto store = [&](size_t position, uint32_t n) {
        std::memcpy(bytes.data() + position * sizeof(n), &n, sizeof(n));
    };
    auto load = [&](size_t position) {
        uint32_t n;
        std::memcpy(&n, bytes.data() + position * sizeof(n), sizeof(n));
        return n;
    };
    const size_t size = items.size();
    const auto range = uint32_t(high - low) + 1;
    for (size_t i = 0; i < size; ++i)
        store(i, uint32_t(int32_t(items[i].asNumber()) - low));
    std::memset(bytes.data() + size * sizeof(uint32_t), 0, range * sizeof(uint32_t));
    for (size_t i = 0; i < size; ++i) {
        const auto bucket = size + load(i);
        store(bucket, load(bucket) + 1);
    }
    size_t out = 0;
    for (uint32_t i = 0; i < range; ++i) {
        const auto key = ascending ? i : range - i - 1;
        for (auto count = load(size + key); count; --count)
            store(out++, key);
    }
    for (size_t i = size; i-- > 0;)
        items[i] = Value::constant(low + int32_t(load(i)));
    return true;
}

void sortStrings(std::span<Value> items) {
    if (items.size() >= 128) {
        if (std::all_of(items.begin(), items.end(), [](Value value) { return value.stringCell()->flatWide(); })) {
            sortFlatStrings(items, [](Value value) -> std::u16string_view { return *value.stringCell()->flatWide(); });
            return;
        }
        if (std::all_of(items.begin(), items.end(), [](Value value) { return value.stringCell()->flatLatin(); })) {
            sortFlatStrings(items, [](Value value) -> std::string_view { return *value.stringCell()->flatLatin(); });
            return;
        }
    }
    auto less = [](Value a, Value b) { return stringLess(a, b); };
    if (!std::is_sorted(items.begin(), items.end(), less))
        std::sort(items.begin(), items.end(), less);
}
} // namespace
std::optional<Machine::NumericComparison> Machine::numericComparison(std::span<const Value> values,
                                                                     const Code &code) {
    const auto plan = code.numericLeaf();
    if (plan.size() != 3 || plan[0].op != NumericOp::Argument || plan[1].op != NumericOp::Argument ||
        plan[2].op != NumericOp::Subtract)
        return {};
    const bool ascending = plan[0].index == 0 && plan[1].index == 1;
    if (!ascending && !(plan[0].index == 1 && plan[1].index == 0))
        return {};

    size_t positiveZeros = 0, negativeZeros = 0;
    for (const auto value : values) {
        if (!value.is(Tag::Number))
            return {};
        const auto number = value.asNumber();
        if (std::isnan(number))
            return {};
        if (number == 0) {
            if (std::signbit(number))
                ++negativeZeros;
            else
                ++positiveZeros;
        }
    }
    return NumericComparison{ascending, positiveZeros && negativeZeros ? positiveZeros + negativeZeros : 0};
}

void Machine::sortNumbers(std::span<Value> values, NumericComparison comparison) {
    checkNativeStack();
    checkAgentStop();
    const auto less = [ascending = comparison.ascending](Value a, Value b) {
        return ascending ? a.asNumber() < b.asNumber() : b.asNumber() < a.asNumber();
    };
    if (!comparison.mixedZeros) {
        if (!std::is_sorted(values.begin(), values.end(), less) &&
            !sortDenseIntegers(values, comparison.ascending))
            std::sort(values.begin(), values.end(), less);
    } else if (comparison.mixedZeros < values.size()) {
        // Preserve the only observable order among equal primitive numbers.
        constexpr size_t bitsPerWord = 64;
        std::pmr::vector<uint64_t> signs((comparison.mixedZeros + bitsPerWord - 1) / bitsPerWord, transientMemory());
        size_t index = 0;
        for (const auto value : values) {
            const double number = value.asNumber();
            if (number == 0) {
                signs[index / bitsPerWord] |= uint64_t(std::signbit(number)) << (index % bitsPerWord);
                ++index;
            }
        }
        std::sort(values.begin(), values.end(), less);
        auto firstZero = std::lower_bound(values.begin(), values.end(), Value::number(0), less);
        for (size_t i = 0; i < comparison.mixedZeros; ++i) {
            const bool negative = (signs[i / bitsPerWord] >> (i % bitsPerWord)) & 1;
            firstZero[i] = Value::constant(negative ? -0.0 : 0.0);
        }
    }
    checkAgentStop();
}

bool Machine::sortPropertyComparison(std::span<Value> values, Code::PropertyComparison comparison) {
    const Value first = values.front();
    if (!first.is(Tag::Object) || first.object()->flavor != Flavor::Plain)
        return false;
    const auto *shape = first.object()->shape();
    if (!shape || shape->indexed)
        return false;
    const auto slot = shape->find(program.strings[comparison.key]);
    if (slot < 0)
        return false;
    // Each comparison reads an ordinary own data slot containing a number.
    for (const auto value : values) {
        if (!value.is(Tag::Object) || value.object()->flavor != Flavor::Plain || value.object()->shape() != shape)
            return false;
        const auto key = value.object()->elements[slot];
        if (!key.is(Tag::Number) || std::isnan(key.asNumber()))
            return false;
    }
    checkNativeStack();
    checkAgentStop();
    std::stable_sort(values.begin(), values.end(), [slot, ascending = comparison.ascending](Value a, Value b) {
        const double left = a.object()->elements[slot].asNumber();
        const double right = b.object()->elements[slot].asNumber();
        return ascending ? left < right : right < left;
    });
    checkAgentStop();
    return true;
}

void Machine::sortValues(std::vector<Value> &values, Value compare) {
    if (compare.is(Tag::Undefined) && stringsOnly(values)) {
        sortStrings(values);
        return;
    }
    if (const auto *code =
            values.size() >= minimumComparatorSize ? arrayCallbackBody(compare) : nullptr) {
        if (auto comparison = numericComparison(values, *code)) {
            sortNumbers(values, *comparison);
            return;
        }
        if (code->callPlan && code->callPlan->comparison.key >= 0 &&
            sortPropertyComparison(values, code->callPlan->comparison))
            return;
    }
    if (compare.is(Tag::Undefined) && std::all_of(values.begin(), values.end(), [](Value v) {
            return !v.is(Tag::Object) && !v.is(Tag::Symbol);
        })) {
        struct Entry {
            Value value, key;
        };
        std::vector<Entry> keyed;
        keyed.reserve(values.size());
        for (auto v : values)
            keyed.push_back({v, stringValue(v)});
        std::stable_sort(keyed.begin(), keyed.end(),
                         [](const Entry &a, const Entry &b) { return a.key.string() < b.key.string(); });
        for (size_t i = 0; i < values.size(); ++i)
            values[i] = keyed[i].value;
    } else {
        // A user comparator may be inconsistent. Merging still terminates and preserves ties.
        std::vector<Value> work(values.size());
        for (size_t width = 1; width < values.size(); width *= 2) {
            for (size_t i = 0; i < values.size(); i += 2 * width) {
                auto mid = std::min(i + width, values.size()),
                     end = std::min(mid + width, values.size());
                size_t a = i, b = mid;
                for (size_t j = i; j < end; ++j) {
                    bool right = a == mid;
                    if (a < mid && b < end) {
                        if (compare.is(Tag::Undefined)) {
                            auto left = toString(values[a]);
                            auto other = toString(values[b]);
                            right = left > other;
                        } else {
                            Value args[] = {values[a], values[b]};
                            right = number(call(compare, {}, args)) > 0;
                        }
                    }
                    work[j] = right ? values[b++] : values[a++];
                }
            }
            values.swap(work);
        }
    }
}

Value Machine::sortArrayByOrigin(Value self, Value compare, bool copy, uint64_t length) {
    struct Entry {
        Value value;
        uint64_t origin;
        Value key = Value::empty();
    };
    std::vector<Entry> entries;
    uint64_t undefined = 0;
    for (uint64_t i = 0; i < length; ++i) {
        auto index = Value::constant(double(i));
        if (!has(self.object(), index))
            continue;
        auto value = getIndex(self, index);
        if (value.is(Tag::Undefined))
            ++undefined;
        else
            entries.push_back({value, i});
    }
    auto orderEntries = [&](Entry &a, Entry &b) {
        if (compare.is(Tag::Undefined)) {
            // Conversion is observable. Cache it per element on first use.
            if (a.key.is(Tag::Empty))
                a.key = stringValue(a.value);
            if (b.key.is(Tag::Empty))
                b.key = stringValue(b.value);
            if (stringLess(a.key, b.key))
                return -1;
            if (stringLess(b.key, a.key))
                return 1;
        } else if (!Value::sameRepresentation(a.value, b.value)) {
            Value pair[] = {a.value, b.value};
            double order = number(call(compare, {}, pair));
            if (order < 0 || order > 0)
                return order < 0 ? -1 : 1;
        }
        return a.origin < b.origin ? -1 : 1;
    };
    orderArrayEntries(std::span(entries), orderEntries);
    if (copy) {
        auto result = array();
        result.object()->elements.initialize(heap.allocationBudget(), size_t(length), [&](size_t i) {
            return i < entries.size() ? entries[i].value : Value{};
        });
        result.object()->length = uint32_t(length);
        return result;
    }
    // The dialect elides stores for unmoved elements, including writes to
    // proxies and read-only properties. Explicit undefined values still move.
    uint64_t index = 0;
    for (const auto &entry : entries) {
        if (entry.origin != index)
            setIndex(self, Value::constant(double(index)), entry.value, true);
        ++index;
    }
    for (uint64_t end = index + undefined; index < end; ++index)
        set(self, std::to_string(index), {});
    while (index < length)
        erase(self, std::to_string(index++), true);
    return self;
}

Value Machine::sortArray(Value self, Value compare, bool copy) {
    if (!compare.is(Tag::Undefined) && (!compare.is(Tag::Object) || !compare.object()->callable()))
        error("TypeError", "invalid comparator");
    self = obj(toObject(self));
    double size = number(get(self, "length"));
    uint64_t len = std::isnan(size) ? 0 : uint64_t(std::clamp(size, 0., 9007199254740991.));
    // Sorting in place needs no indexed access for zero or one item.
    // A copy still has to read the item, as does QuickJS compatibility.
    if (!copy && len <= 1 && !program.quickJSCompatibility)
        return self;
    if (copy && len > UINT32_MAX)
        error("RangeError", "invalid array length");
    auto *target = self.object();
    if (target->flavor == Flavor::Array && !target->indexedFields && target->elements.size() == len) {
        const auto items = target->elements.view();
        if (compare.is(Tag::Undefined) && stringsOnly(items)) {
            auto result = copy ? array(items) : self;
            sortStrings(result.object()->elements.edit(heap.allocationBudget()));
            return result;
        }
        if (!stopAgent || copy) {
            if (const auto *code =
                    items.size() >= minimumComparatorSize ? arrayCallbackBody(compare) : nullptr) {
                if (auto comparison = numericComparison(items, *code)) {
                    auto result = copy ? array(items) : self;
                    sortNumbers(result.object()->elements.edit(heap.allocationBudget()), *comparison);
                    return result;
                }
            }
        }
    }
    if (program.quickJSCompatibility)
        return sortArrayByOrigin(self, compare, copy, len);
    std::vector<Value> values;
    uint64_t undefined = 0;
    for (uint64_t i = 0; i < len; ++i) {
        if (self.object()->flavor == Flavor::Array && i < self.object()->elements.size()) {
            auto v = self.object()->elements[i];
            if (!v.is(Tag::Empty)) {
                if (v.is(Tag::Undefined))
                    ++undefined;
                else
                    values.push_back(v);
                continue;
            }
        }
        auto k = std::to_string(i);
        if (!copy && !has(self.object(), k))
            continue;
        auto v = get(self, k);
        if (v.is(Tag::Undefined))
            ++undefined;
        else
            values.push_back(v);
    }
    sortValues(values, compare);
    if (copy) {
        auto result = array(values);
        result.object()->elements.resize(heap.allocationBudget(), len, Value{});
        result.object()->length = uint32_t(len);
        return result;
    }
    uint64_t i = 0;
    for (auto v : values)
        setIndex(self, Value::number(i++), v, true);
    while (undefined-- != 0)
        set(self, std::to_string(i++), {});
    while (i < len)
        erase(self, std::to_string(i++), true);
    return self;
}
} // namespace rockjs
