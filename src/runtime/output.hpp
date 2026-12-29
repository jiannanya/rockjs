#pragma once
#include <string_view>

namespace rockjs {
struct Output {
    void *context;
    void (*write)(void *, std::string_view);

    void operator()(std::string_view text) const {
        write(context, text);
    }
};
} // namespace rockjs
