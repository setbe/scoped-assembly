#include "sa/registers.hpp"
#include "sa/register_view.hpp"
#include "sa/system_names.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace sa {
namespace {

struct Physical {
    int index = -1; // -1: SP/ZR or unsupported; 0..30: GPR resource.
    int width = 0;
};

Physical physical(const Token &token) {
    if (token.kind != TokenKind::reg)
        fail(token, "SA_INVALID_REGISTER", "expected physical register with '@'");
    const auto &s = token.text;
    if (s == "@sp") return {-1, 64};
    if (s == "@wsp") return {-1, 32};
    if (s == "@xzr") return {-1, 64};
    if (s == "@wzr") return {-1, 32};
    if (s.size() < 3 || (s[1] != 'x' && s[1] != 'w'))
        fail(token, "SA_INVALID_REGISTER", "expected an AArch64 general-purpose register such as @x0 or @w0");
    std::string_view digits(s.data() + 2, s.size() - 2);
    int index = -1;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
    if (ec != std::errc{} || end != digits.data() + digits.size() || index < 0 || index > 30 ||
        (digits.size() > 1 && digits[0] == '0'))
        fail(token, "SA_INVALID_REGISTER", "unknown AArch64 GPR");
    return {index, s[1] == 'x' ? 64 : 32};
}

struct Variable {
    Token declaration;
    int width = 0;
    int fixed = -1;
    bool active = true;
    bool full_initialized = false;
    int epoch = -1;
    int start = 0;
    int end = -1;
};

struct Epoch {
    int variable = -1;
    int start = 0;
    int end = 0; // half-open time interval
    int assigned = -1;
};

struct Reference {
    std::size_t statement = 0;
    std::size_t operand = 0;
    std::size_t start = 0;
    std::size_t length = 0;
    int epoch = -1;
    int width = 0;
};

bool overlap(int a_start, int a_end, int b_start, int b_end) {
    return a_start < b_end && b_start < a_end;
}

class Resolver {
public:
    std::vector<Statement> run(const std::vector<Statement> &input) {
        const bool has_variables = std::any_of(input.begin(), input.end(), [](const Statement &s) {
            return (s.kind == Statement::Kind::instruction && s.name == "reg") ||
                   s.kind == Statement::Kind::entry_decl;
        });
        bool runtime_seen = false;
        bool entry_seen = false;
        for (const auto &s : input) {
            if (s.kind == Statement::Kind::entry_decl) {
                if (entry_seen || runtime_seen)
                    fail(s.head, "SA_ENTRY_CONTRACT", "only one entry block is allowed, and it must come before executable instructions");
                entry_seen = true;
                process_entry(s);
                continue;
            }
            if (s.kind == Statement::Kind::label) {
                if (has_variables)
                    fail(s.head, "SA_REQUIRES_CFG", "a label in this instruction stream needs a control-flow block; use an entry block for the starting label");
                output_.push_back(s);
                continue;
            }
            if (s.kind == Statement::Kind::directive) {
                if (has_variables && (runtime_seen || entry_seen) &&
                    (s.name == ".section" || s.name == ".byte" || s.name == ".hword" ||
                     s.name == ".word" || s.name == ".quad" || s.name == ".ascii" ||
                     s.name == ".asciz" || s.name == ".space" || s.name == ".balign" ||
                     s.name == ".p2align"))
                    fail(s.head, "SA_REQUIRES_CFG",
                         "section changes and data directives cannot appear inside this linear register-variable instruction stream");
                output_.push_back(s);
                continue;
            }
            if (s.kind != Statement::Kind::instruction)
                fail(s.head, "SA_INTERNAL", "unresolved statement reached register pass");
            if (s.name == "reg") { declaration(s.operands, s.head, false); continue; }
            if (s.name == "reserve") { reserve(s.operands, s.head); continue; }
            if (s.name == "forget") { forget(s); continue; }
            if (s.name == "rename") { rename(s); continue; }
            runtime_seen = true;
            if (has_variables && (s.name == "b" || s.name.starts_with("b.") ||
                                  s.name == "cbz" || s.name == "cbnz" ||
                                  s.name == "tbz" || s.name == "tbnz"))
                fail(s.head, "SA_REQUIRES_CFG", "a branch in this instruction stream needs a control-flow block");
            instruction(s);
        }
        const int finish = 2 * instruction_count_ + 1;
        for (auto &v : variables_) if (v.end < 0) v.end = finish;
        assign();
        substitute();
        return output_;
    }

private:
    struct EndedName { std::string reason; Token site; };
    std::vector<Statement> output_;
    std::vector<Variable> variables_;
    std::vector<Epoch> epochs_;
    std::vector<Reference> references_;
    std::map<std::string, int> active_;
    std::map<std::string, EndedName> ended_;
    std::array<int, 31> fixed_owner_{}; // Zero-initialized, stores variable ID + 1.
    std::array<bool, 31> reserved_{};
    std::array<bool, 31> explicit_{};
    int instruction_count_ = 0;

