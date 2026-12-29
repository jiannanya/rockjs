#include "runtime/binary_json.hpp"
#include "runtime/host_callable.hpp"
#include "runtime/host_module.hpp"
#include "vm/machine.hpp"

namespace rockjs {
class BinaryJsonFunction final : public HostCallable {
    const bool write;
  public:
    explicit BinaryJsonFunction(bool write) : write(write) {}
    Value invoke(Machine &, Value, std::span<const Value>) override;
};

Value BinaryJsonFunction::invoke(Machine &machine, Value, std::span<const Value> args) {
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (write) {
        try {
            auto encoded = writeBinaryJson(machine, arg(0), truth(arg(1)));
            machine.globalInitializers.load(IntrinsicFamily::Binary);
            return obj(machine.createBuffer(std::move(encoded)));
        } catch (const MemoryLimitExceeded &) {
            throw;
        } catch (const Error &failure) {
            machine.error("TypeError", failure.what());
        } catch (const std::bad_alloc &) {
            machine.error("InternalError", "out of memory");
        }
    }
    const auto offset = machine.toIndex(arg(1));
    const auto length = machine.toIndex(arg(2));
    const auto source = arg(0);
    const auto *buffer = source.is(Tag::Object) ? payloadIf<BufferObject>(source.object()) : nullptr;
    if (!buffer || buffer->detached)
        machine.error("TypeError", "expected an attached ArrayBuffer");
    return buffer->withBytes([&](std::span<const std::byte> bytes) {
        if (offset > bytes.size() || length > bytes.size() - offset)
            machine.error("RangeError", "Binary JSON input out of bounds");
        try {
            return readBinaryJson(machine, bytes.subspan(size_t(offset), size_t(length)), truth(arg(3)));
        } catch (const MemoryLimitExceeded &) {
            throw;
        } catch (const Error &failure) {
            machine.error("SyntaxError", failure.what());
        } catch (const std::bad_alloc &) {
            machine.error("InternalError", "out of memory");
        }
    });
}

Value createBinaryJsonExport(Machine &machine, const HostExport &entry) {
    auto *callback = machine.heap.make<BinaryJsonFunction>(entry.value != 0);
    return machine.makeHostFunction(entry.name, entry.arity, callback);
}
} // namespace rockjs
