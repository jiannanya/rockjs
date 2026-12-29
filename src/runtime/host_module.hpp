#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rockjs {
class Machine;
class Value;
enum class HostModule { None, Std, Os, BinaryJson };
enum class Native;
enum class HostExportKind { Function, Number, ErrorCodes, Platform, Stream, Worker, BinaryJsonFunction };

struct HostExport {
    const char *name;
    HostExportKind kind;
    int value;
    int arity = 0;
    constexpr HostExport(const char *name, Native entry, int arity)
        : name(name), kind(HostExportKind::Function), value(int(entry)), arity(arity) {}
    constexpr HostExport(const char *name, HostExportKind kind, int value = 0, int arity = 0)
        : name(name), kind(kind), value(value), arity(arity) {}
};

HostModule hostModuleNamed(std::string_view name);
const char *hostModuleName(HostModule);
std::span<const HostExport> hostModuleExports(HostModule);
Value createBinaryJsonExport(Machine &, const HostExport &);
int64_t hostInt64(double);
std::vector<std::string> hostEnvironmentSnapshot();
} // namespace rockjs
