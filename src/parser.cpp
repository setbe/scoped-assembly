#include "sa/parser.hpp"

#include <cctype>
#include <set>
#include <string_view>
#include <utility>

namespace sa {

static std::size_t layout(const Token &token) {
    return token.layout_column ? token.layout_column : token.column;
}

static std::string_view stripped(std::string_view line) {
    const auto first = line.find_first_not_of(" \t");
    return first == std::string_view::npos ? std::string_view{} : line.substr(first);
}

static bool raw_directive(std::string_view line, std::string_view name) {
    line = stripped(line);
    return line.starts_with(name) &&
           (line.size() == name.size() || line[name.size()] == ' ' || line[name.size()] == '\t');
}

static std::string gas_macro_name(const Token &line) {
    auto text = stripped(line.text);
    text.remove_prefix(6); // ".macro"
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        fail(line, "SA_GAS_MACRO_SYNTAX", "expected GAS macro name after .macro");
    text.remove_prefix(first);
    if (!(std::isalpha(static_cast<unsigned char>(text[0])) || text[0] == '_'))
        fail(line, "SA_GAS_MACRO_SYNTAX", "invalid GAS macro name");
    std::size_t end = 1;
    while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_')) ++end;
    if (end < text.size() && text[end] != ' ' && text[end] != '\t' && text[end] != ',')
        fail(line, "SA_GAS_MACRO_SYNTAX", "invalid GAS macro name");
    return std::string(text.substr(0, end));
}

static std::vector<Operand> split_operands(const std::vector<Token> &tokens,
                                           std::size_t start) {
    std::vector<Operand> result;
    if (start == tokens.size()) return result;
    Operand current;
    unsigned depth = 0;
    for (std::size_t i = start; i < tokens.size(); ++i) {
        const auto &t = tokens[i];
        if (t.text == "[" || t.text == "(") ++depth;
        if (t.text == "]" || t.text == ")") {
            if (depth == 0) fail(t, "SA_SYNTAX", "unmatched closing delimiter");
            --depth;
        }
        if (t.text == "," && depth == 0) {
            if (current.empty()) fail(t, "SA_SYNTAX", "empty operand");
            result.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(t);
        }
    }
    if (depth) fail(tokens.back(), "SA_SYNTAX", "unclosed delimiter");
    if (current.empty()) fail(tokens.back(), "SA_SYNTAX", "trailing comma");
    result.push_back(std::move(current));
    return result;
}

std::vector<Statement> parse(const std::vector<Token> &tokens) {
    std::vector<Statement> statements;
    struct Scope { std::string name; std::size_t column; bool braced; };
    std::vector<Scope> scopes;
    std::size_t block_number = 0;
    std::size_t cursor = 0;
    auto take_line = [&]() {
        std::vector<Token> line;
        while (cursor < tokens.size() && tokens[cursor].text != "\n")
            line.push_back(tokens[cursor++]);
        if (cursor < tokens.size()) ++cursor;
        return line;
    };
    auto peek_line = [&]() {
        std::size_t saved = cursor;
        auto line = take_line();
        cursor = saved;
        return line;
    };
    auto indented_body = [&](std::size_t column) {
        std::vector<Token> body;
        unsigned braces = 0;
        while (cursor < tokens.size()) {
            auto line = peek_line();
            if (!line.empty() && braces == 0 && layout(line[0]) <= column) break;
            line = take_line();
            if (!line.empty()) {
                if (line[0].text == "{") ++braces;
                if (line[0].text == "}" && braces) --braces;
                body.insert(body.end(), line.begin(), line.end());
            }
            body.push_back({TokenKind::punctuation, "\n", line.empty() ? 1 : line.back().line,
                            line.empty() ? 1 : line.back().column, line.empty() ? "" : line.back().path});
        }
        return body;
    };
    while (cursor < tokens.size()) {
        std::vector<Token> line = take_line();
        if (line.empty()) continue;
        if (line.size() == 1 && line[0].kind == TokenKind::gas_raw) {
            std::string name;
            if (raw_directive(line[0].text, ".macro")) {
                name = gas_macro_name(line[0]);
            }
            else if (raw_directive(line[0].text, ".endm")) name = ".endm";
            Statement statement{Statement::Kind::gas_raw, line[0], std::move(name), {}, {}};
            statement.raw_gas = line[0].text;
            statements.push_back(std::move(statement));
            continue;
        }
        // A trailing comma continues an operand list on the next more-indented line.
        while (line.back().text == ",") {
            if (cursor >= tokens.size()) fail(line.back(), "SA_SYNTAX", "missing continuation line");
            std::vector<Token> next;
            while (cursor < tokens.size() && tokens[cursor].text != "\n")
                next.push_back(tokens[cursor++]);
            if (cursor < tokens.size()) ++cursor;
            if (next.empty() || layout(next.front()) <= layout(line.front()))
                fail(line.back(), "SA_SYNTAX", "continuation must be indented");
            line.insert(line.end(), next.begin(), next.end());
        }
        if (line[0].text == "END") {
            if (scopes.empty() || scopes.back().braced || line.size() != 2 ||
                line[1].text != scopes.back().name || layout(line[0]) != scopes.back().column)
                fail(line[0], "SA_SYNTAX", "unexpected scope END");
            statements.push_back({Statement::Kind::scope_end, line[0], scopes.back().name, {}, {}});
            scopes.pop_back();
            continue;
        }
        if (line[0].text == "}") {
            if (line.size() != 1 || scopes.empty() || !scopes.back().braced)
                fail(line[0], "SA_SYNTAX", "unexpected closing brace");
            statements.push_back({Statement::Kind::scope_end, line[0], scopes.back().name, {}, {}});
            scopes.pop_back();
            continue;
        }
        if (!scopes.empty() && !scopes.back().braced &&
            layout(line[0]) != scopes.back().column + 4)
            fail(line[0], "SA_SYNTAX", "scope member must be indented four spaces");
        if (line[0].text == "{") {
            if (line.size() != 1) fail(line[0], "SA_SYNTAX", "opening brace must be on its own line");
            const std::string name = "$block" + std::to_string(++block_number);
            statements.push_back({Statement::Kind::scope_begin, line[0], name, {}, {}});
            scopes.push_back({name, layout(line[0]), true});
            continue;
        }
        if (line[0].text == "scope") {
            if (line.size() != 3 || line[1].kind != TokenKind::identifier || line[2].text != ":")
                fail(line[0], "SA_SYNTAX", "expected 'scope name:'");
            statements.push_back({Statement::Kind::scope_begin, line[0], line[1].text, {}, {}});
            scopes.push_back({line[1].text, layout(line[0]), false});
            continue;
        }
        if (line[0].text == "macro") {
            if (line.size() < 5 || line[1].kind != TokenKind::identifier ||
                line[2].text != "(" || line[line.size() - 2].text != ")" ||
                line.back().text != ":")
                fail(line[0], "SA_MACRO_SYNTAX", "expected 'macro name(parameters):'");
            if (line[line.size() - 3].text == ",")
                fail(line[line.size() - 3], "SA_MACRO_SYNTAX", "trailing macro parameter comma");
            Statement decl{Statement::Kind::macro_decl, line[0], line[1].text, {}, {}};
            for (std::size_t p = 3; p + 2 < line.size(); ++p) {
                if (line[p].kind != TokenKind::identifier)
                    fail(line[p], "SA_MACRO_SYNTAX", "expected parameter name");
                decl.fields.push_back({line[p]});
                if (p + 3 < line.size()) {
                    if (line[++p].text != ",")
                        fail(line[p], "SA_MACRO_SYNTAX", "expected comma between parameters");
                }
            }
            std::vector<Token> body;
            bool closed = false;
            unsigned braces = 0;
            while (cursor < tokens.size()) {
                auto part = take_line();
                if (braces == 0 && part.size() == 2 && part[0].text == "END" &&
                    part[1].text == decl.name && layout(part[0]) == layout(line[0])) {
                    closed = true; break;
                }
                if (!part.empty() && braces == 0 && layout(part[0]) < layout(line[0]) + 4)
                    fail(part[0], "SA_MACRO_SYNTAX", "macro body must be indented four spaces");
                if (!part.empty()) {
                    if (part[0].text == "{") ++braces;
                    if (part[0].text == "}" && braces) --braces;
                }
                body.insert(body.end(), part.begin(), part.end());
                body.push_back({TokenKind::punctuation, "\n", part.empty() ? 1 : part.back().line,
                                part.empty() ? 1 : part.back().column, part.empty() ? "" : part.back().path});
            }
            if (!closed) fail(line[0], "SA_MACRO_SYNTAX", "missing END " + decl.name);
            decl.body = parse(body);
            statements.push_back(std::move(decl));
            continue;
        }
        if (line[0].text == "enable") {
            if (line.size() < 4 || line[1].text != "if" || line.back().text != ":")
                fail(line[0], "SA_CONDITIONAL_SYNTAX", "expected 'enable if expression:'");
            Statement decl{Statement::Kind::enable_if, line[0], "enable",
                           {Operand(line.begin() + 2, line.end() - 1)}, {}};
            auto body = indented_body(layout(line[0]));
            if (body.empty()) fail(line[0], "SA_CONDITIONAL_SYNTAX", "empty conditional body");
            decl.body = parse(body);
            auto next = peek_line();
            if (next.size() == 2 && next[0].text == "else" && next[1].text == ":" &&
                layout(next[0]) == layout(line[0])) {
                take_line();
                auto alternative = indented_body(layout(line[0]));
                if (alternative.empty()) fail(next[0], "SA_CONDITIONAL_SYNTAX", "empty else body");
                decl.alternative = parse(alternative);
            }
            statements.push_back(std::move(decl));
            continue;
        }
        if (line[0].text == "repeat") {
            if (line.size() < 8 || line[1].kind != TokenKind::identifier ||
                line[2].text != "in" || line.back().text != ":")
                fail(line[0], "SA_REPEAT_SYNTAX", "expected 'repeat name in start..end:'");
            std::size_t range = 0;
            for (std::size_t p = 3; p + 1 < line.size() - 1; ++p)
                if (line[p].text == "." && line[p + 1].text == ".") { range = p; break; }
            if (range <= 3 || range + 2 >= line.size() - 1)
                fail(line[0], "SA_REPEAT_SYNTAX", "repeat range must be start..end");
            Statement decl{Statement::Kind::repeat_decl, line[0], line[1].text,
                           {Operand(line.begin() + 3, line.begin() + range),
                            Operand(line.begin() + range + 2, line.end() - 1)}, {}};
            auto body = indented_body(layout(line[0]));
            if (body.empty()) fail(line[0], "SA_REPEAT_SYNTAX", "empty repeat body");
            decl.body = parse(body);
            statements.push_back(std::move(decl));
            continue;
        }
        if (line[0].kind == TokenKind::identifier && line.size() >= 2 && line[1].text == ":" &&
            line[1].column == line[0].column + line[0].text.size()) {
            statements.push_back({Statement::Kind::label, line[0], line[0].text, {}, {}});
            if (line.size() == 2) continue;
            line.erase(line.begin(), line.begin() + 2);
            if (line[0].text != ".")
                fail(line[0], "SA_SYNTAX",
                     "only a GAS directive may follow a label on the same line; otherwise use a new line");
        }
        if (line[0].text == "extern") {
            if (line.size() != 3 || (line[1].text != "u32" && line[1].text != "u64") ||
                line[2].kind != TokenKind::identifier)
                fail(line[0], "SA_EXTERN_DECL", "expected 'extern u32|u64 name'");
            statements.push_back({Statement::Kind::extern_decl, line[0], line[2].text,
                                  {Operand(line.begin() + 1, line.end())}, {}});
            continue;
        }
        if (line[0].text == "const" || line[0].text == "assert") {
            if (line.size() == 1) fail(line[0], "SA_SYNTAX", "missing compile-time expression");
            const auto kind = line[0].text == "const" ? Statement::Kind::const_decl
                                                       : Statement::Kind::assert_decl;
            statements.push_back({kind, line[0], line[0].text,
                                  {Operand(line.begin() + 1, line.end())}, {}});
            continue;
        }
        if (line[0].text == "struct" || line[0].text == "entry" || line[0].text == "bits") {
            const bool entry = line[0].text == "entry";
            const bool bits = line[0].text == "bits";
            if (line.size() < 3 || line[1].kind != TokenKind::identifier || line.back().text != ":")
                fail(line[0], "SA_SYNTAX", entry ? "expected 'entry name:'" : bits ?
                     "expected 'bits name : u8|u16|u32|u64:'" : "expected 'struct name:'");
            if (entry && line.size() != 3)
                fail(line[0], "SA_SYNTAX", "entry header accepts only a name");
            if (bits && (line.size() != 5 || line[2].text != ":" ||
                         (line[3].text != "u8" && line[3].text != "u16" &&
                          line[3].text != "u32" && line[3].text != "u64")))
                fail(line[0], "SA_BITS_SYNTAX", "expected 'bits name : u8|u16|u32|u64:'");
            Statement decl{entry ? Statement::Kind::entry_decl : bits ? Statement::Kind::bits_decl : Statement::Kind::struct_decl,
                           line[0], line[1].text,
                           {Operand(line.begin() + 2, line.end() - 1)}, {}};
            bool closed = false;
            while (cursor < tokens.size()) {
                std::vector<Token> field;
                while (cursor < tokens.size() && tokens[cursor].text != "\n")
                    field.push_back(tokens[cursor++]);
                if (cursor < tokens.size()) ++cursor;
                if (field.empty()) continue;
                if (field.size() == 2 && field[0].text == "END" && field[1].text == decl.name &&
                    layout(field[0]) == layout(line[0])) {
                    closed = true; break;
                }
                if (layout(field.front()) != layout(line[0]) + 4)
                    fail(field.front(), "SA_SYNTAX", "block member must be indented four spaces");
                decl.fields.push_back(std::move(field));
            }
            if (!closed) fail(line[0], "SA_SYNTAX", "missing matching END " + decl.name);
            statements.push_back(std::move(decl));
            continue;
        }
        std::size_t start = 1;
        if (line[0].text == ".") {
            if (line.size() < 2 || line[1].kind != TokenKind::identifier)
                fail(line[0], "SA_SYNTAX", "expected directive name");
            statements.push_back({Statement::Kind::directive, line[0],
                                  "." + line[1].text, split_operands(line, 2), {}});
        } else if (line[0].kind == TokenKind::identifier) {
            std::string name = line[0].text;
            if (line.size() >= 3 && line[1].text == "." &&
                line[2].kind == TokenKind::identifier) {
                name += "." + line[2].text;
                start = 3;
            }
            std::optional<Token> flags_definition;
            if (name != "rename" && line.size() >= start + 3 &&
                line[line.size() - 3].text == "-" &&
                line[line.size() - 2].text == ">" &&
                line.back().kind == TokenKind::identifier) {
                flags_definition = line.back();
                line.resize(line.size() - 3);
            }
            auto operands = split_operands(line, start);
            std::optional<Token> flags_consumer;
            if (name.starts_with("b.") && operands.size() == 2 &&
                operands[0].size() == 1 && operands[0][0].kind == TokenKind::identifier) {
                flags_consumer = operands[0][0];
                operands.erase(operands.begin());
            }
            Statement statement{Statement::Kind::instruction, line[0],
                                std::move(name), std::move(operands), {}};
            statement.flags_definition = std::move(flags_definition);
            statement.flags_consumer = std::move(flags_consumer);
            statements.push_back(std::move(statement));
        } else {
            fail(line[0], "SA_SYNTAX", "expected instruction, directive, or label");
        }
    }
    if (!scopes.empty())
        fail(tokens.back(), "SA_SYNTAX", scopes.back().braced ? "missing matching }" :
             "missing matching END " + scopes.back().name);
    std::set<std::string> gas_macros;
    for (const auto &statement : statements)
        if (statement.kind == Statement::Kind::gas_raw && !statement.name.empty() &&
            statement.name != ".endm" && !gas_macros.insert(statement.name).second)
            fail(statement.head, "SA_GAS_MACRO_REDECLARED", "duplicate GAS macro '" + statement.name + "'");
    for (auto &statement : statements) {
        if (statement.kind == Statement::Kind::macro_decl && gas_macros.contains(statement.name))
            fail(statement.head, "SA_GAS_MACRO_REDECLARED", "SA and GAS macros cannot share a name");
    }
    return statements;
}

static std::string render_operand(const Operand &operand) {
    std::string out;
    for (const auto &t : operand) {
        const auto &s = t.text;
        if (s == ",") { out += ", "; continue; }
        if (s == "[" || s == "]" || s == "#" || s == "!" || s == "." || s == "%" || s == "+" || s == "-") {
            out += s; continue;
        }
        if (!out.empty() && out.back() != '[' && out.back() != '#' &&
            out.back() != '.' && out.back() != '%' && out.back() != '+' &&
            out.back() != '-' && out.back() != ' ')
            out += ' ';
        out += t.kind == TokenKind::reg ? s.substr(1) : s;
    }
    return out;
}

std::string render(const Statement &statement) {
    if (statement.kind == Statement::Kind::gas_raw)
        return statement.raw_gas.ends_with('\n') ? statement.raw_gas : statement.raw_gas + '\n';
    if (statement.kind == Statement::Kind::label) return statement.name + ":\n";
    if (statement.kind != Statement::Kind::instruction &&
        statement.kind != Statement::Kind::directive)
        fail(statement.head, "SA_INTERNAL", "compile-time declaration reached GAS emitter");
    std::string out = statement.kind == Statement::Kind::instruction ? "    " : "";
    out += statement.name;
    if (!statement.operands.empty()) out += ' ';
    for (std::size_t i = 0; i < statement.operands.size(); ++i) {
        if (i) out += ", ";
        out += render_operand(statement.operands[i]);
    }
    return out + "\n";
}

} // namespace sa
