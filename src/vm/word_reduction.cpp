#include "vm/indexed_kernels.hpp"
#include <array>
#include <bit>
#include <cmath>

namespace rockjs {
namespace {
using WordRegisters = std::array<int64_t, IndexedLoop::capacity>;
constexpr int64_t exactLimit = INT64_C(1) << 52;

template <class Convert>
bool sumAndAccumulateModulo(const IndexedLoop &plan, WordRegisters &registers,
                            const IndexedCursor *addresses, int64_t count, Convert convert) {
    using Op = IndexedLoop::Op;
    using Role = IndexedLoop::Role;
    if (plan.steps.size() != 4 || count <= 0)
        return false;
    const auto &addElement = plan.steps[0];
    const auto &reduceElement = plan.steps[1];
    const auto &addPrefix = plan.steps[2];
    const auto &reducePrefix = plan.steps[3];
    if (addElement.op != Op::AddElement || reduceElement.op != Op::Mod || addPrefix.op != Op::Add ||
        reducePrefix.op != Op::Mod)
        return false;
    const int sumSlot = reduceElement.out, totalSlot = reducePrefix.out;
    if (sumSlot == totalSlot || addElement.a != sumSlot || addPrefix.a != totalSlot || addPrefix.b != sumSlot ||
        reduceElement.a != addElement.out || reducePrefix.a != addPrefix.out ||
        plan.regs[addElement.out].role != Role::Temporary || plan.regs[addPrefix.out].role != Role::Temporary ||
        plan.regs[reduceElement.b].role != Role::Literal || plan.regs[reducePrefix.b].role != Role::Literal)
        return false;

    const auto modulus = registers[reduceElement.b];
    if (modulus != registers[reducePrefix.b] || modulus <= 0 || modulus > exactLimit / 2 ||
        registers[sumSlot] < 0 || registers[totalSlot] < 0)
        return false;
    auto sum = registers[sumSlot] % modulus;
    auto total = registers[totalSlot] % modulus;
    const auto &address = addresses[addElement.b];
    auto wrap = [modulus](int64_t value) { return value >= modulus ? value - modulus : value; };
    for (int64_t i = 0; i < count; ++i) {
        int64_t input;
        if (!convert(address.first[i * address.stride].asNumber(), input) || input < 0 || input > modulus)
            return false;
        sum = wrap(sum + input);
        total = wrap(total + sum);
    }
    registers[sumSlot] = sum;
    registers[totalSlot] = total;
    return true;
}
} // namespace

bool runWordReduction(const IndexedLoop &plan, double *values, const IndexedCursor *addresses,
                      int64_t count) {
    using Op = IndexedLoop::Op;
    // JS integer additions stay exact within this interval. No writes are
    // published until the whole reduction has completed successfully.
    WordRegisters r{};
    auto convert = [&](double v, int64_t &out) {
        if (!(std::abs(v) <= exactLimit) || v != std::trunc(v) || (v == 0 && std::signbit(v)))
            return false;
        out = static_cast<int64_t>(v);
        return true;
    };
    for (size_t j = 0; j < plan.regs.size(); ++j)
        if (!convert(values[j], r[j]))
            return false;
    auto publish = [&] {
        for (size_t j = 0; j < plan.regs.size(); ++j)
            if (plan.regs[j].written)
                values[j] = double(r[j]);
        return true;
    };
    if (sumAndAccumulateModulo(plan, r, addresses, count, convert))
        return publish();
    for (int64_t i = 0; i < count; ++i) {
        for (const auto &s : plan.steps) {
            switch (s.op) {
            case Op::Load:
                if (!convert(addresses[s.a].first[i * addresses[s.a].stride].asNumber(), r[s.out]))
                    return false;
                break;
            case Op::Copy:
                r[s.out] = r[s.a];
                break;
            case Op::Add:
            case Op::Sub: {
                int64_t v = s.op == Op::Add ? r[s.a] + r[s.b] : r[s.a] - r[s.b];
                if (v > exactLimit || v < -exactLimit)
                    return false;
                r[s.out] = v;
                break;
            }
            case Op::Mod: {
                const auto dividend = r[s.a], divisor = r[s.b];
                if (!divisor)
                    return false;
                const bool bounded = divisor > 0 && uint64_t(dividend) < uint64_t(divisor) * 2;
                const auto reduced = dividend < divisor ? dividend : dividend - divisor;
                const auto rem = bounded ? reduced : dividend % divisor;
                if (!rem && dividend < 0)
                    return false; // Preserve the floating-point negative zero.
                r[s.out] = rem;
                break;
            }
            case Op::AndImm:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) & uint32_t(s.c));
                break;
            case Op::OrImm:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) | uint32_t(s.c));
                break;
            case Op::XorImm:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) ^ uint32_t(s.c));
                break;
            case Op::ShlImm:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) << (uint32_t(s.c) & 31));
                break;
            case Op::ShrImm:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a])) >> (uint32_t(s.c) & 31);
                break;
            case Op::UshrImm:
                r[s.out] = uint32_t(r[s.a]) >> (uint32_t(s.c) & 31);
                break;
            case Op::And:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) & uint32_t(r[s.b]));
                break;
            case Op::Or:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) | uint32_t(r[s.b]));
                break;
            case Op::Xor:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) ^ uint32_t(r[s.b]));
                break;
            case Op::Shl:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a]) << (uint32_t(r[s.b]) & 31));
                break;
            case Op::Shr:
                r[s.out] = std::bit_cast<int32_t>(uint32_t(r[s.a])) >> (uint32_t(r[s.b]) & 31);
                break;
            case Op::Ushr:
                r[s.out] = uint32_t(r[s.a]) >> (uint32_t(r[s.b]) & 31);
                break;
            case Op::BitMix: {
                uint32_t x = uint32_t(r[s.a]);
                const auto &mix = plan.bitMixes[s.c];
                r[s.out] = std::bit_cast<int32_t>(mix.left.apply(x) | mix.right.apply(x));
                break;
            }
            case Op::AddElement: {
                auto &a = addresses[s.b];
                int64_t input;
                if (!convert(a.first[i * a.stride].asNumber(), input))
                    return false;
                int64_t v = r[s.a] + input;
                if (v > exactLimit || v < -exactLimit)
                    return false;
                r[s.out] = v;
                break;
            }
            default:
                return false;
            }
        }
    }
    return publish();
}
} // namespace rockjs
