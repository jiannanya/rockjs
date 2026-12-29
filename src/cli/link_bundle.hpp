#pragma once
#include <filesystem>
#include <functional>
#include <iosfwd>

namespace rockjs::cli {
void linkBundle(const std::filesystem::path &self, const std::filesystem::path &output,
                const std::function<void(std::ostream &)> &write);
}
