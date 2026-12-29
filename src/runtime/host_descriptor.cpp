#include "runtime/host_module.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <utility>
#ifdef _WIN32
#include <filesystem>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

namespace rockjs {
int64_t hostInt64(double value) {
    if (value >= -0x1p63 && value < 0x1p63)
        return int64_t(value);
    if (!std::isfinite(value))
        return 0;
    auto remainder = std::fmod(std::trunc(value), 0x1p64);
    if (remainder >= 0x1p63)
        remainder -= 0x1p64;
    else if (remainder < -0x1p63)
        remainder += 0x1p64;
    return int64_t(remainder);
}

namespace {
Value descriptorResult(int64_t result) {
    return Value::constant(result == -1 ? -errno : double(result));
}

int closeDescriptor(int descriptor) {
#ifdef _WIN32
    return _close(descriptor);
#else
    return ::close(descriptor);
#endif
}

int64_t readFileDescriptorBytes(int descriptor, std::byte *data, size_t count) {
#ifdef _WIN32
    return _read(descriptor, data, unsigned(std::min<size_t>(count, INT_MAX)));
#else
    return ::read(descriptor, data, count);
#endif
}
int64_t writeFileDescriptorBytes(int descriptor, const std::byte *data, size_t count) {
#ifdef _WIN32
    return _write(descriptor, data, unsigned(std::min<size_t>(count, INT_MAX)));
#else
    return ::write(descriptor, data, count);
#endif
}
} // namespace

Value Machine::hostDescriptorBuiltin(Native method, std::span<const Value> args) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto integer = [&](size_t i) { return int32_t(uint32(number(arg(i)))); };
    switch (method) {
    case N::OsOpen: {
        const auto path = key(arg(0));
        const int flags = integer(1);
        const int mode = args.size() < 3 ? 0666 : integer(2);
#ifdef _WIN32
        auto wideName = std::filesystem::path(std::u8string(path.begin(), path.end()));
        const int nativeFlags = flags | ((flags & _O_TEXT) ? 0 : _O_BINARY);
        return descriptorResult(_wopen(wideName.c_str(), nativeFlags, mode & (_S_IREAD | _S_IWRITE)));
#else
        return descriptorResult(::open(path.c_str(), flags, mode_t(mode)));
#endif
    }
    case N::OsGetPid:
#ifdef _WIN32
        return Value::number(_getpid());
#else
        return Value::number(getpid());
#endif
    case N::OsPipe: {
        int descriptors[2];
#ifdef _WIN32
        const auto result = _pipe(descriptors, 8192, _O_BINARY);
#else
        const auto result = ::pipe(descriptors);
#endif
        if (result < 0)
            return Value::null();
        const Value values[]{Value::number(descriptors[0]), Value::number(descriptors[1])};
        try {
            return array(values);
        } catch (...) {
            closeDescriptor(descriptors[0]);
            closeDescriptor(descriptors[1]);
            throw;
        }
    }
    default:
        break;
    }

    const auto descriptor = integer(0);
    switch (method) {
    case N::OsClose:
        return descriptorResult(closeDescriptor(descriptor));
    case N::OsIsTty:
#ifdef _WIN32
        return Value::boolean(_isatty(descriptor));
#else
        return Value::boolean(isatty(descriptor));
#endif
#ifndef _WIN32
    case N::OsTtySize:
    case N::OsTtyRaw:
        return hostTerminalBuiltin(method, descriptor);
#endif
    case N::OsDup:
#ifdef _WIN32
        return descriptorResult(_dup(descriptor));
#else
        return descriptorResult(dup(descriptor));
#endif
    case N::OsDup2: {
        const auto target = integer(1);
#ifdef _WIN32
        const auto result = _dup2(descriptor, target);
        return descriptorResult(result ? result : target);
#else
        return descriptorResult(dup2(descriptor, target));
#endif
    }
    case N::OsSeek: {
        const auto input = arg(1);
        const bool exact = input.is(Tag::BigInt);
        const auto offset = exact ? std::bit_cast<int64_t>(input.big().low64()) : hostInt64(number(input));
        const auto origin = integer(2);
#ifdef _WIN32
        const auto position = _lseeki64(descriptor, offset, origin);
#else
        const auto position = lseek(descriptor, off_t(offset), origin);
#endif
        const int64_t result = position < 0 ? -errno : position;
        if (!exact)
            return Value::constant(double(result));
        BigInt magnitude(result < 0 ? uint64_t(0) - uint64_t(result) : uint64_t(result));
        return big(result < 0 ? magnitude.minus() : std::move(magnitude));
    }
    case N::OsRead:
    case N::OsWrite: {
        const auto value = arg(1);
        const auto offset = toIndex(arg(2));
        const auto count = toIndex(arg(3));
        auto *storage = value.is(Tag::Object) ? payloadIf<BufferObject>(value.object()) : nullptr;
        if (!storage || storage->detached)
            error("TypeError", "expected an attached ArrayBuffer");
        const bool read = method == N::OsRead;
        if (read && storage->isImmutable())
            error("TypeError", "cannot read into an immutable buffer");
        const auto length = storage->size();
        if (offset > length || count > length - offset)
            error("RangeError", "file buffer range is out of bounds");
        if (!count)
            return descriptorResult(read ? readFileDescriptorBytes(descriptor, nullptr, 0)
                                         : writeFileDescriptorBytes(descriptor, nullptr, 0));
        if (!storage->shared()) {
            return descriptorResult(read ? readFileDescriptorBytes(descriptor, storage->editLocal().data() + offset, count)
                                         : writeFileDescriptorBytes(descriptor, storage->local().data() + offset, count));
        }
        // The kernel can block while another agent uses the same shared buffer.
        // Copy under the buffer lock and perform a single system call outside it.
        std::array<std::byte, 4096> stack;
        auto owned = count > stack.size() ? std::make_unique_for_overwrite<std::byte[]>(count) : nullptr;
        auto *data = owned ? owned.get() : stack.data();
        if (!read)
            storage->withBytes([&](auto bytes) {
                std::memcpy(data, bytes.data() + offset, count);
            });
        const auto result = read ? readFileDescriptorBytes(descriptor, data, count) : writeFileDescriptorBytes(descriptor, data, count);
        if (read && result > 0)
            storage->editBytes([&](auto bytes) {
                std::memcpy(bytes.data() + offset, data, size_t(result));
            });
        return descriptorResult(result);
    }
    default:
        error("TypeError", "unknown file descriptor method");
    }
}
} // namespace rockjs
