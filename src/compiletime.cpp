#include "sa/compiletime.hpp"

#include <boost/multiprecision/cpp_int.hpp>

#include <map>
#include <set>
#include <string_view>
#include <tuple>

namespace sa {
namespace {

using Big = boost::multiprecision::cpp_int;

struct Type {
    std::string base;
    Big count = 1;
    Big size = 0;
    Big align = 1;
    bool array = false;
};

struct Field {
    Type type;
    Big offset = 0;
    Big align = 1;
};

struct Layout {
    Big size = 0;
    Big align = 1;
    std::map<std::string, Field> fields;
};

struct BitField {
    unsigned shift = 0;
    unsigned width = 0;
    Big mask = 0;
    Big max = 0;
    std::map<std::string, Big> values;
};

struct BitLayout {
    unsigned width = 0;
    std::map<std::string, BitField> fields;
};

[[noreturn]] void syntax(const Token &at, std::string message) {
    fail(at, "SA_COMPTIME_SYNTAX", std::move(message));
}

[[noreturn]] void semantic(const Token &at, std::string code, std::string message) {
    fail(at, std::move(code), std::move(message));
}

Big number(const Token &token) {
    if (token.kind != TokenKind::number) syntax(token, "expected integer literal");
    std::string_view s = token.text;
    unsigned base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2); base = 16;
    } else if (s.size() > 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        s.remove_prefix(2); base = 2;
    }
    if (s.empty()) syntax(token, "empty integer literal");
    Big value = 0;
    for (char c : s) {
        unsigned digit = c >= '0' && c <= '9' ? unsigned(c - '0') :
                         c >= 'a' && c <= 'f' ? unsigned(c - 'a' + 10) :
                         c >= 'A' && c <= 'F' ? unsigned(c - 'A' + 10) : base;
        if (digit >= base) syntax(token, "invalid integer literal");
        value *= base;
        value += digit;
    }
    return value;
}

class Engine;

class Expression {
public:
    Expression(Engine &engine, const Operand &tokens) : engine_(engine), tokens_(tokens) {}
    Big run(bool evaluate = true);

private:
    Engine &engine_;
    const Operand &tokens_;
    std::size_t pos_ = 0;

    Big parse(int minimum, bool evaluate);
    Big primary(bool evaluate);
    bool take(std::string_view text);
    std::pair<std::string, std::size_t> binary() const;
};

class Engine {
public:
    explicit Engine(const std::vector<Statement> &statements) {
        for (const auto &s : statements) {
            if (s.kind == Statement::Kind::const_decl) {
                const auto &tokens = s.operands.at(0);
                std::size_t i = 0;
                if (primitive(tokens[0].text)) i = 1;
                if (i + 2 >= tokens.size() || tokens[i].kind != TokenKind::identifier ||
                    tokens[i + 1].text != "=")
                    syntax(s.head, "expected constant name");
                const std::string name = tokens[i].text;
                if (name.starts_with("__") && !tokens[i].internal_name)
                    semantic(tokens[i], "SA_RESERVED_NAME", "names beginning with '__' are reserved for linker symbols");
                if (!constants_.emplace(name, &s).second)
                    semantic(tokens[i], "SA_DUPLICATE_CONST", "duplicate constant '" + name + "'");
            } else if (s.kind == Statement::Kind::struct_decl) {
                if (primitive(s.name))
                    semantic(s.head, "SA_DUPLICATE_TYPE", "primitive type cannot be redefined");
                if (!structs_.emplace(s.name, &s).second)
                    semantic(s.head, "SA_DUPLICATE_TYPE", "duplicate struct '" + s.name + "'");
            } else if (s.kind == Statement::Kind::bits_decl) {
                if (!bits_.emplace(s.name, &s).second)
                    semantic(s.head, "SA_DUPLICATE_BITS", "duplicate bitfield type '" + s.name + "'");
            }
        }
        for (const auto &[name, s] : bits_)
            if (structs_.contains(name))
                semantic(s->head, "SA_DUPLICATE_TYPE", "bitfield and struct names must differ");
    }