    static void require_count(const Statement &s, std::size_t count) {
        if (s.operands.size() != count)
            fail(s.head, "SA_OPERAND_COUNT", "'" + s.name + "' requires " + std::to_string(count) + " operands");
    }

    void process_entry(const Statement &s) {
        for (const auto &line : s.fields) {
            if (line.empty() || line[0].kind != TokenKind::identifier)
                fail(s.head, "SA_ENTRY_CONTRACT", "entry accepts register and reserve declarations only");
            if (line[0].text == "reg") {
                declaration({Operand(line.begin() + 1, line.end())}, line[0], true);
            } else if (line[0].text == "reserve") {
                std::vector<Operand> operands;
                Operand current;
                for (std::size_t i = 1; i < line.size(); ++i) {
                    if (line[i].text == ",") {
                        if (current.empty()) fail(line[i], "SA_ENTRY_CONTRACT", "empty reservation");
                        operands.push_back(std::move(current)); current.clear();
                    } else current.push_back(line[i]);
                }
                if (!current.empty()) operands.push_back(std::move(current));
                reserve(operands, line[0]);
            } else {
                fail(line[0], "SA_ENTRY_CONTRACT", "entry accepts register and reserve declarations only");
            }
        }
        output_.push_back({Statement::Kind::label, s.head, s.name, {}, {}});
    }

