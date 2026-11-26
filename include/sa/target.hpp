#pragma once

#include "sa/parser.hpp"

#include <vector>

namespace sa {

// target_el is -1 when the runtime exception level is not asserted.
void validate_aarch64(const std::vector<Statement> &statements, int target_el = -1);

} // namespace sa