    std::vector<Statement> run(const std::vector<Statement> &statements,
                               CompiletimeInfo *info = nullptr) {
        for (const auto &[name, s] : constants_) constant(name, s->head);
        for (const auto &[name, s] : structs_) layout(name, s->head);
        for (const auto &[name, s] : bits_) bit_layout(name, s->head);
        if (info) {
            info->layouts.clear();
            info->constants.clear();
            info->bit_types.clear();
            for (const auto &[name, statement] : structs_) {
                const auto &value = layouts_.at(name);
                LayoutInfo layout_info{name, statement->head,
                                       value.size.convert_to<std::string>(),
                                       value.align.convert_to<std::string>(), {}};
                for (const auto &declaration : statement->fields) {
                    const auto &field_name = declaration.front().text;
                    const auto &field = value.fields.at(field_name);
                    layout_info.fields.push_back({field_name, declaration.front(), field.type.base,
                        field.offset.convert_to<std::string>(),
                        field.type.size.convert_to<std::string>(),
                        field.align.convert_to<std::string>(),
                        field.type.count.convert_to<std::string>()});
                }
                info->layouts.push_back(std::move(layout_info));
            }
            for (const auto &[name, statement] : constants_)
                info->constants.push_back({name, statement->head,
                                           values_.at(name).convert_to<std::string>()});
            for (const auto &[name, statement] : bits_) {
                const auto &value = bit_layouts_.at(name);
                BitTypeInfo bit_info{name, statement->head, value.width, {}};
                for (const auto &declaration : statement->fields) {
                    if (declaration.size() < 3 || declaration[1].text != ":") continue;
                    const auto &field_name = declaration.front().text;
                    const auto &field = value.fields.at(field_name);
                    bit_info.fields.push_back({field_name, declaration.front(), field.shift,
                        field.width, field.mask.convert_to<std::string>(),
                        field.max.convert_to<std::string>()});
                }
                info->bit_types.push_back(std::move(bit_info));
            }
        }
        std::vector<Statement> result;
        for (auto s : statements) {
            if (s.kind == Statement::Kind::const_decl ||
                s.kind == Statement::Kind::struct_decl ||
                s.kind == Statement::Kind::bits_decl) continue;
            if (s.kind == Statement::Kind::assert_decl) {
                if (eval(s.operands.at(0)) == 0)
                    semantic(s.head, "SA_ASSERT_FAILED", "compile-time assertion is false");
                continue;
            }
            if (s.kind == Statement::Kind::instruction) {
                for (auto &op : s.operands) {
                    if (!op.empty() && op[0].text == "#") {
                        op = literal(op, 1, true);
                    } else if (!op.empty() && op[0].text == "[") {
                        memory(op);
                    }
                }
            } else if (s.kind == Statement::Kind::directive) {
                const auto &n = s.name;
                if (n == ".byte" || n == ".hword" || n == ".word" || n == ".quad" ||
                    n == ".balign" || n == ".p2align" || n == ".space" || n == ".size") {
                    const std::size_t start = n == ".size" ? 1 : 0;
                    for (std::size_t i = start; i < s.operands.size(); ++i)
                        s.operands[i] = literal(s.operands[i], 0, false);
                }
            }
            result.push_back(std::move(s));
        }
        return result;
    }

    Big eval(const Operand &tokens) { return Expression(*this, tokens).run(); }

