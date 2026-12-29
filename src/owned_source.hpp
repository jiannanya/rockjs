#pragma once
#include "rockjs/engine.hpp"
#include <cstdio>
#include <memory>
#include <memory_resource>
#include <vector>

namespace rockjs {
void runOwnedSource(std::pmr::string &source, std::string_view filename, std::FILE *output,
                    std::span<const std::string> arguments, const RunOptions &options);

class IncludedScripts {
    struct State;
    std::unique_ptr<State> state;

  public:
    IncludedScripts(std::FILE *output, std::span<const std::string> arguments, const RunOptions &options);
    ~IncludedScripts();
    void include(std::string_view source, std::string_view filename);
    void run(std::string_view source, std::string_view filename, bool module, bool linkOnly);
    void evaluateInteractive(std::string_view source, std::FILE *diagnostics, bool hexadecimal, bool timing);
    std::vector<std::string> completeInteractive(std::string_view object, std::string_view prefix);
    void dumpMemory() const;
};
} // namespace rockjs
