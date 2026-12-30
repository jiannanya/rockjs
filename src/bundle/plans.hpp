#pragma once

#include "bundle/archive.hpp"
#include "compiler/bytecode.hpp"

namespace rockjs::bundle {
// Execution plans contain only scalar data, binding locations and indexes.
// Encode their logical fields instead of copying implementation layouts.
inline void record(Archive &a, Location &v) { a(v.depth, v.slot); }
inline void record(Archive &a, Operand &v) { a(v.kind, v.slot, v.depth); }
inline void record(Archive &a, NumericStep &v) { a(v.op, v.index, v.constant); }
inline void record(Archive &a, GeneratorRangePlan::Input &v) { a(v.parameter, v.literal); }
inline void record(Archive &a, GeneratorRangePlan &v) { a(v.start, v.bound, v.direction, v.inclusive); }
inline void record(Archive &a, Code::FieldPath::Step &v) { a(v.op, v.key, v.argument); }
inline void record(Archive &a, Code::FieldPath &v) { a(v.base, v.first, v.steps); }
inline void record(Archive &a, Code::FieldWriter::Input &v) { a(v.value, v.ifFalsy); }
inline void record(Archive &a, Code::FieldWriter &v) { a(v.layout, v.consecutiveInputs, v.inputs); }
inline void record(Archive &a, BindingPattern::Entry &v) { a(v.target, v.key); }
inline void record(Archive &a, BindingPattern &v) { a(v.array, v.init, v.entries); }
inline void record(Archive &a, FieldInitialization::Input &v) { a(v.operand, v.operation, v.adjustment); }
inline void record(Archive &a, FieldInitialization::Factory &v) { a(v.provider, v.method); }
inline void record(Archive &a, FieldInitialization &v) { a(v.receiver, v.layout, v.values, v.shared, v.factory); }

inline void record(Archive &a, RangeReduction &v) {
    a(v.index, v.total, v.limit, v.fixedLimit, v.inclusive, v.piece, v.prepend, v.previous);
}
inline void record(Archive &a, CountLoop &v) {
    a(v.index, v.limit, v.fixedLimit, v.direction, v.inclusive, v.stepInTest, v.postfix, v.truncateArray,
      v.callReceiver, v.discardedMethod);
}
inline void record(Archive &a, RecordSum::Field &v) {
    a(v.binding, v.name, v.index);
}
inline void record(Archive &a, EnumerableSum &v) {
    // Keep the original boolean wire values for value/key iteration.
    // Earlier decoders reject a third value before reading a record plan.
    uint8_t kind = v.record ? 2 : uint8_t(v.keys);
    a(v.source, v.item, v.total, kind, v.lexical);
    if (kind > 2)
        throw std::runtime_error("invalid enumeration kind");
    v.keys = kind == 1;
    if (kind == 2) {
        if (a.reading())
            v.record = std::make_unique<RecordSum>();
        auto &r = *v.record;
        a(r.op, r.left, r.right, r.store);
        if (r.op > RecordSum::Op::Divide || !v.lexical)
            throw std::runtime_error("invalid record reduction");
    }
}
inline void record(Archive &a, CollectionLoop &v) {
    a(v.action, v.key, v.insert, v.index, v.receiver, v.bound, v.source, v.total, v.resetConstructor, v.callback,
      v.valueOffset, v.indexMask, v.literalBound, v.insertValue, v.literalValueOffset, v.inclusive, v.arrayLengthBound);
}
inline void record(Archive &a, IndexedPresence::OwnQueries &v) { a(v.factory, v.staticMethod, v.prototypeMethod); }
inline void record(Archive &a, IndexedPresence &v) {
    a(v.index, v.receiver, v.total, v.limit, v.keys, v.ownQuery, v.fixedLimit, v.period, v.queries, v.inheritedQueries,
      v.inclusive);
}
inline void record(Archive &a, OrderedScan &v) {
    a(v.index, v.limit, v.array, v.current, v.previous, v.fixedLimit, v.stop, v.inclusive, v.stopAtUndefined);
}

inline void record(Archive &a, OverwritePlan::Expr &v) { a(v.op, v.local, v.number, v.receiver, v.left, v.right); }
inline void record(Archive &a, OverwritePlan::Pattern &v) { a(v.source, v.keys, v.entries, v.array, v.rest); }
inline void record(Archive &a, OverwritePlan &v) { a(v.expressions, v.targets, v.patterns); }
inline void record(Archive &a, NumericLoop::Operand &v) {
    a(v.source, v.local, v.key, v.index, v.number, v.read, v.written);
}
inline void record(Archive &a, NumericLoop::Step &v) { a(v.op, v.out, v.left, v.right); }
inline void record(Archive &a, NumericLoop::Call &v) { a(v.callee, v.arguments, v.result, v.math); }
inline void record(Archive &a, NumericLoop::IndexExpression &v) { a(v.argument, v.period, v.operation); }
inline void record(Archive &a, NumericLoop::NullRecord::Field &v) { a(v.operation, v.number); }
inline void record(Archive &a, NumericLoop::NullRecord &v) { a(v.factory, v.createKey, v.fields); }
inline void record(Archive &a, NumericLoop::WidthConversion &v) { a(v.number, v.receiver, v.input, v.signedResult); }
inline void record(Archive &a, NumericLoop &v) {
    a(v.overwrite, v.fill, v.indexFill, v.boolean, v.objectLayout, v.fieldNames, v.fieldOperands, v.nullRecord,
      v.callsPerIteration, v.stride, v.stream, v.base, v.value, v.sequenceConverter, v.polynomialDegree,
      v.conversions, v.calls, v.operands, v.steps, v.index, v.limit, v.inclusive, v.lastOnly, v.repeatedAddition,
      v.arithmeticRecurrence, v.squareAccumulation, v.integerAccumulation);
}

inline void record(Archive &a, IndexedLoop::Register &v) {
    a(v.role, v.location, v.literal, v.stride, v.written, v.needsInput, v.storesElements);
}
inline void record(Archive &a, IndexedLoop::Address &v) { a(v.array, v.cursor, v.offset); }
inline void record(Archive &a, IndexedLoop::Step &v) { a(v.op, v.out, v.a, v.b, v.c); }
inline void record(Archive &a, IndexedLoop::BitPiece &v) { a(v.mask, v.shift); }
inline void record(Archive &a, IndexedLoop::BitMix &v) { a(v.left, v.right); }
inline void record(Archive &a, IndexedLoop::BitSplit &v) { a(v.mask, v.shift, v.reloaded, v.arithmetic); }
inline void record(Archive &a, IndexedLoop::ElementMap &v) {
    a(v.combine, v.transform, v.left, v.right, v.destination, v.immediate, v.scale);
}
inline void record(Archive &a, IndexedLoop::ConditionalScan &v) {
    a(v.predicate, v.source, v.threshold, v.accumulator, v.increment, v.reset, v.extreme, v.maximum);
}
inline void record(Archive &a, IndexedLoop::NumericScan &v) {
    a(v.accumulator, v.firstAddress, v.secondAddress, v.destination, v.first, v.second, v.scale, v.finish, v.immediate);
}
inline void record(Archive &a, IndexedLoop::IndirectUpdate &v) { a(v.keys, v.destination, v.operand, v.operation); }
inline void record(Archive &a, IndexedLoop::WordMap::Result &v) { a(v.reg, v.rawLoad, v.unsignedWord); }
inline void record(Archive &a, IndexedLoop::WordMap &v) { a(v.bindings, v.unsignedStore); }
inline void record(Archive &a, IndexedLoop::Batch &v) { a(v.kind, v.first, v.end, v.condition); }
inline void record(Archive &a, IndexedLoop &v) {
    a(v.indirectUpdate, v.wordMap, v.scan, v.conditionalScan, v.batch, v.elementMap, v.bitMixes, v.bitSplits,
      v.regs, v.addresses, v.steps, v.index, v.bound, v.inclusive, v.descending, v.conditional, v.indirect,
      v.wordReduction);
}
} // namespace rockjs::bundle
