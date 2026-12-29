#include "rockjs/engine.hpp"
#include "frontend/lexer.hpp"
#include "runtime/calendar.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include "runtime/basic_math.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <ostream>
namespace rockjs {
using N = Native;
Value Machine::primitiveConstructor(Native n, std::span<const Value> args, bool construct, Object *target) {
    const auto input = args.empty() ? Value{} : args.front();
    Value value;
    if (n == N::String) {
        if (!construct && input.is(Tag::Symbol))
            return string(static_cast<Symbol *>(input.cell())->descriptiveString());
        value = args.empty() ? text("") : stringValue(input);
    } else if (n == N::Number) {
        value = args.empty() ? Value::number(0) : numeric(input);
        if (value.is(Tag::BigInt))
            value = Value::constant(value.big().toDouble());
    } else {
        value = Value::boolean(truth(input));
    }
    if (!construct)
        return value;
    if (!target)
        return obj(toObject(value));

    struct RestoreRoots {
        std::vector<Value> &values;
        size_t length;
        ~RestoreRoots() { values.resize(length); }
    } roots{pins, pins.size()};
    pins.push_back(value);
    auto *prototype = prototypeFromConstructor(target, n);
    return obj(heap.make<BoxedPrimitive>(prototype, value));
}

Value Machine::weakRefConstructor(Value value, bool construct, Object *target) {
    if (!construct || !Collection::weakKey(value))
        error("TypeError", "WeakRef requires new and a weakly holdable target");
    auto *prototype = target ? prototypeFromConstructor(target, N::WeakRefCtor) : weakRefProto;
    auto *reference = heap.make<WeakRefObject>(prototype, WeakTarget{value});
    if (!agent.eagerWeakRefs)
        keptObjects.insert(value.cell());
    return obj(reference);
}

void Machine::installErrorCause(Object *error, Value options) {
    if (options.is(Tag::Object) && has(options.object(), "cause"))
        error->define("cause", get(options, "cause"), false);
}
Value Machine::invokeNative(Native n, Value self, std::span<const Value> args, bool construct,
                            std::optional<Signal> *escape) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto mathNumber = [&](Value value) -> std::optional<double> {
        if (value.is(Tag::Object))
            value = primitive(value, "number");
        if (value.is(Tag::BigInt) || value.is(Tag::Symbol)) {
            typeError(numberFailure(value), escape);
            return {};
        }
        return number(value);
    };
    auto require = [&](Value v) {
        if (!v.is(Tag::Object))
            error("TypeError", "expected object");
        return v.object();
    };
    auto integer = [&](Value v) {
        double d = number(v);
        return std::isnan(d) ? 0. : std::trunc(d);
    };
    if (n >= N::MathClz32 && n <= N::MathSumPrecise) {
        if (construct)
            error("TypeError", "method is not a constructor");
        return extraMath(n, args);
    }
    if (n >= N::StdEvalScript && n <= N::OsKill) {
        if (construct)
            error("TypeError", "host function is not a constructor");
        return hostModuleBuiltin(n, args);
    }
    if (n >= N::FileTmp && n <= N::FilePrintf) {
        if (construct)
            error("TypeError", "host function is not a constructor");
        return hostBuiltin(n, self, args);
    }
    if (n >= N::AtomicAdd && n <= N::SetIsDisjoint) {
        if (construct)
            error("TypeError", "method is not a constructor");
        if (n >= N::SetUnion)
            return setOperation(n, self, arg(0));
        return atomicsBuiltin(n, args);
    }
    if (n >= N::StrAnchor && n <= N::StrSup)
        return htmlString(n, self, args);
    if (n >= N::DataViewCtor && n <= N::DataSetLast)
        return dataViewBuiltin(n, self, args, construct);
    if (n == N::BufferCtor || n == N::BufferSize || n == N::BufferSlice ||
        (n >= N::BufferResize && n <= N::BufferTransferImmutable) ||
        (n >= N::SharedBufferCtor && n <= N::SharedBufferSlice))
        return bufferBuiltin(n, self, args, construct);
    if (n >= N::TypedFrom && n <= N::TypedMethodLast) {
        if (construct)
            error("TypeError", "typed array method is not a constructor");
        if (n == N::TypedFrom || n == N::TypedOf)
            return typedStatic(n, self, args);
        return typedMethod(TypedMethod(int(n) - int(N::TypedMethodFirst)), self, args);
    }
    if (n >= N::I8Ctor && n <= N::ViewSlice) {
        if (construct && n > N::BigU64Ctor)
            error("TypeError", "function is not a constructor");
        return typedBuiltin(n, self, args, construct);
    }
    if (n >= N::Uint8FromBase64 && n <= N::Uint8ToHex) {
        if (construct)
            error("TypeError", "method is not a constructor");
        return uint8TextBuiltin(n, self, args);
    }
    if (n >= N::MapCtor && n <= N::CollectionSize) {
        if (construct && n > N::WeakSetCtor)
            error("TypeError", "function is not a constructor");
        return collectionBuiltin(n, self, args, construct);
    }
    if (construct && !(n >= N::Object && n <= N::ReferenceError) && n != N::SyntaxError && n != N::InternalError &&
        n != N::Date && n != N::RegExp && n != N::FunctionCtor &&
        !(n >= N::GeneratorFunctionCtor && n <= N::AsyncGeneratorFunctionCtor) && n != N::WeakRefCtor &&
        n != N::AggregateError)
        error("TypeError", "function is not a constructor");
    switch (n) {
    case N::HostHTMLDDA:
        return args.empty() || (args.front().is(Tag::String) && args.front().stringCell()->length == 0)
                   ? Value::null()
                   : Value{};
    case N::HostCreateRealm:
        return createRealm();
    case N::HostCollectGarbage:
        heap.requestCollection();
        return {};
    case N::AbstractModuleSourceCtor:
        error("TypeError", "AbstractModuleSource is abstract");
    case N::AbstractModuleSourceTag:
        return {};
    case N::HostAgentStart:
    case N::HostAgentBroadcast:
    case N::HostAgentGetReport:
    case N::HostAgentReceive:
    case N::HostAgentReport:
    case N::HostAgentLeaving:
    case N::HostAgentSleep:
        return testAgentBuiltin(n, args);
    case N::MapGetOrInsert:
    case N::MapGetOrInsertComputed:
    case N::WeakMapGetOrInsert:
    case N::WeakMapGetOrInsertComputed:
        return collectionUpsert(n, self, arg(0), arg(1));
    case N::HostDetachBuffer: {
        auto *buffer = require(arg(0));
        auto *storage = payloadIf<BufferObject>(buffer);
        if (!storage || storage->shared() || storage->isImmutable())
            error("TypeError", "expected a detachable ArrayBuffer");
        detachBuffer(*storage);
        buffer->length = 0;
        return Value::null();
    }
    case N::WeakRefCtor:
        return weakRefConstructor(arg(0), construct, nullptr);
    case N::WeakDeref: {
        auto *ref = self.is(Tag::Object) ? payloadIf<WeakRefObject>(self.object()) : nullptr;
        if (!ref)
            error("TypeError", "invalid WeakRef receiver");
        if (ref->value.is(Tag::Undefined))
            return {};
        if (agent.eagerWeakRefs) {
            // Nested native calls may hold values only in C++ locals. A direct
            // observation can trace the JS frames and this invocation's inputs.
            if (protectedDepth == 1 && !frames.empty()) {
                struct Restore {
                    std::vector<Value> &roots;
                    size_t length;
                    ~Restore() { roots.resize(length); }
                } restore{pins, pins.size()};
                pins.push_back(self);
                pins.insert(pins.end(), args.begin(), args.end());
                collect();
            } else
                heap.requestCollection();
        } else
            keptObjects.insert(ref->value.cell());
        return ref->value;
    }
    case N::FinalizationCtor:
    case N::FinalizationRegister:
    case N::FinalizationUnregister:
        return finalizationBuiltin(n, self, args);
    case N::ThrowRestricted:
        if (args.empty() && self.is(Tag::Object) && self.object()->flavor == Flavor::Function) {
            const auto &c = program.functions[self.object()->functionIndex()];
            if (!c.strict && !c.generator && !c.async && !c.arrow &&
                c.functionKind == FunctionKind::Ordinary)
                return {};
        }
        error("TypeError", "restricted function property");
    case N::Noop:
        return {};
    case N::GeneratorFunctionCtor:
    case N::AsyncFunctionCtor:
    case N::AsyncGeneratorFunctionCtor:
    case N::FunctionCtor:
        return createDynamicFunction(n, args);
    case N::ArrayValues:
    case N::ArrayKeys:
    case N::ArrayEntries: {
        auto target = self.is(Tag::Object) ? self : obj(toObject(self));
        auto kind = n == N::ArrayKeys      ? IteratorState::IndexedKeys
                    : n == N::ArrayEntries ? IteratorState::IndexedEntries
                                           : 0;
        return obj(builtinIterator(target, kind));
    }
    case N::StringValues:
        if (self.nullish())
            error("TypeError", "invalid string receiver");
        return obj(builtinIterator(string(toString(self))));
    case N::IteratorSelf:
        return self;
    case N::Escape:
    case N::Unescape:
        return legacyEscape(n, arg(0));
    case N::EncodeURI:
    case N::EncodeURIComponent:
    case N::DecodeURI:
    case N::DecodeURIComponent:
        if (construct)
            error("TypeError", "method is not a constructor");
        return uriBuiltin(n, arg(0));
    case N::ArrayOf:
    case N::ArrayFlat:
    case N::ArrayFlatMap:
        if (construct)
            error("TypeError", "method is not a constructor");
        return n == N::ArrayOf ? arrayOf(self, args) : flattenArray(n, self, args);
    case N::ArrayFrom:
        return arrayFrom(self, args);
    case N::ArrayFromAsync:
        if (construct)
            error("TypeError", "method is not a constructor");
        return arrayFromAsync(self, args);
    case N::Sort:
    case N::ToSorted:
        return sortArray(self, arg(0), n == N::ToSorted);
    case N::RegMatchAll:
    case N::StrMatchAll:
    case N::RegIteratorNext:
        if (construct)
            error("TypeError", "method is not a constructor");
        if (n == N::RegMatchAll)
            return matchAllRegExp(self, arg(0));
        if (n == N::StrMatchAll)
            return matchAllString(self, arg(0));
        return nextRegExpMatch(self);
    case N::RegSplit:
        return splitRegExp(self, args);
    case N::StrRaw:
        return rawString(args);
    case N::StrSplit:
        return splitString(self, args);
    case N::Random:
        if (!randomEngine)
            randomEngine = std::make_unique<std::mt19937_64>(std::random_device{}());
        return Value::constant(std::ldexp(double((*randomEngine)() >> 11), -53));
    case N::ParseInt:
    case N::ParseFloat:
        return parseNumeric(n, args);
    case N::FromCodePoint: {
        std::u16string result;
        for (auto v : args) {
            double x = number(v);
            if (!(x >= 0 && x <= 0x10ffff && std::trunc(x) == x))
                error("RangeError", "invalid code point");
            uint32_t c = uint32_t(x);
            if (c >= 65536) {
                c -= 65536;
                result += char16_t(0xd800 + (c >> 10));
                c = 0xdc00 + (c & 1023);
            }
            result += char16_t(c);
        }
        return string(std::move(result));
    }
    case N::FromCharCode: {
        std::u16string out;
        for (auto v : args)
            out.push_back(char16_t(uint32(number(v))));
        return string(std::move(out));
    }
    case N::DateParse:
        return Value::number(parseDateValue(arg(0)), heap);
    case N::JsonParse:
    case N::JsonStringify:
    case N::JsonRaw:
    case N::JsonIsRaw:
        return jsonBuiltin(n, args);
    case N::Clock:
    case N::HostCodePointRange:
        return hostBuiltin(n, self, args);
    case N::FileOpen:
    case N::FileRead:
    case N::FilePuts:
    case N::FileClose:
        if (construct)
            error("TypeError", "host function is not a constructor");
        return hostBuiltin(n, self, args);
    case N::ToPrecision:
    case N::ToExponential:
        return formatNumber(n, self, args);
    case N::ToFixed:
        return formatFixed(self, args);
    case N::Eval:
        return evaluate(arg(0), globalEnv, false, indirectEvalOrigin);
    case N::HostEvalScript:
        if (construct)
            error("TypeError", "function is not a constructor");
        return evaluateScript(arg(0));
    case N::StrReplace:
    case N::StrReplaceAll:
    case N::RegReplace:
        return replaceProtocol(n, self, args);
    case N::RegMatch:
    case N::RegSearch:
    case N::StrMatch:
    case N::StrSearch:
        return regexProtocol(n, self, args);
    case N::RegLegacyInput:
    case N::RegLegacySetInput:
    case N::RegLegacyMatch:
    case N::RegLegacyParen:
    case N::RegLegacyLeft:
    case N::RegLegacyRight:
    case N::RegLegacyCapture1:
    case N::RegLegacyCapture2:
    case N::RegLegacyCapture3:
    case N::RegLegacyCapture4:
    case N::RegLegacyCapture5:
    case N::RegLegacyCapture6:
    case N::RegLegacyCapture7:
    case N::RegLegacyCapture8:
    case N::RegLegacyCapture9:
        return legacyRegExpProperty(n, self, arg(0));
    case N::RegExp:
    case N::RegCompile:
    case N::RegEscape:
    case N::RegExec:
    case N::RegTest:
    case N::RegSource:
    case N::RegFlags:
    case N::RegIndices:
    case N::RegGlobal:
    case N::RegIgnoreCase:
    case N::RegMultiline:
    case N::RegDotAll:
    case N::RegUnicode:
    case N::RegUnicodeSets:
    case N::RegSticky:
    case N::RegText:
        return regexBuiltin(n, self, args, construct);
    case N::BigLocale:
    case N::NumberLocale: {
        Value v = self.is(Tag::Object) ? self.object()->primitiveValue() : self;
        if (v.tag() != (n == N::BigLocale ? Tag::BigInt : Tag::Number))
            error("TypeError", "incompatible receiver");
        return stringValue(v);
    }
    case N::DateNow:
    case N::Date:
    case N::SetFullYear:
    case N::SetMonth:
    case N::SetDate:
    case N::SetHours:
    case N::SetMinutes:
    case N::SetSeconds:
    case N::SetMilliseconds:
    case N::SetUTCFullYear:
    case N::SetUTCMonth:
    case N::SetUTCDate:
    case N::SetUTCHours:
    case N::SetUTCMinutes:
    case N::SetUTCSeconds:
    case N::SetUTCMilliseconds:
    case N::SetYear:
    case N::GetYear:
    case N::SetTime:
    case N::DateUTC:
    case N::GetTimezoneOffset:
    case N::DateJSON:
    case N::DateDayText:
    case N::DateTimeText:
    case N::DatePrimitive:
    case N::DateLocale:
    case N::DateLocaleDay:
    case N::DateLocaleTime:
    case N::UTCText:
    case N::DateText:
    case N::ISOText:
    case N::GetFullYear:
    case N::GetMonth:
    case N::GetDate:
    case N::GetDay:
    case N::GetHours:
    case N::GetMinutes:
    case N::GetSeconds:
    case N::GetMilliseconds:
    case N::GetUTCFullYear:
    case N::GetUTCMonth:
    case N::GetUTCDate:
    case N::GetUTCDay:
    case N::GetUTCHours:
    case N::GetUTCMinutes:
    case N::GetUTCSeconds:
    case N::GetUTCMilliseconds:
    case N::DateTime:
        return dateBuiltin(n, self, args, construct);
    case N::CoerciveNaN:
        return Value::boolean(std::isnan(number(arg(0))));
    case N::CoerciveFinite:
        return Value::boolean(std::isfinite(number(arg(0))));
    case N::Bind:
        return bindFunction(self, args);
    case N::FunctionText:
        return functionText(self);
    case N::FunctionFileName:
    case N::FunctionLineNumber:
    case N::FunctionColumnNumber:
        return functionLocation(n, self);
    case N::OrdinaryInstance:
        return Value::boolean(ordinaryInstance(arg(0), self));
    case N::SymbolFn: {
        auto v = symbol(arg(0).is(Tag::Undefined) ? u"" : toString(arg(0)));
        static_cast<Symbol *>(v.cell())->defined = arg(0).tag() != Tag::Undefined;
        return v;
    }
    case N::SymbolFor: {
        auto key = toString(arg(0));
        auto [i, fresh] = registeredSymbols.try_emplace(key);
        if (fresh) {
            i->second = symbol(key);
            static_cast<Symbol *>(i->second.cell())->registered = true;
        }
        return i->second;
    }
    case N::SymbolKeyFor: {
        if (arg(0).tag() != Tag::Symbol)
            error("TypeError", "expected symbol");
        auto *s = static_cast<Symbol *>(arg(0).cell());
        return s->registered ? string(std::u16string(s->description())) : Value{};
    }
    case N::SymbolDescription: {
        auto v = self.is(Tag::Object) ? self.object()->primitiveValue() : self;
        if (!v.is(Tag::Symbol))
            error("TypeError", "expected symbol");
        auto *s = static_cast<Symbol *>(v.cell());
        return s->defined ? string(std::u16string(s->description())) : Value{};
    }
    case N::BigIntAsIntN:
    case N::BigIntAsUintN:
        return bigIntAsN(n, arg(0), arg(1));
    case N::BigIntFn: {
        auto v = primitive(arg(0), "number");
        if (v.is(Tag::Number)) {
            if (!std::isfinite(v.asNumber()) || std::trunc(v.asNumber()) != v.asNumber())
                error("RangeError", "expected integer");
            return integralBigInt(v.asNumber());
        }
        return toBigInt(v);
    }
    case N::StdInspect:
        if (construct)
            error("TypeError", "function is not a constructor");
        return hostInspect(arg(0));
    case N::Print:
        printValues(args);
        return {};
    case N::Object:
        if (arg(0).nullish())
            return obj(plain(objectProto));
        return obj(toObject(arg(0)));
    case N::Array: {
        if (args.size() == 1 && args[0].is(Tag::Number)) {
            auto v = array();
            set(v, "length", args[0]);
            return v;
        }
        return array(args);
    }
    case N::String:
    case N::Number:
    case N::Boolean:
        return primitiveConstructor(n, args, construct, nullptr);
    case N::Error:
    case N::TypeError:
    case N::EvalError:
    case N::URIError:
    case N::RangeError:
    case N::ReferenceError:
    case N::InternalError:
    case N::SyntaxError: {
        auto *e = makeErrorObject(intrinsicPrototype(n));
        if (arg(0).tag() != Tag::Undefined)
            e->define("message", stringValue(arg(0)), false);
        installErrorCause(e, arg(1));
        captureErrorStack(e, true);
        return obj(e);
    }
    case N::AggregateError: {
        auto *e = makeErrorObject(errorPrototype(n));
        if (arg(1).tag() != Tag::Undefined)
            e->define("message", stringValue(arg(1)), false);
        installErrorCause(e, arg(2));
        auto errors = array();
        auto *it = iterator(arg(0));
        Value value;
        while (advance(it, value))
            element(errors.object(), errors.object()->length, value);
        e->define("errors", errors, false);
        captureErrorStack(e, true);
        return obj(e);
    }
    case N::ErrorIsError:
        return Value::boolean(arg(0).is(Tag::Object) && arg(0).object()->flavor == Flavor::Error);
    case N::ErrorText: {
        if (!self.is(Tag::Object))
            error("TypeError", "invalid Error receiver");
        auto a = get(self, "name");
        auto name = a.is(Tag::Undefined) ? u"Error" : toString(a);
        auto b = get(self, "message");
        auto message = b.is(Tag::Undefined) ? u"" : toString(b);
        return string(name.empty() ? message : message.empty() ? name : name + u": " + message);
    }
    case N::ViewTag: {
        if (!self.is(Tag::Object) || !payloadIf<ViewObject>(self.object()))
            return {};
        return text(typedArrayNames[size_t(payload<ViewObject>(self.object()).type)]);
    }
    case N::ObjectText: {
        if (self.nullish())
            return text(self.is(Tag::Null) ? "[object Null]" : "[object Undefined]");
        auto *object = toObject(self);
        bool array = isArray(obj(object));
        auto custom = get(obj(object), propertyKey(tagSymbol));
        if (custom.is(Tag::String)) {
            std::u16string description = u"[object ";
            description.append(custom.string());
            description.push_back(u']');
            return string(std::move(description));
        }
        const char *tag = array ? "Array" : "Object";
        const auto wrapped = object->primitiveValue().tag();
        if (object->callable())
            tag = "Function";
        else if (wrapped == Tag::Boolean)
            tag = "Boolean";
        else if (wrapped == Tag::Number)
            tag = "Number";
        else if (wrapped == Tag::String)
            tag = "String";
        else
            switch (object->flavor) {
            case Flavor::Array:
                tag = "Array";
                break;
            case Flavor::Arguments:
                tag = "Arguments";
                break;
            case Flavor::Error:
                tag = "Error";
                break;
            case Flavor::Date:
                tag = "Date";
                break;
            case Flavor::Regex:
                tag = "RegExp";
                break;
            default:
                break;
            }
        return text(std::string("[object ") + tag + "]");
    }
    case N::ValueOf:
        return obj(toObject(self));
    case N::StringText:
    case N::NumberText:
    case N::BooleanText:
    case N::BigText:
    case N::SymbolText:
    case N::StringValue:
    case N::NumberValue:
    case N::BooleanValue:
    case N::BigValue:
    case N::SymbolValue: {
        auto v = self;
        if (self.is(Tag::Object))
            v = self.object()->primitiveValue();
        bool unwrap = n >= N::StringValue;
        const Tag tags[] = {Tag::String, Tag::Number, Tag::Boolean, Tag::BigInt, Tag::Symbol};
        if (v.tag() != tags[int(n) - int(unwrap ? N::StringValue : N::StringText)])
            error("TypeError", "incompatible receiver");
        if (unwrap)
            return v;
        if (n == N::NumberText && arg(0).tag() != Tag::Undefined) {
            double radix = integer(arg(0));
            if (!(radix >= 2 && radix <= 36))
                error("RangeError", "invalid radix");
            if (radix != 10)
                return text(numberRadixText(v.asNumber(), unsigned(radix), agent.quickJSCompatibility));
        }
        if (v.is(Tag::Symbol))
            return string(static_cast<Symbol *>(v.cell())->descriptiveString());
        if (v.is(Tag::BigInt)) {
            double radix = arg(0).is(Tag::Undefined) ? 10 : integer(arg(0));
            if (!(radix >= 2 && radix <= 36))
                error("RangeError", "invalid radix");
            return latin1String(v.big().format(int(radix)));
        }
        return stringValue(v);
    }
    case N::FromEntries:
        return fromEntries(arg(0));
    case N::GroupMap:
    case N::GroupObject:
        return groupBy(arg(0), arg(1), n == N::GroupMap);
    case N::Keys:
    case N::OwnNames:
    case N::OwnSymbols:
    case N::ReflectKeys:
    case N::Values:
    case N::Entries:
    case N::Assign:
    case N::Descriptors:
    case N::DefineProperties:
    case N::PropertyEnumerable:
    case N::PreventExtensions:
    case N::IsExtensible:
    case N::Seal:
    case N::Freeze:
    case N::IsSealed:
    case N::IsFrozen:
        return objectBuiltin(n, self, args);
    case N::Descriptor:
        descriptor(require(arg(0)), propertyKey(arg(1)), arg(2));
        return arg(0);
    case N::Describe:
        return describe(toObject(arg(0)), propertyKey(arg(1)));
    case N::HasOwnStatic: {
        auto *object = toObject(arg(0));
        return Value::boolean(hasOwnProperty(object, arg(1)));
    }
    case N::DefineGetter:
    case N::DefineSetter:
        return defineLegacyAccessor(n, self, arg(0), arg(1));
    case N::LookupGetter:
    case N::LookupSetter: {
        auto *o = toObject(self);
        auto key = propertyKey(arg(0));
        for (; o; o = getPrototype(o))
            if (auto desc = ownDescriptor(o, key))
                return desc->isAccessor() ? (n == N::LookupGetter ? desc->getter() : desc->setter()) : Value{};
        return {};
    }
    case N::HasOwn: {
        auto input = arg(0);
        if (self.is(Tag::Object) && input.is(Tag::Number))
            return Value::boolean(hasOwnProperty(self.object(), input));
        auto key = propertyKey(input);
        return Value::boolean(hasOwnProperty(toObject(self), key));
    }
    case N::Create:
        if (!arg(0).nullish() && arg(0).tag() != Tag::Object)
            error("TypeError", "invalid prototype");
        if (arg(0).is(Tag::Undefined))
            error("TypeError", "invalid prototype");
        {
            auto *result = plain(arg(0).is(Tag::Null) ? nullptr : arg(0).object());
            if (arg(1).tag() != Tag::Undefined)
                defineProperties(result, arg(1));
            return obj(result);
        }
    case N::ObjectLocale:
        return call(get(self, "toString"), self, {});
    case N::IsPrototypeOf: {
        if (arg(0).tag() != Tag::Object)
            return Value::boolean(false);
        auto *proto = toObject(self);
        return Value::boolean(inheritsFrom(arg(0).object(), proto));
    }
    case N::ReflectHas:
        return Value::boolean(has(require(arg(0)), arg(1)));
    case N::ReflectSet:
    case N::ReflectDefine:
    case N::ReflectDelete:
    case N::ReflectDescribe:
    case N::ReflectGet: {
        Value target = arg(0);
        auto *object = require(target);
        auto key = propertyKey(arg(1));
        if (n == N::ReflectSet)
            return Value::boolean(setFrom(object, key, arg(2), args.size() > 3 ? args[3] : target));
        if (n == N::ReflectDefine)
            return Value::boolean(applyDescriptor(object, key, readDescriptor(arg(2)), false));
        if (n == N::ReflectGet)
            return getFrom(object, key, args.size() > 2 ? args[2] : target);
        if (n == N::ReflectDescribe)
            return describe(object, key);
        return Value::boolean(erase(target, key, false));
    }
    case N::ReflectPreventExtensions:
        return Value::boolean(preventExtensions(require(arg(0))));
    case N::ReflectIsExtensible:
        return Value::boolean(isExtensible(require(arg(0))));
    case N::ReflectGetPrototype:
    case N::ProtoGet:
    case N::GetPrototype: {
        auto *o =
            n == N::ReflectGetPrototype ? require(arg(0)) : toObject(n == N::ProtoGet ? self : arg(0));
        auto *p = getPrototype(o);
        return p ? obj(p) : Value::null();
    }
    case N::ReflectSetPrototype:
    case N::ProtoSet:
    case N::SetPrototype: {
        Value target = n == N::ProtoSet ? self : arg(0), proto = n == N::ProtoSet ? arg(0) : arg(1);
        if (target.nullish() || (n == N::ReflectSetPrototype && !target.is(Tag::Object)))
            error("TypeError", "expected object");
        if (!proto.is(Tag::Object) && !proto.is(Tag::Null)) {
            if (n == N::ProtoSet)
                return {};
            error("TypeError", "invalid prototype");
        }
        if (!target.is(Tag::Object))
            return n == N::ProtoSet ? Value{} : target;
        auto *o = target.object();
        auto *p = proto.is(Tag::Null) ? nullptr : proto.object();
        bool allowed = setPrototype(o, p);
        if (n == N::ReflectSetPrototype)
            return Value::boolean(allowed);
        if (!allowed)
            error("TypeError", "cannot set prototype");
        return n == N::ProtoSet ? Value{} : target;
    }
    case N::Is:
        return Value::boolean(sameValue(arg(0), arg(1)));
    case N::IsArray:
        return Value::boolean(isArray(arg(0)));
    case N::Call:
        return call(self, arg(0), args.subspan(std::min<size_t>(1, args.size())));
    case N::ReflectApply:
    case N::ReflectConstruct:
    case N::Apply: {
        Value target = n == N::Apply ? self : arg(0);
        Value newTarget = args.size() < 3 ? target : arg(2);
        if (n == N::ReflectConstruct && (!constructible(target) || !constructible(newTarget)))
            error("TypeError", "invalid Reflect.construct constructor");
        size_t first = n == N::ReflectApply ? 1 : 0;
        Value receiver = arg(first), arguments = arg(first + 1);
        if (!target.is(Tag::Object) || !target.object()->callable())
            error("TypeError", "invalid apply target");
        std::vector<Value> values;
        if (n != N::Apply || !arguments.nullish()) {
            auto *list = require(arguments);
            double length = std::trunc(number(get(arguments, "length")));
            if (length > maxApplyArguments)
                error("RangeError", "too many arguments in function call");
            size_t count = length > 0 ? size_t(length) : 0;
            values.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                if (auto *mapped = mappedArgument(list, i))
                    values.push_back(*mapped);
                else if (list->indexed() && i < list->elements.size() &&
                         !list->elements[i].is(Tag::Empty))
                    values.push_back(list->elements[i]);
                else
                    values.push_back(get(arguments, std::to_string(i)));
            }
        }
        if (n == N::ReflectConstruct)
            return constructWithTarget(target, newTarget.object(), values);
        return call(target, receiver, values);
    }
    case N::Shift:
    case N::Unshift:
    case N::Reverse:
    case N::CopyWithin:
    case N::Splice:
    case N::ToSpliced:
    case N::ToReversed:
    case N::ArrayWith:
        return editArray(n, self, args);
    case N::IndexOf:
    case N::LastIndexOf:
    case N::ArrayIncludes:
    case N::ArrayAt:
    case N::Map:
    case N::ForEach:
    case N::Reduce:
    case N::ReduceRight:
    case N::Some:
    case N::Every:
    case N::Find:
    case N::FindIndex:
    case N::FindLast:
    case N::FindLastIndex:
    case N::Filter:
        return iterateArray(n, self, args);
    case N::Push:
    case N::Pop:
    case N::Slice:
    case N::ArrayConcat:
    case N::Fill:
    case N::Join:
    case N::ArrayLocale:
        return arrayBuiltin(n, self, args);
    case N::ArrayText: {
        auto object = obj(toObject(self));
        auto join = get(object, "join");
        if (join.is(Tag::Object) && join.object()->callable())
            return call(join, object, {});
        return invokeNative(N::ObjectText, object, {}, false);
    }
    case N::StrLastIndex:
    case N::StrConcat:
    case N::StrAt:
    case N::CodePoint:
    case N::PadStart:
    case N::PadEnd:
    case N::TrimStart:
    case N::TrimEnd:
    case N::IsWellFormed:
    case N::ToWellFormed:
    case N::Starts:
    case N::Ends:
    case N::Includes:
    case N::Substring:
    case N::Substr:
    case N::StrIndex:
    case N::CharAt:
    case N::CharCode:
    case N::StrSlice:
    case N::Repeat:
    case N::Upper:
    case N::Lower:
    case N::Trim:
    case N::StrLocaleCompare:
    case N::StrNormalize:
        return stringBuiltin(n, self, args);
    case N::IsNaN:
    case N::IsFinite:
    case N::IsInteger:
    case N::IsSafeInteger: {
        Value v = arg(0);
        if (!v.is(Tag::Number))
            return Value::boolean(false);
        double x = v.asNumber();
        if (n == N::IsNaN)
            return Value::boolean(std::isnan(x));
        if (n == N::IsFinite)
            return Value::boolean(std::isfinite(x));
        return Value::boolean(std::isfinite(x) && std::trunc(x) == x &&
                              (n != N::IsSafeInteger || std::abs(x) <= 9007199254740991.));
    }
    case N::Min:
    case N::Max: {
        const bool maximum = n == N::Max;
        double r = maximum ? -INFINITY : INFINITY;
        bool nan = false;
        for (auto v : args) {
            auto argument = mathNumber(v);
            if (!argument)
                return {};
            double x = *argument;
            nan |= std::isnan(x);
            r = selectMathExtremum(maximum, r, x);
        }
        return Value::number(nan ? NAN : r, heap);
    }
    case N::Abs:
    case N::Floor:
    case N::Ceil:
    case N::Trunc:
    case N::Round:
    case N::Sqrt: {
        auto value = mathNumber(arg(0));
        return value ? Value::number(unaryMath(n, *value), heap) : Value{};
    }
    default: {
        auto argument = mathNumber(arg(0));
        if (!argument)
            return {};
        double x = *argument;
        switch (n) {
        case N::Log:
            return Value::number(std::log(x), heap);
        case N::Exp:
            return Value::number(std::exp(x), heap);
        case N::Sin:
            return Value::number(std::sin(x), heap);
        case N::Cos:
            return Value::number(std::cos(x), heap);
        case N::Tan:
            return Value::number(std::tan(x), heap);
        case N::Asin:
            return Value::number(std::asin(x), heap);
        case N::Acos:
            return Value::number(std::acos(x), heap);
        case N::Atan:
            return Value::number(std::atan(x), heap);
        case N::Sinh:
            return Value::number(std::sinh(x), heap);
        case N::Cosh:
            return Value::number(std::cosh(x), heap);
        case N::Tanh:
            return Value::number(std::tanh(x), heap);
        case N::Asinh:
            return Value::number(std::asinh(x), heap);
        case N::Acosh:
            return Value::number(std::acosh(x), heap);
        case N::Atanh:
            return Value::number(std::atanh(x), heap);
        case N::Log10:
            return Value::number(std::log10(x), heap);
        case N::Log1p:
            return Value::number(std::log1p(x), heap);
        case N::Expm1:
            return Value::number(std::expm1(x), heap);
        case N::Cbrt:
            return Value::number(std::cbrt(x), heap);
        case N::Atan2: {
            auto second = mathNumber(arg(1));
            return second ? Value::number(std::atan2(x, *second), heap) : Value{};
        }
        case N::Log2:
            return Value::number(std::log2(x), heap);
        case N::Pow:
            return binary(Operator::Power, Value::number(x, heap), arg(1));
        default:
            error("TypeError", "unknown native function");
        }
    }
    }
}
} // namespace rockjs
