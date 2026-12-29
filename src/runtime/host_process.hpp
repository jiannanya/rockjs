#pragma once
#include <optional>
#include <string>
#include <vector>

namespace rockjs {
std::optional<std::string> captureHostCommand(std::vector<std::string> arguments);
} // namespace rockjs
