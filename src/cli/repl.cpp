#include "cli/repl.hpp"
#include "cli/terminal_line.hpp"
#include "frontend/parser.hpp"
#include "owned_source.hpp"
#include <cstdio>
#include <string>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace rockjs {
namespace {
bool isTerminal(std::FILE *file) {
#ifdef _WIN32
    return _isatty(_fileno(file)) != 0;
#else
    return isatty(fileno(file)) != 0;
#endif
}

bool readLine(std::string &line) {
    line.clear();
    for (int ch; (ch = std::fgetc(stdin)) != EOF;) {
        if (ch == '\n')
            return true;
        line.push_back(char(ch));
    }
    return !line.empty();
}
} // namespace

bool terminalInput() { return isTerminal(stdin); }

int runInteractive(IncludedScripts &session, bool quickJSCompatibility) {
    const bool prompts = terminalInput() && isTerminal(stdout);
    if (prompts)
        std::fputs("rockjs - Type \"\\h\" for help\n", stdout);
    bool hexadecimal = false, timing = false;
    std::string pending, line;
    TerminalLine editor;
    const TerminalLine::Complete complete = [&](std::string_view object, std::string_view prefix) {
        return session.completeInteractive(object, prefix);
    };
    for (;;) {
        if (prompts) {
            const auto prompt = pending.empty() ? "rockjs > " : "... ";
            const auto result = editor.read(prompt, line, complete);
            if (result == TerminalLine::Result::End)
                break;
            if (result == TerminalLine::Result::Error)
                return 1;
            if (result == TerminalLine::Result::Interrupted) {
                pending.clear();
                continue;
            }
            if (result == TerminalLine::Result::Unavailable) {
                std::fputs(prompt, stdout);
                std::fflush(stdout);
                if (!readLine(line))
                    break;
            }
        } else if (!readLine(line))
            break;
        if (pending.empty()) {
            if (line == "\\q" || line == "\\quit")
                return 0;
            if (line == "\\h" || line == "\\help") {
                std::fputs("\\h          this help\n\\x          hexadecimal number display\n"
                           "\\d          decimal number display\n\\t          toggle timing display\n"
                           "\\clear      clear the terminal\n\\q          exit\n", stdout);
                continue;
            }
            if (line == "\\x" || line == "\\d") {
                hexadecimal = line == "\\x";
                continue;
            }
            if (line == "\\t") {
                timing = !timing;
                continue;
            }
            if (line == "\\clear") {
                if (prompts)
                    std::fputs("\x1b[2J\x1b[H", stdout);
                continue;
            }
            if (line.empty())
                continue;
        }
        if (!pending.empty())
            pending += '\n';
        pending += line;
        if (scriptNeedsMoreInput(pending, "<evalScript>", {.quickJSCompatibility = quickJSCompatibility}))
            continue;
        session.evaluateInteractive(pending, stderr, hexadecimal, timing);
        pending.clear();
        std::fflush(stdout);
    }
    if (!pending.empty())
        session.evaluateInteractive(pending, stderr, hexadecimal, timing);
    return std::ferror(stdin) ? 1 : 0;
}
} // namespace rockjs