    BitLayout bit_layout(const std::string &name, const Token &at) {
        const auto found = bits_.find(name);
        if (found == bits_.end()) semantic(at, "SA_UNKNOWN_BITS", "unknown bitfield type '" + name + "'");
        if (auto cached = bit_layouts_.find(name); cached != bit_layouts_.end()) return cached->second;
        if (!visiting_bits_.insert(name).second)
            semantic(at, "SA_COMPTIME_CYCLE", "recursive bitfield definition '" + name + "'");
        const Statement &s = *found->second;
        const auto &header = s.operands.at(0);
        BitLayout result;
        result.width = static_cast<unsigned>(std::stoul(header[1].text.substr(1)));
        Big occupied = 0;
        for (const auto &line : s.fields) {
            if (line.size() < 3 || line[0].kind != TokenKind::identifier) {
                syntax(line.front(), "expected bitfield declaration or named value");
            }
            if (line[1].text != ":") continue;
            if (result.fields.contains(line[0].text))
                semantic(line[0], "SA_DUPLICATE_FIELD", "duplicate bitfield '" + line[0].text + "'");
            std::size_t range = 0;
            for (std::size_t i = 2; i + 1 < line.size(); ++i)
                if (line[i].text == "." && line[i + 1].text == ".") { range = i; break; }
            Operand lower(line.begin() + 2, range ? line.begin() + range : line.end());
            Operand upper = range ? Operand(line.begin() + range + 2, line.end()) : lower;
            if (lower.empty() || upper.empty()) syntax(line[0], "bit range is empty");
            Big lo = eval(lower), hi = eval(upper);
            if (lo < 0 || hi < lo || hi >= result.width)
                semantic(line[0], "SA_BITS_RANGE", "bit range exceeds its type or is reversed");
            unsigned shift = lo.convert_to<unsigned>();
            unsigned width = (hi - lo + 1).convert_to<unsigned>();
            Big max = (Big(1) << width) - 1;
            Big mask = max << shift;
            if ((occupied & mask) != 0)
                semantic(line[0], "SA_BITS_OVERLAP", "bitfield overlaps an earlier field");
            occupied |= mask;
            result.fields.emplace(line[0].text, BitField{shift, width, mask, max, {}});
        }
        bit_layouts_.emplace(name, result);
        for (const auto &line : s.fields) {
            if (line.size() < 3 || line[1].text == ":") continue;
            if (line.size() < 5 || line[1].text != "." ||
                line[2].kind != TokenKind::identifier || line[3].text != "=")
                syntax(line[0], "expected 'field.VALUE = expression'");
            if (!result.fields.contains(line[0].text))
                semantic(line[0], "SA_UNKNOWN_FIELD", "named value refers to unknown bitfield");
            Operand expression(line.begin() + 4, line.end());
            if (expression.empty()) syntax(line[3], "named value requires an expression");
            if (line[2].text == "shift" || line[2].text == "width" ||
                line[2].text == "mask" || line[2].text == "max")
                semantic(line[2], "SA_BITS_SYNTAX", "named value conflicts with a bitfield property");
            auto value_key = std::make_tuple(name, line[0].text, line[2].text);
            if (!bit_value_expressions_.emplace(value_key, std::move(expression)).second)
                semantic(line[2], "SA_DUPLICATE_FIELD", "duplicate bitfield named value");
        }
        for (const auto &line : s.fields)
            if (line.size() >= 5 && line[1].text == ".")
                named_bit_value(name, line[0].text, line[2].text, line[2]);
        visiting_bits_.erase(name);
        return bit_layouts_.at(name);
    }

    Big named_bit_value(const std::string &type, const std::string &field,
                        const std::string &value, const Token &at) {
        auto layout = bit_layouts_.find(type);
        if (layout == bit_layouts_.end()) semantic(at, "SA_UNKNOWN_BITS", "unknown bitfield type");
        auto selected = layout->second.fields.find(field);
        if (selected == layout->second.fields.end()) semantic(at, "SA_UNKNOWN_FIELD", "unknown bitfield field");
        if (auto known = selected->second.values.find(value); known != selected->second.values.end())
            return known->second;
        const auto value_key = std::make_tuple(type, field, value);
        auto pending = bit_value_expressions_.find(value_key);
        if (pending == bit_value_expressions_.end())
            semantic(at, "SA_BITS_SYNTAX", "unknown bitfield named value");
        if (!visiting_bit_values_.insert(value_key).second)
            semantic(at, "SA_COMPTIME_CYCLE", "cyclic bitfield named values");
        Big computed = eval(pending->second);
        if (computed < 0 || computed > selected->second.max)
            semantic(at, "SA_BITS_VALUE", "named value does not fit bitfield width");
        selected->second.values.emplace(value, computed);
        visiting_bit_values_.erase(value_key);
        return computed;
    }

