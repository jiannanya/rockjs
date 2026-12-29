#pragma once
#include <string>
#include <utility>
#include <vector>

namespace rockjs {
enum class ModulePhase { Evaluation, Source, Deferred };

struct ModuleRequest {
    std::string specifier;
    std::vector<std::pair<std::string, std::string>> attributes;
    ModulePhase phase = ModulePhase::Evaluation;
    bool operator==(const ModuleRequest &) const = default;
};

struct ImportDeclaration {
    int request;
    std::string imported, local;
    bool namespaceImport;
};

struct ExportDeclaration {
    enum class Kind { Local, Indirect, Namespace, Star };
    Kind kind;
    std::string exported, target;
    int request = -1;
};

} // namespace rockjs
