#pragma once

#include "sa/source.hpp"

#include <filesystem>
#include <vector>

namespace sa {

std::vector<Token> expand_includes(const std::vector<Token> &tokens,
                                   const std::filesystem::path &source_path,
                                   std::vector<std::filesystem::path> *dependencies = nullptr);

} // namespace sa
