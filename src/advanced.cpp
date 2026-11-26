#include "sa/advanced.hpp"
#include "sa/compiletime.hpp"
#include "sa/system_names.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>

namespace sa {
namespace {

using Big = boost::multiprecision::cpp_int;
using Replacement = std::map<std::string, Operand>;

bool declaration(const Statement &s) {
    return s.kind == Statement::Kind::const_decl ||
           s.kind == Statement::Kind::struct_decl ||
           s.kind == Statement::Kind::bits_decl;
}

using SourceKey = std::tuple<std::string, std::size_t, std::size_t, int>;
SourceKey key(const Statement &s) {
    return {s.head.path, s.head.line, s.head.column, static_cast<int>(s.kind)};
}

void transform_tokens(Operand &tokens, const Replacement &replacements,
                      const std::string &trace, bool generated,
                      const std::vector<ExpansionFrame> &frames) {
    Operand result;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const Token &token = tokens[i];
        const bool field = i > 0 && tokens[i - 1].text == ".";
        auto found = token.kind == TokenKind::identifier && !field
            ? replacements.find(token.text) : replacements.end();
        if (found != replacements.end()) {
            for (auto replacement : found->second) {
                if (!trace.empty()) {
                    replacement.path = token.path;
                    replacement.line = token.line;
                    replacement.column = token.column;
                    replacement.layout_column = token.layout_column;
                }
                replacement.generated = generated || replacement.generated;
                replacement.expansion_trace += trace;
                replacement.expansion_frames = frames;
                result.push_back(std::move(replacement));
            }
        } else {
            Token copy = token;
            copy.generated = generated || copy.generated;
            copy.expansion_trace += trace;
            copy.expansion_frames = frames;
            result.push_back(std::move(copy));
        }
    }
    tokens = std::move(result);
}

void transform(Statement &s, const Replacement &replacements,
               const std::string &trace, bool generated,
               const std::vector<ExpansionFrame> &frames) {
    if (s.kind == Statement::Kind::label || s.kind == Statement::Kind::scope_begin ||
        s.kind == Statement::Kind::scope_end || s.kind == Statement::Kind::bits_decl ||
        s.kind == Statement::Kind::struct_decl || s.kind == Statement::Kind::entry_decl ||
        s.kind == Statement::Kind::repeat_decl) {
        auto found = replacements.find(s.name);
        if (found != replacements.end() && found->second.size() == 1)
            s.name = found->second[0].text;
    }
    s.head.generated = generated || s.head.generated;
    s.head.expansion_trace += trace;
    s.head.expansion_frames = frames;
    for (auto &operand : s.operands) transform_tokens(operand, replacements, trace, generated, frames);
    for (auto &field : s.fields) {
        std::optional<Token> member_name;
        if (!trace.empty() && !field.empty() &&
            (s.kind == Statement::Kind::bits_decl || s.kind == Statement::Kind::struct_decl)) {
            member_name = field[0];
            member_name->generated = generated || member_name->generated;
            member_name->expansion_trace += trace;
            member_name->expansion_frames = frames;
        }
        transform_tokens(field, replacements, trace, generated, frames);
        if (member_name) field[0] = *member_name;
    }
    if (s.flags_definition) {
        Operand tokens{*s.flags_definition};
        transform_tokens(tokens, replacements, trace, generated, frames);
        if (tokens.size() == 1) s.flags_definition = tokens[0];
    }
    if (s.flags_consumer) {
        Operand tokens{*s.flags_consumer};
        transform_tokens(tokens, replacements, trace, generated, frames);
        if (tokens.size() == 1) s.flags_consumer = tokens[0];
    }
    for (auto &child : s.body) transform(child, replacements, trace, generated, frames);
    for (auto &child : s.alternative) transform(child, replacements, trace, generated, frames);
}

void collect_local(const std::vector<Statement> &body, std::set<std::string> &names) {
    for (const auto &s : body) {
        if (s.kind == Statement::Kind::label || s.kind == Statement::Kind::bits_decl ||
            s.kind == Statement::Kind::struct_decl ||
            s.kind == Statement::Kind::repeat_decl ||
            (s.kind == Statement::Kind::scope_begin && !s.name.starts_with("$block")))
            names.insert(s.name);
        if (s.kind == Statement::Kind::instruction && s.name == "reg" &&
            s.operands.size() == 1 && s.operands[0].size() >= 2)
            names.insert(s.operands[0][1].text);
        if (s.kind == Statement::Kind::const_decl && !s.operands.empty()) {
            const auto &op = s.operands[0];
            const std::size_t i = !op.empty() && (op[0].text == "u8" || op[0].text == "u16" ||
                                                  op[0].text == "u32" || op[0].text == "u64") ? 1 : 0;
            if (i < op.size()) names.insert(op[i].text);
        }
        if (s.flags_definition) names.insert(s.flags_definition->text);
        collect_local(s.body, names);
        collect_local(s.alternative, names);
    }
}

void validate_authored_names(const std::vector<Statement> &body) {
    for (const auto &s : body) {
        if (s.kind == Statement::Kind::instruction && s.name == "reg" &&
            s.operands.size() == 1 && s.operands[0].size() >= 2) {
            const auto &name = s.operands[0][1];
            if (name.text.starts_with("__") && !name.internal_name)
                fail(name, "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
            check_register_variable_name(name);
        }
        if (s.kind == Statement::Kind::instruction && s.name == "rename" &&
            s.operands.size() == 1 && s.operands[0].size() == 4) {
            const auto &name = s.operands[0][3];
            if (name.text.starts_with("__") && !name.internal_name)
                fail(name, "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
            check_register_variable_name(name);
        }
        if (s.kind == Statement::Kind::const_decl && !s.operands.empty()) {
            const auto &op = s.operands[0];
            const std::size_t i = !op.empty() && (op[0].text == "u8" || op[0].text == "u16" ||
                                                  op[0].text == "u32" || op[0].text == "u64") ? 1 : 0;
            if (i < op.size() && op[i].text.starts_with("__") && !op[i].internal_name)
                fail(op[i], "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
        }
        validate_authored_names(s.body);
        validate_authored_names(s.alternative);
    }
}

std::vector<Operand> arguments(const Statement &s) {
    if (s.operands.size() != 1 || s.operands[0].size() < 2 ||
        s.operands[0].front().text != "(" || s.operands[0].back().text != ")")
        fail(s.head, "SA_MACRO_CALL", "macro invocation requires parentheses");
    const auto &tokens = s.operands[0];
    std::vector<Operand> result;
    Operand current;
    unsigned depth = 0;
    for (std::size_t i = 1; i + 1 < tokens.size(); ++i) {
        const auto &token = tokens[i];
        if (token.text == "(" || token.text == "[") ++depth;
        if (token.text == ")" || token.text == "]") {
            if (!depth) fail(token, "SA_MACRO_CALL", "unmatched macro argument delimiter");
            --depth;
        }
        if (token.text == "," && depth == 0) {
            if (current.empty()) fail(token, "SA_MACRO_CALL", "empty macro argument");
            result.push_back(std::move(current)); current.clear();
        } else current.push_back(token);
    }
    if (depth) fail(s.head, "SA_MACRO_CALL", "unclosed macro argument");
    if (!current.empty()) result.push_back(std::move(current));
    else if (!result.empty()) fail(s.head, "SA_MACRO_CALL", "trailing macro argument comma");
    return result;
}

class Expander {
public:
    explicit Expander(const std::vector<Statement> &input) {
        int lexical_depth = 0;
        for (const auto &s : input) {
            if (s.kind == Statement::Kind::scope_begin) ++lexical_depth;
            if (s.kind == Statement::Kind::scope_end) --lexical_depth;
            if (s.kind == Statement::Kind::macro_decl) {
                validate_authored_names(s.body);
                if (lexical_depth != 0)
                    fail(s.head, "SA_MACRO_SYNTAX", "macro definitions must be at file scope");
                if (!macros_.emplace(s.name, s).second)
                    fail(s.head, "SA_MACRO_REDECLARED", "duplicate macro '" + s.name + "'");
                std::set<std::string> parameters;
                for (const auto &field : s.fields) {
                    const auto &formal = field[0];
                    if (!parameters.insert(formal.text).second)
                        fail(formal, "SA_MACRO_SYNTAX", "duplicate macro parameter");
                    if (formal.text.starts_with("__"))
                        fail(formal, "SA_RESERVED_NAME", "macro parameters cannot use the linker-symbol namespace");
                }
            }
            if (declaration(s)) {
                globals_.push_back(s);
                global_keys_.insert(key(s));
            }
        }
    }

    std::vector<Statement> run(const std::vector<Statement> &input) {
        expand(input, true);
        return std::move(output_);
    }

private:
    std::map<std::string, Statement> macros_;
    std::vector<Statement> globals_;
    std::vector<Statement> extras_;
    std::set<SourceKey> global_keys_;
    std::vector<Statement> output_;
    std::vector<std::string> stack_;
    std::size_t generation_ = 0;
    std::size_t expansion_depth_ = 0;

    void emit(Statement s) {
        if (output_.size() >= 100000)
            fail(s.head, "SA_EXPANSION_BUDGET", "expanded program exceeds 100000 statements");
        if (declaration(s) && (s.head.generated || !global_keys_.contains(key(s))))
            extras_.push_back(s);
        output_.push_back(std::move(s));
    }

    Big evaluate(const Operand &expression) {
        std::vector<Statement> environment = globals_;
        environment.insert(environment.end(), extras_.begin(), extras_.end());
        return evaluate_compiletime_expression(environment, expression);
    }

    Replacement locals(const std::vector<Statement> &body,
                       const std::set<std::string> &parameters, std::size_t id,
                       const Token &at) {
        std::set<std::string> names;
        collect_local(body, names);
        Replacement replacements;
        for (const auto &name : names) {
            if (parameters.contains(name))
                fail(at, "SA_MACRO_HYGIENE", "macro parameter is also declared locally: '" + name + "'");
            Token generated = at;
            generated.kind = TokenKind::identifier;
            generated.text = "__sa_macro_" + std::to_string(id) + "_" + name;
            generated.generated = true;
            generated.internal_name = true;
            replacements.emplace(name, Operand{std::move(generated)});
        }
        return replacements;
    }

    void scoped(std::vector<Statement> body, const Token &at,
                const Replacement &parameters, const std::set<std::string> &names,
                const std::string &trace, const ExpansionFrame &frame) {
        validate_authored_names(body);
        const std::size_t id = ++generation_;
        const auto local = locals(body, names, id, at);
        auto frames = at.expansion_frames;
        frames.push_back(frame);
        for (auto &s : body) {
            transform(s, local, trace, true, frames);
            transform(s, parameters, "", true, frames);
        }
        const std::string scope = "$blockm" + std::to_string(id);
        emit({Statement::Kind::scope_begin, at, scope, {}, {}});
        expand(body);
        emit({Statement::Kind::scope_end, at, scope, {}, {}});
    }

    void macro_call(const Statement &call, const Statement &macro) {
        if (std::find(stack_.begin(), stack_.end(), macro.name) != stack_.end())
            fail(call.head, "SA_MACRO_RECURSION", "recursive macro expansion of '" + macro.name + "'");
        if (stack_.size() >= 64)
            fail(call.head, "SA_EXPANSION_BUDGET", "macro expansion nesting exceeds 64");
        auto actual = arguments(call);
        if (actual.size() != macro.fields.size())
            fail(call.head, "SA_MACRO_CALL", "macro '" + macro.name + "' argument count does not match");
        Replacement parameters;
        std::set<std::string> names;
        for (std::size_t i = 0; i < actual.size(); ++i) {
            const auto &formal = macro.fields[i][0];
            names.insert(formal.text);
            parameters.emplace(formal.text, std::move(actual[i]));
        }
        const auto &at = call.head;
        const std::string trace = "\n  expanded from macro '" + macro.name + "' invoked at " +
            at.path + ":" + std::to_string(at.line) + ":" + std::to_string(at.column) +
            " (defined at " + macro.head.path + ":" + std::to_string(macro.head.line) + ")";
        const ExpansionFrame frame{"macro", macro.name,
                                   {at.path, at.line, at.column},
                                   {macro.head.path, macro.head.line, macro.head.column}};
        stack_.push_back(macro.name);
        scoped(macro.body, at, parameters, names, trace, frame);
        stack_.pop_back();
    }

    void repeat(const Statement &s) {
        Big first = evaluate(s.operands[0]);
        Big last = evaluate(s.operands[1]);
        if (first > last)
            fail(s.head, "SA_REPEAT_RANGE", "repeat end must not precede start");
        if (last - first > 10000)
            fail(s.head, "SA_EXPANSION_BUDGET", "repeat count exceeds 10000");
        for (Big value = first; value < last; ++value) {
            Operand literal;
            Token at = s.head;
            if (value < 0) {
                at.kind = TokenKind::punctuation; at.text = "-";
                literal.push_back(at);
            }
            at.kind = TokenKind::number;
            at.text = (value < 0 ? -value : value).convert_to<std::string>();
            literal.push_back(at);
            Replacement iterator{{s.name, literal}};
            scoped(s.body, s.head, iterator, {s.name}, "\n  expanded from repeat at " +
                   s.head.path + ":" + std::to_string(s.head.line) + ":" +
                   std::to_string(s.head.column),
                   {"repeat", value.convert_to<std::string>(),
                    {s.head.path, s.head.line, s.head.column},
                    {s.head.path, s.head.line, s.head.column}});
        }
    }

    void expand(const std::vector<Statement> &statements, bool top_level = false) {
        if (++expansion_depth_ > 64)
            fail(statements.empty() ? Token{TokenKind::identifier, "", 1, 1} : statements[0].head,
                 "SA_EXPANSION_BUDGET", "nested compile-time expansion exceeds 64 levels");
        for (const auto &s : statements) {
            if (s.kind == Statement::Kind::macro_decl) {
                if (!top_level)
                    fail(s.head, "SA_MACRO_SYNTAX", "macro definitions must be at file scope");
                continue;
            }
            if (s.kind == Statement::Kind::enable_if) {
                expand(evaluate(s.operands.at(0)) != 0 ? s.body : s.alternative);
            } else if (s.kind == Statement::Kind::repeat_decl) {
                repeat(s);
            } else if (s.kind == Statement::Kind::instruction && macros_.contains(s.name) &&
                       s.operands.size() == 1 && !s.operands[0].empty() &&
                       s.operands[0].front().text == "(") {
                macro_call(s, macros_.at(s.name));
            } else {
                emit(s);
            }
        }
        --expansion_depth_;
    }
};

} // namespace

std::vector<Statement> expand_advanced(const std::vector<Statement> &statements) {
    return Expander(statements).run(statements);
}

} // namespace sa
