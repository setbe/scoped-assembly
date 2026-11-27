#include "sa/tooling.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>

namespace sa {
namespace {

using Json = std::string;

Json json_string(std::string_view value) {
    Json out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : value) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += hex[c >> 4];
                out += hex[c & 15];
            } else out += static_cast<char>(c);
        }
    }
    return out + '"';
}

Json number(std::size_t value) { return std::to_string(value); }
Json number(int value) { return std::to_string(value); }
Json boolean(bool value) { return value ? "true" : "false"; }

Json object(const std::vector<std::pair<std::string, Json>> &fields) {
    Json result = "{";
    for (const auto &[key, value] : fields) {
        if (result.size() > 1) result += ',';
        result += json_string(key) + ':' + value;
    }
    return result + '}';
}

Json array(const std::vector<Json> &items) {
    Json result = "[";
    for (const auto &item : items) {
        if (result.size() > 1) result += ',';
        result += item;
    }
    return result + ']';
}

Json point(const SourcePoint &value) {
    return object({{"path", json_string(value.path)}, {"line", number(value.line)},
                   {"column", number(value.column)}});
}

Json frames(const std::vector<ExpansionFrame> &items) {
    std::vector<Json> output;
    for (const auto &frame : items)
        output.push_back(object({{"kind", json_string(frame.kind)},
                                 {"name", json_string(frame.name)},
                                 {"call", point(frame.call)},
                                 {"definition", point(frame.definition)}}));
    return array(output);
}

Json location(const Token &token) {
    return object({{"path", json_string(token.path)}, {"line", number(token.line)},
                   {"column", number(token.column)}, {"generated", boolean(token.generated)},
                   {"expansionTrace", json_string(token.expansion_trace)},
                   {"expansion", frames(token.expansion_frames)}});
}

Json source_entries(const ToolingModel &model) {
    std::vector<Json> entries;
    for (std::size_t i = 0; i < model.emitted.size(); ++i) {
        const auto &s = model.emitted[i];
        std::vector<Json> operands;
        for (const auto &op : s.operands) {
            std::vector<Json> tokens;
            for (const auto &token : op)
                tokens.push_back(object({{"text", json_string(token.text)},
                                         {"source", location(token)}}));
            operands.push_back(array(tokens));
        }
        entries.push_back(object({{"generatedLine", number(i + 1)},
                                  {"source", location(s.head)},
                                  {"kind", json_string(s.kind == Statement::Kind::label ? "label" :
                                                  s.kind == Statement::Kind::directive ? "directive" : "instruction")},
                                  {"gas", json_string(model.annotated ? render_annotated(s) : render(s))},
                                  {"operands", array(operands)}}));
    }
    return array(entries);
}

Json instruction_entries(const ToolingModel &model) {
    std::vector<Json> entries;
    for (std::size_t i = 0; i < model.emitted.size(); ++i) {
        const auto &s = model.emitted[i];
        entries.push_back(object({{"generatedLine", number(i + 1)},
                                  {"kind", json_string(s.kind == Statement::Kind::label ? "label" :
                                                  s.kind == Statement::Kind::directive ? "directive" : "instruction")},
                                  {"name", json_string(s.name)}, {"gas", json_string(render(s))},
                                  {"source", location(s.head)}}));
    }
    return array(entries);
}

Json layout_entries(const ToolingModel &model) {
    std::vector<Json> entries;
    for (const auto &layout : model.compiletime.layouts) {
        std::vector<Json> fields;
        for (const auto &field : layout.fields)
            fields.push_back(object({{"name", json_string(field.name)},
                                     {"source", location(field.declaration)},
                                     {"type", json_string(field.type)},
                                     {"offset", json_string(field.offset)},
                                     {"size", json_string(field.size)},
                                     {"alignment", json_string(field.alignment)},
                                     {"count", json_string(field.count)}}));
        entries.push_back(object({{"name", json_string(layout.name)},
                                  {"source", location(layout.declaration)},
                                  {"size", json_string(layout.size)},
                                  {"alignment", json_string(layout.alignment)},
                                  {"fields", array(fields)}}));
    }
    return array(entries);
}

