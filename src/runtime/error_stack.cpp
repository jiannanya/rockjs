#include "frontend/diagnostics.hpp"
#include "frontend/lexer.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>

namespace rockjs {
void Machine::syntaxError(const SyntaxError &failure, std::string_view filename) {
    const auto [line, column, regexp] = failure.location;
    // A regular expression validated by a native compiler entry has
    // already acquired a stack by the time the parser supplies its position.
    const bool stackFirst = regexp && nativeFrame && nativeFrame->scriptDepth == frames.size();
    const ErrorLocation location{filename, size_t(line), column, stackFirst};
    const std::string_view message = program.quickJSCompatibility ? std::string_view(failure.detail) : failure.what();
    error("SyntaxError", message, column ? &location : nullptr);
}

Object *Machine::makeErrorObject(Object *prototype) {
    auto *error = make(Flavor::Error, prototype);
    error->setShape(&emptyShape);
    return error;
}

namespace {
bool errorConstructor(Native native) {
    return (native >= Native::Error && native <= Native::ReferenceError) || native == Native::SyntaxError ||
           native == Native::InternalError ||
           native == Native::AggregateError || native == Native::SuppressedError;
}

void appendDisplayName(std::string &stack, Object *function) {
    if (!function) {
        stack += "<eval>";
        return;
    }
    if (function->dictionary()) {
        const auto &properties = function->dictionary()->fields;
        auto name = properties.find("name");
        if (name != properties.end() && !name->second.isAccessor() && name->second.data().is(Tag::String)) {
            const auto value = name->second.data().string();
            if (!value.empty()) {
                stack += utf8(value);
                return;
            }
        }
    } else {
        std::string_view name;
        if (const auto *native = payloadIf<NativeObject>(function))
            name = native->initialName;
        else if (const auto *script = payloadIf<FunctionObject>(function); script && script->propertiesPending)
            name = script->realm->functionMetadata(function->functionIndex()).name;
        if (!name.empty()) {
            stack += name;
            return;
        }
    }
    stack += "<anonymous>";
}
} // namespace

void Machine::captureErrorStack(Object *error, bool constructed, const ErrorLocation *location) {
    auto scriptDepth = frames.size();
    const auto *native = nativeFrame;
    if (constructed && native && native->scriptDepth == scriptDepth &&
        errorConstructor(Native(native->function->functionIndex())))
        native = native->caller;

    // The compiled name and instruction position determine a short script-only
    // trace. Reflected function names and native frames use the full formatter.
    decltype(lastErrorStack.positions) positions;
    size_t depth = 0;
    if (!location && !native && scriptDepth <= positions.size()) {
        for (size_t i = scriptDepth; i; --i) {
            const auto &frame = *frames[i - 1];
            const auto &code = program.functions[frame.code];
            if (!code.script) {
                auto *function = frame.function.is(Tag::Object) ? frame.function.object() : nullptr;
                const auto *script = function ? payloadIf<FunctionObject>(function) : nullptr;
                if (!script || function->dictionary() || !script->propertiesPending || function->functionIndex() != frame.code) {
                    depth = 0;
                    break;
                }
            }
            positions[depth++] = {frame.code, frame.line};
            if (code.backtraceBarrier)
                break;
        }
    }
    auto &cached = lastErrorStack;
    if (depth && cached.depth == depth && std::equal(positions.begin(), positions.begin() + depth,
                                                     cached.positions.begin())) {
        error->define("stack", cached.text, false);
        return;
    }

    std::string stack;
    if (location) {
        stack += "    at ";
        stack += location->source;
        stack += ':';
        stack += std::to_string(location->line);
        stack += ':';
        stack += std::to_string(location->column);
        stack += '\n';
    }
    while (scriptDepth || native) {
        stack += "    at ";
        if (native && native->scriptDepth == scriptDepth) {
            appendDisplayName(stack, native->function);
            stack += " (native)\n";
            native = native->caller;
            continue;
        }
        const auto &frame = *frames[--scriptDepth];
        const auto &code = program.functions[frame.code];
        appendDisplayName(stack, !code.script && frame.function.is(Tag::Object) ? frame.function.object() : nullptr);
        if (program.keepSourceLocations) {
            stack += " (";
            if (code.evalCode || (code.source.line & FunctionSource::generatedName))
                stack += "<input>";
            else
                stack += program.sourceFile(code.origin);
            const auto location = program.locationAt(frame.line);
            stack += ':';
            stack += std::to_string(location.line);
            if (location.column) {
                stack += ':';
                stack += std::to_string(location.column);
            }
            stack += ')';
        }
        stack += '\n';
        if (code.backtraceBarrier)
            break;
    }
    if (cached.text.is(Tag::String))
        if (const auto previous = cached.text.stringCell()->flatLatin(); previous && *previous == stack) {
            std::copy_n(positions.begin(), depth, cached.positions.begin());
            cached.depth = depth;
            error->define("stack", cached.text, false);
            return;
        }
    const bool ascii = std::all_of(stack.begin(), stack.end(), [](unsigned char byte) { return byte < 128; });
    const bool cacheable = ascii && stack.size() >= 2 && stack.size() <= 8192;
    const auto formatted = ascii ? latin1String(std::move(stack)) : text(stack);
    if (cacheable) {
        std::copy_n(positions.begin(), depth, cached.positions.begin());
        cached.depth = depth;
        cached.text = formatted;
    }
    error->define("stack", formatted, false);
}
} // namespace rockjs
