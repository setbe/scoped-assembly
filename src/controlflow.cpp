#include "sa/controlflow.hpp"
#include "sa/register_view.hpp"
#include "sa/system_names.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sa {
namespace {

struct Physical { int index = -1; int width = 0; };

Physical physical(const Token &token) {
    if (token.kind != TokenKind::reg)
        fail(token, "SA_INVALID_REGISTER", "expected physical register with '@'");
    const auto &s = token.text;
    if (s == "@sp" || s == "@xzr") return {-1, 64};
    if (s == "@wsp" || s == "@wzr") return {-1, 32};
    if (s.size() < 3 || (s[1] != 'x' && s[1] != 'w'))
        fail(token, "SA_INVALID_REGISTER", "only AArch64 general-purpose registers are supported here (for example, @x0 or @w0)");
    std::string_view digits(s.data() + 2, s.size() - 2);
    int index = -1;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
    if (ec != std::errc{} || end != digits.data() + digits.size() || index < 0 || index > 30 ||
        (digits.size() > 1 && digits[0] == '0'))
        fail(token, "SA_INVALID_REGISTER", "unknown AArch64 GPR");
    return {index, s[1] == 'x' ? 64 : 32};
}

struct Variable {
    Token name;
    int width = 0;
    int fixed = -1;
    int scope = 0;
    bool incoming = false;
};

struct Binding {
    int id;
    int scope;
    bool operator==(const Binding &) const = default;
};

struct Ended {
    int id;
    int scope;
    bool forgotten;
    Token site;
    bool operator==(const Ended &other) const {
        return id == other.id && scope == other.scope && forgotten == other.forgotten;
    }
};

struct State {
    std::map<std::string, std::vector<Binding>> names;
    std::map<std::string, Ended> ended;
    std::vector<bool> initialized;
    std::vector<bool> full_initialized;
};

struct Effect { std::size_t operand; bool write; bool memory; };
struct Reference {
    std::size_t operand;
    std::size_t start;
    std::size_t length;
    int variable;
    int width;
    int epoch = -1;
    bool operator==(const Reference &) const = default;
};

struct Node {
    Statement statement;
    int scope = 0;
    int variable = -1;
    int target = -1;
    bool entry_member = false;
    bool entry_label = false;
    std::vector<int> successors;
    std::vector<Effect> effects;
    std::vector<Reference> references;
    std::set<int> uses;
    std::set<int> defs;
    std::set<int> kills;
    std::set<int> physical_reads;
    std::set<int> physical_writes;
    int flag_producer = -1;
    int flag_consumer = -1;
};

class ControlFlow {
public:
    ControlFlow(std::size_t search_budget, std::string *report, AllocationInfo *info,
                bool fragment)
        : search_budget_(search_budget), report_(report), info_(info), fragment_(fragment) {}

    std::vector<Statement> run(const std::vector<Statement> &input) {
        flatten(input);
        prepare();
        connect();
        connect_calls();
        if (info_) {
            info_->cfg.clear();
            for (std::size_t i = 0; i < nodes_.size(); ++i) {
                const auto &node = nodes_[i];
                std::string kind = node.statement.kind == Statement::Kind::label ? "label" :
                    node.statement.kind == Statement::Kind::instruction ? "instruction" :
                    node.statement.kind == Statement::Kind::directive ? "directive" : "scope";
                info_->cfg.push_back({i, node.statement.head, node.statement.name,
                                      kind, node.scope, node.successors});
            }
        }
        analyze();
        validate_inline_data();
        validate_unreachable_externs();
        analyze_flags();
        fill_unreachable();
        color();
        return emit();
    }

private:
    std::vector<Node> nodes_;
    std::vector<Variable> variables_;
    std::vector<int> parent_{-1};
    std::vector<bool> braced_scope_{false};
    std::vector<std::optional<State>> incoming_;
    std::vector<std::array<bool, 31>> reserved_by_scope_;
    std::map<std::pair<int, std::string>, int> labels_;
    std::map<std::pair<int, std::string>, int> flag_names_;
    std::map<std::string, std::vector<int>> all_labels_;
    std::set<int> exported_labels_;
    std::vector<int> epoch_assignment_;
    std::vector<int> epoch_variable_;
    std::vector<Token> epoch_origin_;
    std::vector<int> initial_epoch_;
    std::vector<std::map<int, int>> write_epoch_;
    std::vector<int> call_scope_by_node_;
    std::vector<std::size_t> inline_data_nodes_;
    std::size_t search_budget_ = 1000000;
    std::string *report_ = nullptr;
    AllocationInfo *info_ = nullptr;
    bool fragment_ = false;

    bool ancestor(int outer, int inner) const {
        for (int s = inner; s >= 0; s = parent_[s]) if (s == outer) return true;
        return false;
    }

    static bool branch(const std::string &name) {
        return name == "b" || name == "bl" || name.starts_with("b.") || name == "cbz" ||
               name == "cbnz" || name == "tbz" || name == "tbnz";
    }

    static bool conditional(const std::string &name) {
        return name.starts_with("b.") || name == "cbz" || name == "cbnz" ||
               name == "tbz" || name == "tbnz";
    }

    static bool machine(const Statement &s) {
        return s.kind == Statement::Kind::instruction &&
               s.name != "reg" && s.name != "reserve" &&
               s.name != "forget" && s.name != "rename";
    }

    static bool writes_flags(const Statement &s) {
        return s.name == "cmp" || s.name == "tst" || s.name == "adds" || s.name == "subs" ||
               s.name == "ands" ||
               (s.name == "msr" && s.operands.size() == 2 &&
                s.operands[0].size() == 1 && s.operands[0][0].text == "@NZCV");
    }

    static void count(const Statement &s, std::size_t n) {
        if (s.operands.size() != n)
            fail(s.head, "SA_OPERAND_COUNT", "'" + s.name + "' requires " + std::to_string(n) + " operands");
    }

    void append(Statement s, int scope, bool member = false, bool entry_label = false) {
        nodes_.push_back({std::move(s), scope, -1, -1, member, entry_label,
                          {}, {}, {}, {}, {}, {}, {}, {}});
    }

    void flatten(const std::vector<Statement> &input) {
        int scope = 0;
        bool entry_seen = false;
        bool runtime_seen = false;
        for (const auto &s : input) {
            if (s.kind == Statement::Kind::scope_begin) {
                parent_.push_back(scope);
                braced_scope_.push_back(s.name.starts_with("$block"));
                scope = static_cast<int>(parent_.size()) - 1;
                append(s, scope);
            } else if (s.kind == Statement::Kind::scope_end) {
                if (scope == 0) fail(s.head, "SA_SYNTAX", "unexpected scope end");
                append(s, scope);
                scope = parent_[scope];
            } else if (s.kind == Statement::Kind::entry_decl) {
                if (scope != 0 || entry_seen || runtime_seen)
                    fail(s.head, "SA_ENTRY_CONTRACT", "one entry block is allowed before runtime instructions at file scope");
                entry_seen = true;
                for (const auto &line : s.fields) {
                    if (line.empty() || (line[0].text != "reg" && line[0].text != "reserve"))
                        fail(s.head, "SA_ENTRY_CONTRACT", "entry accepts register and reserve declarations only");
                    if (line[0].text == "reg") {
                        append({Statement::Kind::instruction, line[0], "reg",
                                {Operand(line.begin() + 1, line.end())}, {}}, 0, true);
                    } else {
                        std::vector<Operand> operands;
                        Operand current;
                        for (std::size_t i = 1; i < line.size(); ++i) {
                            if (line[i].text == ",") {
                                if (current.empty()) fail(line[i], "SA_RESERVE", "empty reservation");
                                operands.push_back(std::move(current)); current.clear();
                            } else current.push_back(line[i]);
                        }
                        if (current.empty() && !operands.empty())
                            fail(line.back(), "SA_RESERVE", "trailing comma");
                        if (!current.empty()) operands.push_back(std::move(current));
                        append({Statement::Kind::instruction, line[0], "reserve", std::move(operands), {}}, 0, true);
                    }
                }
                append({Statement::Kind::label, s.head, s.name, {}, {}}, 0, false, true);
            } else {
                if (machine(s)) runtime_seen = true;
                append(s, scope);
            }
        }
        if (scope != 0) fail(input.back().head, "SA_SYNTAX", "unclosed scope");
    }

