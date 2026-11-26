#pragma once

#include "sa/parser.hpp"

#include <vector>

namespace sa {

// Linear register semantics for instruction streams without control flow.
std::vector<Statement> resolve_registers(const std::vector<Statement> &statements);

} // namespace sa