    Big constant(const std::string &name, const Token &at) {
        const auto found = constants_.find(name);
        if (found == constants_.end())
            semantic(at, "SA_UNKNOWN_CONST", "unknown compile-time constant '" + name + "'");
        if (const auto value = values_.find(name); value != values_.end()) return value->second;
        if (!visiting_constants_.insert(name).second)
            semantic(at, "SA_COMPTIME_CYCLE", "cycle involving constant '" + name + "'");
        const auto &tokens = found->second->operands.at(0);
        std::size_t i = 0;
        unsigned width = 0;
        if (primitive(tokens[0].text)) {
            width = static_cast<unsigned>(std::stoul(tokens[0].text.substr(1)));
            i = 1;
        }
        if (i + 2 >= tokens.size() || tokens[i].kind != TokenKind::identifier ||
            tokens[i + 1].text != "=")
            syntax(found->second->head, "expected 'const [uN] name = expression'");
        Operand expression(tokens.begin() + i + 2, tokens.end());
        Big value = eval(expression);
        if (width && (value < 0 || value >= (Big(1) << width)))
            semantic(tokens[i], "SA_CONST_OVERFLOW", "constant does not fit u" + std::to_string(width));
        visiting_constants_.erase(name);
        values_.emplace(name, value);
        return value;
    }

    Layout layout(const std::string &name, const Token &at) {
        const auto found = structs_.find(name);
        if (found == structs_.end())
            semantic(at, "SA_UNKNOWN_TYPE", "unknown type '" + name + "'");
        if (const auto value = layouts_.find(name); value != layouts_.end()) return value->second;
        if (!visiting_structs_.insert(name).second)
            semantic(at, "SA_COMPTIME_CYCLE", "recursive struct layout '" + name + "'");
        const auto &s = *found->second;
        const auto &header = s.operands.at(0);
        bool packed = false;
        std::size_t h = 0;
        if (h < header.size() && header[h].text == "packed") { packed = true; ++h; }
        Operand explicit_align;
        if (h < header.size()) {
            if (header[h].text != "align" || h + 1 == header.size())
                syntax(header[h], "expected 'packed' or 'align expression' in struct header");
            explicit_align.assign(header.begin() + h + 1, header.end());
        }
        Layout result;
        Big cursor = 0;
        for (const auto &tokens : s.fields) {
            if (tokens.size() < 3 || tokens[0].kind != TokenKind::identifier || tokens[1].text != ":")
                syntax(tokens.front(), "expected 'field: type' in struct");
            if (result.fields.contains(tokens[0].text))
                semantic(tokens[0], "SA_DUPLICATE_FIELD", "duplicate field '" + tokens[0].text + "'");
            std::size_t type_end = 2;
            unsigned bracket = 0;
            while (type_end < tokens.size()) {
                if (tokens[type_end].text == "[") ++bracket;
                if (tokens[type_end].text == "]") {
                    if (!bracket) syntax(tokens[type_end], "unmatched array bracket");
                    --bracket;
                }
                if (!bracket && (tokens[type_end].text == "align" || tokens[type_end].text == "offset")) break;
                ++type_end;
            }
            if (bracket) syntax(tokens.back(), "unclosed array bracket");
            Operand type_tokens(tokens.begin() + 2, tokens.begin() + type_end);
            Type type = parse_type(type_tokens);
            Operand field_align, field_offset;
            std::size_t p = type_end;
            while (p < tokens.size()) {
                const bool is_align = tokens[p].text == "align";
                const bool is_offset = tokens[p].text == "offset";
                if (!is_align && !is_offset) syntax(tokens[p], "expected 'align' or 'offset'");
                const auto at_option = tokens[p++];
                const auto start = p;
                while (p < tokens.size() && tokens[p].text != "align" && tokens[p].text != "offset") ++p;
                if (p == start) syntax(at_option, "missing layout expression");
                Operand expression(tokens.begin() + start, tokens.begin() + p);
                auto &target = is_align ? field_align : field_offset;
                if (!target.empty()) syntax(at_option, "duplicate layout option");
                target = std::move(expression);
            }
            Big align = packed ? Big(1) : type.align;
            if (!field_align.empty()) {
                align = positive_power_of_two(eval(field_align), field_align.front());
                if (!packed && align < type.align)
                    semantic(field_align.front(), "SA_INVALID_LAYOUT", "explicit field alignment cannot lower natural alignment");
            }
            Big offset = field_offset.empty() ? round_up(cursor, align) : eval(field_offset);
            if (offset < cursor || offset < 0 || offset % align != 0)
                semantic(field_offset.empty() ? tokens[0] : field_offset.front(),
                         "SA_INVALID_LAYOUT", "field offset overlaps storage or violates alignment");
            result.fields.emplace(tokens[0].text, Field{type, offset, align});
            cursor = offset + type.size;
            if (align > result.align) result.align = align;
        }
        if (!explicit_align.empty()) {
            Big align = positive_power_of_two(eval(explicit_align), explicit_align.front());
            if (align < result.align)
                semantic(explicit_align.front(), "SA_INVALID_LAYOUT", "struct alignment cannot be lower than field alignment");
            result.align = align;
        }
        result.size = round_up(cursor, result.align);
        visiting_structs_.erase(name);
        layouts_.emplace(name, result);
        return result;
    }

