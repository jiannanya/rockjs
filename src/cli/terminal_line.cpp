#include "cli/terminal_line.hpp"

#ifndef _WIN32
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cwchar>
#include <locale.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace rockjs {
namespace {

class TerminalMode {
    termios previous{};
    bool active = false;

  public:
    TerminalMode() {
        if (tcgetattr(STDIN_FILENO, &previous) != 0)
            return;
        auto raw = previous;
        raw.c_iflag &= ~(IXON | ISTRIP);
        raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        active = tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0;
    }
    ~TerminalMode() {
        if (active)
            tcsetattr(STDIN_FILENO, TCSANOW, &previous);
    }
    explicit operator bool() const { return active; }
};

class DisplayLocale {
    locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    locale_t previous = nullptr;

  public:
    DisplayLocale() {
        if (!utf8)
            utf8 = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", nullptr);
        if (utf8)
            previous = uselocale(utf8);
    }
    ~DisplayLocale() {
        if (previous)
            uselocale(previous);
        if (utf8)
            freelocale(utf8);
    }
};

enum Key {
    EndOfInput = -1, ReadError = -2, Ignored = -3,
    Left = 256, Right, Up, Down, Home, End, Delete
};

int readByte() {
    unsigned char byte;
    ssize_t count;
    do {
        count = ::read(STDIN_FILENO, &byte, 1);
    } while (count < 0 && errno == EINTR);
    return count == 1 ? int(byte) : count == 0 ? EndOfInput : ReadError;
}

int escapeByte() {
    pollfd input{STDIN_FILENO, POLLIN, 0};
    return poll(&input, 1, 40) > 0 && (input.revents & POLLIN) ? readByte() : Ignored;
}

int readKey() {
    const auto first = readByte();
    if (first != 27)
        return first;
    const auto mode = escapeByte();
    if (mode != '[' && mode != 'O')
        return Ignored;
    const auto command = escapeByte();
    switch (command) {
    case 'A': return Up;
    case 'B': return Down;
    case 'C': return Right;
    case 'D': return Left;
    case 'H': return Home;
    case 'F': return End;
    case '1': case '3': case '4': {
        const int final = escapeByte();
        if (final == '~')
            return command == '1' ? Home : command == '3' ? Delete : End;
        if (final >= 0 && final < '@')
            for (int i = 0; i < 8; ++i)
                if (int next = escapeByte(); next < 0 || next >= '@')
                    break;
        return Ignored;
    }
    default:
        if (command >= 0 && command < '@')
            for (int i = 0; i < 8; ++i)
                if (int next = escapeByte(); next < 0 || next >= '@')
                    break;
        return Ignored;
    }
}

bool continuation(unsigned char byte) { return (byte & 0xc0) == 0x80; }

size_t previousCharacter(std::string_view line, size_t position) {
    if (position)
        do { --position; } while (position && continuation(line[position]));
    return position;
}

size_t nextCharacter(std::string_view line, size_t position) {
    if (position < line.size())
        do { ++position; } while (position < line.size() && continuation(line[position]));
    return position;
}

size_t displayWidth(std::string_view character) {
    std::mbstate_t state{};
    wchar_t decoded;
    if (std::mbrtowc(&decoded, character.data(), character.size(), &state) != character.size())
        return 1;
    return size_t(std::max(0, wcwidth(decoded)));
}

void write(std::string_view bytes) { std::fwrite(bytes.data(), 1, bytes.size(), stdout); }

void redraw(std::string_view prompt, std::string_view line, size_t cursor) {
    winsize dimensions{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &dimensions);
    size_t columns = dimensions.ws_col ? dimensions.ws_col : 80;
    size_t available = columns > prompt.size() + 1 ? columns - prompt.size() - 1 : 1;
    size_t first = cursor, used = 0;
    while (first) {
        auto previous = previousCharacter(line, first);
        auto width = displayWidth(line.substr(previous, first - previous));
        if (used + width > available)
            break;
        used += width;
        first = previous;
    }
    size_t last = cursor, after = 0;
    while (last < line.size()) {
        auto next = nextCharacter(line, last);
        auto width = displayWidth(line.substr(last, next - last));
        if (used + after + width > available)
            break;
        after += width;
        last = next;
    }
    write("\r\x1b[2K");
    write(prompt);
    write(line.substr(first, last - first));
    if (after)
        std::fprintf(stdout, "\x1b[%zuD", after);
    std::fflush(stdout);
}

bool identifierByte(unsigned char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || byte == '_' || byte == '$' || byte >= 128;
}

void completeLine(std::string &line, size_t &cursor, const TerminalLine::Complete &complete) {
    if (cursor < line.size() && identifierByte(line[cursor]))
        return;
    size_t start = cursor;
    while (start && (identifierByte(line[start - 1]) || line[start - 1] == '.'))
        --start;
    const auto expression = std::string_view(line).substr(start, cursor - start);
    auto dot = expression.rfind('.');
    auto parent = dot == std::string_view::npos ? std::string_view{} : expression.substr(0, dot);
    auto prefix = dot == std::string_view::npos ? expression : expression.substr(dot + 1);
    if (prefix.empty() && parent.empty())
        return;
    auto matches = complete(parent, prefix);
    if (matches.empty())
        return;
    const auto &first = matches.front();
    const auto &last = matches.back();
    auto end = size_t(std::mismatch(first.begin(), first.end(), last.begin(), last.end()).first - first.begin());
    while (end < first.size() && continuation(first[end]))
        --end;
    if (end > prefix.size()) {
        line.insert(cursor, first, prefix.size(), end - prefix.size());
        cursor += end - prefix.size();
    } else if (matches.size() > 1) {
        write("\n");
        size_t count = std::min<size_t>(matches.size(), 40);
        for (size_t i = 0; i < count; ++i) {
            write(matches[i]);
            write(i + 1 == count ? "\n" : "  ");
        }
    }
}

unsigned inputLength(unsigned char byte) {
    if (byte < 128) return 1;
    if (byte >= 194 && byte < 224) return 2;
    if (byte >= 224 && byte < 240) return 3;
    if (byte >= 240 && byte < 245) return 4;
    return 0;
}

} // namespace

