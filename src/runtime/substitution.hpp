#pragma once
#include <algorithm>
#include <string>
#include <string_view>
#include <type_traits>

namespace rockjs {
// Capture zero is the full match. Named properties are read for each occurrence,
// so a getter in a scripted exec result observes the specified order.
template<class Char = char16_t, class Emit, class Capture, class NamedCapture>
void visitSubstitution(Emit emit, std::type_identity_t<std::basic_string_view<Char>> format,
                       std::type_identity_t<std::basic_string_view<Char>> input, size_t position,
                       std::type_identity_t<std::basic_string_view<Char>> matched, size_t count, Capture capture,
                       bool hasNames, NamedCapture namedCapture) {
    for (size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '$') {
            auto next = std::min(format.find('$', i + 1), format.size());
            emit(format.substr(i, next - i));
            i = next - 1;
            continue;
        }
        if (i + 1 == format.size()) {
            emit(format.substr(i, 1));
            return;
        }
        Char next = format[i + 1];
        if (next == '$')
            emit(format.substr(i, 1));
        else if (next == '&')
            emit(matched);
        else if (next == 96)
            emit(input.substr(0, position));
        else if (next == 39)
            emit(input.substr(std::min(position + matched.size(), input.size())));
        else if (next == '<' && hasNames) {
            auto end = format.find('>', i + 2);
            if (end == format.npos) {
                emit(format.substr(i, 1));
                continue;
            }
            emit(namedCapture(format.substr(i + 2, end - i - 2)));
            i = end;
            continue;
        } else if (next >= '0' && next <= '9') {
            const size_t dollar = i;
            size_t group = next - '0';
            if (i + 2 < format.size() && format[i + 2] >= '0' && format[i + 2] <= '9') {
                size_t pair = group * 10 + format[i + 2] - '0';
                if (pair && pair <= count) {
                    group = pair;
                    ++i;
                }
            }
            if (!group || group > count) {
                emit(format.substr(dollar, 1));
                continue;
            }
            emit(capture(group));
        } else {
            emit(format.substr(i, 1));
            continue;
        }
        ++i;
    }
}
} // namespace rockjs
