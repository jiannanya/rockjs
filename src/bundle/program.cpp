#include "bundle/program.hpp"
#include "bundle/plans.hpp"
#include <algorithm>
#include <array>
#include <string>
#include <unordered_map>

namespace rockjs::bundle {
void record(Archive &a, Instruction &v) {
    a(v.op, v.a, v.b, v.line);
    if (v.op == Op::Register || v.op > Op::IndexedPresence)
        throw std::runtime_error("unexpected opcode in unlowered program");
}
void record(Archive &a, Layout &v) {
    // Ordinary and With retain the original 0/1 encoding.
    a(v.kind, v.evalBindings, v.owner, v.functionName, v.module);
    if (v.kind > Layout::Kind::FormalArguments)
        throw std::runtime_error("invalid environment in program image");
    const auto bindings = a.count(v.bindingCount());
    for (size_t i = 0; i < bindings; ++i) {
        int atom = a.reading() ? 0 : v.nameAt(int(i));
        bool constant = !a.reading() && v.isConstant(int(i));
        a(atom, constant);
        if (a.reading())
            v.add(atom, constant);
    }
    const auto declarations = a.count(v.lexicalDeclarations.size());
    for (size_t i = 0; i < declarations; ++i) {
        int slot = a.reading() ? 0 : v.lexicalDeclarations[i];
        a(slot);
        if (slot < 0 || size_t(slot) >= bindings)
            throw std::runtime_error("invalid lexical declaration in program image");
        if (a.reading())
            v.addLexicalDeclaration(slot);
    }
}
void record(Archive &a, ScriptDeclarations::Function &v) { a(v.name, v.code); }
void record(Archive &a, ScriptDeclarations::LegacyBinding &v) { a(v.name, v.slot, v.define); }
void record(Archive &a, ScriptDeclarations &v) { a(v.functions, v.variables, v.legacy); }
void record(Archive &a, Code::LocalTest &v) { a(v.left, v.right, v.constant, v.op); }
void record(Archive &a, Code::FusedReadPositions &v) { a(v.instruction, v.operands[0], v.operands[1]); }
void record(Archive &a, TemplateElement &v) { a(v.cooked, v.raw); }
void record(Archive &a, Program::Unwind &v) { a(v.environments, v.handlers); }
void record(Archive &a, BytecodeLocation &v) { a(v.line, v.column); }
void record(Archive &a, RegExpLiteral &v) { a(v.pattern, v.flags); }
void record(Archive &a, ModuleRequest &v) { a(v.specifier, v.attributes, v.phase); }
void record(Archive &a, CompiledModule::Import &v) { a(v.slot, v.request, v.namespaceImport, v.imported); }
void record(Archive &a, CompiledModule::Export &v) { a(v.kind, v.name, v.request, v.local, v.imported); }
void record(Archive &a, CompiledModule::HoistedFunction &v) { a(v.slot, v.code); }
void record(Archive &a, CompiledModule &v) {
    a(v.file, v.code, v.topLevelAwait, v.host, v.requests, v.imports, v.exports, v.hoisted);
}
// Nested functions share the compiler's compressed source blocks. Store a
// table once and refer to it by ordinal, independent of allocator addresses.
class SourceTable {
    std::pmr::deque<SourceText> &texts;
    std::unordered_map<const SourceText *, size_t> ids;

    static void transfer(Archive &a, SourceText &text) {
        a(text.rawOrigin, text.bytes);
        const size_t blocks = a.count(text.blocks.size());
        if (a.reading())
            text.blocks.resize(blocks);
        for (auto &block : text.blocks) {
            a(block.index, block.offset, block.compressed);
            if (block.offset >= text.bytes.size())
                throw std::runtime_error("invalid source block in program image");
        }
        const size_t ranges = a.count(text.wideRanges ? text.wideRanges->size() : 0);
        if (a.reading() && ranges)
            text.wideRanges = std::make_unique<std::vector<SourceText::Range>>(ranges);
        if (ranges)
            for (auto &range : *text.wideRanges)
                a(range.begin, range.end);
    }

  public:
    SourceTable(Archive &a, Program &p) : texts(p.sources) {
        const auto count = a.count(texts.size());
        if (a.reading())
            texts.resize(count);
        for (size_t i = 0; i < count; ++i) {
            transfer(a, texts[i]);
            if (!a.reading())
                ids.emplace(&texts[i], i + 1);
        }
    }