Json bit_type_entries(const ToolingModel &model) {
    std::vector<Json> entries;
    for (const auto &type : model.compiletime.bit_types) {
        std::vector<Json> fields;
        for (const auto &field : type.fields)
            fields.push_back(object({{"name", json_string(field.name)},
                                     {"source", location(field.declaration)},
                                     {"shift", number(static_cast<std::size_t>(field.shift))},
                                     {"width", number(static_cast<std::size_t>(field.width))},
                                     {"mask", json_string(field.mask)},
                                     {"max", json_string(field.max)}}));
        entries.push_back(object({{"name", json_string(type.name)},
                                  {"source", location(type.declaration)},
                                  {"width", number(static_cast<std::size_t>(type.width))},
                                  {"fields", array(fields)}}));
    }
    return array(entries);
}

Json field_references(const ToolingModel &model) {
    std::vector<Json> entries;
    const auto &layouts = model.compiletime.layouts;
    const auto &bit_types = model.compiletime.bit_types;
    auto visit = [&](const Operand &tokens) {
        for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
            if (tokens[i + 1].text != ".") continue;
            const auto bits = std::find_if(bit_types.begin(), bit_types.end(), [&](const auto &type) {
                return type.name == tokens[i].text;
            });
            if (bits != bit_types.end()) {
                const auto field = std::find_if(bits->fields.begin(), bits->fields.end(), [&](const auto &item) {
                    return item.name == tokens[i + 2].text;
                });
                if (field != bits->fields.end())
                    entries.push_back(object({{"kind", json_string("bits")},
                                              {"owner", json_string(bits->name)},
                                              {"name", json_string(field->name)},
                                              {"source", location(tokens[i + 2])}}));
                continue;
            }
            auto layout = std::find_if(layouts.begin(), layouts.end(), [&](const auto &type) {
                return type.name == tokens[i].text;
            });
            if (layout == layouts.end()) continue;
            std::size_t j = i + 1;
            while (j + 1 < tokens.size() && tokens[j].text == ".") {
                const auto field = std::find_if(layout->fields.begin(), layout->fields.end(),
                    [&](const auto &item) { return item.name == tokens[j + 1].text; });
                if (field == layout->fields.end()) break;
                entries.push_back(object({{"kind", json_string("struct")},
                                          {"owner", json_string(layout->name)},
                                          {"name", json_string(field->name)},
                                          {"source", location(tokens[j + 1])}}));
                j += 2;
                if (j < tokens.size() && tokens[j].text == "[") {
                    unsigned depth = 0;
                    do {
                        if (tokens[j].text == "[") ++depth;
                        if (tokens[j].text == "]") --depth;
                        ++j;
                    } while (j < tokens.size() && depth);
                }
                layout = std::find_if(layouts.begin(), layouts.end(), [&](const auto &type) {
                    return type.name == field->type;
                });
                if (layout == layouts.end()) break;
            }
        }
    };
    for (const auto &statement : model.source) {
        for (const auto &operand : statement.operands) visit(operand);
        for (const auto &field : statement.fields) visit(field);
    }
    return array(entries);
}

Json register_entries(const ToolingModel &model) {
    const auto &allocation = model.allocation;
    std::vector<Json> variables, epochs, reservations, conflicts, references;
    for (const auto &v : allocation.variables)
        variables.push_back(object({{"id", number(v.id)}, {"name", json_string(v.declaration.text)},
                                    {"source", location(v.declaration)}, {"width", number(v.width)},
                                    {"fixed", v.fixed < 0 ? "null" : json_string("x" + std::to_string(v.fixed))},
                                    {"scope", number(v.scope)}, {"incoming", boolean(v.incoming)}}));
    for (const auto &e : allocation.epochs)
        epochs.push_back(object({{"id", number(e.id)}, {"variable", number(e.variable)},
                                 {"source", location(e.definition)},
                                 {"register", json_string("x" + std::to_string(e.physical))},
                                 {"firstLiveLine", e.first_line < 0 ? "null" : number(e.first_line)},
                                 {"lastLiveLine", e.last_line < 0 ? "null" : number(e.last_line)}}));
    for (std::size_t scope = 0; scope < allocation.reservations.size(); ++scope) {
        std::vector<Json> resources;
        for (int r : allocation.reservations[scope]) resources.push_back(json_string("x" + std::to_string(r)));
        reservations.push_back(object({{"scope", number(scope)}, {"registers", array(resources)}}));
    }
    for (const auto &[a, b] : allocation.conflicts)
        conflicts.push_back(array({number(a), number(b)}));
    for (const auto &ref : allocation.references)
        references.push_back(object({{"generatedLine", number(ref.generated_line)},
                                     {"variable", number(ref.variable)},
                                     {"epoch", number(ref.epoch)},
                                     {"name", json_string(ref.source.text)},
                                     {"source", location(ref.source)},
                                     {"width", number(ref.width)},
                                     {"register", json_string(std::string(ref.width == 64 ? "x" : "w") +
                                                               std::to_string(ref.physical))},
                                     {"access", json_string(ref.write ? "write" : "read")}}));
    return object({{"solver", json_string(allocation.solver)}, {"class", json_string("AArch64 GPR")},
                   {"states", number(allocation.states)},
                   {"maximumPressure", number(allocation.maximum_pressure)},
                   {"conflictEdges", number(allocation.conflict_edges)},
                   {"conflictsOmitted", number(allocation.conflicts_omitted)},
                   {"searchSteps", number(allocation.search_steps)},
                   {"variables", array(variables)}, {"epochs", array(epochs)},
                   {"reservations", array(reservations)}, {"conflicts", array(conflicts)},
                   {"references", array(references)}});
}

