#include "sa/advanced.hpp"
#include "sa/compiletime.hpp"
#include "sa/controlflow.hpp"
#include "sa/includes.hpp"
#include "sa/gas_macros.hpp"
#include "sa/parser.hpp"
#include "sa/registers.hpp"
#include "sa/source.hpp"
#include "sa/target.hpp"
#include "sa/tooling.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace {

struct Options {
    std::string input;
    std::string output;
    bool check = false;
    std::size_t allocation_budget = 1000000;
    std::string allocation_report;
    std::vector<std::string> reports;
    std::string report_format = "text";
    std::string semantic_output;
    std::string source_map_output;
    std::string depfile_output;
    bool emit_source_map = false;
    bool annotate = false;
    bool diagnostics_json = false;
    bool source_stdin = false;
    bool fragment = false;
    int target_el = -1;
};

void usage(std::ostream &out) {
    out << "usage: scoped-asm INPUT.sa -o OUTPUT.s [--arch=aarch64] [--annotate]\n"
           "       scoped-asm INPUT.sa --check [--arch=aarch64]\n"
           "       scoped-asm HEADER.sah --check [--arch=aarch64]\n"
           "       [--diagnostics=json] [--source-stdin] [--fragment] [--report-format=text|json]\n"
           "       [--report-registers|--report-lifetimes|--report-layout|--report-cfg]\n"
           "       [--report-instructions|--report-macros|--report-symbols]\n"
           "       [--allocation-report FILE] [--semantic-json FILE]\n"
           "       [--emit-source-map] [--source-map FILE] [--depfile FILE]\n"
           "       [--allocation-budget N] [--target-el=el0|el1|el2|el3]\n"
           "SA transpiles .sa source to AArch64 GNU Assembler source.\n"
           ".sah headers contribute compile-time declarations and emit no GAS text.\n"
           "Use --check to validate a file without writing output.\n";
}