    Variable declaration(const Node &node) const {
        const auto &s = node.statement;
        if (s.operands.size() != 1 || s.operands[0].size() < 2 || s.operands[0].size() > 4)
            fail(s.head, "SA_REGISTER_DECL", "expected 'reg u32|u64 name [@wN|@xN] [in]'");
        const auto &op = s.operands[0];
        if (op[0].text != "u32" && op[0].text != "u64")
            fail(op[0], "SA_REGISTER_CLASS", "register variables support u32 and u64 GPRs only");
        if (op[1].kind != TokenKind::identifier)
            fail(op[1], "SA_REGISTER_DECL", "expected register variable name");
        if (op[1].text.starts_with("__") && !op[1].internal_name)
            fail(op[1], "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
        check_register_variable_name(op[1]);
        const int width = op[0].text == "u64" ? 64 : 32;
        int fixed = -1;
        if (op.size() >= 3) {
            if (op[2].kind != TokenKind::reg)
                fail(op[2], "SA_REGISTER_DECL", "expected fixed register before 'in'");
            const auto p = physical(op[2]);
            if (p.index < 0 || p.width != width)
                fail(op[2], "SA_FIXED_REGISTER", "fixed register must be an allocatable GPR of matching width");
            fixed = p.index;
        }
        bool incoming = false;
        if (op.size() == 4) {
            if (op[3].text != "in") fail(op[3], "SA_REGISTER_DECL", "expected 'in'");
            incoming = true;
        }
        if (incoming && (!node.entry_member || fixed < 0))
            fail(op.back(), "SA_ENTRY_CONTRACT", "'in' requires a fixed register inside an entry block");
        return {op[1], width, fixed, node.scope, incoming};
    }

    Variable external(const Node &node) const {
        const auto &s = node.statement;
        const auto &op = s.operands.at(0);
        const auto &name = op[1];
        if (name.text.starts_with("__") && !name.internal_name)
            fail(name, "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
        check_register_variable_name(name);
        return {name, op[0].text == "u64" ? 64 : 32, -1, node.scope, true};
    }

    static std::vector<Effect> effects(const Statement &s) {
        const auto &n = s.name;
        if (n == "add" || n == "sub" || n == "adds" || n == "subs" ||
            n == "and" || n == "orr" || n == "eor" || n == "ands" || n == "bic") {
            count(s, 3);
            if (!s.operands[2].empty() && s.operands[2][0].text == "#")
                return {{1, false, false}, {0, true, false}};
            return {{1, false, false}, {2, false, false}, {0, true, false}};
        }
        if (n == "csel") { count(s, 4); return {{1, false, false}, {2, false, false}, {0, true, false}}; }
        if (n == "ubfx") { count(s, 4); return {{1, false, false}, {0, true, false}}; }
        if (n == "lsl" || n == "lsr") {
            count(s, 3);
            if (!s.operands[2].empty() && s.operands[2][0].text == "#")
                return {{1, false, false}, {0, true, false}};
            return {{1, false, false}, {2, false, false}, {0, true, false}};
        }
        if (n == "rev") { count(s, 2); return {{1, false, false}, {0, true, false}}; }
        if (n == "cmp" || n == "tst") { count(s, 2); return {{0, false, false}, {1, false, false}}; }
        if (n == "ldr") { count(s, 2); return {{1, false, true}, {0, true, false}}; }
        if (n == "str") { count(s, 2); return {{0, false, false}, {1, false, true}}; }
        if (n == "ldrb" || n == "strb") {
            if (s.operands.size() != 2 && s.operands.size() != 3)
                fail(s.head, "SA_OPERAND_COUNT", "byte load/store requires two or three operands");
            std::vector<Effect> result;
            if (n == "strb") result.push_back({0, false, false});
            result.push_back({1, false, true});
            if (s.operands.size() == 3) result.push_back({1, true, true});
            if (n == "ldrb") result.push_back({0, true, false});
            return result;
        }
        if (n == "ldp") { count(s, 3); return {{2, false, true}, {0, true, false}, {1, true, false}}; }
        if (n == "stp") { count(s, 3); return {{0, false, false}, {1, false, false}, {2, false, true}}; }
        if (n == "cbz" || n == "cbnz") { count(s, 2); return {{0, false, false}}; }
        if (n == "tbz" || n == "tbnz") { count(s, 3); return {{0, false, false}}; }
        if (n == "b" || n == "bl" || n.starts_with("b.")) { count(s, 1); return {}; }
        if (n == "mrs") { count(s, 2); return {{0, true, false}}; }
        if (n == "adrp") { count(s, 2); return {{0, true, false}}; }
        if (n == "adr") { count(s, 2); return {{0, true, false}}; }
        if (n == "mov") {
            count(s, 2);
            if (!s.operands[1].empty() && s.operands[1][0].text == "#")
                return {{0, true, false}};
            return {{1, false, false}, {0, true, false}};
        }
        if (n == "msr") { count(s, 2); return {{1, false, false}}; }
        if (n == "movz" || n == "movn" || n == "movk") {
            if (s.operands.size() != 2 && s.operands.size() != 3)
                fail(s.head, "SA_OPERAND_COUNT", "move-wide instruction requires two or three operands");
            return n == "movk" ? std::vector<Effect>{{0, false, false}, {0, true, false}} :
                                  std::vector<Effect>{{0, true, false}};
        }
        if (n == "isb" || n == "dsb" || n == "dmb") {
            if (n != "isb" || !s.operands.empty()) count(s, 1);
            return {};
        }
        if (n == "wfi") { count(s, 0); return {}; }
        if (n == "br" || n == "blr") { count(s, 1); return {}; }
        if (n == "ret") {
            if (s.operands.size() > 1) fail(s.head, "SA_OPERAND_COUNT", "ret accepts zero or one operand");
            return {};
        }
        fail(s.head, "SA_UNSUPPORTED_INSTRUCTION", "this instruction is not supported in a block with register variables or branches");
    }

    void prepare() {
        reserved_by_scope_.resize(parent_.size());
        const bool has_variables = std::any_of(nodes_.begin(), nodes_.end(), [this](const Node &node) {
            return (node.statement.kind == Statement::Kind::instruction && node.statement.name == "reg") ||
                   (fragment_ && node.statement.kind == Statement::Kind::extern_decl &&
                    !node.statement.head.included);
        });
        const bool has_named_flags = std::any_of(nodes_.begin(), nodes_.end(), [](const Node &node) {
            return node.statement.flags_definition || node.statement.flags_consumer;
        });
        bool stream_started = false;
        std::string current_section;
        std::vector<std::string> section_stack;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            auto &node = nodes_[i];
            const auto &s = node.statement;
            if (s.kind == Statement::Kind::label) {
                auto key = std::make_pair(node.scope, s.name);
                if (!labels_.emplace(key, static_cast<int>(i)).second)
                    fail(s.head, "SA_DUPLICATE_LABEL", "duplicate label in lexical scope");
                all_labels_[s.name].push_back(static_cast<int>(i));
                if (node.entry_label) stream_started = true;
            } else if (s.kind == Statement::Kind::extern_decl) {
                const Variable contract = external(node);
                if (fragment_ && !s.head.included) {
                    node.variable = static_cast<int>(variables_.size());
                    variables_.push_back(contract);
                    node.kills.insert(node.variable);
                }
            } else if (s.kind == Statement::Kind::instruction) {
                if (s.flags_definition) {
                    if (s.name != "cmp" && s.name != "tst" && s.name != "adds" &&
                        s.name != "subs" && s.name != "ands")
                        fail(*s.flags_definition, "SA_FLAGS_PRODUCER",
                             "named flags producer must be cmp, tst, adds, subs, or ands");
                    if (!flag_names_.emplace(std::make_pair(node.scope, s.flags_definition->text),
                                             static_cast<int>(i)).second)
                        fail(*s.flags_definition, "SA_FLAGS_REDECLARED", "flags token is already defined in this scope");
                    node.flag_producer = static_cast<int>(i);
                }
                if (s.name == "reg") {
                    node.variable = static_cast<int>(variables_.size());
                    variables_.push_back(declaration(node));
                    node.kills.insert(node.variable);
                } else if (s.name == "reserve") {
                    if (s.operands.empty()) fail(s.head, "SA_RESERVE", "reserve requires physical registers");
                    for (const auto &op : s.operands) {
                        if (op.size() != 1 || op[0].kind != TokenKind::reg)
                            fail(op.empty() ? s.head : op[0], "SA_RESERVE", "reserve requires @xN or @wN");
                        const auto p = physical(op[0]);
                        if (p.index < 0) fail(op[0], "SA_RESERVE", "SP and zero registers are not allocatable");
                        reserved_by_scope_[node.scope][p.index] = true;
                    }
                } else if (s.name == "forget") {
                    if (s.operands.empty()) fail(s.head, "SA_OPERAND_COUNT", "forget requires at least one name");
                    for (const auto &op : s.operands)
                        if (op.size() != 1 || op[0].kind != TokenKind::identifier)
                            fail(op.empty() ? s.head : op[0], "SA_REGISTER_DECL", "forget requires names");
                } else if (s.name == "rename") {
                    count(s, 1);
                    const auto &op = s.operands[0];
                    if (op.size() != 4 || op[0].kind != TokenKind::identifier ||
                        op[1].text != "-" || op[2].text != ">" || op[3].kind != TokenKind::identifier)
                        fail(s.head, "SA_REGISTER_DECL", "expected 'rename old -> new'");
                    if (op[3].text.starts_with("__") && !op[3].internal_name)
                        fail(op[3], "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
                    check_register_variable_name(op[3]);
                } else {
                    node.effects = effects(s);
                    stream_started = true;
                }
            } else if (s.kind == Statement::Kind::directive) {
                std::string next_section;
                if (s.name == ".section" || s.name == ".pushsection")
                    for (std::size_t op = 0; op < s.operands.size(); ++op) {
                        if (op) next_section += ',';
                        for (const auto &token : s.operands[op]) next_section += token.text;
                    }
                if (s.name == ".section") {
                    if ((has_variables || has_named_flags) && stream_started &&
                        current_section != next_section)
                        fail(s.head, "SA_REQUIRES_CFG",
                             "section changes inside a register stream need a separate entry contract");
                    current_section = std::move(next_section);
                } else if (s.name == ".pushsection") {
                    section_stack.push_back(current_section);
                    current_section = std::move(next_section);
                } else if (s.name == ".popsection") {
                    if (!section_stack.empty()) {
                        current_section = section_stack.back();
                        section_stack.pop_back();
                    }
                } else if ((has_variables || has_named_flags) && stream_started &&
                           (s.name == ".byte" || s.name == ".hword" || s.name == ".word" ||
                            s.name == ".quad" || s.name == ".ascii" || s.name == ".asciz" ||
                            s.name == ".space" || s.name == ".balign" ||
                            s.name == ".p2align")) {
                    inline_data_nodes_.push_back(i);
                }
            }
        }
        for (std::size_t scope = 1; scope < parent_.size(); ++scope)
            for (int r = 0; r <= 30; ++r)
                reserved_by_scope_[scope][r] = reserved_by_scope_[scope][r] ||
                    reserved_by_scope_[parent_[scope]][r];
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            auto &node = nodes_[i];
            const auto &use = node.statement.flags_consumer;
            if (!use) continue;
            for (int scope = node.scope; scope >= 0; scope = parent_[scope]) {
                auto found = flag_names_.find({scope, use->text});
                if (found == flag_names_.end()) continue;
                if (found->second >= static_cast<int>(i)) continue;
                node.flag_consumer = found->second;
                break;
            }
            if (node.flag_consumer < 0)
                fail(*use, "SA_FLAGS_UNDEFINED", "flags token is not visible here");
        }
        int entry = -1;
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].entry_label) entry = static_cast<int>(i);
        for (const auto &node : nodes_) {
            const auto &s = node.statement;
            if (s.kind != Statement::Kind::directive ||
                (s.name != ".global" && s.name != ".weak")) continue;
            for (const auto &op : s.operands) {
                if (op.size() != 1 || op[0].kind != TokenKind::identifier) continue;
                auto found = all_labels_.find(op[0].text);
                if (found == all_labels_.end()) continue;
                auto root_label = labels_.find({0, op[0].text});
                int target = root_label == labels_.end() ? -1 : root_label->second;
                if (target < 0 && found->second.size() == 1) {
                    const int candidate = found->second.front();
                    if (braced_scope_[nodes_[candidate].scope]) target = candidate;
                }
                if (target < 0)
                    fail(op[0], "SA_SCOPE_SYMBOL", "only an unambiguous brace-scoped entry label may be externally visible");
                if (has_variables && target != entry) {
                    if (entry >= 0 || std::any_of(nodes_.begin(), nodes_.begin() + target,
                                                  [](const Node &prior) { return machine(prior.statement); }))
                        fail(op[0], "SA_ENTRY_CONTRACT",
                             "externally visible code label needs the single entry contract");
                    entry = target;
                    nodes_[target].entry_label = true;
                }
                exported_labels_.insert(target);
            }
        }
        for (const auto &node : nodes_) {
            const auto &s = node.statement;
            if (s.kind != Statement::Kind::directive ||
                (s.name != ".local" && s.name != ".type" && s.name != ".size")) continue;
            for (const auto &op : s.operands) {
                if (op.size() != 1 || op[0].kind != TokenKind::identifier) continue;
                auto found = all_labels_.find(op[0].text);
                if (found == all_labels_.end()) continue;
                bool local = false;
                for (int target : found->second)
                    if (nodes_[target].scope != 0 &&
                        ancestor(nodes_[target].scope, node.scope)) local = true;
                if (local || !labels_.contains({0, op[0].text}))
                    fail(op[0], "SA_SCOPE_SYMBOL", "directive cannot refer to a scoped label by its source name");
            }
        }
    }

