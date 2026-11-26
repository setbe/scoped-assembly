#pragma once

#include "sa/compiletime.hpp"
#include "sa/controlflow.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace sa {

struct ToolingModel {
    const std::vector<Statement> &source;
    const std::vector<Statement> &expanded;
    const std::vector<Statement> &emitted;
    const CompiletimeInfo &compiletime;
    const AllocationInfo &allocation;
    std::string input_path;
    std::string output_path;
    int target_el;
    std::size_t allocation_budget;
    bool annotated;
};

std::string diagnostic_json(const Diagnostic &diagnostic, std::string_view fallback_path);
std::string diagnostic_text(const Diagnostic &diagnostic, std::string_view fallback_path);
std::string source_map_json(const ToolingModel &model);
std::string semantic_json(const ToolingModel &model);
std::string report_json(const ToolingModel &model, const std::vector<std::string> &sections);
std::string report_text(const ToolingModel &model, const std::vector<std::string> &sections,
                        std::string_view legacy_register_report);
std::string render_annotated(const Statement &statement);

} // namespace sa