    Type parse_type(const Operand &tokens) {
        if (tokens.empty() || tokens[0].kind != TokenKind::identifier)
            syntax(tokens.empty() ? Token{TokenKind::identifier, "", 1, 1} : tokens[0], "expected type name");
        Type result;
        result.base = tokens[0].text;
        if (primitive(result.base)) {
            const unsigned bits = static_cast<unsigned>(std::stoul(result.base.substr(1)));
            result.size = bits / 8;
            result.align = bits / 8;
        } else {
            const auto nested = layout(result.base, tokens[0]);
            result.size = nested.size;
            result.align = nested.align;
        }
        if (tokens.size() > 1) {
            if (tokens.size() < 4 || tokens[1].text != "[" || tokens.back().text != "]")
                syntax(tokens[1], "expected fixed array syntax T[count]");
            Operand count(tokens.begin() + 2, tokens.end() - 1);
            result.count = eval(count);
            if (result.count <= 0)
                semantic(count.front(), "SA_INVALID_LAYOUT", "array length must be positive");
            result.size *= result.count;
            result.array = true;
        }
        return result;
    }

    Big path(const Operand &tokens, bool want_size, bool want_align, bool want_offset) {
        if (tokens.empty() || tokens[0].kind != TokenKind::identifier)
            syntax(tokens.empty() ? Token{TokenKind::identifier, "", 1, 1} : tokens[0], "expected type path");
        if (bits_.contains(tokens[0].text)) {
            BitLayout b = bit_layout(tokens[0].text, tokens[0]);
            if (tokens.size() == 1) {
                if (want_size || want_align) return b.width / 8;
                semantic(tokens[0], "SA_BITS_SYNTAX", "bitfield type requires a field and property");
            }
            if (tokens.size() < 3 || tokens[1].text != ".")
                syntax(tokens[0], "expected bitfield path");
            auto field = b.fields.find(tokens[2].text);
            if (field == b.fields.end())
                semantic(tokens[2], "SA_UNKNOWN_FIELD", "unknown bitfield field");
            if (want_size || want_align)
                semantic(tokens[0], "SA_BITS_SYNTAX", "sizeof and alignof require the bitfield type");
            if (tokens.size() == 5 && tokens[3].text == ".") {
                const auto &property = tokens[4].text;
                if (property == "shift") return field->second.shift;
                if (property == "width") return field->second.width;
                if (property == "mask") return field->second.mask;
                if (property == "max") return field->second.max;
            }
            if (tokens.size() == 5 && tokens[3].text == ".") {
                return named_bit_value(tokens[0].text, tokens[2].text, tokens[4].text, tokens[4]);
            }
            if (tokens.size() == 7 && tokens[3].text == "." && tokens[5].text == "." &&
                tokens[6].text == "bits") {
                return named_bit_value(tokens[0].text, tokens[2].text, tokens[4].text, tokens[4]) << field->second.shift;
            }
            semantic(tokens.back(), "SA_BITS_SYNTAX", "unknown bitfield property or named value");
        }
        std::size_t i = 1;
        Type current;
        current.base = tokens[0].text;
        if (primitive(current.base)) {
            auto bits = static_cast<unsigned>(std::stoul(current.base.substr(1)));
            current.size = bits / 8; current.align = bits / 8;
        } else {
            auto root = layout(current.base, tokens[0]);
            current.size = root.size; current.align = root.align;
        }
        Big offset = 0;
        Big effective_align = current.align;
        bool selected_field = false;
        while (i < tokens.size()) {
            if (tokens[i].text == ".") {
                if (i + 1 >= tokens.size() || tokens[i + 1].kind != TokenKind::identifier)
                    syntax(tokens[i], "expected field name after '.'");
                if (current.array)
                    semantic(tokens[i], "SA_INVALID_LAYOUT", "array requires an index before a nested field");
                if (primitive(current.base))
                    semantic(tokens[i], "SA_INVALID_LAYOUT", "primitive type has no fields");
                auto l = layout(current.base, tokens[i]);
                auto found = l.fields.find(tokens[i + 1].text);
                if (found == l.fields.end())
                    semantic(tokens[i + 1], "SA_UNKNOWN_FIELD", "unknown field '" + tokens[i + 1].text + "'");
                offset += found->second.offset;
                current = found->second.type;
                effective_align = found->second.align;
                selected_field = true;
                i += 2;
            } else if (tokens[i].text == "[") {
                if (!current.array)
                    semantic(tokens[i], "SA_INVALID_LAYOUT", "indexing a non-array type");
                std::size_t close = i + 1;
                unsigned depth = 1;
                for (; close < tokens.size(); ++close) {
                    if (tokens[close].text == "[") ++depth;
                    if (tokens[close].text == "]" && --depth == 0) break;
                }
                if (close >= tokens.size() || close == i + 1)
                    syntax(tokens[i], "unclosed or empty array index");
                Operand expression(tokens.begin() + i + 1, tokens.begin() + close);
                Big index = eval(expression);
                if (index < 0 || index >= current.count)
                    semantic(tokens[i], "SA_INVALID_LAYOUT", "array index out of range");
                Big element_size = current.size / current.count;
                offset += index * element_size;
                current.size = element_size;
                current.count = 1;
                current.array = false;
                i = close + 1;
            } else {
                syntax(tokens[i], "unexpected token in type path");
            }
        }
        if (want_offset) {
            if (!selected_field) semantic(tokens[0], "SA_INVALID_LAYOUT", "offsetof requires a field path");
            return offset;
        }
        if (want_size) return current.size;
        if (want_align) return effective_align;
        return offset;
    }

private:
    friend class Expression;
    std::map<std::string, const Statement *> constants_;
    std::map<std::string, const Statement *> structs_;
    std::map<std::string, const Statement *> bits_;
    std::map<std::string, Big> values_;
    std::map<std::string, Layout> layouts_;
    std::map<std::string, BitLayout> bit_layouts_;
    std::map<std::tuple<std::string, std::string, std::string>, Operand> bit_value_expressions_;
    std::set<std::string> visiting_constants_;
    std::set<std::string> visiting_structs_;
    std::set<std::string> visiting_bits_;
    std::set<std::tuple<std::string, std::string, std::string>> visiting_bit_values_;

