#pragma once

#include "sa/controlflow.hpp"

namespace sa {

// GAS owns macro expansion. Bind only globally fixed SA register names in the
// opaque lines so the assembler receives physical register spellings.
void promote_gas_macro_calls(std::vector<Statement> &statements);
void bind_gas_macros(std::vector<Statement> &statements, const AllocationInfo &allocation);

} // namespace sa