Json lifetime_entries(const ToolingModel &model) {
    std::vector<Json> entries;
    for (const auto &v : model.allocation.variables) {
        std::vector<Json> epochs;
        std::vector<Json> ends;
        for (const auto &e : model.allocation.epochs)
            if (e.variable == v.id) epochs.push_back(number(e.id));
        for (const auto &end : v.ends)
            ends.push_back(object({{"kind", json_string(end.kind)},
                                   {"source", location(end.source)}}));
        entries.push_back(object({{"variable", number(v.id)}, {"name", json_string(v.declaration.text)},
                                  {"declaration", location(v.declaration)},
                                  {"scope", number(v.scope)},
                                  {"valueEpochs", array(epochs)},
                                  {"ends", array(ends)}}));
    }
    return array(entries);
}

Json cfg_entries(const ToolingModel &model) {
    std::vector<Json> entries;
    for (const auto &node : model.allocation.cfg) {
        std::vector<Json> successors;
        for (int target : node.successors) successors.push_back(number(target));
        entries.push_back(object({{"id", number(node.id)}, {"kind", json_string(node.kind)},
                                  {"name", json_string(node.name)}, {"scope", number(node.scope)},
                                  {"source", location(node.source)},
                                  {"successors", array(successors)}}));
    }
    return array(entries);
}

Json macro_entries(const ToolingModel &model) {
    std::vector<Json> definitions, generated;
    for (const auto &s : model.source)
        if (s.kind == Statement::Kind::macro_decl)
            definitions.push_back(object({{"name", json_string(s.name)},
                                          {"source", location(s.head)},
                                          {"parameters", number(s.fields.size())}}));
    for (std::size_t i = 0; i < model.emitted.size(); ++i)
        if (model.emitted[i].head.generated)
            generated.push_back(object({{"generatedLine", number(i + 1)},
                                        {"source", location(model.emitted[i].head)}}));
    return object({{"definitions", array(definitions)}, {"expandedStatements", array(generated)}});
}

Json symbol_entries(const ToolingModel &model) {
    std::vector<Json> entries;
    auto append = [&](std::string_view kind, std::string_view name, const Token &at) {
        entries.push_back(object({{"kind", json_string(kind)}, {"name", json_string(name)},
                                  {"source", location(at)}}));
    };
    for (const auto &v : model.compiletime.constants) append("constant", v.name, v.declaration);
    for (const auto &v : model.compiletime.layouts) append("struct", v.name, v.declaration);
    for (const auto &v : model.compiletime.bit_types) append("bits", v.name, v.declaration);
    for (const auto &v : model.allocation.variables) append("register", v.declaration.text, v.declaration);
    for (const auto &s : model.source)
        if (s.kind == Statement::Kind::macro_decl) append("macro", s.name, s.head);
    for (const auto &s : model.emitted)
        if (s.kind == Statement::Kind::label) append("label", s.name, s.head);
    return array(entries);
}

Json section(const ToolingModel &model, std::string_view name) {
    if (name == "registers") return register_entries(model);
    if (name == "lifetimes") return lifetime_entries(model);
    if (name == "layout") return layout_entries(model);
    if (name == "cfg") return cfg_entries(model);
    if (name == "instructions") return instruction_entries(model);
    if (name == "macros") return macro_entries(model);
    if (name == "symbols") return symbol_entries(model);
    return "null";
}

std::string clean_comment(std::string_view input) {
    std::string result;
    for (unsigned char c : input)
        result += c >= 0x20 && c != 0x7f ? static_cast<char>(c) : ' ';
    return result;
}