    void reference(Archive &a, FunctionSource &source) const {
        size_t id = source.text ? ids.at(source.text) : 0;
        a(id, source.line, source.column);
        if (!id)
            return;
        if (id > texts.size())
            throw std::runtime_error("invalid source identifier in program image");
        source.text = &texts[id - 1];
        a(source.offset, source.size);
        if (source.size == UINT32_MAX &&
            (!source.text->wideRanges || source.offset >= source.text->wideRanges->size()))
            throw std::runtime_error("invalid source reference in program image");
    }
};
namespace {
void flags(Archive &a, Code &c) {
    uint32_t bits = uint32_t(c.strict) | uint32_t(c.arrow) << 1 | uint32_t(c.generator) << 2 |
                    uint32_t(c.async) << 3 | uint32_t(c.evalCode) << 4 | uint32_t(c.needsArguments) << 5 |
                    uint32_t(c.escapes) << 6 | uint32_t(c.parameterDefaults) << 7 |
                    uint32_t(c.backtraceBarrier) << 8 | uint32_t(c.returnsSelf) << 9 |
                    uint32_t(c.returnsForwardedResult) << 10 | uint32_t(c.needsLowering) << 11;
    a(bits);
    if (a.reading()) {
        c.strict = bits & 1;
        c.arrow = bits & 2;
        c.generator = bits & 4;
        c.async = bits & 8;
        c.evalCode = bits & 16;
        c.needsArguments = bits & 32;
        c.escapes = bits & 64;
        c.parameterDefaults = bits & 128;
        c.backtraceBarrier = bits & 256;
        c.returnsSelf = bits & 512;
        c.returnsForwardedResult = bits & 1024;
        c.needsLowering = bits & 2048;
    }
}
void function(Archive &a, Program &program, const SourceTable &sources, Code &c) {
    if (!a.reading())
        unpackInstructions(c);
    a(c.homeSlot, c.constructorSlot, c.newTargetSlot, c.origin, c.layout, c.params, c.restSlot, c.nameLayout,
      c.thisSlot, c.argumentsSlot, c.nameAtom, c.functionKind);
    flags(a, c);
    sources.reference(a, c.source);
    // Preserve the existing image representation, including absent plans.
    Code::CallPlan empty;
    auto &plan = c.callPlan ? *c.callPlan : empty;
    a(c.parameterSlots, c.varSlots, c.lexicalSlots, c.script, c.instructions, c.fusedReadPositions,
      c.generatorRange, plan.update.binding, plan.update.decrement, plan.update.postfix,
      plan.update.returnsValue, plan.comparison.key, plan.comparison.ascending,
      plan.forwardedMethod, plan.applyKey, c.reader, c.writer);
    auto count = a.count(plan.stepCount);
    if (a.reading() && count) {
        plan.stepCount = uint32_t(count);
        plan.steps = std::make_unique<NumericStep[]>(count);
    }
    for (size_t i = 0; i < count; ++i)
        a(plan.steps[i]);
    if (a.reading() && !c.callPlan && !plan.empty())
        c.callPlan = std::make_unique<Code::CallPlan>(std::move(plan));
    size_t tests = 0;
    for (const auto &ins : c.instructions) {
        if (ins.op == Op::CompareLocalsFalse) {
            if (ins.b < 0 || size_t(ins.b) >= c.instructions.size())
                throw std::runtime_error("invalid local comparison in program image");
            tests = std::max(tests, size_t(ins.b) + 1);
        }
    }
    if (a.reading() && tests)
        c.localTests = std::make_unique<Code::LocalTest[]>(tests);
    for (size_t i = 0; i < tests; ++i)
        a(c.localTests[i]);
    if (a.reading()) {
        auto &layout = program.layouts.at(c.layout);
        if (c.script && layout.needsLexicalSearchOrder()) {
            auto &slots = layout.lexicalDeclarations;
            auto search = std::make_unique<int[]>(slots.size());
            std::copy(slots.begin(), slots.end(), search.get());
            std::sort(search.get(), search.get() + slots.size(),
                      [&](int left, int right) { return layout.nameAt(left) < layout.nameAt(right); });
            c.script->lexicalSearchOrder = std::move(search);
        }
        if (c.needsLowering)
            packInstructions(c);
    }
}
} // namespace

void programTables(Archive &a, Program &p) {
    a(p.file, p.keepSource, p.keepSourceLocations, p.strings, p.numbers, p.patterns, p.sourceLocations,
      p.layouts, p.modules, p.arrayLiterals, p.templates, p.objectLiterals, p.fieldInitializations,
      p.bindingPatterns, p.indexedLoops, p.indexedPresence, p.orderedScans, p.collectionLoops,
      p.enumerableSums, p.numericLoops, p.counts, p.reductions, p.exits);
    SourceTable sources(a, p);
    size_t functions = a.count(p.functions.size());
    if (a.reading())
        p.functions.resize(functions);
    for (auto &fn : p.functions)
        function(a, p, sources, fn);
    if (a.reading() && p.useRegisters)
        for (auto &fn : p.functions)
            if (!fn.needsLowering)
                prepareRegisters(p, fn);
}
} // namespace rockjs::bundle
