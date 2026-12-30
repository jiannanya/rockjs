#include "runtime/host_module.hpp"
#include "runtime/host_text.hpp"
#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <utility>
#ifdef _WIN32
#include <io.h>
#endif
namespace rockjs {
Value Machine::hostText(std::string_view bytes) {
    // Remember only the last ASCII input, weakly. Equality against that
    // value also proves that the incoming bytes need no UTF-8 decoding.
    if (lastHostAscii && lastHostAscii->length == bytes.size() && lastHostAscii->flatLatin() == bytes)
        return Value::stringReference(lastHostAscii);
    if (!isHostAscii(bytes))
        return string(decodeHostText(bytes));
    auto value = copyString(bytes);
    if (bytes.size() > 1)
        lastHostAscii = value.stringCell();
    return value;
}
Value Machine::hostOwnedText(std::string &&bytes) {
    if (bytes.size() <= 10)
        return hostText(bytes);
    if (isHostAscii(bytes))
        return latin1String(std::move(bytes));
    return string(decodeHostText(bytes));
}

int FileState::closeStream(std::FILE *stream, FileStream kind) noexcept {
    if (!stream || kind == FileStream::Borrowed)
        return 0;
    int result;
    if (kind == FileStream::Pipe) {
#ifdef _WIN32
        result = _pclose(stream);
#else
        result = pclose(stream);
#endif
    } else {
        result = std::fclose(stream);
    }
    return result < 0 ? -errno : result;
}

Value Machine::wrapFile(std::FILE *stream, FileStream kind) {
    if (!filePrototype) {
        filePrototype = plain(objectProto);
        using N = Native;
        struct FileMethod {
            const char *name;
            Native method;
            int arity = 0;
        };
        constexpr FileMethod methods[] = {
            {"close", N::FileClose}, {"puts", N::FilePuts, 1}, {"printf", N::FilePrintf, 1},
            {"flush", N::FileFlush}, {"tell", N::FileTell}, {"tello", N::FileTellBig},
            {"seek", N::FileSeek, 2}, {"eof", N::FileEof}, {"fileno", N::FileDescriptor},
            {"error", N::FileError}, {"clearerr", N::FileClearError}, {"read", N::FileReadBytes, 3},
            {"write", N::FileWriteBytes, 3}, {"getline", N::FileGetLine}, {"readAsString", N::FileRead},
            {"getByte", N::FileGetByte}, {"putByte", N::FilePutByte, 1},
        };
        for (const auto &[name, method, arity] : methods)
            deferMethod(filePrototype, name, method, arity);
    }
    auto *file = make(Flavor::File, filePrototype);
    payload<FileObject>(file).stream = stream;
    payload<FileObject>(file).kind = kind;
    return obj(file);
}

Value Machine::hostBuiltin(Native n, Value self, std::span<const Value> args) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (n == N::Clock)
        return Value::constant(std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count());
    if (n == N::HostCodePointRange) {
        const auto begin = toIndex(arg(0));
        const auto end = toIndex(arg(1));
        if (begin > end || end > 0x110000)
            error("RangeError", "invalid Unicode code point range");
        if (end <= 0x80) {
            std::string result(end - begin, '\0');
            for (auto cp = begin; cp < end; ++cp)
                result[cp - begin] = char(cp);
            return latin1String(std::move(result));
        }
        std::u16string result;
        const auto supplementary = end - std::min(end, std::max<uint64_t>(0x10000, begin));
        result.reserve(end - begin + supplementary);
        for (auto cp = begin; cp < end; ++cp) {
            if (cp <= 0xffff)
                result.push_back(char16_t(cp));
            else {
                auto offset = cp - 0x10000;
                result.push_back(char16_t(0xd800 + (offset >> 10)));
                result.push_back(char16_t(0xdc00 + (offset & 0x3ff)));
            }
        }
        return string(std::move(result));
    }
    if (!standardLibrary && !agent.allowHostModules)
        error("TypeError", "file library is disabled");
    if (n == N::FileOpen || n == N::FileFdOpen || n == N::FileTmp || n == N::FilePipeOpen) {
        std::FILE *stream;
        auto kind = FileStream::File;
        if (n == N::FileTmp) {
            stream = std::tmpfile();
        } else if (n == N::FileFdOpen) {
            const auto fd = int32_t(uint32(number(arg(0))));
            const auto flags = key(arg(1));
#ifdef _WIN32
            stream = _fdopen(fd, flags.c_str());
#else
            stream = fdopen(fd, flags.c_str());
#endif
        } else if (n == N::FilePipeOpen) {
            const auto command = key(arg(0));
            const auto flags = key(arg(1));
            const std::string_view mode(flags.c_str());
            if (mode.find_first_not_of("rw") != mode.npos)
                error("TypeError", "invalid file mode");
            kind = FileStream::Pipe;
            if (mode.size() != 1) {
                stream = nullptr;
                errno = EINVAL;
            } else {
#ifdef _WIN32
                stream = _popen(command.c_str(), mode.data());
#else
                stream = popen(command.c_str(), mode.data());
#endif
            }
        } else {
            const auto filename = key(arg(0));
            const auto flags = key(arg(1));
#ifdef _WIN32
            const auto nativePath = std::filesystem::path(std::u8string(filename.begin(), filename.end()));
            const auto nativeFlags = std::filesystem::path(std::u8string(flags.begin(), flags.end()));
            stream = _wfopen(nativePath.c_str(), nativeFlags.c_str());
#else
            stream = std::fopen(filename.c_str(), flags.c_str());
#endif
        }
        const int failure = stream ? 0 : errno;
        auto close = [kind](std::FILE *handle) { FileState::closeStream(handle, kind); };
        std::unique_ptr<std::FILE, decltype(close)> owned(stream, close);
        const auto status = arg(n == N::FileTmp ? 0 : 2);
        if (status.is(Tag::Object)) {
            try {
                set(status, "errno", Value::number(failure), false);
            } catch (const Signal &) {
                // Failure to publish errno leaves the file operation's result intact.
            }
        }
        if (!stream)
            return Value::null();
        auto result = wrapFile(stream, kind);
        owned.release();
        return result;
    }
    auto *file = self.is(Tag::Object) ? payloadIf<FileObject>(self.object()) : nullptr;
    if (!file || !file->stream)
        error("TypeError", "invalid file handle");
    auto *stream = file->stream;
    switch (n) {
    case N::FileClose:
        return Value::number(FileState::closeStream(std::exchange(file->stream, nullptr), file->kind));
    case N::FileFlush:
        std::fflush(stream);
        return {};
    case N::FileTell:
    case N::FileTellBig: {
#ifdef _WIN32
        const int64_t position = _ftelli64(stream);
#else
        const int64_t position = ftello(stream);
#endif
        if (n == N::FileTellBig) {
            auto magnitude = position < 0 ? uint64_t(0) - uint64_t(position) : uint64_t(position);
            BigInt integer(magnitude);
            return big(position < 0 ? integer.minus() : std::move(integer));
        }
        return Value::constant(double(position));
    }
    case N::FileSeek: {
        const auto input = arg(0);
        const auto position = input.is(Tag::BigInt) ? std::bit_cast<int64_t>(input.big().low64()) : hostInt64(number(input));
        const auto whence = int32_t(uint32(number(arg(1))));
        if (!file->stream)
            error("TypeError", "invalid file handle");
#ifdef _WIN32
        const int result = _fseeki64(file->stream, position, whence);
#else
        const int result = fseeko(file->stream, off_t(position), whence);
#endif
        return Value::number(result == 0 ? 0 : -errno);
    }
    case N::FileEof:
        return Value::boolean(std::feof(stream));
    case N::FileError:
        return Value::boolean(std::ferror(stream));
    case N::FileClearError:
        std::clearerr(stream);
        return {};
    case N::FileDescriptor:
#ifdef _WIN32
        return Value::number(_fileno(stream));
#else
        return Value::number(fileno(stream));
#endif
    case N::FileGetByte:
        return Value::number(std::fgetc(stream));
    case N::FilePutByte: {
        const auto byte = int(uint32(number(arg(0))) & 255);
        if (!file->stream)
            error("TypeError", "invalid file handle");
        return Value::number(std::fputc(byte, file->stream));
    }
    case N::FileGetLine: {
        std::string output;
        int byte;
        while ((byte = std::fgetc(stream)) != EOF && byte != '\n') {
            if (output.size() >= 3 * size_t(String::maxLength))
                error("RangeError", "file line is too long");
            output.push_back(char(byte));
        }
        return output.empty() && byte == EOF ? Value::null() : hostOwnedText(std::move(output));
    }
    case N::FileRead: {
        uint64_t remaining = arg(0).is(Tag::Undefined) ? UINT64_MAX : toIndex(arg(0));
        if (!file->stream)
            error("TypeError", "invalid file handle");
        std::string output;
        char buffer[4096];
        while (remaining) {
            const size_t requested = size_t(std::min<uint64_t>(sizeof(buffer), remaining));
            const size_t got = std::fread(buffer, 1, requested, file->stream);
            if (got > 3 * size_t(String::maxLength) - output.size())
                error("RangeError", "file data exceeds the maximum string length");
            output.append(buffer, got);
            if (got != requested)
                break;
            remaining -= got;
        }
        return hostOwnedText(std::move(output));
    }
    case N::FilePuts:
        for (auto value : args) {
            const auto bytes = key(value);
            if (!file->stream)
                error("TypeError", "invalid file handle");
            std::fwrite(bytes.data(), 1, bytes.size(), file->stream);
        }
        return {};
    case N::FilePrintf: {
        const auto output = formatHost(args);
        if (!file->stream)
            error("TypeError", "invalid file handle");
        return Value::number(std::fwrite(output.data(), 1, output.size(), file->stream));
    }
    case N::FileReadBytes:
    case N::FileWriteBytes: {
        const auto buffer = arg(0);
        auto *storage = buffer.is(Tag::Object) ? payloadIf<BufferObject>(buffer.object()) : nullptr;
        if (!storage)
            error("TypeError", "expected an ArrayBuffer");
        const bool read = n == N::FileReadBytes;
        if (read && storage->isImmutable())
            error("TypeError", "cannot read into an immutable buffer");
        const auto offset = toIndex(arg(1)), count = toIndex(arg(2));
        if (!file->stream || storage->detached)
            error("TypeError", "closed file or detached ArrayBuffer");
        const auto size = storage->size();
        if (offset > size || count > size - offset)
            error("RangeError", "file buffer range is out of bounds");
        if (!count)
            return Value::number(0);
        if (!storage->shared()) {
            return Value::number(read ? std::fread(storage->editLocal().data() + offset, 1, count, file->stream)
                                      : std::fwrite(storage->local().data() + offset, 1, count, file->stream));
        }
        std::array<std::byte, 8192> chunk;
        size_t transferred = 0;
        while (transferred < count) {
            const auto amount = std::min<size_t>(chunk.size(), count - transferred);
            size_t actual;
            if (read) {
                actual = std::fread(chunk.data(), 1, amount, file->stream);
                storage->editBytes([&](auto bytes) {
                    std::memcpy(bytes.data() + offset + transferred, chunk.data(), actual);
                });
            } else {
                storage->withBytes([&](auto bytes) {
                    std::memcpy(chunk.data(), bytes.data() + offset + transferred, amount);
                });
                actual = std::fwrite(chunk.data(), 1, amount, file->stream);
            }
            transferred += actual;
            if (actual != amount)
                break;
        }
        return Value::number(transferred);
    }
    default:
        error("TypeError", "unknown file method");
    }
}
} // namespace rockjs