    static bool primitive(std::string_view name) {
        return name == "u8" || name == "u16" || name == "u32" || name == "u64";
    }

    static Big round_up(const Big &value, const Big &align) {
        return ((value + align - 1) / align) * align;
    }

    static Big positive_power_of_two(const Big &value, const Token &at) {
        if (value <= 0 || (value & (value - 1)) != 0)
            semantic(at, "SA_INVALID_LAYOUT", "alignment must be a positive power of two");
        return value;
    }

    static Operand numeric_tokens(const Big &value, const Token &at, bool hash) {
        Operand out;
        auto append = [&](TokenKind kind, std::string text) {
            Token token = at;
            token.kind = kind;
            token.text = std::move(text);
            out.push_back(std::move(token));
        };
        if (hash) append(TokenKind::punctuation, "#");
        if (value < 0) append(TokenKind::punctuation, "-");
        const Big magnitude = value < 0 ? -value : value;
        append(TokenKind::number, magnitude.convert_to<std::string>());
        return out;
    }

    Operand literal(const Operand &op, std::size_t start, bool hash) {
        if (op.size() <= start) syntax(op.front(), "missing compile-time operand");
        Operand expression(op.begin() + start, op.end());
        return numeric_tokens(eval(expression), op.front(), hash);
    }

    void memory(Operand &op) {
        if (op.size() < 5 || op.back().text != "]" || op[2].text != ",") return;
        if (op[3].kind == TokenKind::reg) return; // ISA validator diagnoses unsupported addressing.
        const std::size_t start = op[3].text == "#" ? 4 : 3;
        if (start >= op.size() - 1) syntax(op[3], "missing memory offset");
        Operand expression(op.begin() + start, op.end() - 1);
        Operand replacement = numeric_tokens(eval(expression), op[3], true);
        Operand normalized(op.begin(), op.begin() + 3);
        normalized.insert(normalized.end(), replacement.begin(), replacement.end());
        normalized.push_back(op.back());
        op = std::move(normalized);
    }
};

