#pragma once

#include "sa/source.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>

namespace sa {

// Reserve the architectural EL register namespace and the system-register
// aliases without an EL suffix. A user variable must not shadow MRS/MSR names.
inline bool system_register_name(std::string_view name) {
    std::string lower;
    lower.reserve(name.size());
    for (unsigned char c : name) lower += static_cast<char>(std::tolower(c));
    static constexpr std::array<std::string_view, 17> aliases{
        "currentel", "nzcv", "daif", "daifset", "daifclr", "spsel",
        "pan", "uao", "dit", "ssbs", "tco", "fpcr", "fpsr", "fpmr",
        "svcr", "rndr", "rndrrs"};
    if (std::find(aliases.begin(), aliases.end(), lower) != aliases.end()) return true;
    return lower.size() > 4 && lower.compare(lower.size() - 4, 3, "_el") == 0 &&
           lower.back() >= '0' && lower.back() <= '3';
}

inline void check_register_variable_name(const Token &name) {
    if (system_register_name(name.text))
        fail(name, "SA_SYSTEM_REGISTER_NAME",
             "register variable name conflicts with an AArch64 system register");
}

} // namespace sa