Options options(int argc, char **argv) {
    Options out;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") { usage(std::cout); std::exit(0); }
        if (arg == "--version") { std::cout << "scoped-asm 0.11.0 - Scoped Assembly transpiler\n"; std::exit(0); }
        if (arg == "--check") { out.check = true; continue; }
        if (arg == "--source-stdin") { out.source_stdin = true; continue; }
        if (arg == "--fragment") { out.fragment = true; continue; }
        if (arg == "--annotate") { out.annotate = true; continue; }
        if (arg == "--diagnostics=json") { out.diagnostics_json = true; continue; }
        if (arg == "--diagnostics=text") { out.diagnostics_json = false; continue; }
        if (arg == "--report-format=json") { out.report_format = "json"; continue; }
        if (arg == "--report-format=text") { out.report_format = "text"; continue; }
        if (arg == "--emit-source-map") { out.emit_source_map = true; continue; }
        if (arg == "--source-map") {
            if (++i >= argc || !out.source_map_output.empty())
                throw std::runtime_error("--source-map requires one path");
            out.source_map_output = argv[i];
            out.emit_source_map = true;
            continue;
        }
        if (arg == "--depfile") {
            if (++i >= argc || !out.depfile_output.empty())
                throw std::runtime_error("--depfile requires one path");
            out.depfile_output = argv[i];
            continue;
        }
        if (arg == "--semantic-json") {
            if (++i >= argc || !out.semantic_output.empty())
                throw std::runtime_error("--semantic-json requires one path or '-'");
            out.semantic_output = argv[i];
            continue;
        }
        if (arg == "--arch=aarch64") continue;
        if (arg.starts_with("--target-el=")) {
            const auto value = arg.substr(12);
            if (value.size() != 3 || value[0] != 'e' || value[1] != 'l' ||
                value[2] < '0' || value[2] > '3')
                throw std::runtime_error("expected --target-el=el0|el1|el2|el3");
            out.target_el = value[2] - '0';
            continue;
        }
        const std::string prefix = "--report-";
        if (arg.starts_with(prefix) && arg != "--report-format=json" && arg != "--report-format=text") {
            const std::string name = arg.substr(prefix.size());
            if (name == "registers" || name == "lifetimes" || name == "layout" ||
                name == "cfg" || name == "instructions" || name == "macros" ||
                name == "symbols") {
                if (std::find(out.reports.begin(), out.reports.end(), name) == out.reports.end())
                    out.reports.push_back(name);
                continue;
            }
        }
        if (arg == "--allocation-report") {
            if (++i >= argc || !out.allocation_report.empty())
                throw std::runtime_error("--allocation-report requires one path");
            out.allocation_report = argv[i];
            continue;
        }
        if (arg == "--allocation-budget") {
            if (++i >= argc) throw std::runtime_error("--allocation-budget requires a number");
            const std::string value = argv[i];
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), out.allocation_budget);
            if (ec != std::errc{} || end != value.data() + value.size())
                throw std::runtime_error("invalid --allocation-budget");
            continue;
        }
        if (arg == "--arch") {
            if (++i >= argc || std::string(argv[i]) != "aarch64")
                throw std::runtime_error("SA currently supports only --arch=aarch64");
            continue;
        }
        if (arg == "-o") {
            if (++i >= argc || !out.output.empty()) throw std::runtime_error("-o requires one output path");
            out.output = argv[i];
            continue;
        }
        if (!arg.empty() && arg[0] == '-') throw std::runtime_error("unknown option: " + arg);
        if (!out.input.empty()) throw std::runtime_error("expected one input file");
        out.input = arg;
    }
    if (out.input.empty()) throw std::runtime_error("missing input file");
    if (out.fragment && !out.check)
        throw std::runtime_error("--fragment requires --check; unresolved externs cannot be emitted");
    const auto input_extension = std::filesystem::path(out.input).extension();
    if (input_extension != ".sa" && input_extension != ".sah")
        throw std::runtime_error("input file must have .sa or .sah extension");
    if (out.check && !out.output.empty())
        throw std::runtime_error("--check does not write an output file");
    if (!out.check && out.output.empty()) throw std::runtime_error("missing -o OUTPUT.s");
    if (out.check && out.annotate) throw std::runtime_error("--annotate requires -o OUTPUT.s");
    if (out.check && out.emit_source_map)
        throw std::runtime_error("source maps require -o OUTPUT.s");
    if (out.check && !out.depfile_output.empty())
        throw std::runtime_error("dependency files require -o OUTPUT.s");
    if (out.emit_source_map && out.source_map_output.empty())
        out.source_map_output = out.output + ".map.json";
    if (out.semantic_output == "-" && !out.reports.empty())
        throw std::runtime_error("--semantic-json - cannot share stdout with reports");
    if (!out.check && std::filesystem::absolute(out.input).lexically_normal() ==
                          std::filesystem::absolute(out.output).lexically_normal())
        throw std::runtime_error("input and output paths must differ");
    if (!out.allocation_report.empty()) {
        const auto report = std::filesystem::absolute(out.allocation_report).lexically_normal();
        if (report == std::filesystem::absolute(out.input).lexically_normal() ||
            (!out.output.empty() && report == std::filesystem::absolute(out.output).lexically_normal()))
            throw std::runtime_error("allocation report path must differ from input and output");
    }
    for (const auto &sidecar : {out.source_map_output, out.semantic_output, out.depfile_output}) {
        if (sidecar.empty() || sidecar == "-") continue;
        const auto path = std::filesystem::absolute(sidecar).lexically_normal();
        if (path == std::filesystem::absolute(out.input).lexically_normal() ||
            (!out.output.empty() && path == std::filesystem::absolute(out.output).lexically_normal()) ||
            (!out.allocation_report.empty() &&
             path == std::filesystem::absolute(out.allocation_report).lexically_normal()))
            throw std::runtime_error("sidecar output path must differ from input and other outputs");
    }
    if (!out.source_map_output.empty() && !out.semantic_output.empty() && out.semantic_output != "-" &&
        std::filesystem::absolute(out.source_map_output).lexically_normal() ==
        std::filesystem::absolute(out.semantic_output).lexically_normal())
        throw std::runtime_error("source map and semantic output paths must differ");
    if (!out.depfile_output.empty())
        for (const auto &other : {out.source_map_output, out.semantic_output})
            if (!other.empty() && other != "-" &&
                std::filesystem::absolute(out.depfile_output).lexically_normal() ==
                std::filesystem::absolute(other).lexically_normal())
                throw std::runtime_error("dependency file path must differ from other outputs");
    return out;
}

void write_file(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot open output file: " + path);
    out << content;
    if (!out) throw std::runtime_error("failed writing output file: " + path);
}

std::string make_path(const std::filesystem::path &path) {
    std::string escaped;
    for (char c : path.string()) {
        if (c == '\n' || c == '\r') throw std::runtime_error("newline in dependency path");
        if (c == ' ' || c == '#' || c == '\\' || c == ':') escaped += '\\';
        if (c == '$') escaped += '$';
        escaped += c;
    }
    return escaped;
}

} // namespace

