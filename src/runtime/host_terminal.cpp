#ifndef _WIN32
#include "vm/machine.hpp"
#include <algorithm>
#include <fcntl.h>
#include <mutex>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

namespace rockjs {
namespace {
struct TerminalIdentity {
    dev_t device;
    ino_t inode;
    dev_t terminal;

    explicit TerminalIdentity(const struct stat &info)
        : device(info.st_dev), inode(info.st_ino), terminal(info.st_rdev) {}
    bool operator==(const TerminalIdentity &) const = default;
};

struct TemporaryDescriptor {
    int fd;
    ~TemporaryDescriptor() {
        if (fd >= 0)
            close(fd);
    }
};

class TerminalModes {
    struct Entry {
        TerminalIdentity identity;
        int descriptor;
        termios original;
    };
    std::mutex mutex;
    std::vector<Entry> saved;

  public:
    ~TerminalModes() {
        std::lock_guard guard(mutex);
        for (auto at = saved.rbegin(); at != saved.rend(); ++at) {
            struct stat info;
            if (fstat(at->descriptor, &info) == 0 && TerminalIdentity(info) == at->identity) {
                tcsetattr(at->descriptor, TCSANOW, &at->original);
                close(at->descriptor);
            }
        }
    }

    void setRaw(int descriptor) {
        std::lock_guard guard(mutex);
        TemporaryDescriptor retained{fcntl(descriptor, F_DUPFD_CLOEXEC, 3)};
        termios original;
        struct stat info;
        if (retained.fd < 0 || tcgetattr(retained.fd, &original) != 0 || fstat(retained.fd, &info) != 0)
            return;

        auto raw = original;
        raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
        raw.c_lflag &= ~(ECHO | ICANON | IEXTEN);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;

        const TerminalIdentity identity(info);
        const bool firstChange = std::none_of(saved.begin(), saved.end(), [&](const Entry &terminal) {
            return terminal.identity == identity;
        });
        if (firstChange)
            saved.push_back({identity, retained.fd, original});
        const auto result = tcsetattr(retained.fd, TCSANOW, &raw);
        if (firstChange) {
            if (result == 0)
                retained.fd = -1;
            else
                saved.pop_back();
        }
    }
};
} // namespace

Value Machine::hostTerminalBuiltin(Native method, int descriptor) {
    if (method == Native::OsTtySize) {
        winsize dimensions{};
        if (ioctl(descriptor, TIOCGWINSZ, &dimensions) != 0)
            return Value::null();
        const Value result[]{Value::number(dimensions.ws_col), Value::number(dimensions.ws_row)};
        return array(result);
    }
    static TerminalModes terminals;
    terminals.setRaw(descriptor);
    return {};
}
} // namespace rockjs
#endif
