#pragma once

#include "sa/source.hpp"

#include <optional>
#include <string>
#include <vector>

namespace sa {

using Operand = std::vector<Token>;

struct Statement {
    enum class Kind { label, instruction, directive, extern_decl, const_decl, assert_decl, struct_decl,
                      entry_decl, bits_decl, macro_decl, enable_if, repeat_decl,
                      scope_begin, scope_end, gas_raw } kind;
    Token head;
    std::string name;
    std::vector<Operand> operands;
    std::vector<Operand> fields;
    std::optional<Token> flags_definition = std::nullopt;
    std::optional<Token> flags_consumer = std::nullopt;
    std::vector<Statement> body = {};
    std::vector<Statement> alternative = {};
    std::string raw_gas = {};
};

std::vector<Statement> parse(const std::vector<Token> &tokens);
std::string render(const Statement &statement);

} // namespace sa
