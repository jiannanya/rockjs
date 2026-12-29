#include "vm/machine.hpp"
#include <array>
namespace rockjs {
bool Machine::runBigPolynomial(const NumericLoop &plan, Env *env, uint64_t count) {
    using Source = NumericLoop::Source;
    using Op = NumericLoop::Op;
    const auto registerCount = plan.operands.size();
    std::array<BigInt, 12> localRegisters;
    std::vector<BigInt> largerRegisters;
    std::span<BigInt> registers;
    if (registerCount <= localRegisters.size()) {
        registers = std::span(localRegisters).first(registerCount);
    } else {
        largerRegisters.resize(registerCount);
        registers = largerRegisters;
    }
    struct Output {
        int index;
        Value *destination;
    };
    std::array<Output, NumericLoop::maxRegisters> outputs;
    size_t outputCount = 0;
    for (int i = 0; i < int(registerCount); ++i) {
        if (i == plan.index || i == plan.limit || plan.operands[i].source == Source::Temporary)
            continue;
        if (plan.operands[i].source != Source::Local)
            return false;
        auto *slot = loopBinding(env, plan.operands[i].local, plan.operands[i].written);
        if (!slot || !slot->is(Tag::BigInt) || slot->big().bits() > 4096)
            return false;
        registers[i] = slot->big().copy();
        if (plan.operands[i].written)
            outputs[outputCount++] = {i, slot};
    }
    // A bounded-degree integer polynomial is determined by its first d+1 values.
    // Newton's forward formula uses exact integers even for negative increments.
    unsigned degree = plan.polynomialDegree;
    using SampleRow = std::array<BigInt, 5>;
    std::array<SampleRow, 4> localSamples;
    std::vector<SampleRow> largerSamples;
    std::span<SampleRow> samples;
    if (outputCount <= localSamples.size()) {
        samples = std::span(localSamples).first(outputCount);
    } else {
        largerSamples.resize(outputCount);
        samples = largerSamples;
    }
    for (unsigned k = 0; k <= degree; ++k) {
        for (size_t i = 0; i < outputCount; ++i)
            samples[i][k] = registers[outputs[i].index];
        if (k == degree)
            break;
        for (auto &s : plan.steps) {
            const auto &a = registers[s.left];
            const auto &b = registers[s.right];
            registers[s.out] = s.op == Op::Add        ? a.add(b)
                               : s.op == Op::Subtract ? a.add(b.minus())
                                                      : a.multiply(b);
        }
    }
    std::array<BigInt, 5> choose;
    choose[0] = BigInt(1);
    for (unsigned k = 1; k <= degree; ++k)
        choose[k] = choose[k - 1].multiply(BigInt(count - k + 1)).divide(BigInt(k), BigInt::Division::Quotient).first;
    std::array<Value, NumericLoop::maxRegisters> results;
    for (size_t i = 0; i < outputCount; ++i) {
        auto &row = samples[i];
        BigInt result = row[0];
        for (unsigned k = 1; k <= degree; ++k) {
            for (unsigned j = 0; j <= degree - k; ++j)
                row[j] = row[j + 1].add(row[j].minus());
            result = result.add(choose[k].multiply(row[0]));
        }
        results[i] = big(std::move(result));
    }
    for (size_t i = 0; i < outputCount; ++i)
        *outputs[i].destination = results[i];
    return true;
}
} // namespace rockjs
