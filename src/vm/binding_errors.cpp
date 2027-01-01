#include "runtime/property_access.hpp"
#include "vm/machine.hpp"
#include <exception>

namespace rockjs {
// Keep naming and formatting off the interpreter's normal read/write paths.
void Machine::bindingError(BindingFailure reason, int atom) {
    using F = BindingFailure;
    const auto &name = program.strings[atom];
    const bool compat = program.quickJSCompatibility;
    switch (reason) {
    case F::Missing:
        error("ReferenceError", compat ? nameDiagnostic("'", name, "' is not defined") : name + " is not defined");
    case F::Uninitialized:
        error("ReferenceError", compat ? nameDiagnostic("", name, " is not initialized")
                                       : "binding is uninitialized");
    case F::ReadOnly:
        error("TypeError", compat ? nameDiagnostic("'", name, "' is read-only") : "assignment to constant");
    case F::Redeclaration:
    case F::RestrictedGlobal:
    case F::EvalConflict: {
        if (compat)
            error("SyntaxError", nameDiagnostic("redeclaration of '", name, "'"));
        const char *prefix = reason == F::EvalConflict ? "eval var conflicts with lexical declaration '"
                           : reason == F::RestrictedGlobal ? "lexical declaration conflicts with global property '"
                                                          : "redeclaration of global binding '";
        error("SyntaxError", prefix + name + "'");
    }
    case F::GlobalFunction:
    case F::GlobalVariable:
    case F::GlobalEval: {
        if (compat)
            error("TypeError", nameDiagnostic("cannot define variable '", name, "'"));
        const char *prefix = reason == F::GlobalEval ? "cannot declare global eval binding '"
                           : reason == F::GlobalFunction ? "cannot declare global function '"
                                                         : "cannot declare global variable '";
        error("TypeError", prefix + name + "'");
    }
    }
    std::terminate();
}

void Machine::uninitializedRead(const Env *environment, int slot) {
    bindingError(BindingFailure::Uninitialized, program.layouts[environment->layout].nameAt(slot));
}

void Machine::uninitializedWrite(const Layout &layout, int slot) {
    const bool readOnly = program.quickJSCompatibility && layout.isConstant(slot) && slot != layout.functionName;
    bindingError(readOnly ? BindingFailure::ReadOnly : BindingFailure::Uninitialized, layout.nameAt(slot));
}
} // namespace rockjs
