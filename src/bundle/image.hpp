#pragma once

#include "rockjs/engine.hpp"
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rockjs::bundle {
struct Source {
    std::string path;
    bool module = false;
    bool dependency = false;
    bool detectModule = true;
};
struct Options {
    Backend backend = Backend::Register;
    bool keepSource = false;
    bool keepLocations = true;
    bool standardLibrary = false;
    bool quickJSCompatibility = false;
    bool bigEndian = false;
    std::string outputFile;
    size_t stackSize = 1024 * 1024;
};
std::vector<uint8_t> compile(std::span<const Source>, Options);
} // namespace rockjs::bundle
