#pragma once

#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace rockjs {

class TerminalLine {
    std::deque<std::string> history;

  public:
    enum class Result { Submitted, Interrupted, End, Unavailable, Error };
    using Complete = std::function<std::vector<std::string>(std::string_view, std::string_view)>;
    Result read(std::string_view prompt, std::string &line, const Complete &complete);
};

} // namespace rockjs
