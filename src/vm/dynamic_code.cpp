#include "vm/dynamic_code.hpp"
#include "compiler/bytecode.hpp"
#include <algorithm>
#include <utility>

namespace rockjs {
DynamicCodePool::Start::Start(const Program &p) : layouts(p.layouts.size()), sources(p.sources.size()) {}
size_t DynamicCodePool::Start::storageSince(const Program &p, int firstCode, size_t sourceBytes) const {
    // Charge the collection budget before publish can relocate the new tail.
    size_t bytes = sourceBytes + (p.layouts.size() - layouts) * sizeof(Layout) +
                   (p.sources.size() - sources) * sizeof(SourceText);
    for (size_t i = firstCode; i < p.functions.size(); ++i)
        bytes += sizeof(Code) + p.functions[i].instructions.capacity() * sizeof(Instruction);
    return bytes;
}

DynamicCodePin::DynamicCodePin(Code &body) : code(body), prior(body.pinned) { code.pinned = true; }
DynamicCodePin::~DynamicCodePin() { code.pinned = prior; }

namespace {
// Only self-contained, ordinary bodies are relocatable. The eval entry
// may create closures, but those closures cannot capture further scopes,
// invoke direct eval, suspend, or publish their own environment.
bool selfContained(const Program &p, int first, DynamicCodePool::Start start) {
    if (p.sources.size() > start.sources + 1)
        return false;
    const auto *source = p.sources.size() == start.sources ? nullptr : &p.sources.back();
    size_t layout = start.layouts;
    for (int i = first; i < int(p.functions.size()); ++i) {
        const auto &code = p.functions[i];
        if (code.generator || code.async || code.needsArguments || code.functionKind != FunctionKind::Ordinary ||
            code.deferred != Code::Deferred::None || code.registers || (code.source.text && code.source.text != source))
            return false;
        if (code.evalCode) {
            if (i != first || code.packedInstructions)
                return false;
            for (const auto &ins : code.instructions) {
                if (ins.op == Op::EvalCall || (ins.op == Op::CallList && Op(ins.a) == Op::EvalCall))
                    return false;
                if (ins.op == Op::Function && (ins.a <= first || ins.a >= int(p.functions.size())))
                    return false;
            }
        } else if (code.escapes)
            return false;
        if (code.nameLayout >= 0 && size_t(code.nameLayout) != layout++)
            return false;
        if (size_t(code.layout) != layout++)
            return false;
    }
    // No block, with, parameter or class scopes with embedded layout operands.
    return layout == p.layouts.size();
}
} // namespace

int DynamicCodePool::publish(Program &p, Start start, int first) {
    if (!selfContained(p, first, start))
        return first;
    const int sources = int(p.sources.size() - start.sources);
    const int count = int(p.functions.size()) - first;
    const int layouts = int(p.layouts.size() - start.layouts);
    // Search by dimensions, not by the number of previously discarded
    // scripts. Sweeping can link a slot directly without allocating.
    const auto found = std::ranges::find_if(bins, [&](const Bin &bin) {
        return bin.codeCount == count && bin.layoutCount == layouts && bin.hasSource == bool(sources);
    });
    const auto index = int(found - bins.begin());
    if (found == bins.end())
        bins.push_back({count, layouts, bool(sources)});
    auto &bin = bins[index];
    if (bin.first < 0) {
        ranges.push_back({first, int(start.layouts), sources ? int(start.sources) : -1, index});
        for (int n = 0; n < count; ++n)
            p.functions[first + n].recyclable = true;
        return first;
    }
    // Compilation appends to stable tables. Move only the unpublished tail
    // and keep all existing indices and live Code addresses unchanged.
    auto &slot = ranges[bin.first];
    bin.first = std::exchange(slot.next, allocated);
    const int codeDelta = slot.firstCode - first;
    const int layoutDelta = slot.firstLayout - int(start.layouts);
    if (sources)
        p.sources[slot.source] = std::move(p.sources.back());
    for (int n = 0; n < layouts; ++n) {
        auto &target = p.layouts[slot.firstLayout + n];
        target = std::move(p.layouts[start.layouts + n]);
        target.owner += codeDelta;
    }
    for (int n = 0; n < count; ++n) {
        auto &target = p.functions[slot.firstCode + n];
        target = std::move(p.functions[first + n]);
        target.recyclable = true;
        target.layout += layoutDelta;
        if (target.nameLayout >= 0)
            target.nameLayout += layoutDelta;
        if (target.source.text)
            target.source.text = &p.sources[slot.source];
        if (target.evalCode)
            for (auto &ins : target.instructions)
                if (ins.op == Op::Function)
                    ins.a += codeDelta;
    }
    p.functions.resize(first);
    p.layouts.resize(start.layouts);
    p.sources.resize(start.sources);
    return slot.firstCode;
}

void DynamicCodePool::sweep(Program &p) {
    for (size_t i = 0; i < ranges.size(); ++i) {
        auto &slot = ranges[i];
        if (slot.next != allocated)
            continue;
        auto &bin = bins[slot.bin];
        bool live = false;
        for (int n = 0; n < bin.codeCount; ++n) {
            auto &body = p.functions[slot.firstCode + n];
            live |= body.referenced || body.pinned;
            body.referenced = false;
        }
        if (live)
            continue;
        for (int n = 0; n < bin.codeCount; ++n)
            p.functions[slot.firstCode + n] = Code{};
        for (int n = 0; n < bin.layoutCount; ++n)
            p.layouts[slot.firstLayout + n] = Layout{};
        if (slot.source >= 0)
            p.sources[slot.source] = SourceText{};
        slot.next = std::exchange(bin.first, int(i));
    }
}
} // namespace rockjs