std::string source_line(std::string_view path, std::size_t line) {
    std::ifstream input(std::string(path), std::ios::binary);
    std::string text;
    for (std::size_t current = 1; input && current <= line; ++current)
        if (!std::getline(input, text)) return {};
    if (!text.empty() && text.back() == '\r') text.pop_back();
    // A lexer error may be caused by malformed UTF-8 in this very line.
    // Never copy those raw bytes into diagnostics or JSON output.
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) { ++i; continue; }
        const unsigned length = c >= 0xC2 && c <= 0xDF ? 2 :
                                c >= 0xE0 && c <= 0xEF ? 3 :
                                c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        if (!length || i + length > text.size()) return {};
        for (unsigned j = 1; j < length; ++j) {
            const auto d = static_cast<unsigned char>(text[i + j]);
            if ((d & 0xC0) != 0x80 ||
                (j == 1 && ((c == 0xE0 && d < 0xA0) || (c == 0xED && d >= 0xA0) ||
                            (c == 0xF0 && d < 0x90) || (c == 0xF4 && d >= 0x90))))
                return {};
        }
        i += length;
    }
    return text;
}

} // namespace

static std::string_view diagnostic_help(std::string_view code) {
    if (code == "SA_UNKNOWN_REGISTER") return "Declare the register variable with reg u32 or reg u64 before using it. In an included file, declare an extern contract at the top.";
    if (code == "SA_REGISTER_UNINITIALIZED") return "Write a value to this variable on every path before reading it. A declaration alone does not initialize it.";
    if (code == "SA_REGISTER_USE_AFTER_FORGET" || code == "SA_DOUBLE_FORGET") return "A variable cannot be used after forget or after its enclosing scope ends. Move the use earlier or declare a new variable.";
    if (code == "SA_EXTERN_UNRESOLVED" || code == "SA_EXTERN_WIDTH") return "Open and check the root main.sa. Its include site must have an active register variable with the same name and width.";
    if (code == "SA_INCLUDE_OPEN") return "Check the #include path. It is resolved relative to the file containing the directive.";
    if (code == "SA_INCLUDE_CYCLE") return "Remove the include that loads a file already present earlier in this include chain.";
    if (code == "SA_HEADER_INCLUDE") return "A .sah header may include only another .sah header. Move instructions and .sa includes into a .sa source file.";
    if (code == "SA_HEADER_CONTENT") return "Keep only const, struct, bits, assert, SA macro definitions, comments, and .sah includes in a .sah header. Put instructions outside macros and register variables in a .sa file.";
    if (code == "SA_UNDEFINED_LABEL" || code == "SA_SCOPE_SYMBOL") return "Check the label spelling and scope. A branch cannot jump into a nested scope from outside it.";
    if (code == "SA_SCOPE_ENTRY") return "Move the label outside the nested scope or branch from inside that scope.";
    if (code == "SA_UNSUPPORTED_INSTRUCTION" || code == "SA_UNSUPPORTED_FORM") return "Check the instruction spelling, operand widths and immediate range. SA accepts only the AArch64 forms described in docs/index.html.";
    if (code == "SA_OPERAND_COUNT") return "Compare this instruction with a supported example in docs/index.html and check its commas and operands.";
    if (code == "SA_FIXED_CONFLICT" || code == "SA_FIXED_CLOBBER") return "Two live values cannot own the same physical register. Change the fixed binding or end one lifetime with forget.";
    if (code == "SA_ALLOCATION_IMPOSSIBLE" || code == "SA_OPERAND_CONFLICT") return "Reduce values that are live together, remove a reserve, or choose a different fixed register. SA does not insert moves or spills.";
    if (code == "SA_ALLOCATION_BUDGET") return "Allocation analysis reached a limit; this does not prove a physical-register shortage. --allocation-budget raises only the exact-search limit, not the CFG-state limit.";
    if (code == "SA_FLAGS_UNDEFINED" || code == "SA_FLAGS_CLOBBER") return "Produce the named flags with cmp, adds, subs, ands or tst on every incoming path, without replacing NZCV before the branch.";
    if (code == "SA_SYSTEM_REGISTER_NAME") return "Register variable names cannot match AArch64 system register names, regardless of letter case. Choose another name.";
    if (code == "SA_RESERVED_NAME") return "Names beginning with __ belong to linker script symbols. Use another name for an SA variable.";
    if (code == "SA_INVALID_INDENT") return "Use four spaces for each named block level. Braces do not need extra indentation.";
    if (code == "SA_GAS_MACRO_VARIABLE") return "A GAS macro body may use explicit @ registers or variables fixed at file scope. SA cannot allocate a different register per GAS expansion.";
    if (code == "SA_CALL_CONTRACT_REQUIRED") return "Use one direct bl to a label in the same scope, then plain ret in that subroutine. Nested calls and multiple call sites are not supported yet.";
    if (code == "SA_RETURN_ADDRESS_CLOBBER") return "Keep x30 unchanged between bl and ret. Use another physical register for the value.";
    if (code == "SA_CONTROL_FLOW_CONTRACT") return "Indirect br and blr need target contracts that SA does not support yet. Use a direct branch or call.";
    if (code == "SA_CLI") return "Run scoped-asm --help for accepted options and example commands.";
    return {};
}

