#include "frontend/lexer.hpp"
#include "runtime/calendar.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>

namespace rockjs {
namespace {
std::string_view inspectionClass(Object *object) {
    switch (object->flavor) {
    case Flavor::Array: return "Array";
    case Flavor::Function:
    case Flavor::Native:
    case Flavor::Bound: return "Function";
    case Flavor::Buffer: return payload<BufferObject>(object).shared() ? "SharedArrayBuffer" : "ArrayBuffer";
    case Flavor::Typed: return typedArrayNames[unsigned(payload<ViewObject>(object).type)];
    case Flavor::DataView: return "DataView";
    case Flavor::Date: return "Date";
    case Flavor::Regex: return "RegExp";
    case Flavor::Error: return "Error";
    case Flavor::Promise: return "Promise";
    case Flavor::File: return "FILE";
    case Flavor::WeakRef: return "WeakRef";
    case Flavor::FinalizationRegistry: return "FinalizationRegistry";
    case Flavor::HostWorker: return "Worker";
    case Flavor::Collection: {
        auto &collection = payload<CollectionObject>(object);
        return collection.set ? (collection.weak ? "WeakSet" : "Set") : (collection.weak ? "WeakMap" : "Map");
    }
    case Flavor::Plain:
        switch (object->primitiveValue().tag()) {
        case Tag::Number: return "Number";
        case Tag::String: return "String";
        case Tag::Boolean: return "Boolean";
        case Tag::BigInt: return "BigInt";
        case Tag::Symbol: return "Symbol";
        default: break;
        }
        break;
    default:
        break;
    }
    return "Object";
}

bool identifier(std::string_view text) {
    auto initial = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
    };
    return !text.empty() && initial(text.front()) && std::all_of(text.begin() + 1, text.end(), [&](char c) {
        return initial(c) || (c >= '0' && c <= '9');
    });
}
} // namespace

