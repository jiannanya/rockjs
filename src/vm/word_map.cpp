#include "runtime/value.hpp"
#include "vm/indexed_kernels.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <exception>
#include <functional>

namespace rockjs {
bool runWordMap(const IndexedLoop &plan, double *regs, const IndexedCursor *addresses,
                Value *const *bindings, int64_t count) {
    using Op = IndexedLoop::Op;
    const auto store = plan.steps.back();
    const auto out = addresses[store.out];
    auto *destination = bindings[plan.addresses[store.out].array]->object();
    // Grouping reads across iterations is valid for distinct arrays or identical
    // nonrepeating cells. Other aliases need the original per-iteration order.
    for (auto s : plan.steps) {
        if (s.op != Op::Load || bindings[plan.addresses[s.a].array]->object() != destination)
            continue;
        const auto input = addresses[s.a];
        if (!out.stride || input.first != out.first || input.stride != out.stride)
            return false;
    }
    // Save full Number values before an in-place store can overwrite the last input.
    for (auto binding : plan.wordMap->bindings)
        if (binding.rawLoad >= 0) {
            const auto input = addresses[binding.rawLoad];
            regs[binding.reg] = input.first[(count - 1) * input.stride].asNumber();
        }
    constexpr int lanes = 32;
    std::array<std::array<uint32_t, lanes>, IndexedLoop::capacity> words;
    auto number = [](uint32_t word, bool isUnsigned) {
        return isUnsigned ? double(word) : double(std::bit_cast<int32_t>(word));
    };
    for (int64_t base = 0; base < count; base += lanes) {
        const int width = int(std::min<int64_t>(lanes, count - base));
        for (auto s : plan.steps) {
            auto &dst = words[s.out];
            auto unary = [&](auto op) {
                for (int j = 0; j < width; ++j)
                    dst[j] = op(words[s.a][j]);
            };
            auto binary = [&](auto op) {
                for (int j = 0; j < width; ++j)
                    dst[j] = op(words[s.a][j], words[s.b][j]);
            };
            uint32_t imm = uint32_t(s.c);
            switch (s.op) {
            case Op::Load: {
                auto input = addresses[s.a];
                for (int j = 0; j < width; ++j)
                    dst[j] = uint32(input.first[(base + j) * input.stride].asNumber());
                break;
            }
            case Op::Copy:
                unary([](uint32_t x) { return x; });
                break;
            case Op::And:
                binary(std::bit_and<>{});
                break;
            case Op::Or:
                binary(std::bit_or<>{});
                break;
            case Op::Xor:
                binary(std::bit_xor<>{});
                break;
            case Op::AndImm:
                unary([&](uint32_t x) { return x & imm; });
                break;
            case Op::OrImm:
                unary([&](uint32_t x) { return x | imm; });
                break;
            case Op::XorImm:
                unary([&](uint32_t x) { return x ^ imm; });
                break;
            case Op::ShlImm:
                unary([&](uint32_t x) { return x << (imm & 31); });
                break;
            case Op::ShrImm:
                unary([&](uint32_t x) { return uint32_t(std::bit_cast<int32_t>(x) >> (imm & 31)); });
                break;
            case Op::UshrImm:
                unary([&](uint32_t x) { return x >> (imm & 31); });
                break;
            case Op::BitMix: {
                const auto &mix = plan.bitMixes[s.c];
                unary([&](uint32_t x) { return mix.left.apply(x) | mix.right.apply(x); });
                break;
            }
            case Op::Store:
                for (int j = 0; j < width; ++j)
                    out.store(base + j, Value::constant(number(words[s.a][j], plan.wordMap->unsignedStore)));
                break;
            default:
                std::terminate();
            }
        }
        if (base + width == count)
            for (auto result : plan.wordMap->bindings)
                if (result.rawLoad < 0)
                    regs[result.reg] = number(words[result.reg][width - 1], result.unsignedWord);
    }
    return true;
}
} // namespace rockjs