bool Expression::take(std::string_view text) {
    if (pos_ < tokens_.size() && tokens_[pos_].text == text) { ++pos_; return true; }
    return false;
}

std::pair<std::string, std::size_t> Expression::binary() const {
    if (pos_ >= tokens_.size()) return {"", 0};
    const auto &a = tokens_[pos_].text;
    const auto b = pos_ + 1 < tokens_.size() ? tokens_[pos_ + 1].text : "";
    if ((a == "<" && b == "<") || (a == ">" && b == ">") ||
        (a == "<" && b == "=") || (a == ">" && b == "=") ||
        (a == "=" && b == "=") || (a == "!" && b == "=") ||
        (a == "&" && b == "&") || (a == "|" && b == "|"))
        return {a + b, 2};
    return {a, 1};
}

static int precedence(const std::string &op) {
    if (op == "||") return 1;
    if (op == "&&") return 2;
    if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") return 3;
    if (op == "|") return 4;
    if (op == "^") return 5;
    if (op == "&") return 6;
    if (op == "<<" || op == ">>") return 7;
    if (op == "+" || op == "-") return 8;
    if (op == "*" || op == "/" || op == "%") return 9;
    return 0;
}

Big Expression::primary(bool evaluate) {
    if (pos_ >= tokens_.size()) syntax(tokens_.back(), "expected expression");
    const Token at = tokens_[pos_];
    if (take("+")) return primary(evaluate);
    if (take("-")) { Big x = primary(evaluate); return evaluate ? -x : Big(0); }
    if (take("~")) { Big x = primary(evaluate); return evaluate ? ~x : Big(0); }
    if (take("!")) { Big x = primary(evaluate); return evaluate ? Big(x == 0) : Big(0); }
    if (take("(")) {
        Big x = parse(1, evaluate);
        if (!take(")")) syntax(at, "expected ')' in expression");
        return x;
    }
    if (at.kind == TokenKind::number) { ++pos_; return evaluate ? number(at) : Big(0); }
    if (at.kind != TokenKind::identifier)
        syntax(at, "expected compile-time expression");
    ++pos_;
    if (take("(")) {
        Operand argument;
        unsigned depth = 1;
        while (pos_ < tokens_.size() && depth) {
            if (tokens_[pos_].text == "(") ++depth;
            if (tokens_[pos_].text == ")") {
                if (--depth == 0) { ++pos_; break; }
            }
            argument.push_back(tokens_[pos_++]);
        }
        if (depth || argument.empty()) syntax(at, "missing or unclosed function argument");
        if (at.text == "is_power_of_two") {
            Big x = Expression(engine_, argument).run(evaluate);
            return evaluate ? Big(x > 0 && (x & (x - 1)) == 0) : Big(0);
        }
        if (at.text != "sizeof" && at.text != "alignof" && at.text != "offsetof")
            syntax(at, "unknown compile-time function '" + at.text + "'");
        if (!evaluate) return 0;
        return engine_.path(argument, at.text == "sizeof", at.text == "alignof", at.text == "offsetof");
    }
    Operand path{at};
    while (pos_ < tokens_.size() && (tokens_[pos_].text == "." || tokens_[pos_].text == "[")) {
        if (take(".")) {
            path.push_back(tokens_[pos_ - 1]);
            if (pos_ >= tokens_.size() || tokens_[pos_].kind != TokenKind::identifier)
                syntax(path.back(), "expected field name");
            path.push_back(tokens_[pos_++]);
        } else {
            unsigned depth = 0;
            do {
                if (tokens_[pos_].text == "[") ++depth;
                if (tokens_[pos_].text == "]") --depth;
                path.push_back(tokens_[pos_++]);
            } while (pos_ < tokens_.size() && depth);
            if (depth) syntax(at, "unclosed array index");
        }
    }
    if (!evaluate) return 0;
    if (path.size() > 1) return engine_.path(path, false, false, true);
    return engine_.constant(at.text, at);
}