std::string diagnostic_json(const Diagnostic &d, std::string_view fallback_path) {
    const auto path = d.path.empty() ? fallback_path : std::string_view(d.path);
    std::vector<Json> related;
    for (const auto &item : d.related)
        related.push_back(object({{"message", json_string(item.message)},
                                  {"path", json_string(item.path)},
                                  {"range", object({
                                      {"start", object({{"line", number(item.line)},
                                                         {"column", number(item.column)}})},
                                      {"end", object({{"line", number(item.line)},
                                                       {"column", number(item.column + item.length)}})}
                                  })}}));
    return object({{"schemaVersion", number(1)}, {"diagnostics", array({object({
        {"severity", json_string("error")}, {"code", json_string(d.id)},
        {"message", json_string(d.what())}, {"help", json_string(diagnostic_help(d.id))},
        {"path", json_string(path)},
        {"sourceLine", json_string(source_line(path, d.line))},
        {"range", object({{"start", object({{"line", number(d.line)},
                                                 {"column", number(d.column)}})},
                          {"end", object({{"line", number(d.line)},
                                           {"column", number(d.column + d.length)}})}})},
        {"expansionTrace", json_string(d.expansion_trace)},
        {"expansion", frames(d.expansion_frames)}, {"related", array(related)}
    })})}}) + "\n";
}

std::string diagnostic_text(const Diagnostic &d, std::string_view fallback_path) {
    const auto path = d.path.empty() ? fallback_path : std::string_view(d.path);
    std::string result = std::string(path) + ':' + std::to_string(d.line) + ':' +
        std::to_string(d.column) + ": error [" + d.id + "]: " + d.what() + '\n';
    const auto line = source_line(path, d.line);
    if (!line.empty()) {
        result += "    " + line + '\n';
        result += "    " + std::string(std::min<std::size_t>(d.column - 1, line.size()), ' ') +
                  std::string(std::max<std::size_t>(1, std::min<std::size_t>(d.length, line.size() + 1)), '^') + '\n';
    }
    if (const auto help = diagnostic_help(d.id); !help.empty())
        result += "  help: " + std::string(help) + '\n';
    result += d.expansion_trace;
    if (!d.expansion_trace.empty()) result += '\n';
    for (const auto &item : d.related)
        result += "  note: " + item.message + " at " + item.path + ':' +
                  std::to_string(item.line) + ':' + std::to_string(item.column) + '\n';
    return result;
}

std::string source_map_json(const ToolingModel &model) {
    return object({{"schemaVersion", number(2)}, {"transpiler", json_string("scoped-asm 0.12.2")},
                   {"source", json_string(model.input_path)}, {"output", json_string(model.output_path)},
                   {"target", json_string("aarch64")},
                   {"analysisMode", json_string(model.allocation.cfg.empty() ? "linear" : "cfg")},
                   {"targetEL", model.target_el < 0 ? "null" : number(model.target_el)},
                   {"allocationBudget", number(model.allocation_budget)},
                   {"annotated", boolean(model.annotated)},
                   {"mappings", source_entries(model)}}) + "\n";
}

std::string report_json(const ToolingModel &model, const std::vector<std::string> &sections) {
    std::vector<std::pair<std::string, Json>> report_fields;
    for (const auto &name : sections) report_fields.emplace_back(name, section(model, name));
    return object({{"schemaVersion", number(1)},
                   {"analysisMode", json_string(model.allocation.cfg.empty() ? "linear" : "cfg")},
                   {"reports", object(report_fields)}}) + "\n";
}

