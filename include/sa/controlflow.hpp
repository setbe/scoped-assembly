#pragma once

#include "sa/parser.hpp"

#include <cstddef>
#include <utility>
#include <string>
#include <vector>

namespace sa {

struct AllocationVariable {
    struct End {
        Token source;
        std::string kind;
    };
    std::size_t id;
    Token declaration;
    int width;
    int fixed;
    int scope;
    bool incoming;
    std::vector<End> ends;
};

struct AllocationEpoch {
    std::size_t id;
    std::size_t variable;
    Token definition;
    int physical;
    int first_line;
    int last_line;
};

struct ControlFlowNode {
    std::size_t id;
    Token source;
    std::string name;
    std::string kind;
    int scope;
    std::vector<int> successors;
};

struct RegisterReferenceInfo {
    std::size_t generated_line;
    std::size_t variable;
    std::size_t epoch;
    Token source;
    int width;
    int physical;
    bool write;
};

struct AllocationInfo {
    std::string solver = "none";
    std::size_t states = 0;
    std::size_t maximum_pressure = 0;
    std::size_t conflict_edges = 0;
    std::size_t conflicts_omitted = 0;
    std::size_t search_steps = 0;
    std::vector<AllocationVariable> variables;
    std::vector<AllocationEpoch> epochs;
    std::vector<std::vector<int>> reservations;
    std::vector<std::pair<int, int>> conflicts;
    std::vector<ControlFlowNode> cfg;
    std::vector<RegisterReferenceInfo> references;
};

// Scoped control-flow semantics and value-epoch register allocation.
std::vector<Statement> resolve_controlflow(const std::vector<Statement> &statements,
                                           std::size_t search_budget = 1000000,
                                           std::string *report = nullptr,
                                           AllocationInfo *info = nullptr,
                                           bool fragment = false);

} // namespace sa
