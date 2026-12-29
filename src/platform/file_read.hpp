#pragma once
#include <cstdio>
#include <filesystem>
#include <memory_resource>
#include <string>

namespace rockjs {
enum class FileReadResult { Complete, CannotOpen, CannotRead };

// Append bytes to the destination. The caller owns any supplied stream.
bool readStreamContents(std::FILE *, std::pmr::string &);
FileReadResult readFileContents(const std::string &path, std::pmr::string &);
FileReadResult readFileContents(const std::filesystem::path &, std::string &);
} // namespace rockjs