Big Expression::parse(int minimum, bool evaluate) {
    Big lhs = primary(evaluate);
    for (;;) {
        auto [op, width] = binary();
        const int prec = precedence(op);
        if (prec < minimum) break;
        const Token at = tokens_[pos_];
        pos_ += width;
        const bool right_evaluate = evaluate &&
            !(op == "&&" && lhs == 0) && !(op == "||" && lhs != 0);
        Big rhs = parse(prec + 1, right_evaluate);
        if (!evaluate) continue;
        if (op == "+") lhs += rhs;
        else if (op == "-") lhs -= rhs;
        else if (op == "*") lhs *= rhs;
        else if (op == "/" || op == "%") {
            if (rhs == 0) semantic(at, "SA_DIVIDE_BY_ZERO", "division by zero");
            if (op == "/") lhs /= rhs; else lhs %= rhs;
        } else if (op == "<<" || op == ">>") {
            if (rhs < 0 || rhs > 4096)
                semantic(at, "SA_COMPTIME_BUDGET", "shift count must be between 0 and 4096");
            const auto shift = rhs.convert_to<unsigned>();
            if (op == "<<") lhs <<= shift; else lhs >>= shift;
        } else if (op == "&") lhs &= rhs;
        else if (op == "^") lhs ^= rhs;
        else if (op == "|") lhs |= rhs;
        else if (op == "==") lhs = lhs == rhs;
        else if (op == "!=") lhs = lhs != rhs;
        else if (op == "<") lhs = lhs < rhs;
        else if (op == "<=") lhs = lhs <= rhs;
        else if (op == ">") lhs = lhs > rhs;
        else if (op == ">=") lhs = lhs >= rhs;
        else if (op == "&&") lhs = lhs != 0 && rhs != 0;
        else if (op == "||") lhs = lhs != 0 || rhs != 0;
    }
    return lhs;
}

Big Expression::run(bool evaluate) {
    if (tokens_.empty()) throw Diagnostic("SA_COMPTIME_SYNTAX", 1, 1, "empty expression");
    Big result = parse(1, evaluate);
    if (pos_ != tokens_.size()) syntax(tokens_[pos_], "unexpected token in expression");
    return result;
}

} // namespace

std::vector<Statement> evaluate_compiletime(const std::vector<Statement> &statements,
                                            CompiletimeInfo *info) {
    return Engine(statements).run(statements, info);
}

boost::multiprecision::cpp_int evaluate_compiletime_expression(
    const std::vector<Statement> &declarations, const Operand &expression) {
    return Engine(declarations).eval(expression);
}

} // namespace sa
