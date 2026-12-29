#include "vm/data_view_batch.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_encoding.hpp"
#include "vm/indexed_kernels.hpp"
#include "vm/typed_store.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace rockjs {
namespace {
using E = ElementType;
constexpr std::array formats{E::I8, E::U8, E::I16, E::U16, E::I32, E::U32,
                             E::F16, E::F32, E::F64, E::BigI64, E::BigU64};
static_assert(formats.size() == dataFormats.size());

double readNumber(E type, const std::byte *data, unsigned width, bool reverse) {
    std::byte word[8];
    if (reverse && width > 1) {
        std::reverse_copy(data, data + width, word);
        data = word;
    }
    if (type == E::BigI64 || type == E::BigU64) {
        uint64_t bits;
        std::memcpy(&bits, data, sizeof(bits));
        return type == E::BigI64 ? double(std::bit_cast<int64_t>(bits)) : double(bits);
    }
    return decodeElement(type, data);
}
} // namespace

bool DataViewBatch::apply(std::span<const double> writes, std::span<const double> values,
                          std::span<const double> reads, double &sum) const {
    const unsigned width = elementSize(type);
    auto fits = [&](double number) {
        const auto index = std::trunc(number);
        return index >= 0 && index + width <= length;
    };
    if (!output) {
        if (!std::ranges::all_of(writes, fits) || !std::ranges::all_of(reads, fits))
            return false;
        if (input)
            for (auto offset : reads)
                sum += readNumber(type, input + size_t(std::trunc(offset)), width, reverse);
        return true;
    }

    auto store = [&](auto encode) {
        for (size_t j = 0; j < writes.size(); ++j) {
            auto value = encode(values[j]);
            auto *dest = output + size_t(std::trunc(writes[j]));
            std::memcpy(dest, &value, sizeof(value));
            if (sizeof(value) > 1 && reverse)
                std::reverse(dest, dest + sizeof(value));
            if (!reads.empty())
                sum += readNumber(type, output + size_t(std::trunc(reads[j])), width, reverse);
        }
    };
    if (type == E::BigI64 || type == E::BigU64)
        store([](double value) { return uint64_t(int64_t(value)); });
    else
        withNumericEncoder(type, store);
    return true;
}

bool runDataViewBatch(Heap &heap, const IndexedLoop &plan, double *regs, Value *const *bindings, int64_t count,
                      bool convertsToBigInt) {
    const auto &batch = *plan.batch;
    const auto &first = plan.steps[batch.end];
    const auto *view = payloadIf<DataViewObject>(bindings[batch.writesView() ? first.out : first.a]->object());
    if (!view || view->outOfBounds() || unsigned(first.c) >= formats.size())
        return false;
    const auto type = formats[first.c];
    const auto length = view->length();
    auto &buffer = payload<BufferObject>(view->buffer);
    if (length < elementSize(type) || buffer.shared() ||
        (batch.writesView() && (buffer.isImmutable() || (type == E::BigI64 || type == E::BigU64) != convertsToBigInt)) ||
        !validStoreInputs(plan, regs, count, convertsToBigInt))
        return false;

    const bool reverse = batch.littleEndian() != (std::endian::native == std::endian::little);
    DataViewBatch access{type, length, reverse};
    auto run = [&] {
        return runBatchedLoop(heap, plan, regs, nullptr, nullptr, count, nullptr, &access) == count;
    };
    // Read-only loops can discard their uncommitted accumulator on a miss.
    // A loop with stores checks every offset before touching the first byte.
    if (!batch.writesView()) {
        return buffer.withBytes([&](auto bytes) {
            access.input = bytes.data() + view->offset;
            return run();
        });
    }
    if (!run())
        return false;
    bool ok = false;
    buffer.editRange(view->offset, length, [&](auto bytes) {
        access.output = bytes.data();
        ok = run();
    });
    return ok;
}
} // namespace rockjs
