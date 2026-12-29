#include "bundle/image.hpp"
#include "cli/input_options.hpp"
#include "cli/link_bundle.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <set>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using namespace rockjs;
enum class Mode { Executable, Data, Entry };
struct Command {
    Mode mode = Mode::Executable;
    bundle::Options options;
    std::vector<bundle::Source> inputs;
    fs::path output;
    std::string name;
    std::string prefix = "qjsc_";
};
void usage() {
    std::cout << "Usage: rockjsc [-c|-e] [-o output] [-m|--script] [-D module] [-N name] [-p prefix]\n"
                 "               [-s] [-x] [--keep-source] [-S bytes] [--std] [--quickjs-compat]\n"
                 "               [--backend=stack|register] files...\n"
                 "Compile scripts and modules to a native executable with embedded rockjs bytecode.\n"
                 "  -c   write C arrays containing trusted rockjs program images\n"
                 "  -e   write C arrays and a main function for librockjs_engine\n";
}
Command parse(int argc, char **argv) {
    Command cmd;
    bool flags = true, module = false, automatic = true;
    for (int i = 1; i < argc; ++i) {
        std::string_view token(argv[i]);
        auto take = [&]() -> std::string {
            if (++i == argc)
                throw Error("missing value for " + std::string(token));
            return argv[i];
        };
        if (!flags || !token.starts_with("-")) {
            const auto path = fs::absolute(argv[i]).lexically_normal();
            cmd.inputs.push_back({path.string(), module || (automatic && path.extension() == ".mjs"), false, automatic});
        } else if (token == "--")
            flags = false;
        else if (token == "-c")
            cmd.mode = Mode::Data;
        else if (token == "-e")
            cmd.mode = Mode::Entry;
        else if (token == "-o")
            cmd.output = take();
        else if (token == "-x")
            cmd.options.bigEndian = true;
        else if (token == "-p")
            cmd.prefix = take();
        else if (token == "-N")
            cmd.name = take();
        else if (token == "-m" || token == "--module" || token == "--script") {
            module = token != "--script";
            automatic = false;
        } else if (token == "-D")
            cmd.inputs.push_back({fs::absolute(take()).lexically_normal().string(), true, true});
        else if (token == "-s") {
            cmd.options.keepSource = false;
            cmd.options.keepLocations = false;
        } else if (token == "--keep-source")
            cmd.options.keepSource = true;
        else if (token == "--quickjs-compat")
            cmd.options.quickJSCompatibility = true;
        else if (token == "--std")
            cmd.options.standardLibrary = true;
        else if (token == "--backend=stack")
            cmd.options.backend = Backend::Stack;
        else if (token == "--backend=register")
            cmd.options.backend = Backend::Register;
        else if (token == "-S") {
            if (!cli::parseStackSize(take(), cmd.options.stackSize))
                throw Error("invalid stack size");
        } else
            throw Error("unknown option " + std::string(token));
    }
    if (cmd.output.empty())
        cmd.output = cmd.mode == Mode::Executable ? "a.out" : "out.c";
    cmd.options.outputFile = cmd.output.string();
    for (const auto &source : cmd.inputs)
        if (fs::exists(cmd.output) && fs::equivalent(source.path, cmd.output))
            throw Error("the output would overwrite an input file");
    return cmd;
}
bool identifierChar(char c) {
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9') || c == '_';
}
std::string identifier(const Command &cmd, const bundle::Source &input, bool first) {
    auto stem = fs::path(input.path).stem().string();
    for (auto &ch : stem)
        if (!identifierChar(ch))
            ch = '_';
    auto name = first && !cmd.name.empty() ? cmd.name : cmd.prefix + stem;
    if (name.empty() || ('0' <= name.front() && name.front() <= '9') ||
        !std::all_of(name.begin(), name.end(), identifierChar))
        throw Error("invalid C identifier " + name);
    return name;
}
struct Unit {
    std::string name;
    std::vector<uint8_t> bytes;
};
std::vector<Unit> compile(const Command &cmd) {
    std::vector<Unit> images;
    std::set<std::string> symbols;
    for (const auto &input : cmd.inputs) {
        if (input.dependency)
            continue;
        auto name = identifier(cmd, input, images.empty());
        if (!symbols.insert(name).second || !symbols.insert(name + "_size").second)
            throw Error("duplicate generated C symbol " + name);
        if (cmd.mode != Mode::Data) {
            images.push_back({std::move(name), bundle::compile(cmd.inputs, cmd.options)});
            break;
        }
        std::vector<bundle::Source> sources{input};
        for (const auto &extra : cmd.inputs)
            if (extra.dependency)
                sources.push_back(extra);
        images.push_back({std::move(name), bundle::compile(sources, cmd.options)});
    }
    if (images.empty())
        throw Error("expected an input script or module");
    return images;
}
void writeProgram(std::ostream &out, std::span<const Unit> images, bool mainFunction) {
    out << "/* Trusted rockjs program image. Link with the matching librockjs_engine. */\n"
           "#include <stdint.h>\n#include <stddef.h>\n"
           "#ifdef __cplusplus\nextern \"C\" {\n#endif\n";
    for (const auto &[name, bytes] : images) {
        if (bytes.size() > UINT32_MAX)
            throw Error("generated image exceeds the C interface size limit");
        out << "extern const uint32_t " << name << "_size;\nextern const uint8_t " << name << "[];\n";
        out << "const uint32_t " << name << "_size = " << bytes.size() << ";\n"
            << "const uint8_t " << name << "[" << bytes.size() << "] = {";
        for (size_t i = 0; i < bytes.size(); ++i) {
            if (!(i % 16))
                out << "\n    ";
            out << unsigned(bytes[i]) << ',';
        }
        out << "\n};\n";
    }
    if (mainFunction)
        out << "int rockjs_run_embedded(const uint8_t *, size_t, int, char **);\n";
    out << "#ifdef __cplusplus\n}\n#endif\n";
    if (mainFunction)
        out << "int main(int argc, char **argv) {\n    return rockjs_run_embedded(" << images[0].name << ", "
            << images[0].name << "_size, argc, argv);\n}\n";
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 1 || std::string_view(argv[1]) == "-h" || std::string_view(argv[1]) == "--help") {
            usage();
            return argc == 1;
        }
        auto command = parse(argc, argv);
        auto images = compile(command);
        auto write = [&](std::ostream &out) { writeProgram(out, images, command.mode != Mode::Data); };
        if (command.mode == Mode::Executable)
            rockjs::cli::linkBundle(argv[0], command.output, write);
        else {
            std::ofstream file;
            file.exceptions(std::ios::badbit | std::ios::failbit);
            file.open(command.output);
            write(file);
            file.close();
        }
    } catch (const std::exception &error) {
        std::cerr << "rockjsc: " << error.what() << '\n';
        return 1;
    }
}