std::string Machine::inspect(Value input, bool hexadecimal) {
    using N = Native;
    std::string result;
    std::vector<Object *> ancestors;
    auto printName = [&](std::string_view name, bool allowIndex = true) {
        uint32_t index;
        if (identifier(name) || (allowIndex && indexOf(name, index))) {
            result += name;
            return;
        }
        auto text = string(utf16(name));
        result += key(jsonBuiltin(N::JsonStringify, {&text, 1}));
    };
    auto walk = [&](auto &walk, Value value) -> void {
        if (value.is(Tag::String)) {
            result += key(jsonBuiltin(N::JsonStringify, {&value, 1}));
            return;
        }
        if (value.is(Tag::Symbol)) {
            result += "Symbol(";
            printName(utf8(static_cast<Symbol *>(value.cell())->description()), false);
            result += ')';
            return;
        }
        if (!value.is(Tag::Object)) {
            if (hexadecimal && value.is(Tag::Number)) {
                double number = value.asNumber(), magnitude = std::abs(number);
                if (magnitude < 0x1p64 && magnitude == std::trunc(magnitude)) {
                    if (std::signbit(number))
                        result += '-';
                    result += "0x";
                    char buffer[16];
                    auto converted = std::to_chars(buffer, buffer + sizeof buffer, uint64_t(magnitude), 16);
                    result.append(buffer, converted.ptr);
                    return;
                }
            }
            if (hexadecimal && value.is(Tag::BigInt)) {
                auto digits = value.big().format(16);
                if (digits.starts_with('-')) {
                    result += '-';
                    digits.erase(0, 1);
                }
                result += "0x" + digits + 'n';
                return;
            }
            result += value.is(Tag::Number) && value.asNumber() == 0 && std::signbit(value.asNumber()) ? "-0"
                                                                                                     : key(value);
            if (value.is(Tag::BigInt))
                result += 'n';
            return;
        }

        auto *object = value.object();
        if (auto match = std::find(ancestors.begin(), ancestors.end(), object); match != ancestors.end()) {
            result += "[circular " + std::to_string(match - ancestors.begin()) + ']';
            return;
        }
        const auto type = inspectionClass(object);
        if (ancestors.size() >= 2) {
            result += '[';
            result += type;
            result += ']';
            return;
        }
        if (object->flavor == Flavor::Proxy) {
            result += "Object {  }";
            return;
        }
        bool prefix = false;
        if (object->callable()) {
            const auto name = ownDescriptor(object, "name");
            result += "[Function ";
            result += name && name->value().is(Tag::String) && name->value().stringCell()->length
                          ? key(name->value()) : "(anonymous)";
            result += ']';
            prefix = true;
        } else if (const auto *pattern = payloadIf<RegExpObject>(object); pattern && pattern->code) {
            result += '/' + utf8(pattern->code->source()) + '/' + pattern->code->flags();
            prefix = true;
        } else if (object->flavor == Flavor::Date && std::isfinite(payload<DateObject>(object))) {
            DateTextBuffer buffer;
            result += formatDate(payload<DateObject>(object), DateFormat::ISO, buffer);
            prefix = true;
        } else if (object->flavor == Flavor::Error) {
            auto data = [&](const char *name, std::string_view fallback) {
                for (auto *current = object; current && current->flavor != Flavor::Proxy;
                     current = current->prototype) {
                    if (const auto field = ownDescriptor(current, name))
                        return field->value().is(Tag::String) ? key(field->value()) : std::string(fallback);
                }
                return std::string(fallback);
            };
            const auto name = data("name", "Error");
            const auto message = data("message", "");
            const auto stack = data("stack", "");
            result += name;
            if (!message.empty()) {
                if (!name.empty())
                    result += ": ";
                result += message;
            }
            if (!stack.empty())
                result += '\n' + stack;
            prefix = true;
        }

        const auto *view = payloadIf<ViewObject>(object);
        const auto *collection = payloadIf<CollectionObject>(object);
        const bool list = view || object->flavor == Flavor::Array;
        const auto length = view ? view->length() : object->length;
        std::vector<std::string> names;
        if (list || object->flavor == Flavor::ModuleNamespace) {
            names = keys(object, true, true);
        } else if (object->shape()) {
            names = object->shape()->names(true);
        } else {
            for (const auto *entry : object->properties().order)
                if (entry->second.enumerable && !isPrivateKey(entry->first))
                    names.push_back(entry->first);
        }
        if (object->flavor == Flavor::Error)
            std::erase_if(names, [](const auto &name) { return name == "message" || name == "stack"; });
        if (prefix) {
            if (names.empty())
                return;
            result += ' ';
        } else if (view || (collection && !collection->weak)) {
            result += type;
            result += '(' + std::to_string(view ? length : collection->size()) + ") ";
        } else if (type != "Object" && !list) {
            result += type;
            result += ' ';
        }
        result += list ? "[ " : "{ ";
        ancestors.push_back(object);
        bool joined = false;
        auto separate = [&] {
            if (joined)
                result += ", ";
            joined = true;
        };
        if (collection && !collection->weak) {
            for (auto [entryKey, entryValue] : collection->entries) {
                if (entryKey.is(Tag::Empty))
                    continue;
                separate();
                walk(walk, entryKey);
                if (!collection->set) {
                    result += " => ";
                    walk(walk, entryValue);
                }
            }
        }

        bool dense = list && names.size() >= length;
        for (uint32_t i = 0; dense && i < length; ++i) {
            uint32_t index;
            dense = indexOf(names[i], index) && index == i;
        }
        for (const auto &name : names) {
            if (object->fixedStringProperty(name))
                continue;
            if (const auto field = ownDescriptor(object, name)) {
                separate();
                uint32_t index;
                if (!(dense && indexOf(name, index) && index < length)) {
                    if (!name.empty() && uint8_t(name.front()) == 255) {
                        const auto &symbol = *static_cast<Symbol *>(symbolKeys.at(name).cell());
                        printName(utf8(symbol.description()), false);
                    } else
                        printName(name);
                    result += ": ";
                }
                if (field->isAccessor()) {
                    const bool getter = !field->getter().is(Tag::Undefined);
                    result += !getter ? "[Setter]" : field->setter().is(Tag::Undefined) ? "[Getter]" : "[Getter/Setter]";
                } else
                    walk(walk, field->value());
            }
        }
        ancestors.pop_back();
        result += list ? " ]" : " }";
    };

    walk(walk, input);
    return result;
}

void Machine::printValues(std::span<const Value> arguments) {
    for (size_t i = 0; i < arguments.size(); ++i) {
        if (i)
            writeOutput(" ");
        const auto value = arguments[i];
        if (value.is(Tag::Object) || value.is(Tag::Symbol) || value.is(Tag::BigInt))
            writeOutput(inspect(value));
        else if (value.is(Tag::Number) && value.asNumber() == 0 && std::signbit(value.asNumber()))
            writeOutput("-0");
        else
            writeOutput(key(value));
    }
    writeOutput("\n");
}

Value Machine::hostInspect(Value input) {
    auto result = inspect(input);
    std::fwrite(result.data(), 1, result.size(), stdout);
    return {};
}
} // namespace rockjs