TerminalLine::Result TerminalLine::read(std::string_view prompt, std::string &line, const Complete &complete) {
    TerminalMode mode;
    if (!mode)
        return Result::Unavailable;
    DisplayLocale locale;
    line.clear();
    std::string draft, character;
    size_t cursor = 0, position = history.size();
    auto recall = [&](bool older) {
        if (older && position) {
            if (position == history.size())
                draft = line;
            --position;
        } else if (!older && position < history.size())
            ++position;
        else
            return;
        line = position == history.size() ? draft : history[position];
        cursor = line.size();
    };
    redraw(prompt, line, cursor);
    for (;;) {
        const int key = readKey();
        if (!character.empty() && (key < 0 || key >= 256 || !continuation(key)))
            character.clear();
        switch (key) {
        case EndOfInput: return Result::End;
        case ReadError: return Result::Error;
        case '\n': case '\r':
            if (!line.empty() && (history.empty() || history.back() != line)) {
                constexpr size_t historyLimit = 512;
                if (history.size() == historyLimit)
                    history.pop_front();
                history.push_back(line);
            }
            redraw(prompt, line, line.size());
            write("\n");
            std::fflush(stdout);
            return Result::Submitted;
        case 3:
            write("^C\n");
            std::fflush(stdout);
            return Result::Interrupted;
        case 4:
            if (line.empty()) {
                write("\n");
                std::fflush(stdout);
                return Result::End;
            }
            [[fallthrough]];
        case Delete: line.erase(cursor, nextCharacter(line, cursor) - cursor); break;
        case '\t': completeLine(line, cursor, complete); break;
        case Left: case 2: cursor = previousCharacter(line, cursor); break;
        case Right: case 6: cursor = nextCharacter(line, cursor); break;
        case Home: case 1: cursor = 0; break;
        case End: case 5: cursor = line.size(); break;
        case Up: case 16: recall(true); break;
        case Down: case 14: recall(false); break;
        case 11: line.erase(cursor); break;
        case 21: line.erase(0, cursor); cursor = 0; break;
        case 8: case 127: {
            auto first = previousCharacter(line, cursor);
            line.erase(first, cursor - first);
            cursor = first;
            break;
        }
        default:
            if (key < 32 || key > 255)
                continue;
            if (character.empty() && !inputLength(key))
                continue;
            character += char(key);
            if (character.size() < inputLength(character.front()))
                continue;
            line.insert(cursor, character);
            cursor += character.size();
            character.clear();
        }
        redraw(prompt, line, cursor);
    }
}

} // namespace rockjs
#else
rockjs::TerminalLine::Result rockjs::TerminalLine::read(std::string_view, std::string &, const Complete &) {
    return Result::Unavailable;
}
#endif
