#include "sa/gas_macros.hpp"
#include "sa/system_names.hpp"

#include <cctype>
#include <charconv>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace sa {
namespace {

bool initial(unsigned char c) { return std::isalpha(c) || c == '_'; }
bool later(unsigned char c) { return std::isalnum(c) || c == '_'; }

bool physical_name(std::string_view name) {
    if (name == "sp" || name == "wsp" || name == "xzr" || name == "wzr" ||
        system_register_name(name)) return true;
    if (name.size() < 2 || (name[0] != 'x' && name[0] != 'w')) return false;
    unsigned index = 31;
    const auto digits = name.substr(1);
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
    return error == std::errc{} && end == digits.data() + digits.size() &&
           index <= 30 && (digits.size() == 1 || digits[0] != '0');
}

bool directive(std::string_view line, std::string_view name) {
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string_view::npos) return false;
    line.remove_prefix(first);
    return line.starts_with(name) &&
           (line.size() == name.size() || line[name.size()] == ' ' || line[name.size()] == '\t');
}

struct Binding { int width; int fixed; bool ambiguous = false; };

void substitute(Statement &statement, const std::map<std::string, Binding> &bindings) {
    const std::string &source = statement.raw_gas;
    std::string output;
    output.reserve(source.size());
    bool quoted = false;
    for (std::size_t i = 0; i < source.size();) {
        const char c = source[i];
        if (!quoted && c == '/' && i + 1 < source.size() && source[i + 1] == '/') {
            output.append(source.substr(i));
            break;
        }
        if (c == '"') { quoted = !quoted; output += c; ++i; continue; }
        if (quoted && c == '\\' && i + 1 < source.size()) {
            output.append(source.substr(i, 2)); i += 2; continue;
        }
        if (!quoted && c == '@' && i + 1 < source.size() &&
            initial(static_cast<unsigned char>(source[i + 1]))) {
            std::size_t end = i + 2;
            while (end < source.size() && later(static_cast<unsigned char>(source[end]))) ++end;
            const auto name = source.substr(i + 1, end - i - 1);
            if (physical_name(name)) {
                output += name;
                i = end;
                continue;
            }
        }
        if (!quoted && initial(static_cast<unsigned char>(c))) {
            const auto start = i++;
            while (i < source.size() && later(static_cast<unsigned char>(source[i]))) ++i;
            const auto name = source.substr(start, i - start);
            const auto binding = bindings.find(name);
            if (binding == bindings.end() || (start > 0 &&
                (source[start - 1] == '\\' || source[start - 1] == '.'))) {
                output += name;
                continue;
            }
            Token at = statement.head;
            at.column = start + 1;
            at.text = name;
            if (binding->second.ambiguous || binding->second.fixed < 0)
                fail(at, "SA_GAS_MACRO_VARIABLE",
                     "GAS macro may use only an unambiguous file-scope fixed register variable");
            output += (binding->second.width == 64 ? 'x' : 'w');
            output += std::to_string(binding->second.fixed);
        } else {
            output += c;
            ++i;
        }
    }
    statement.raw_gas = std::move(output);
}

} // namespace

void promote_gas_macro_calls(std::vector<Statement> &statements) {
    std::set<std::string> names;
    for (const auto &statement : statements) {
        if (statement.kind != Statement::Kind::gas_raw ||
            !directive(statement.raw_gas, ".macro")) continue;
        if (!names.insert(statement.name).second)
            fail(statement.head, "SA_GAS_MACRO_REDECLARED", "duplicate GAS macro '" + statement.name + "'");
    }
    for (auto &statement : statements) {
        if (statement.kind != Statement::Kind::instruction || !names.contains(statement.name)) continue;
        if (statement.flags_definition || statement.flags_consumer)
            fail(statement.head, "SA_GAS_MACRO_SYNTAX", "GAS macro invocation cannot use SA flags tokens");
        statement.raw_gas = render(statement);
        statement.kind = Statement::Kind::gas_raw;
    }
}

void bind_gas_macros(std::vector<Statement> &statements, const AllocationInfo &allocation) {
    std::map<std::string, Binding> bindings;
    for (const auto &variable : allocation.variables) {
        const auto [it, added] = bindings.emplace(variable.declaration.text,
            Binding{variable.width, variable.scope == 0 ? variable.fixed : -1});
        if (!added) it->second.ambiguous = true;
    }
    unsigned depth = 0;
    for (auto &statement : statements) {
        if (statement.kind != Statement::Kind::gas_raw) continue;
        if (directive(statement.raw_gas, ".macro")) { ++depth; continue; }
        if (directive(statement.raw_gas, ".endm")) {
            if (depth) --depth;
            continue;
        }
        if (depth || !statement.name.empty()) substitute(statement, bindings);
    }
}

} // namespace sa
