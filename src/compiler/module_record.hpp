#pragma once
#include "frontend/module_declarations.hpp"
#include "runtime/host_module.hpp"
#include <string>
#include <vector>

namespace rockjs {
struct CompiledModule {
    struct Import {
        int slot;
        int request;
        bool namespaceImport;
        std::string imported;
    };
    struct Export {
        ExportDeclaration::Kind kind;
        std::string name;
        int request;
        int local;
        std::string imported;
    };
    struct HoistedFunction {
        int slot, code;
    };
    std::string file;
    int code;
    bool topLevelAwait = false;
    HostModule host = HostModule::None;
    std::vector<ModuleRequest> requests;
    std::vector<Import> imports;
    std::vector<Export> exports;
    std::vector<HoistedFunction> hoisted;
};
} // namespace rockjs