int main(int argc, char **argv) {
    std::string path = "<command line>";
    const bool json_errors = std::any_of(argv + 1, argv + argc, [](const char *arg) {
        return std::string_view(arg) == "--diagnostics=json";
    });
    try {
        const auto opts = options(argc, argv);
        path = opts.input;
        std::ifstream file;
        if (!opts.source_stdin) {
            file.open(opts.input, std::ios::binary);
            if (!file) throw std::runtime_error("cannot open input file; check its path and read permissions");
        }
        std::istream &in = opts.source_stdin ? std::cin : file;
        const std::string source(std::istreambuf_iterator<char>{in}, {});
        if (in.bad()) throw std::runtime_error("failed while reading input source");
        std::vector<std::filesystem::path> dependencies;
        const auto tokens = sa::expand_includes(sa::lex(source, opts.input), opts.input,
                                                &dependencies);
        const auto source_statements = sa::parse(tokens);
        auto parsed = sa::expand_advanced(source_statements);
        sa::promote_gas_macro_calls(parsed);
        int scope_depth = 0;
        for (const auto &s : parsed) {
            if (s.kind == sa::Statement::Kind::scope_begin) ++scope_depth;
            else if (s.kind == sa::Statement::Kind::scope_end) --scope_depth;
            else if (scope_depth > 0 && !s.head.generated &&
                     s.kind == sa::Statement::Kind::const_decl)
                sa::fail(s.head, "SA_SCOPED_COMPTIME_UNSUPPORTED",
                         "const declarations are not supported inside scopes");
        }
        sa::CompiletimeInfo compiletime_info;
        const auto expanded = sa::evaluate_compiletime(parsed, &compiletime_info);
        const bool scoped = std::any_of(expanded.begin(), expanded.end(), [](const sa::Statement &s) {
            return s.kind == sa::Statement::Kind::scope_begin;
        });
        const bool variables = std::any_of(expanded.begin(), expanded.end(), [](const sa::Statement &s) {
            return s.kind == sa::Statement::Kind::entry_decl ||
                   s.kind == sa::Statement::Kind::extern_decl ||
                   (s.kind == sa::Statement::Kind::instruction && s.name == "reg");
        });
        const bool architectural = std::any_of(expanded.begin(), expanded.end(), [](const sa::Statement &s) {
            return s.kind == sa::Statement::Kind::instruction &&
                   (s.flags_definition || s.flags_consumer || s.name == "adds" || s.name == "subs" ||
                    s.name == "ands" || s.name == "tst" || s.name == "mrs" || s.name == "msr" ||
                    s.name == "mov" || s.name == "adrp" || s.name == "adr" ||
                    s.name == "ubfx" || s.name == "rev" || s.name == "bic" ||
                    s.name == "lsl" || s.name == "lsr" ||
                    s.name == "csel" || s.name == "ldrb" || s.name == "strb" ||
                    s.name == "ldp" || s.name == "stp" || s.name == "movz" ||
                    s.name == "movk" || s.name == "movn" || s.name == "isb" || s.name == "dsb" ||
                    s.name == "dmb" || s.name == "wfi" || s.name == "tbz" || s.name == "tbnz" ||
                    s.name == "bl" || s.name == "blr" ||
                    s.name == "br" || s.name == "ret");
        });
        const bool gas_macros = std::any_of(expanded.begin(), expanded.end(), [](const sa::Statement &s) {
            return s.kind == sa::Statement::Kind::gas_raw;
        });
        std::string report;
        sa::AllocationInfo allocation_info;
        auto statements = (scoped || variables || architectural || gas_macros)
            ? sa::resolve_controlflow(expanded, opts.allocation_budget, &report, &allocation_info,
                                      opts.fragment)
            : sa::resolve_registers(expanded);
        sa::bind_gas_macros(statements, allocation_info);
        sa::validate_aarch64(statements, opts.target_el);
        const sa::ToolingModel model{source_statements, expanded, statements,
                                     compiletime_info, allocation_info,
                                     opts.input, opts.output, opts.target_el,
                                     opts.allocation_budget, opts.annotate};
        if (!opts.allocation_report.empty()) {
            std::ofstream out(opts.allocation_report, std::ios::binary | std::ios::trunc);
            if (!out) throw std::runtime_error("cannot open allocation report file");
            out << (report.empty() ? "SA register allocation\nepochs=0\n" : report);
            if (!out) throw std::runtime_error("failed while writing allocation report");
        }
        if (!opts.reports.empty())
            std::cout << (opts.report_format == "json" ? sa::report_json(model, opts.reports) :
                          sa::report_text(model, opts.reports, report));
        if (!opts.semantic_output.empty()) {
            const auto data = sa::semantic_json(model);
            if (opts.semantic_output == "-") std::cout << data;
            else write_file(opts.semantic_output, data);
        }
        if (opts.check) return 0;
        std::string generated;
        generated.reserve(source.size());
        for (const auto &statement : statements)
            generated += opts.annotate ? sa::render_annotated(statement) : sa::render(statement);
        write_file(opts.output, generated);
        if (opts.emit_source_map)
            write_file(opts.source_map_output, sa::source_map_json(model));
        if (!opts.depfile_output.empty()) {
            std::string depfile = make_path(opts.output) + ':';
            for (const auto &dependency : dependencies) depfile += " " + make_path(dependency);
            write_file(opts.depfile_output, depfile + '\n');
        }
        return 0;
    } catch (const sa::Diagnostic &d) {
        if (json_errors) std::cerr << sa::diagnostic_json(d, path);
        else std::cerr << sa::diagnostic_text(d, path);
    } catch (const std::exception &e) {
        if (json_errors) std::cerr << sa::diagnostic_json(sa::Diagnostic("SA_CLI", 1, 1, e.what(), path), path);
        else {
            std::cerr << path << ": error [SA_CLI]: " << e.what() << '\n';
            usage(std::cerr);
        }
    }
    return 1;
}
