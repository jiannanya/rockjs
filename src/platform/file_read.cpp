#include "platform/file_read.hpp"
#include <cerrno>
#include <cstdint>
#include <memory>
#include <type_traits>
#if defined(_WIN32)
#include <io.h>
#include <sys/stat.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rockjs {
namespace {
constexpr size_t smallChunk = 4096;
constexpr size_t largeChunk = 16 * 1024;

template <class String> void reserveRegularFile(int descriptor, String &contents) {
#if defined(_WIN32)
    struct _stat64 info;
    if (_fstat64(descriptor, &info) != 0 || (info.st_mode & _S_IFMT) != _S_IFREG)
        return;
#elif defined(__unix__) || defined(__APPLE__)
    struct stat info;
    if (fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode))
        return;
#else
    (void)descriptor;
    (void)contents;
    return;
#endif
#if defined(_WIN32) || defined(__unix__) || defined(__APPLE__)
    if (info.st_size > 0 && uintmax_t(info.st_size) <= contents.max_size())
        contents.reserve(size_t(info.st_size));
#endif
}

template <class String> bool readStream(std::FILE *stream, String &contents) {
    char buffer[largeChunk];
    size_t size = std::fread(buffer, 1, sizeof(buffer), stream);
    if (size == sizeof(buffer) && contents.empty()) {
#if defined(_WIN32)
        reserveRegularFile(_fileno(stream), contents);
#elif defined(__unix__) || defined(__APPLE__)
        reserveRegularFile(fileno(stream), contents);
#endif
    }
    for (;;) {
        contents.append(buffer, size);
        if (size < sizeof(buffer))
            return !std::ferror(stream);
        size = std::fread(buffer, 1, sizeof(buffer), stream);
    }
}

#if defined(__unix__) || defined(__APPLE__)
template <size_t capacity, class String> bool readDescriptor(int descriptor, String &contents) {
    char buffer[capacity];
    for (;;) {
        const auto size = read(descriptor, buffer, sizeof(buffer));
        if (size == 0)
            return true;
        if (size < 0) {
            if (errno != EINTR)
                return false;
            continue;
        }
        const bool expand = capacity == smallChunk && size_t(size) == capacity;
        if (expand && contents.empty())
            reserveRegularFile(descriptor, contents);
        contents.append(buffer, size_t(size));
        if constexpr (capacity == smallChunk)
            if (expand)
                return readDescriptor<largeChunk>(descriptor, contents);
    }
}
#endif

template <class Char, class String> FileReadResult readPath(const Char *path, String &contents) {
#if defined(__unix__) || defined(__APPLE__)
    int descriptor;
    do {
        descriptor = open(path, O_RDONLY | O_CLOEXEC);
    } while (descriptor < 0 && errno == EINTR);
    if (descriptor < 0)
        return FileReadResult::CannotOpen;
    struct CloseDescriptor {
        int descriptor;
        ~CloseDescriptor() { close(descriptor); }
    } file{descriptor};
    const bool complete = readDescriptor<smallChunk>(descriptor, contents);
#else
    std::FILE *handle;
#if defined(_WIN32)
    if constexpr (std::is_same_v<Char, wchar_t>)
        handle = _wfopen(path, L"rb");
    else
#endif
        handle = std::fopen(path, "rb");
    if (!handle)
        return FileReadResult::CannotOpen;
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(handle, &std::fclose);
    const bool complete = readStream(file.get(), contents);
#endif
    return complete ? FileReadResult::Complete : FileReadResult::CannotRead;
}
} // namespace

bool readStreamContents(std::FILE *stream, std::pmr::string &contents) {
    return readStream(stream, contents);
}
FileReadResult readFileContents(const std::string &path, std::pmr::string &contents) {
    return readPath(path.c_str(), contents);
}
FileReadResult readFileContents(const std::filesystem::path &path, std::string &contents) {
    return readPath(path.c_str(), contents);
}
} // namespace rockjs