std::string semantic_json(const ToolingModel &model) {
    const std::vector<std::string> sections{"registers", "lifetimes", "layout", "cfg",
                                             "instructions", "macros", "symbols"};
    std::vector<std::pair<std::string, Json>> report_fields;
    for (const auto &name : sections) report_fields.emplace_back(name, section(model, name));
    return object({{"schemaVersion", number(2)}, {"transpiler", json_string("scoped-asm 0.12.2")},
                   {"target", json_string("aarch64")},
                   {"analysisMode", json_string(model.allocation.cfg.empty() ? "linear" : "cfg")},
                   {"targetEL", model.target_el < 0 ? "null" : number(model.target_el)},
                   {"allocationBudget", number(model.allocation_budget)},
                   {"annotated", boolean(model.annotated)},
                   {"input", json_string(model.input_path)}, {"output", json_string(model.output_path)},
                   {"reports", object(report_fields)},
                   {"bitTypes", bit_type_entries(model)},
                   {"fieldReferences", field_references(model)},
                   {"sourceMap", source_entries(model)}}) + "\n";
}

std::string report_text(const ToolingModel &model, const std::vector<std::string> &sections,
                        std::string_view legacy_register_report) {
    std::ostringstream out;
    for (const auto &name : sections) {
        if (name == "registers") {
            out << (legacy_register_report.empty() ? "SA register allocation\nepochs=0\n" : legacy_register_report);
        } else if (name == "layout") {
            for (const auto &layout : model.compiletime.layouts) {
                out << "struct " << layout.name << " size=" << layout.size
                    << " alignment=" << layout.alignment << '\n';
                for (const auto &field : layout.fields)
                    out << "  " << field.name << " offset=" << field.offset
                        << " size=" << field.size << " alignment=" << field.alignment << '\n';
            }
        } else if (name == "lifetimes") {
            for (const auto &v : model.allocation.variables)
                out << "variable " << v.id << ' ' << v.declaration.text
                    << " declared=" << v.declaration.path << ':' << v.declaration.line
                    << " scope=" << v.scope << '\n';
            for (const auto &v : model.allocation.variables)
                for (const auto &end : v.ends)
                    out << "end " << v.id << ' ' << end.kind << ' '
                        << end.source.path << ':' << end.source.line << '\n';
            for (const auto &e : model.allocation.epochs)
                out << "epoch " << e.id << " variable=" << e.variable << " @x"
                    << e.physical << " live_lines=" << e.first_line << '-'
                    << e.last_line << '\n';
        } else if (name == "cfg") {
            for (const auto &node : model.allocation.cfg) {
                out << "node " << node.id << " scope=" << node.scope
                    << ' ' << node.kind << ' ' << node.name << " ->";
                for (int target : node.successors) out << ' ' << target;
                out << '\n';
            }
        } else if (name == "instructions") {
            for (std::size_t i = 0; i < model.emitted.size(); ++i)
                out << i + 1 << ' ' << model.emitted[i].head.path << ':'
                    << model.emitted[i].head.line << ' ' << render(model.emitted[i]);
        } else if (name == "macros") {
            for (const auto &s : model.source)
                if (s.kind == Statement::Kind::macro_decl)
                    out << "macro " << s.name << ' ' << s.head.path << ':' << s.head.line << '\n';
            for (std::size_t i = 0; i < model.emitted.size(); ++i)
                if (model.emitted[i].head.generated)
                    out << "expanded line=" << i + 1 << ' ' << model.emitted[i].head.path
                        << ':' << model.emitted[i].head.line << '\n';
        } else if (name == "symbols") {
            for (const auto &v : model.compiletime.constants)
                out << "constant " << v.name << '=' << v.value << '\n';
            for (const auto &v : model.compiletime.layouts)
                out << "struct " << v.name << '\n';
            for (const auto &v : model.compiletime.bit_types)
                out << "bits " << v.name << " width=" << v.width << '\n';
            for (const auto &v : model.allocation.variables)
                out << "register " << v.declaration.text << '\n';
            for (const auto &s : model.emitted)
                if (s.kind == Statement::Kind::label) out << "label " << s.name << '\n';
        }
    }
    return out.str();
}

std::string render_annotated(const Statement &statement) {
    if (statement.kind == Statement::Kind::gas_raw) return render(statement);
    std::string gas = render(statement);
    gas.pop_back();
    gas += " // " + clean_comment(statement.head.path) + ':' +
           std::to_string(statement.head.line) + ':' + std::to_string(statement.head.column);
    if (statement.head.generated) gas += " expanded";
    return gas + '\n';
}

} // namespace sa
