#pragma once
#include "frontend/module_declarations.hpp"
#include "frontend/parser.hpp"

namespace rockjs {
struct ModuleSyntax {
    SyntaxTree tree;
    std::vector<ModuleRequest> requests;
    std::vector<ImportDeclaration> imports;
    std::vector<ExportDeclaration> exports;
};

ModuleSyntax parseModule(std::string_view source, std::string_view filename, ParseOptions = {});
} // namespace rockjs