    void declaration(const std::vector<Operand> &operands, const Token &at, bool entry) {
        if (operands.size() != 1 || operands[0].size() < 2 || operands[0].size() > 4)
            fail(at, "SA_REGISTER_DECL", "expected 'reg u32|u64 name [@wN|@xN] [in]'");
        const auto &op = operands[0];
        if (op[0].text != "u32" && op[0].text != "u64")
            fail(op[0], "SA_REGISTER_CLASS", "register variables must use u32 or u64; for example, reg u64 value");
        if (op[1].kind != TokenKind::identifier)
            fail(op[1], "SA_REGISTER_DECL", "expected register variable name");
        if (op[1].text.starts_with("__") && !op[1].internal_name)
            fail(op[1], "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
        check_register_variable_name(op[1]);
        if (active_.contains(op[1].text))
            fail(op[1], "SA_REGISTER_REDECLARED", "register variable is already active");
        const int width = op[0].text == "u64" ? 64 : 32;
        int fixed = -1;
        bool incoming = false;
        if (op.size() >= 3) {
            if (op[2].kind != TokenKind::reg)
                fail(op[2], "SA_REGISTER_DECL", "expected fixed register before 'in'");
            Physical p = physical(op[2]);
            if (p.index < 0 || p.width != width)
                fail(op[2], "SA_FIXED_REGISTER", "fixed register must be an allocatable GPR of matching width");
            fixed = p.index;
        }
        if (op.size() == 4) {
            if (op[3].text != "in") fail(op[3], "SA_REGISTER_DECL", "expected 'in'");
            incoming = true;
        }
        if (incoming && (!entry || fixed < 0))
            fail(op.back(), "SA_ENTRY_CONTRACT", "'in' requires a fixed register inside an entry block");
        if (fixed >= 0 && fixed_owner_[fixed])
            fail(op[1], "SA_FIXED_CONFLICT", "physical register is owned by another active variable");
        const int id = static_cast<int>(variables_.size());
        variables_.push_back({op[1], width, fixed, true, incoming && width == 64,
                              -1, 2 * instruction_count_, -1});
        active_[op[1].text] = id;
        ended_.erase(op[1].text);
        if (fixed >= 0) fixed_owner_[fixed] = id + 1;
        if (incoming) {
            int tick = 2 * instruction_count_;
            int epoch = static_cast<int>(epochs_.size());
            epochs_.push_back({id, tick, tick + 1, fixed});
            variables_[id].epoch = epoch;
        }
    }

    void reserve(const std::vector<Operand> &operands, const Token &at) {
        if (operands.empty()) fail(at, "SA_RESERVE", "reserve requires physical registers");
        for (const auto &op : operands) {
            if (op.size() != 1 || op[0].kind != TokenKind::reg)
                fail(op.front(), "SA_RESERVE", "reserve requires @xN or @wN");
            const auto p = physical(op[0]);
            if (p.index < 0)
                fail(op[0], "SA_RESERVE", "SP and zero registers cannot be reserved for allocation");
            reserved_[p.index] = true;
        }
    }

    int lookup(const Token &name) const {
        const auto found = active_.find(name.text);
        if (found != active_.end()) return found->second;
        const auto ended = ended_.find(name.text);
        if (ended != ended_.end()) {
            const bool forgotten = ended->second.reason == "forget";
            fail_related(name, forgotten ? "SA_REGISTER_USE_AFTER_FORGET" : "SA_REGISTER_RENAMED",
                         "register variable '" + name.text + "' is no longer available",
                         {forgotten ? "lifetime ended here" : "renamed here",
                          ended->second.site.path, ended->second.site.line,
                          ended->second.site.column,
                          std::max<std::size_t>(1, ended->second.site.text.size())});
        }
        fail(name, "SA_UNKNOWN_REGISTER", "unknown register variable '" + name.text + "'");
    }

    void forget(const Statement &s) {
        if (s.operands.empty()) fail(s.head, "SA_OPERAND_COUNT", "forget requires at least one name");
        std::set<int> seen;
        for (const auto &op : s.operands) {
            if (op.size() != 1 || op[0].kind != TokenKind::identifier)
                fail(op.front(), "SA_REGISTER_DECL", "forget requires register variable names");
            const auto found = active_.find(op[0].text);
            if (found == active_.end()) {
                if (ended_.contains(op[0].text) && ended_.at(op[0].text).reason == "forget")
                    fail(op[0], "SA_DOUBLE_FORGET", "register variable was already forgotten");
                lookup(op[0]);
            }
            if (!seen.insert(found->second).second)
                fail(op[0], "SA_DOUBLE_FORGET", "register variable listed twice");
        }
        for (const auto &op : s.operands) {
            int id = active_.at(op[0].text);
            auto &v = variables_[id];
            v.active = false;
            v.end = 2 * instruction_count_;
            if (v.fixed >= 0) fixed_owner_[v.fixed] = 0;
            active_.erase(op[0].text);
            ended_[op[0].text] = {"forget", op[0]};
        }
    }

    void rename(const Statement &s) {
        require_count(s, 1);
        const auto &op = s.operands[0];
        if (op.size() != 4 || op[0].kind != TokenKind::identifier || op[1].text != "-" ||
            op[2].text != ">" || op[3].kind != TokenKind::identifier)
            fail(s.head, "SA_REGISTER_DECL", "expected 'rename old -> new'");
        if (op[3].text.starts_with("__") && !op[3].internal_name)
            fail(op[3], "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
        check_register_variable_name(op[3]);
        const int id = lookup(op[0]);
        if (active_.contains(op[3].text))
            fail(op[3], "SA_REGISTER_REDECLARED", "new register variable name is active");
        active_.erase(op[0].text);
        ended_[op[0].text] = {"rename", op[0]};
        ended_.erase(op[3].text);
        active_[op[3].text] = id;
    }

    struct Access {
        std::size_t operand;
        bool write;
        bool memory;
    };

    static std::vector<Access> accesses(const Statement &s) {
        const auto &n = s.name;
        if (n == "add" || n == "sub" || n == "and" || n == "orr" || n == "eor") {
            require_count(s, 3);
            return {{1, false, false}, {2, false, false}, {0, true, false}};
        }
        if (n == "cmp") { require_count(s, 2); return {{0, false, false}, {1, false, false}}; }
        if (n == "rev") { require_count(s, 2); return {{1, false, false}, {0, true, false}}; }
        if (n == "ldr") { require_count(s, 2); return {{1, false, true}, {0, true, false}}; }
        if (n == "str") { require_count(s, 2); return {{0, false, false}, {1, false, true}}; }
        if (n == "cbz" || n == "cbnz") { require_count(s, 2); return {{0, false, false}}; }
        if (n == "tbz" || n == "tbnz") { require_count(s, 3); return {{0, false, false}}; }
        if (n == "b" || n.starts_with("b.")) return {};
        fail(s.head, "SA_UNSUPPORTED_INSTRUCTION", "this instruction is not supported with register variables");
    }

    struct ParsedOperand {
        bool physical_register = false;
        int resource = -1;
        int variable = -1;
        int width = 0;
        std::size_t start = 0;
        std::size_t length = 0;
    };

    ParsedOperand parse_register(const Operand &op, bool memory) {
        std::size_t start = 0, end = op.size();
        if (memory) {
            if (op.size() < 3 || op[0].text != "[")
                fail(op.front(), "SA_INVALID_OPERAND", "expected memory operand");
            start = 1; end = start;
            while (end < op.size() && op[end].text != "," && op[end].text != "]") ++end;
        }
        if (start >= end) fail(op.front(), "SA_INVALID_OPERAND", "missing register operand");
        if (op[start].kind == TokenKind::reg) {
            if (end != start + 1)
                fail(op[start], "SA_INVALID_OPERAND", "invalid physical register operand");
            const auto p = physical(op[start]);
            if (p.index >= 0) explicit_[p.index] = true;
            return {true, p.index, -1, p.width, start, 1};
        }
        const auto view = register_variable_view(op, start, end);
        const auto &name = op[view.name_index];
        if (!active_.contains(name.text) && !ended_.contains(name.text) &&
            (name.text == "sp" || name.text == "wsp" ||
             name.text == "xzr" || name.text == "wzr" ||
             ((name.text.size() >= 2) &&
              (name.text[0] == 'x' || name.text[0] == 'w') &&
              std::all_of(name.text.begin() + 1, name.text.end(),
                          [](char c) { return c >= '0' && c <= '9'; }))))
            fail(name, "SA_INVALID_OPERAND", "physical register must start with '@'");
        const int id = lookup(name);
        const int width = view.width ? view.width : variables_[id].width;
        return {false, -1, id, width, start, end - start};
    }

    void instruction(const Statement &s) {
        const auto effects = accesses(s);
        const std::size_t output_index = output_.size();
        output_.push_back(s);
        const int read_tick = 2 * instruction_count_;
        const int write_tick = read_tick + 1;
        for (const auto &effect : effects) {
            if (!effect.memory && !s.operands[effect.operand].empty() &&
                s.operands[effect.operand][0].text == "#") continue;
            const auto parsed = parse_register(s.operands[effect.operand], effect.memory);
            if (parsed.physical_register) {
                if (effect.write && parsed.resource >= 0 && fixed_owner_[parsed.resource])
                    fail(s.operands[effect.operand][parsed.start], "SA_FIXED_CLOBBER",
                         "direct write overlaps a fixed register variable");
                continue;
            }
            auto &variable = variables_[parsed.variable];
            if (effect.write) {
                const int epoch = static_cast<int>(epochs_.size());
                epochs_.push_back({parsed.variable, write_tick, write_tick + 1, variable.fixed});
                variable.epoch = epoch;
                variable.full_initialized = true;
                references_.push_back({output_index, effect.operand, parsed.start, parsed.length, epoch, parsed.width});
            } else {
                if (variable.epoch < 0)
                    fail(s.operands[effect.operand][parsed.start], "SA_REGISTER_UNINITIALIZED",
                         "register variable may be read before initialization");
                if (parsed.width == 64 && !variable.full_initialized)
                    fail(s.operands[effect.operand][parsed.start], "SA_REGISTER_UNINITIALIZED",
                         "64-bit view reads an undefined high half of an incoming 32-bit register");
                const int epoch = variable.epoch;
                epochs_[epoch].end = std::max(epochs_[epoch].end, read_tick + 1);
                references_.push_back({output_index, effect.operand, parsed.start, parsed.length, epoch, parsed.width});
            }
        }
        ++instruction_count_;
    }

    void assign() {
        // Reserve every directly named physical GPR for explicit source use.
        // Keep physical operands unavailable to automatic allocation throughout
        // a linear instruction stream.
        std::vector<int> autos;
        for (std::size_t e = 0; e < epochs_.size(); ++e)
            if (variables_[epochs_[e].variable].fixed < 0) autos.push_back(static_cast<int>(e));
        if (autos.size() > 4096)
            fail(variables_[epochs_[autos.back()].variable].declaration,
                 "SA_ALLOCATION_BUDGET", "too many automatically allocated values in one linear instruction stream (limit: 4096)");
        auto candidates = [&](int epoch) {
            std::vector<int> result;
            const auto &e = epochs_[epoch];
            for (int r = 0; r <= 30; ++r) {
                if (reserved_[r] || explicit_[r]) continue;
                bool conflict = false;
                for (const auto &v : variables_)
                    if (v.fixed == r && overlap(e.start, e.end, v.start, v.end)) { conflict = true; break; }
                if (!conflict) result.push_back(r);
            }
            return result;
        };
        std::vector<std::vector<int>> choices(epochs_.size());
        std::vector<int> events;
        for (int id : autos) {
            choices[id] = candidates(id);
            events.push_back(epochs_[id].start);
            events.push_back(epochs_[id].end);
            if (choices[id].empty())
                fail(variables_[epochs_[id].variable].declaration,
                     "SA_ALLOCATION_IMPOSSIBLE", "no GPR is available for this value epoch");
        }
        std::sort(events.begin(), events.end());
        events.erase(std::unique(events.begin(), events.end()), events.end());
        for (int tick : events) {
            unsigned live = 0;
            std::uint32_t available = 0;
            for (int id : autos) {
                if (epochs_[id].start <= tick && tick < epochs_[id].end) {
                    ++live;
                    for (int r : choices[id]) available |= std::uint32_t{1} << r;
                }
            }
            if (live > static_cast<unsigned>(std::popcount(available)))
                fail(variables_[epochs_[autos.back()].variable].declaration,
                     "SA_ALLOCATION_IMPOSSIBLE", "simultaneously live values exceed available GPRs; spilling is forbidden");
        }
        std::size_t search_steps = 0;
        std::function<bool(std::size_t)> search = [&](std::size_t position) {
            if (position == autos.size()) return true;
            if (++search_steps > 1000000) return false;
            const int id = autos[position];
            const auto &current = epochs_[id];
            for (int r : choices[id]) {
                bool conflict = false;
                for (std::size_t previous = 0; previous < position; ++previous) {
                    const auto &other = epochs_[autos[previous]];
                    if (other.assigned == r && overlap(current.start, current.end, other.start, other.end)) {
                        conflict = true; break;
                    }
                }
                if (conflict) continue;
                epochs_[id].assigned = r;
                if (search(position + 1)) return true;
                epochs_[id].assigned = -1;
            }
            return false;
        };
        if (!search(0)) {
            const Token at = autos.empty() ? Token{TokenKind::identifier, "", 1, 1}
                                           : variables_[epochs_[autos.back()].variable].declaration;
            if (search_steps > 1000000)
                fail(at, "SA_ALLOCATION_BUDGET", "register allocation search ran out of its budget; increase --allocation-budget or reduce register pressure");
            fail(at, "SA_ALLOCATION_IMPOSSIBLE", "no physical register assignment satisfies these instructions; shorten a value's lifetime with forget or free a reserved register");
        }
    }

    void substitute() {
        // Replace from right to left within each operand so token spans remain valid.
        std::sort(references_.begin(), references_.end(), [](const Reference &a, const Reference &b) {
            if (a.statement != b.statement) return a.statement > b.statement;
            if (a.operand != b.operand) return a.operand > b.operand;
            return a.start > b.start;
        });
        for (const auto &ref : references_) {
            auto &op = output_[ref.statement].operands[ref.operand];
            const auto at = op[ref.start];
            const int resource = epochs_[ref.epoch].assigned;
            if (resource < 0) fail(at, "SA_INTERNAL", "unassigned register epoch");
            Token replacement{TokenKind::reg,
                              std::string("@") + (ref.width == 64 ? "x" : "w") + std::to_string(resource),
                              at.line, at.column, at.path, at.layout_column, at.generated, at.expansion_trace};
            replacement.expansion_frames = at.expansion_frames;
            op.erase(op.begin() + ref.start, op.begin() + ref.start + ref.length);
            op.insert(op.begin() + ref.start, std::move(replacement));
        }
    }
};

} // namespace

std::vector<Statement> resolve_registers(const std::vector<Statement> &statements) {
    return Resolver().run(statements);
}

} // namespace sa
