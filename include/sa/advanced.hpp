#pragma once

#include "sa/parser.hpp"

#include <vector>

namespace sa {

std::vector<Statement> expand_advanced(const std::vector<Statement> &statements);

} // namespace sa
