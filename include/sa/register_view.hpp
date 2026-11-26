#pragma once

#include "sa/parser.hpp"

namespace sa {

struct RegisterVariableView {
    std::size_t name_index;
    int width; // Zero selects the declared width.
};

inline RegisterVariableView register_variable_view(const Operand &op,
                                                   std::size_t start,
                                                   std::size_t end) {
    if (op[start].text == ":") {
        if (end != start + 4 || (op[start + 1].text != "u32" && op[start + 1].text != "u64") ||
            op[start + 2].text != ":" || op[start + 3].kind != TokenKind::identifier)
            fail(op[start], "SA_REGISTER_VIEW", "expected :u32:name or :u64:name register view");
        return {start + 3, op[start + 1].text == "u32" ? 32 : 64};
    }
    if (op[start].kind != TokenKind::identifier)
        fail(op[start], "SA_INVALID_OPERAND", "expected register variable or physical register");
    if (end == start + 1) return {start, 0};
    if (end != start + 3 || op[start + 1].text != "." ||
        (op[start + 2].text != "u32" && op[start + 2].text != "u64"))
        fail(op[start], "SA_REGISTER_VIEW", "expected .u32 or .u64 register view");
    return {start, op[start + 2].text == "u32" ? 32 : 64};
}

} // namespace sa
