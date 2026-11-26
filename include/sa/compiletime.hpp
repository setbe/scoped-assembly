#pragma once

#include "sa/parser.hpp"

#include <boost/multiprecision/cpp_int.hpp>

#include <string>
#include <vector>

namespace sa {

struct LayoutFieldInfo {
    std::string name;
    Token declaration;
    std::string type;
    std::string offset;
    std::string size;
    std::string alignment;
    std::string count;
};

struct BitFieldInfo {
    std::string name;
    Token declaration;
    unsigned shift;
    unsigned width;
    std::string mask;
    std::string max;
};

struct LayoutInfo {
    std::string name;
    Token declaration;
    std::string size;
    std::string alignment;
    std::vector<LayoutFieldInfo> fields;
};

struct ConstantInfo {
    std::string name;
    Token declaration;
    std::string value;
};

struct BitTypeInfo {
    std::string name;
    Token declaration;
    unsigned width;
    std::vector<BitFieldInfo> fields;
};

struct CompiletimeInfo {
    std::vector<LayoutInfo> layouts;
    std::vector<ConstantInfo> constants;
    std::vector<BitTypeInfo> bit_types;
};

// Resolves compile-time declarations and replaces constant operands with literals.
// Returned statements contain only runtime instructions, labels, and GAS data.
std::vector<Statement> evaluate_compiletime(const std::vector<Statement> &statements,
                                            CompiletimeInfo *info = nullptr);
boost::multiprecision::cpp_int evaluate_compiletime_expression(
    const std::vector<Statement> &declarations, const Operand &expression);

} // namespace sa