    int resolve_label(const Node &source, const Operand &operand, bool allow_entry = false) const {
        if (operand.size() != 1 || operand[0].kind != TokenKind::identifier)
            fail(operand.empty() ? source.statement.head : operand[0], "SA_INVALID_OPERAND", "branch target must be a label");
        const auto &name = operand[0].text;
        for (int s = source.scope; s >= 0; s = parent_[s]) {
            auto it = labels_.find({s, name});
            if (it != labels_.end()) {
                if (!allow_entry && nodes_[it->second].entry_label)
                    fail(operand[0], "SA_ENTRY_CONTRACT", "a branch cannot re-enter an external entry contract");
                return it->second;
            }
        }
        auto found = all_labels_.find(name);
        if (found != all_labels_.end())
            for (int target : found->second)
                if (ancestor(source.scope, nodes_[target].scope))
                    fail(operand[0], "SA_SCOPE_ENTRY", "branch from outside into a nested scope");
        fail(operand[0], "SA_UNDEFINED_LABEL", "branch target is not visible from this scope");
    }

    void connect() {
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            auto &node = nodes_[i];
            const auto &s = node.statement;
            if (machine(s) && branch(s.name)) {
                const std::size_t label_operand = (s.name == "tbz" || s.name == "tbnz") ? 2 :
                    (s.name == "cbz" || s.name == "cbnz") ? 1 : 0;
                node.target = resolve_label(node, s.operands[label_operand]);
                node.successors.push_back(node.target);
                if (conditional(s.name) && i + 1 < nodes_.size())
                    node.successors.push_back(static_cast<int>(i + 1));
            } else if (machine(s) && s.name == "ret") {
                // A matching local call supplies the return edge below.
            } else if (machine(s) && s.name == "adr") {
                if (s.operands[1].size() == 1 &&
                    !s.operands[1][0].text.starts_with("__"))
                    node.target = resolve_label(node, s.operands[1], true);
                if (i + 1 < nodes_.size())
                    node.successors.push_back(static_cast<int>(i + 1));
            } else if (i + 1 < nodes_.size()) {
                node.successors.push_back(static_cast<int>(i + 1));
            }
        }
    }

    void connect_calls() {
        call_scope_by_node_.assign(nodes_.size(), -1);
        std::map<int, int> caller_by_target;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const auto &node = nodes_[i];
            if (node.statement.name != "bl" || !machine(node.statement)) continue;
            if (node.target < 0 || node.scope != nodes_[node.target].scope ||
                exported_labels_.contains(node.target))
                fail(node.statement.head, "SA_CALL_CONTRACT_REQUIRED",
                     "bl must name a local label in the same scope as the call");
            if (i + 1 >= nodes_.size())
                fail(node.statement.head, "SA_CALL_CONTRACT_REQUIRED",
                     "bl needs an instruction or label to return to");
            if (!caller_by_target.emplace(node.target, static_cast<int>(i)).second)
                fail(node.statement.head, "SA_CALL_CONTRACT_REQUIRED",
                     "this local subroutine has more than one call site; use one direct bl per label for now");
        }
        std::vector<int> owner(nodes_.size(), -1);
        for (const auto &[target, caller] : caller_by_target) {
            const int call_scope = nodes_[caller].scope;
            std::vector<int> pending{target};
            bool has_return = false;
            while (!pending.empty()) {
                const int index = pending.back(); pending.pop_back();
                if (owner[index] == target) continue;
                if (owner[index] >= 0 ||
                    (index != target && caller_by_target.contains(index)))
                    fail(nodes_[index].statement.head, "SA_CALL_CONTRACT_REQUIRED",
                         "local subroutines cannot share a body or enter another subroutine");
                owner[index] = target;
                call_scope_by_node_[index] = call_scope;
                const auto &node = nodes_[index];
                const auto &s = node.statement;
                if (node.variable >= 0 && variables_[node.variable].scope != call_scope)
                    fail(variables_[node.variable].name, "SA_CALL_CONTRACT_REQUIRED",
                         "register variables in a local subroutine must be declared in its call scope");
                if (node.variable >= 0 && variables_[node.variable].fixed == 30)
                    fail(variables_[node.variable].name, "SA_RETURN_ADDRESS_CLOBBER",
                         "x30 holds the return address until ret; this subroutine cannot own it");
                for (const auto &effect : node.effects) {
                    if (!effect.write) continue;
                    const auto &operand = s.operands[effect.operand];
                    const std::size_t start = effect.memory ? 1 : 0;
                    if (start < operand.size() && operand[start].kind == TokenKind::reg &&
                        physical(operand[start]).index == 30)
                        fail(operand[start], "SA_RETURN_ADDRESS_CLOBBER",
                             "writing x30 inside a local subroutine destroys its return address");
                }
                if (machine(s) && s.name == "bl")
                    fail(s.head, "SA_CALL_CONTRACT_REQUIRED",
                         "nested bl would overwrite x30; nested calls are not supported yet");
                if (machine(s) && s.name == "ret") {
                    if (!s.operands.empty() || node.scope != call_scope)
                        fail(s.head, "SA_CALL_CONTRACT_REQUIRED",
                             "this local subroutine must use plain ret in the same scope as bl");
                    has_return = true;
                    nodes_[index].successors.push_back(caller + 1);
                    continue;
                }
                if (node.successors.empty())
                    fail(s.head, "SA_CALL_CONTRACT_REQUIRED",
                         "a local subroutine path ends without ret");
                pending.insert(pending.end(), node.successors.begin(), node.successors.end());
            }
            if (!has_return)
                fail(nodes_[target].statement.head, "SA_CALL_CONTRACT_REQUIRED",
                     "a local subroutine needs a reachable ret");
        }
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const auto &node = nodes_[i];
            if (machine(node.statement) && node.statement.name == "ret" && owner[i] < 0)
                fail(node.statement.head, "SA_CALL_CONTRACT_REQUIRED",
                     "ret has no matching local bl in this scope");
            for (int next : node.successors) {
                if (owner[i] == owner[next]) continue;
                if (machine(node.statement) && node.statement.name == "bl" && next == node.target) continue;
                if (machine(node.statement) && node.statement.name == "ret" &&
                    caller_by_target.contains(owner[i]) &&
                    next == caller_by_target.at(owner[i]) + 1) continue;
                fail(nodes_[next].statement.head, "SA_CALL_CONTRACT_REQUIRED",
                     "control flow enters or leaves a local subroutine without bl or ret");
            }
        }
        if (!owner.empty() && owner[0] >= 0)
            fail(nodes_[0].statement.head, "SA_CALL_CONTRACT_REQUIRED",
                 "program entry cannot start inside a local subroutine");
    }

    void prune(State &state, int target_scope) const {
        for (auto it = state.names.begin(); it != state.names.end();) {
            auto &stack = it->second;
            stack.erase(std::remove_if(stack.begin(), stack.end(), [&](const Binding &b) {
                return !ancestor(b.scope, target_scope);
            }), stack.end());
            if (stack.empty()) it = state.names.erase(it); else ++it;
        }
        for (auto it = state.ended.begin(); it != state.ended.end();) {
            if (!ancestor(it->second.scope, target_scope)) it = state.ended.erase(it);
            else ++it;
        }
        std::set<int> active;
        for (const auto &[name, stack] : state.names) {
            (void)name;
            for (const auto &b : stack) active.insert(b.id);
        }
        for (std::size_t id = 0; id < state.initialized.size(); ++id)
            if (!active.contains(static_cast<int>(id))) {
                state.initialized[id] = false;
                state.full_initialized[id] = false;
            }
    }

    int lookup(const State &state, const Token &token) const {
        auto found = state.names.find(token.text);
        if (found != state.names.end() && !found->second.empty()) return found->second.back().id;
        auto ended = state.ended.find(token.text);
        if (ended != state.ended.end())
            fail_related(token, ended->second.forgotten ? "SA_REGISTER_USE_AFTER_FORGET" : "SA_REGISTER_RENAMED",
                         "register variable name is no longer active",
                         {ended->second.forgotten ? "lifetime ended here" : "renamed here",
                          ended->second.site.path, ended->second.site.line,
                          ended->second.site.column,
                          std::max<std::size_t>(1, ended->second.site.text.size())});
        fail(token, "SA_UNKNOWN_REGISTER", "unknown register variable '" + token.text + "'");
    }

    void check_external_contract(const Node &node, const State &state) const {
        const auto &op = node.statement.operands[0];
        const auto found = state.names.find(op[1].text);
        if (found == state.names.end() || found->second.empty()) {
            if (state.ended.contains(op[1].text)) lookup(state, op[1]);
            fail(op[1], "SA_EXTERN_UNRESOLVED",
                 "extern contract has no active register variable at the include site");
        }
        const int id = lookup(state, op[1]);
        const int width = op[0].text == "u64" ? 64 : 32;
        if (variables_[id].width != width)
            fail_related(op[1], "SA_EXTERN_WIDTH",
                         "extern contract width does not match active register variable",
                         {"register variable declared here", variables_[id].name.path,
                          variables_[id].name.line, variables_[id].name.column,
                          variables_[id].name.text.size()});
    }

    void validate_unreachable_externs() const {
        State lexical;
        lexical.initialized.resize(variables_.size());
        lexical.full_initialized.resize(variables_.size());
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const auto &node = nodes_[i];
            const auto &s = node.statement;
            if (s.kind == Statement::Kind::extern_decl &&
                (!fragment_ || s.head.included) && !incoming_[i])
                check_external_contract(node, lexical);
            if (s.kind == Statement::Kind::scope_end) {
                prune(lexical, parent_[node.scope]);
            } else if (node.variable >= 0) {
                lexical.names[variables_[node.variable].name.text].push_back({node.variable, node.scope});
                lexical.ended.erase(variables_[node.variable].name.text);
            } else if (s.kind == Statement::Kind::instruction && s.name == "forget") {
                for (const auto &op : s.operands) {
                    if (op.empty()) continue;
                    auto it = lexical.names.find(op[0].text);
                    if (it == lexical.names.end() || it->second.empty()) continue;
                    const auto old = it->second.back();
                    it->second.pop_back();
                    if (it->second.empty()) lexical.names.erase(it);
                    lexical.ended[op[0].text] = {old.id, old.scope, true, op[0]};
                }
            } else if (s.kind == Statement::Kind::instruction && s.name == "rename" &&
                       s.operands.size() == 1 && s.operands[0].size() == 4) {
                const auto &op = s.operands[0];
                auto it = lexical.names.find(op[0].text);
                if (it == lexical.names.end() || it->second.empty()) continue;
                const auto old = it->second.back();
                it->second.pop_back();
                if (it->second.empty()) lexical.names.erase(it);
                lexical.names[op[3].text].push_back(old);
                lexical.ended[op[0].text] = {old.id, old.scope, false, op[0]};
                lexical.ended.erase(op[3].text);
            }
        }
    }

    std::set<int> active_fixed(const State &state) const {
        std::set<int> result;
        for (const auto &[name, stack] : state.names) {
            (void)name;
            for (const auto &b : stack)
                if (variables_[b.id].fixed >= 0) result.insert(b.id);
        }
        return result;
    }

    struct Parsed {
        bool physical = false;
        int resource = -1;
        int variable = -1;
        int width = 0;
        std::size_t start = 0;
        std::size_t length = 0;
    };

    Parsed parse_operand(const Operand &op, bool memory, const State &state) {
        std::size_t start = 0, end = op.size();
        if (memory) {
            if (op.size() < 3 || op[0].text != "[")
                fail(op.empty() ? Token{TokenKind::identifier, "", 1, 1} : op[0],
                     "SA_INVALID_OPERAND", "expected memory operand");
            start = 1; end = start;
            while (end < op.size() && op[end].text != "," && op[end].text != "]") ++end;
        }
        if (start >= end) fail(op[0], "SA_INVALID_OPERAND", "missing register operand");
        if (op[start].kind == TokenKind::reg) {
            if (end != start + 1) fail(op[start], "SA_INVALID_OPERAND", "invalid physical register operand");
            const auto p = physical(op[start]);
            return {true, p.index, -1, p.width, start, 1};
        }
        const auto view = register_variable_view(op, start, end);
        const int id = lookup(state, op[view.name_index]);
        const int width = view.width ? view.width : variables_[id].width;
        return {false, -1, id, width, start, end - start};
    }

    State transfer(std::size_t index, State state) {
        auto &node = nodes_[index];
        const auto &s = node.statement;
        if (s.kind == Statement::Kind::scope_end) {
            prune(state, parent_[node.scope]);
        } else if (s.kind == Statement::Kind::extern_decl &&
                   (!fragment_ || s.head.included)) {
            check_external_contract(node, state);
        } else if ((s.kind == Statement::Kind::instruction && s.name == "reg") ||
                   (fragment_ && s.kind == Statement::Kind::extern_decl && !s.head.included)) {
            const int id = node.variable;
            if (call_scope_by_node_[index] >= 0 &&
                variables_[id].scope != call_scope_by_node_[index])
                fail(variables_[id].name, "SA_CALL_CONTRACT_REQUIRED",
                     "register variables used by a local subroutine must be declared in its call scope");
            if (call_scope_by_node_[index] >= 0 && variables_[id].fixed == 30)
                fail(variables_[id].name, "SA_RETURN_ADDRESS_CLOBBER",
                     "x30 holds the return address until ret; this subroutine cannot own it");
            auto &stack = state.names[variables_[id].name.text];
            if (!stack.empty() && stack.back().scope == node.scope)
                fail(variables_[id].name, "SA_REGISTER_REDECLARED", "register variable is already active in this scope");
            if (variables_[id].fixed >= 0)
                for (int owner : active_fixed(state))
                    if (variables_[owner].fixed == variables_[id].fixed)
                        fail(variables_[id].name, "SA_FIXED_CONFLICT", "overlapping fixed register lifetimes");
            stack.push_back({id, node.scope});
            state.ended.erase(variables_[id].name.text);
            state.initialized[id] = variables_[id].incoming;
            state.full_initialized[id] = variables_[id].incoming && variables_[id].width == 64;
        } else if (s.kind == Statement::Kind::instruction && s.name == "forget") {
            std::set<int> seen;
            for (const auto &op : s.operands) {
                auto found = state.names.find(op[0].text);
                if (found == state.names.end() || found->second.empty()) {
                    auto ended = state.ended.find(op[0].text);
                    if (ended != state.ended.end() && ended->second.forgotten)
                        fail(op[0], "SA_DOUBLE_FORGET", "register variable was already forgotten");
                    lookup(state, op[0]);
                }
                if (!seen.insert(found->second.back().id).second)
                    fail(op[0], "SA_DOUBLE_FORGET", "register variable listed twice");
            }
            for (const auto &op : s.operands) {
                auto &stack = state.names.at(op[0].text);
                const Binding old = stack.back();
                stack.pop_back();
                if (stack.empty()) state.names.erase(op[0].text);
                state.ended[op[0].text] = {old.id, old.scope, true, op[0]};
                state.initialized[old.id] = false;
                state.full_initialized[old.id] = false;
                node.kills.insert(old.id);
            }
        } else if (s.kind == Statement::Kind::instruction && s.name == "rename") {
            const auto &op = s.operands[0];
            int id = lookup(state, op[0]);
            if (op[0].text == op[3].text)
                fail(op[3], "SA_REGISTER_REDECLARED", "new register name is already active");
            auto &old_stack = state.names.at(op[0].text);
            const Binding old = old_stack.back();
            old_stack.pop_back();
            if (old_stack.empty()) state.names.erase(op[0].text);
            auto &new_stack = state.names[op[3].text];
            if (!new_stack.empty() && new_stack.back().scope == old.scope)
                fail(op[3], "SA_REGISTER_REDECLARED", "new register name is active in this scope");
            new_stack.push_back({id, old.scope});
            state.ended[op[0].text] = {id, old.scope, false, op[0]};
            state.ended.erase(op[3].text);
        } else if (machine(s)) {
            std::vector<Reference> refs;
            std::set<int> uses, defs;
            const auto fixed = active_fixed(state);
            if (s.name == "bl") {
                for (int owner : fixed)
                    if (variables_[owner].fixed == 30)
                        fail(s.head, "SA_FIXED_CLOBBER", "bl overwrites x30 owned by an active fixed variable");
                node.physical_writes.insert(30);
            }
            if (s.name == "ret") {
                for (int owner : fixed)
                    if (variables_[owner].fixed == 30)
                        fail(s.head, "SA_RETURN_ADDRESS_CLOBBER",
                             "x30 holds the return address until ret; a fixed variable owns it");
                node.physical_reads.insert(30);
            }
            if (s.name == "blr") {
                fail(s.head, "SA_CALL_CONTRACT_REQUIRED",
                     "indirect blr has no known local target or return contract");
            }
            if (s.name == "br")
                fail(s.head, "SA_CONTROL_FLOW_CONTRACT",
                     "indirect control flow requires an explicit target and state contract");
            for (const auto &effect : node.effects) {
                const auto &op = s.operands[effect.operand];
                if (!effect.memory && !op.empty() && op[0].text == "#") continue;
                Parsed parsed = parse_operand(op, effect.memory, state);
                if (parsed.physical) {
                    if (parsed.resource >= 0) {
                        if (effect.write && parsed.resource == 30 && call_scope_by_node_[index] >= 0)
                            fail(op[parsed.start], "SA_RETURN_ADDRESS_CLOBBER",
                                 "writing x30 inside a local subroutine destroys its return address");
                        if (effect.write) node.physical_writes.insert(parsed.resource);
                        else node.physical_reads.insert(parsed.resource);
                    }
                    if (effect.write && parsed.resource >= 0)
                        for (int owner : fixed)
                            if (variables_[owner].fixed == parsed.resource)
                                fail(op[parsed.start], "SA_FIXED_CLOBBER", "direct write overlaps a fixed variable");
                } else {
                    if (call_scope_by_node_[index] >= 0 &&
                        variables_[parsed.variable].scope != call_scope_by_node_[index])
                        fail(op[parsed.start], "SA_CALL_CONTRACT_REQUIRED",
                             "register variables used by a local subroutine must be declared in its call scope");
                    if (call_scope_by_node_[index] >= 0 && effect.write &&
                        variables_[parsed.variable].fixed == 30)
                        fail(op[parsed.start], "SA_RETURN_ADDRESS_CLOBBER",
                             "writing x30 inside a local subroutine destroys its return address");
                    if (std::none_of(refs.begin(), refs.end(), [&](const Reference &ref) {
                            return ref.operand == effect.operand && ref.variable == parsed.variable;
                        }))
                        refs.push_back({effect.operand, parsed.start, parsed.length,
                                        parsed.variable, parsed.width});
                    if (effect.write) {
                        defs.insert(parsed.variable);
                        state.initialized[parsed.variable] = true;
                        state.full_initialized[parsed.variable] = true;
                    } else {
                        if (!state.initialized[parsed.variable])
                            fail(op[parsed.start], "SA_REGISTER_UNINITIALIZED",
                                 "register variable is not initialized on every incoming path");
                        if (parsed.width == 64 && !state.full_initialized[parsed.variable])
                            fail(op[parsed.start], "SA_REGISTER_UNINITIALIZED",
                                 "64-bit view reads an undefined high half of an incoming 32-bit register");
                        uses.insert(parsed.variable);
                    }
                }
            }
            if (s.name == "ldp" && !s.operands[0].empty() && !s.operands[1].empty() &&
                std::any_of(refs.begin(), refs.end(), [&](const Reference &first) {
                    return first.operand == 0 && std::any_of(refs.begin(), refs.end(),
                        [&](const Reference &second) {
                            return second.operand == 1 && first.variable == second.variable;
                        });
                }))
                fail(s.operands[1][0], "SA_OPERAND_CONFLICT", "LDP destinations must be distinct variables");
            if (!node.references.empty() && node.references != refs)
                fail(s.head, "SA_LIFETIME_MERGE", "register operand resolves differently across paths");
            node.references = std::move(refs);
            node.uses = std::move(uses);
            node.defs = std::move(defs);
        }
        return state;
    }

    void analyze() {
        incoming_.resize(nodes_.size());
        if (nodes_.empty()) return;
        State initial;
        initial.initialized.resize(variables_.size(), false);
        initial.full_initialized.resize(variables_.size(), false);
        incoming_[0] = initial;
        std::deque<int> queue{0};
        std::vector<bool> queued(nodes_.size(), false);
        queued[0] = true;
        while (!queue.empty()) {
            const int index = queue.front(); queue.pop_front(); queued[index] = false;
            State outgoing = transfer(index, *incoming_[index]);
            for (int target : nodes_[index].successors) {
                State edge = outgoing;
                prune(edge, nodes_[target].scope);
                if (!incoming_[target]) {
                    incoming_[target] = std::move(edge);
                    if (!queued[target]) { queue.push_back(target); queued[target] = true; }
                    continue;
                }
                auto &merged = *incoming_[target];
                if (merged.names != edge.names || merged.ended != edge.ended)
                    fail(nodes_[target].statement.head, "SA_LIFETIME_MERGE",
                         "register names or lifetimes disagree at a control-flow merge");
                bool changed = false;
                for (std::size_t id = 0; id < merged.initialized.size(); ++id) {
                    const bool value = merged.initialized[id] && edge.initialized[id];
                    if (value != merged.initialized[id]) { merged.initialized[id] = value; changed = true; }
                    const bool full = merged.full_initialized[id] && edge.full_initialized[id];
                    if (full != merged.full_initialized[id]) { merged.full_initialized[id] = full; changed = true; }
                }
                if (changed && !queued[target]) { queue.push_back(target); queued[target] = true; }
            }
        }
    }

    void validate_inline_data() const {
        for (std::size_t index : inline_data_nodes_)
            if (incoming_[index])
                fail(nodes_[index].statement.head, "SA_REQUIRES_CFG",
                     "data is reachable by instruction flow; branch around it before embedding literals");
    }

    void analyze_flags() {
        if (nodes_.empty()) return;
        std::vector<std::set<int>> incoming(nodes_.size());
        incoming[0].insert(-1); // external/raw NZCV state has no named producer.
        std::deque<int> queue{0};
        std::vector<bool> queued(nodes_.size(), false);
        queued[0] = true;
        while (!queue.empty()) {
            int index = queue.front(); queue.pop_front(); queued[index] = false;
            const auto &node = nodes_[index];
            if (!incoming_[index]) continue;
            if (node.flag_consumer >= 0 &&
                incoming[index] != std::set<int>{node.flag_consumer})
                fail(*node.statement.flags_consumer, "SA_FLAGS_CLOBBER",
                     "named NZCV value is absent or was overwritten on an incoming path");
            std::set<int> outgoing = incoming[index];
            if (machine(node.statement) && writes_flags(node.statement)) {
                outgoing.clear();
                outgoing.insert(node.flag_producer >= 0 ? node.flag_producer : -1);
            }
            for (int successor : node.successors) {
                if (!incoming_[successor]) continue;
                auto &target = incoming[successor];
                const auto old_size = target.size();
                target.insert(outgoing.begin(), outgoing.end());
                if (target.size() != old_size && !queued[successor]) {
                    queue.push_back(successor); queued[successor] = true;
                }
            }
        }
    }

    void fill_unreachable() {
        // Unreachable instructions still have to become legal GAS. Resolve their
        // written variable names against the nearest visible declaration or
        // rename in source order, without treating the block as a runtime edge.
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            auto &node = nodes_[i];
            if (incoming_[i] || !machine(node.statement)) continue;
            const auto &s = node.statement;
            if (s.name == "blr")
                fail(s.head, "SA_CALL_CONTRACT_REQUIRED", "indirect blr has no known local call contract");
            if (s.name == "br")
                fail(s.head, "SA_CONTROL_FLOW_CONTRACT", "indirect control flow requires an explicit contract");
            for (const auto &effect : node.effects) {
                const auto &op = s.operands[effect.operand];
                if (!effect.memory && !op.empty() && op[0].text == "#") continue;
                std::size_t start = effect.memory ? 1 : 0;
                std::size_t end = start;
                if (effect.memory)
                    while (end < op.size() && op[end].text != "," && op[end].text != "]") ++end;
                else end = op.size();
                if (start >= end) fail(op.empty() ? s.head : op[0], "SA_INVALID_OPERAND", "missing register operand");
                if (op[start].kind == TokenKind::reg) {
                    physical(op[start]);
                    continue;
                }
                const auto view = register_variable_view(op, start, end);
                int id = -1;
                for (std::size_t j = 0; j < i; ++j) {
                    const auto &earlier = nodes_[j];
                    if (earlier.variable >= 0 && ancestor(variables_[earlier.variable].scope, node.scope) &&
                        variables_[earlier.variable].name.text == op[view.name_index].text)
                        id = earlier.variable;
                    if (earlier.statement.kind == Statement::Kind::instruction &&
                        earlier.statement.name == "rename" && earlier.statement.operands.size() == 1) {
                        const auto &r = earlier.statement.operands[0];
                        if (r.size() == 4 && r[3].text == op[view.name_index].text) {
                            for (std::size_t k = 0; k < j; ++k)
                                if (nodes_[k].variable >= 0 &&
                                    ancestor(variables_[nodes_[k].variable].scope, node.scope) &&
                                    variables_[nodes_[k].variable].name.text == r[0].text)
                                    id = nodes_[k].variable;
                        }
                    }
                }
                if (id < 0)
                    fail(op[view.name_index], "SA_UNKNOWN_REGISTER", "unknown register variable in unreachable code");
                const int width = view.width ? view.width : variables_[id].width;
                if (std::none_of(node.references.begin(), node.references.end(),
                    [&](const Reference &ref) { return ref.operand == effect.operand && ref.variable == id; }))
                    node.references.push_back({effect.operand, start, end - start, id, width});
            }
        }
    }

    void color() {
        // Each static definition is an epoch. The expanded CFG records which
        // definition reaches an instruction on each path, including backedges.
        const int variable_count = static_cast<int>(variables_.size());
        if (variable_count > 4096)
            fail(variables_.back().name, "SA_ALLOCATION_BUDGET",
                 "value-epoch variable budget exhausted");
        initial_epoch_.resize(variable_count);
        write_epoch_.resize(nodes_.size());
        auto epoch = [&](int variable, const Token &origin) {
            int id = static_cast<int>(epoch_variable_.size());
            epoch_variable_.push_back(variable);
            epoch_origin_.push_back(origin);
            return id;
        };
        for (int v = 0; v < variable_count; ++v)
            initial_epoch_[v] = epoch(v, variables_[v].name);
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            for (int variable : nodes_[i].defs)
                write_epoch_[i][variable] = epoch(variable, nodes_[i].statement.head);
        const int epoch_count = static_cast<int>(epoch_variable_.size());
        std::vector<int> equal(epoch_count);
        for (int e = 0; e < epoch_count; ++e) equal[e] = e;
        auto root = [&](int e) {
            while (equal[e] != e) { equal[e] = equal[equal[e]]; e = equal[e]; }
            return e;
        };
        auto join = [&](int a, int b) {
            a = root(a); b = root(b);
            if (a != b) equal[std::max(a, b)] = std::min(a, b);
        };
        struct Path {
            int node;
            std::vector<int> values;
            std::vector<int> successors;
            std::set<int> uses, defs;
        };
        // A reaching value matters only while some future instruction can read
        // it before the next definition. Macro calls that write long-lived
        // variables must not distinguish paths after those values become dead.
        std::vector<std::set<int>> needed_in(nodes_.size());
        bool needed_changed = true;
        while (needed_changed) {
            needed_changed = false;
            for (std::size_t i = nodes_.size(); i-- > 0;) {
                if (!incoming_[i]) continue;
                std::set<int> out;
                for (int target : nodes_[i].successors)
                    if (incoming_[target])
                        out.insert(needed_in[target].begin(), needed_in[target].end());
                std::set<int> in = nodes_[i].uses;
                for (int v : out)
                    if (!nodes_[i].defs.contains(v) && !nodes_[i].kills.contains(v) &&
                        nodes_[i].variable != v)
                        in.insert(v);
                if (in != needed_in[i]) {
                    needed_in[i] = std::move(in);
                    needed_changed = true;
                }
            }
        }
        std::vector<Path> paths;
        std::map<std::pair<int, std::vector<int>>, int> known;
        std::deque<int> queue;
        auto add_path = [&](int node, std::vector<int> values) {
            auto key = std::make_pair(node, values);
            auto found = known.find(key);
            if (found != known.end()) return found->second;
            if (paths.size() >= 20000 ||
                (paths.size() + 1) * static_cast<std::size_t>(variable_count) > 2000000)
                fail(nodes_[node].statement.head, "SA_ALLOCATION_BUDGET",
                     "value-epoch CFG state budget exhausted");
            int id = static_cast<int>(paths.size());
            known.emplace(std::move(key), id);
            paths.push_back({node, std::move(values), {}, {}, {}});
            queue.push_back(id);
            return id;
        };
        std::vector<std::vector<bool>> active(nodes_.size(), std::vector<bool>(variable_count));
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (!incoming_[i]) continue;
            for (const auto &[name, stack] : incoming_[i]->names) {
                (void)name;
                for (const auto &binding : stack) active[i][binding.id] = true;
            }
        }
        if (!nodes_.empty()) add_path(0, std::vector<int>(variable_count, -1));
        while (!queue.empty()) {
            int path = queue.front(); queue.pop_front();
            const int node_id = paths[path].node;
            auto values = paths[path].values;
            auto &node = nodes_[node_id];
            if (node.variable >= 0)
                values[node.variable] = variables_[node.variable].incoming ?
                    initial_epoch_[node.variable] : -1;
            for (auto &ref : node.references) {
                const bool write = std::any_of(node.effects.begin(), node.effects.end(), [&](const Effect &effect) {
                    return effect.operand == ref.operand && effect.write;
                });
                int e = write ? write_epoch_[node_id].at(ref.variable) : values[ref.variable];
                if (e < 0)
                    fail(node.statement.operands[ref.operand][ref.start], "SA_REGISTER_UNINITIALIZED",
                         "register variable has no reaching definition");
                if (ref.epoch < 0) ref.epoch = e;
                else if (!write) join(ref.epoch, e);
                if (write) {
                    if (node.statement.name == "movk" ||
                        ((node.statement.name == "ldrb" || node.statement.name == "strb") &&
                         node.statement.operands.size() == 3 && ref.operand == 1)) {
                        const int previous = values[ref.variable];
                        if (previous < 0)
                            fail(node.statement.operands[ref.operand][ref.start],
                                 "SA_REGISTER_UNINITIALIZED", "MOVK needs an initialized destination");
                        join(previous, e);
                        paths[path].uses.insert(previous);
                    }
                    paths[path].defs.insert(e);
                    values[ref.variable] = e;
                }
                else paths[path].uses.insert(e);
            }
            for (int v : node.kills)
                if (v != node.variable) values[v] = -1;
            for (int target : node.successors) {
                if (!incoming_[target]) continue;
                auto next = values;
                for (int v = 0; v < variable_count; ++v)
                    if (!active[target][v] || !needed_in[target].contains(v)) next[v] = -1;
                int successor = add_path(target, std::move(next));
                paths[path].successors.push_back(successor);
            }
        }

        // Liveness and raw physical-register liveness are computed over the
        // same expanded graph, so branch alternatives never become a fake
        // simultaneous pressure constraint.
        std::vector<std::set<int>> live_in(paths.size()), live_out(paths.size());
        std::vector<std::set<int>> raw_in(paths.size()), raw_out(paths.size());
        bool changed = true;
        while (changed) {
            changed = false;
            for (std::size_t p = paths.size(); p-- > 0;) {
                const auto &path = paths[p];
                const auto &node = nodes_[path.node];
                std::set<int> out, raw;
                for (int next : path.successors) {
                    out.insert(live_in[next].begin(), live_in[next].end());
                    raw.insert(raw_in[next].begin(), raw_in[next].end());
                }
                std::set<int> in = path.uses;
                for (int e : out)
                    if (!node.defs.contains(epoch_variable_[e]) &&
                        !node.kills.contains(epoch_variable_[e])) in.insert(e);
                std::set<int> physical = node.physical_reads;
                for (int r : raw)
                    if (!node.physical_writes.contains(r)) physical.insert(r);
                if (in != live_in[p] || out != live_out[p] ||
                    physical != raw_in[p] || raw != raw_out[p]) {
                    live_in[p] = std::move(in); live_out[p] = std::move(out);
                    raw_in[p] = std::move(physical); raw_out[p] = std::move(raw);
                    changed = true;
                }
            }
        }

        std::vector<std::set<int>> conflict(epoch_count);
        std::vector<std::array<bool, 31>> allowed(epoch_count);
        std::vector<bool> operand_bound(epoch_count);
        for (int e = 0; e < epoch_count; ++e) {
            allowed[e].fill(true);
            int fixed = variables_[epoch_variable_[e]].fixed;
            if (fixed >= 0)
                for (int r = 0; r <= 30; ++r) allowed[e][r] = r == fixed;
        }
        auto edge = [&](int a, int b) {
            if (a == b) return;
            conflict[a].insert(b); conflict[b].insert(a);
        };
        auto clique = [&](const std::set<int> &items) {
            for (int a : items) for (int b : items) edge(a, b);
        };
        for (std::size_t p = 0; p < paths.size(); ++p) {
            const auto &path = paths[p];
            const auto &node = nodes_[path.node];
            clique(live_in[p]); clique(live_out[p]); clique(path.uses);
            clique(path.defs);
            for (int d : path.defs) for (int l : live_out[p]) edge(d, l);
            std::set<int> present = live_in[p];
            present.insert(live_out[p].begin(), live_out[p].end());
            present.insert(path.defs.begin(), path.defs.end());
            std::set<int> fixed_resources;
            for (int v : active_fixed(*incoming_[path.node]))
                fixed_resources.insert(variables_[v].fixed);
            for (int e : present) {
                if (variables_[epoch_variable_[e]].fixed >= 0) continue;
                for (int r = 0; r <= 30; ++r)
                    if (reserved_by_scope_[node.scope][r] || fixed_resources.contains(r))
                        allowed[e][r] = false;
            }
            for (int e : live_in[p]) {
                if (variables_[epoch_variable_[e]].fixed >= 0) continue;
                for (int r : node.physical_reads) {
                    allowed[e][r] = false; operand_bound[e] = true;
                }
            }
            for (int e : live_out[p]) {
                if (variables_[epoch_variable_[e]].fixed >= 0) continue;
                for (int r : node.physical_writes) {
                    allowed[e][r] = false; operand_bound[e] = true;
                }
            }
            for (int e : path.defs) {
                if (variables_[epoch_variable_[e]].fixed >= 0) continue;
                if (node.statement.name == "ldp")
                    for (int r : node.physical_writes) {
                        allowed[e][r] = false; operand_bound[e] = true;
                    }
                for (int r : raw_out[p]) {
                    allowed[e][r] = false; operand_bound[e] = true;
                }
            }
        }
        // Unreachable instructions still need concrete GAS registers; they
        // cannot affect the allocation proof for reachable code.
        for (auto &node : nodes_)
            if (!incoming_[&node - nodes_.data()])
                for (auto &ref : node.references)
                    ref.epoch = initial_epoch_[ref.variable];

        std::map<int, int> group_index;
        std::vector<int> group_epoch;
        std::vector<std::array<bool, 31>> candidates;
        std::vector<bool> group_operand;
        for (int e = 0; e < epoch_count; ++e) {
            int representative = root(e);
            if (!group_index.contains(representative)) {
                int g = static_cast<int>(group_epoch.size());
                group_index[representative] = g;
                group_epoch.push_back(representative);
                candidates.push_back(allowed[e]);
                group_operand.push_back(operand_bound[e]);
            } else {
                int g = group_index[representative];
                for (int r = 0; r <= 30; ++r) candidates[g][r] &= allowed[e][r];
                group_operand[g] = group_operand[g] || operand_bound[e];
            }
        }
        const int groups = static_cast<int>(group_epoch.size());
        std::vector<std::set<int>> edges(groups);
        for (int e = 0; e < epoch_count; ++e)
            for (int other : conflict[e]) {
                int a = group_index[root(e)], b = group_index[root(other)];
                if (a == b)
                    fail(epoch_origin_[e], "SA_OPERAND_CONFLICT",
                         "one instruction operand requires interfering value epochs to share a register");
                edges[a].insert(b);
            }
        for (int g = 0; g < groups; ++g)
            if (std::none_of(candidates[g].begin(), candidates[g].end(), [](bool value) { return value; }))
                fail(epoch_origin_[group_epoch[g]], group_operand[g] ? "SA_OPERAND_CONFLICT" :
                     "SA_ALLOCATION_IMPOSSIBLE", "value epoch has no permitted physical register");
        auto pressure = [&](const std::set<int> &items) {
            std::set<int> simultaneous;
            std::set<int> resources;
            for (int e : items) simultaneous.insert(group_index[root(e)]);
            for (int g : simultaneous)
                for (int r = 0; r <= 30; ++r)
                    if (candidates[g][r]) resources.insert(r);
            if (simultaneous.size() > resources.size()) {
                const int g = *simultaneous.begin();
                fail(epoch_origin_[group_epoch[g]], "SA_ALLOCATION_IMPOSSIBLE",
                     "proven pressure: required " + std::to_string(simultaneous.size()) +
                     " registers, available " + std::to_string(resources.size()));
            }
        };
        for (std::size_t p = 0; p < paths.size(); ++p) {
            pressure(live_in[p]); pressure(live_out[p]); pressure(paths[p].uses);
        }
        std::vector<int> order(groups);
        for (int g = 0; g < groups; ++g) order[g] = g;
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            if (edges[a].size() != edges[b].size()) return edges[a].size() > edges[b].size();
            int ca = std::count(candidates[a].begin(), candidates[a].end(), true);
            int cb = std::count(candidates[b].begin(), candidates[b].end(), true);
            return ca < cb;
        });
        std::vector<int> colors(groups, -1);
        auto fits = [&](int g, int r) {
            if (!candidates[g][r]) return false;
            for (int other : edges[g]) if (colors[other] == r) return false;
            return true;
        };
        bool greedy = true;
        for (int g : order) {
            for (int r = 0; r <= 30; ++r)
                if (fits(g, r)) { colors[g] = r; break; }
            if (colors[g] < 0) { greedy = false; break; }
        }
        std::size_t steps = 0;
        bool exhausted = false;
        if (!greedy) {
            std::fill(colors.begin(), colors.end(), -1);
            std::function<bool(std::size_t)> search = [&](std::size_t position) {
                if (position == order.size()) return true;
                if (steps >= search_budget_) { exhausted = true; return false; }
                ++steps;
                int g = order[position];
                for (int r = 0; r <= 30; ++r) {
                    if (!fits(g, r)) continue;
                    colors[g] = r;
                    if (search(position + 1)) return true;
                    colors[g] = -1;
                    if (exhausted) return false;
                }
                return false;
            };
            if (!search(0))
                fail(group_epoch.empty() ? Token{TokenKind::identifier, "", 1, 1} :
                     epoch_origin_[group_epoch[order.front()]],
                     exhausted ? "SA_ALLOCATION_BUDGET" : "SA_ALLOCATION_IMPOSSIBLE",
                     exhausted ? "exact register search budget exhausted" :
                     "exact register search proved the constraints unsatisfiable");
        }
        epoch_assignment_.resize(epoch_count);
        for (int e = 0; e < epoch_count; ++e)
            epoch_assignment_[e] = colors[group_index[root(e)]];
        if (report_ || info_) {
            std::vector<int> first_line(epoch_count, -1), last_line(epoch_count, -1);
            std::size_t maximum_pressure = 0;
            auto observe = [&](const std::set<int> &items, int line) {
                std::set<int> simultaneous;
                for (int e : items) {
                    simultaneous.insert(group_index[root(e)]);
                    if (first_line[e] < 0 || line < first_line[e]) first_line[e] = line;
                    if (line > last_line[e]) last_line[e] = line;
                }
                maximum_pressure = std::max(maximum_pressure, simultaneous.size());
            };
            for (std::size_t p = 0; p < paths.size(); ++p) {
                const auto &statement = nodes_[paths[p].node].statement;
                if (!machine(statement)) continue;
                int line = statement.head.line;
                observe(live_in[p], line);
                observe(live_out[p], line);
                observe(paths[p].defs, line);
            }
            std::size_t conflict_edges = 0;
            for (const auto &neighbors : edges) conflict_edges += neighbors.size();
            if (info_) {
                info_->solver = greedy ? "greedy" : "exact";
                info_->states = paths.size();
                info_->maximum_pressure = maximum_pressure;
                info_->conflict_edges = conflict_edges / 2;
                info_->conflicts_omitted = 0;
                info_->search_steps = steps;
                info_->variables.clear();
                info_->epochs.clear();
                info_->reservations.clear();
                info_->conflicts.clear();
                for (int v = 0; v < variable_count; ++v) {
                    const auto &variable = variables_[v];
                    info_->variables.push_back({static_cast<std::size_t>(v), variable.name,
                                                variable.width, variable.fixed,
                                                variable.scope, variable.incoming, {}});
                }
                for (std::size_t n = 0; n < nodes_.size(); ++n) {
                    const auto &node = nodes_[n];
                    if (node.statement.kind == Statement::Kind::instruction &&
                        node.statement.name == "forget")
                        for (int id : node.kills)
                            info_->variables[id].ends.push_back({node.statement.head, "forget"});
                    if (node.statement.kind != Statement::Kind::scope_end || !incoming_[n]) continue;
                    for (const auto &[name, stack] : incoming_[n]->names) {
                        (void)name;
                        for (const auto &binding : stack)
                            if (variables_[binding.id].scope == node.scope)
                                info_->variables[binding.id].ends.push_back({node.statement.head, "scope_exit"});
                    }
                }
                for (int e = 0; e < epoch_count; ++e)
                    info_->epochs.push_back({static_cast<std::size_t>(e),
                                             static_cast<std::size_t>(epoch_variable_[e]),
                                             epoch_origin_[e], epoch_assignment_[e],
                                             first_line[e], last_line[e]});
                for (const auto &reserved : reserved_by_scope_) {
                    std::vector<int> resources;
                    for (int r = 0; r <= 30; ++r)
                        if (reserved[r]) resources.push_back(r);
                    info_->reservations.push_back(std::move(resources));
                }
                for (int g = 0; g < groups; ++g)
                    for (int other : edges[g])
                        if (other > g) {
                            if (info_->conflicts.size() < 128)
                                info_->conflicts.emplace_back(group_epoch[g], group_epoch[other]);
                            else ++info_->conflicts_omitted;
                        }
            }
            if (report_) {
            *report_ = "SA register allocation\nsolver=" + std::string(greedy ? "greedy" : "exact") +
                "\nclass=AArch64 GPR" +
                "\nstates=" + std::to_string(paths.size()) +
                "\nepochs=" + std::to_string(epoch_count) +
                "\nmaximum_pressure=" + std::to_string(maximum_pressure) +
                "\nconflict_edges=" + std::to_string(conflict_edges / 2) +
                "\nsearch_steps=" + std::to_string(steps) + "\n";
            for (std::size_t scope = 0; scope < reserved_by_scope_.size(); ++scope) {
                *report_ += "reserved scope=" + std::to_string(scope) + ":";
                for (int r = 0; r <= 30; ++r)
                    if (reserved_by_scope_[scope][r]) *report_ += " x" + std::to_string(r);
                *report_ += "\n";
            }
            for (int v = 0; v < variable_count; ++v)
                if (variables_[v].fixed >= 0)
                    *report_ += "fixed " + variables_[v].name.text + " @x" +
                        std::to_string(variables_[v].fixed) + "\n";
            for (int e = 0; e < epoch_count; ++e)
                *report_ += "epoch " + std::to_string(e) + " " +
                    variables_[epoch_variable_[e]].name.text + " " +
                    std::to_string(epoch_origin_[e].line) + ":" +
                    std::to_string(epoch_origin_[e].column) + " @x" +
                    std::to_string(epoch_assignment_[e]) + " live_lines=" +
                    (first_line[e] < 0 ? std::string("unused") :
                     std::to_string(first_line[e]) + "-" + std::to_string(last_line[e])) + "\n";
            for (int r = 0; r <= 30; ++r) {
                std::vector<int> sharing;
                for (int e = 0; e < epoch_count; ++e)
                    if (first_line[e] >= 0 && epoch_assignment_[e] == r) sharing.push_back(e);
                if (sharing.size() < 2) continue;
                *report_ += "reuse @x" + std::to_string(r) + ":";
                for (int e : sharing) *report_ += " " + std::to_string(e);
                *report_ += "\n";
            }
            std::size_t listed = 0;
            for (int g = 0; g < groups; ++g)
                for (int other : edges[g]) {
                    if (other <= g) continue;
                    if (listed++ < 128)
                        *report_ += "conflict " + std::to_string(group_epoch[g]) + " " +
                            std::to_string(group_epoch[other]) + "\n";
                }
            if (listed > 128)
                *report_ += "conflicts_omitted=" + std::to_string(listed - 128) + "\n";
            }
        }
    }

    std::vector<Statement> emit() {
        std::vector<Statement> output;
        if (info_) info_->references.clear();
        for (auto &node : nodes_) {
            Statement s = node.statement;
            if (s.kind == Statement::Kind::scope_begin || s.kind == Statement::Kind::scope_end ||
                s.kind == Statement::Kind::extern_decl ||
                (s.kind == Statement::Kind::instruction &&
                 (s.name == "reg" || s.name == "reserve" || s.name == "forget" || s.name == "rename")))
                continue;
            if (s.kind == Statement::Kind::label && node.scope != 0 &&
                !s.name.starts_with(".L") &&
                !exported_labels_.contains(static_cast<int>(&node - nodes_.data())))
                s.name = ".Lsa_s" + std::to_string(node.scope) + "_" + s.name;
            if (machine(s) && branch(s.name)) {
                const std::size_t operand = (s.name == "tbz" || s.name == "tbnz") ? 2 :
                    (s.name == "cbz" || s.name == "cbnz") ? 1 : 0;
                const auto &target = nodes_[node.target];
                s.operands[operand][0].text = target.scope == 0 ||
                    target.statement.name.starts_with(".L") || exported_labels_.contains(node.target) ?
                    target.statement.name :
                    ".Lsa_s" + std::to_string(target.scope) + "_" + target.statement.name;
            }
            if (machine(s) && s.name == "adr" && node.target >= 0) {
                const auto &target = nodes_[node.target];
                s.operands[1][0].text = target.scope == 0 ||
                    target.statement.name.starts_with(".L") || exported_labels_.contains(node.target) ?
                    target.statement.name :
                    ".Lsa_s" + std::to_string(target.scope) + "_" + target.statement.name;
            }
            if (info_)
                for (const auto &ref : node.references) {
                    const auto &operand = s.operands[ref.operand];
                    const std::size_t name = operand[ref.start].text == ":" ? ref.start + 3 : ref.start;
                    const bool write = std::any_of(node.effects.begin(), node.effects.end(),
                        [&](const Effect &effect) { return effect.operand == ref.operand && effect.write; });
                    info_->references.push_back({output.size() + 1,
                        static_cast<std::size_t>(ref.variable), static_cast<std::size_t>(ref.epoch),
                        operand[name], ref.width, epoch_assignment_[ref.epoch], write});
                }
            auto refs = node.references;
            std::sort(refs.begin(), refs.end(), [](const Reference &a, const Reference &b) {
                if (a.operand != b.operand) return a.operand > b.operand;
                return a.start > b.start;
            });
            for (const auto &ref : refs) {
                auto &op = s.operands[ref.operand];
                Token at = op[ref.start];
                Token replacement{TokenKind::reg,
                                  std::string("@") + (ref.width == 64 ? "x" : "w") +
                                  std::to_string(epoch_assignment_[ref.epoch]),
                                  at.line, at.column, at.path, at.layout_column, at.generated, at.expansion_trace};
                replacement.expansion_frames = at.expansion_frames;
                op.erase(op.begin() + ref.start, op.begin() + ref.start + ref.length);
                op.insert(op.begin() + ref.start, std::move(replacement));
            }
            output.push_back(std::move(s));
        }
        return output;
    }
};

} // namespace

std::vector<Statement> resolve_controlflow(const std::vector<Statement> &statements,
                                           std::size_t search_budget, std::string *report,
                                           AllocationInfo *info, bool fragment) {
    return ControlFlow(search_budget, report, info, fragment).run(statements);
}

} // namespace sa
