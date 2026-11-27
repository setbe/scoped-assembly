#include "sa/target.hpp"

#include <charconv>
#include <cstdint>
#include <limits>
#include <set>
#include <string_view>
#include <vector>

namespace sa {
namespace {

struct Register {
    int width = 0;
    enum class Class { general, sp, zr } cls = Class::general;
    int index = -1;
};

[[noreturn]] void bad(const Token &at, std::string message) {
    fail(at, "SA_INVALID_OPERAND", std::move(message));
}

Register reg(const Operand &op) {
    if (op.size() != 1 || op[0].kind != TokenKind::reg)
        bad(op.front(), "physical register must start with '@'");
    const std::string name = op[0].text.substr(1);
    if (name == "sp") return {64, Register::Class::sp};
    if (name == "wsp") return {32, Register::Class::sp};
    if (name == "xzr") return {64, Register::Class::zr};
    if (name == "wzr") return {32, Register::Class::zr};
    if (name.size() >= 2 && (name[0] == 'x' || name[0] == 'w')) {
        const std::string_view digits(name.data() + 1, name.size() - 1);
        unsigned n = 0;
        const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
        if (ec == std::errc{} && ptr == digits.data() + digits.size() && n <= 30 &&
            !(digits.size() > 1 && digits[0] == '0'))
            return {name[0] == 'x' ? 64 : 32, Register::Class::general, static_cast<int>(n)};
    }
    bad(op[0], "unknown or unsupported AArch64 register '" + op[0].text + "'");
}

void allowed(const Operand &op, const Register &r, bool sp, bool zr) {
    if ((r.cls == Register::Class::sp && !sp) ||
        (r.cls == Register::Class::zr && !zr))
        bad(op[0], "register is not encodable in this operand");
}

struct Integer { bool negative; std::uint64_t magnitude; };

Integer integer_tokens(const Operand &op, std::size_t start, bool hash) {
    std::size_t i = start;
    if (hash) {
        if (i >= op.size() || op[i].text != "#")
            bad(op.front(), "immediate must start with '#'");
        ++i;
    }
    bool negative = false;
    if (i < op.size() && (op[i].text == "-" || op[i].text == "+")) {
        negative = op[i].text == "-";
        ++i;
    }
    if (i + 1 != op.size() || op[i].kind != TokenKind::number)
        bad(op.front(), "expected integer literal");
    std::string_view s = op[i].text;
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2); base = 16;
    } else if (s.size() > 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        s.remove_prefix(2); base = 2;
    }
    std::uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value, base);
    if (s.empty() || ec != std::errc{} || ptr != s.data() + s.size())
        bad(op[i], "invalid or overflowing integer literal");
    return {negative, value};
}

std::uint64_t nonnegative(const Operand &op, bool hash) {
    auto n = integer_tokens(op, 0, hash);
    if (n.negative && n.magnitude != 0) bad(op.front(), "negative immediate is not allowed");
    return n.magnitude;
}

bool is_immediate(const Operand &op) { return !op.empty() && op[0].text == "#"; }

void count(const Statement &s, std::size_t n) {
    if (s.operands.size() != n)
        fail(s.head, "SA_OPERAND_COUNT", "'" + s.name + "' requires " +
             std::to_string(n) + " operand(s)");
}

void equal_width(const Operand &at, const Register &a, const Register &b) {
    if (a.width != b.width) bad(at.front(), "register widths must match");
}

void addsub(const Statement &s, bool set_flags = false) {
    count(s, 3);
    auto d = reg(s.operands[0]), a = reg(s.operands[1]);
    equal_width(s.operands[1], d, a);
    if (is_immediate(s.operands[2])) {
        allowed(s.operands[0], d, !set_flags, set_flags);
        allowed(s.operands[1], a, true, false);
        auto n = nonnegative(s.operands[2], true);
        if (!(n <= 4095 || (n % 4096 == 0 && n / 4096 <= 4095)))
            bad(s.operands[2][0], "AArch64 add/sub immediate must be 12 bits, optionally shifted by 12");
    } else {
        auto b = reg(s.operands[2]);
        equal_width(s.operands[2], d, b);
        allowed(s.operands[0], d, false, true);
        allowed(s.operands[1], a, false, true);
        allowed(s.operands[2], b, false, true);
    }
}

void system_register(const Operand &op, bool write, int target_el) {
    if (op.size() != 1 || op[0].kind != TokenKind::reg)
        bad(op.front(), "system register must start with '@'");
    const auto &name = op[0].text;
    if (name == "@CurrentEL") {
        if (write) bad(op[0], "CurrentEL is read-only");
        if (target_el >= 0 && target_el < 1)
            fail(op[0], "SA_TARGET_EL", "CurrentEL requires EL1 or higher");
        return;
    }
    if (name == "@NZCV") return;
    static const std::set<std::string> el2{
        "@SCTLR_EL2", "@TTBR0_EL2", "@TCR_EL2", "@VBAR_EL2",
        "@HCR_EL2", "@MAIR_EL2"};
    if (el2.contains(name)) {
        if (target_el >= 0 && target_el < 2)
            fail(op[0], "SA_TARGET_EL", "EL2 system register requires EL2 or higher");
        return;
    }
    bad(op[0], "unknown or unsupported AArch64 system register");
}

void system_transfer(const Statement &s, int target_el) {
    count(s, 2);
    const bool read = s.name == "mrs";
    const auto &system = s.operands[read ? 1 : 0];
    const auto &general = s.operands[read ? 0 : 1];
    system_register(system, !read, target_el);
    const auto gpr = reg(general);
    if (gpr.width != 64 || gpr.cls != Register::Class::general)
        bad(general.front(), "MRS/MSR requires an X0-X30 operand");
}

void move_wide(const Statement &s) {
    if (s.operands.size() != 2 && s.operands.size() != 3)
        fail(s.head, "SA_OPERAND_COUNT", "move-wide instruction requires two or three operands");
    const auto d = reg(s.operands[0]);
    allowed(s.operands[0], d, false, true);
    const auto immediate = nonnegative(s.operands[1], true);
    if (immediate > 65535) bad(s.operands[1][0], "move-wide immediate must fit 16 bits");
    if (s.operands.size() == 3) {
        const auto &shift = s.operands[2];
        if (shift.size() < 3 || shift[0].text != "lsl")
            bad(shift.front(), "expected 'lsl #0|16|32|48'");
        Operand amount(shift.begin() + 1, shift.end());
        const auto bits = nonnegative(amount, true);
        if (bits % 16 != 0 || bits > (d.width == 64 ? 48u : 16u))
            bad(shift.front(), "move-wide shift must be a supported 16-bit position");
    }
}

void barrier(const Statement &s) {
    if (s.name == "isb" && s.operands.empty()) return;
    count(s, 1);
    const auto &op = s.operands[0];
    if (op.size() != 1 || op[0].kind != TokenKind::identifier ||
        (op[0].text != "sy" && !(s.name != "isb" && op[0].text == "ish")))
        bad(op.front(), "supported barrier domains are sy and, for DMB/DSB, ish");
}

void logical(const Statement &s) {
    count(s, 3);
    auto d = reg(s.operands[0]), a = reg(s.operands[1]);
    equal_width(s.operands[1], d, a);
    allowed(s.operands[0], d, false, true);
    allowed(s.operands[1], a, false, true);
    if (is_immediate(s.operands[2])) {
        const auto integer = integer_tokens(s.operands[2], 0, true);
        if ((d.width == 32 && !integer.negative && integer.magnitude > 0xffffffffu) ||
            (integer.negative && integer.magnitude > (std::uint64_t{1} << (d.width - 1))))
            bad(s.operands[2][0], "logical immediate exceeds its signed or unsigned register width");
        const std::uint64_t width_mask = d.width == 64 ? ~std::uint64_t{0} : 0xffffffffu;
        const std::uint64_t value = (integer.negative ? std::uint64_t{0} - integer.magnitude :
                                     integer.magnitude) & width_mask;
        bool encodable = false;
        for (unsigned bits = 2; bits <= static_cast<unsigned>(d.width) && !encodable; bits *= 2) {
            const std::uint64_t element_mask = bits == 64 ? ~std::uint64_t{0} :
                                               (std::uint64_t{1} << bits) - 1;
            for (unsigned ones = 1; ones < bits && !encodable; ++ones) {
                const std::uint64_t run = (std::uint64_t{1} << ones) - 1;
                for (unsigned rotation = 0; rotation < bits && !encodable; ++rotation) {
                    const std::uint64_t pattern = rotation == 0 ? run :
                        ((run >> rotation) | (run << (bits - rotation))) & element_mask;
                    std::uint64_t repeated = 0;
                    for (unsigned offset = 0; offset < static_cast<unsigned>(d.width); offset += bits)
                        repeated |= pattern << offset;
                    encodable = repeated == value;
                }
            }
        }
        if (!encodable)
            bad(s.operands[2][0], "logical immediate is not an AArch64 rotated bitmask");
    } else {
        auto b = reg(s.operands[2]);
        equal_width(s.operands[2], d, b);
        allowed(s.operands[2], b, false, true);
    }
}

void bitfield_extract(const Statement &s) {
    count(s, 4);
    auto d = reg(s.operands[0]), source = reg(s.operands[1]);
    equal_width(s.operands[1], d, source);
    allowed(s.operands[0], d, false, true);
    allowed(s.operands[1], source, false, true);
    const auto shift = nonnegative(s.operands[2], true);
    const auto width = nonnegative(s.operands[3], true);
    if (shift >= static_cast<unsigned>(d.width) || width == 0 ||
        width > static_cast<unsigned>(d.width) - shift)
        bad(s.operands[2][0], "ubfx shift and width exceed the register width");
}

void shift(const Statement &s) {
    count(s, 3);
    const auto d = reg(s.operands[0]);
    const auto source = reg(s.operands[1]);
    equal_width(s.operands[1], d, source);
    allowed(s.operands[0], d, false, true);
    allowed(s.operands[1], source, false, true);
    if (is_immediate(s.operands[2])) {
        const auto amount = nonnegative(s.operands[2], true);
        if (amount >= static_cast<unsigned>(d.width))
            bad(s.operands[2][0], "shift amount must be smaller than the register width");
    } else {
        const auto amount = reg(s.operands[2]);
        equal_width(s.operands[2], d, amount);
        allowed(s.operands[2], amount, false, true);
    }
}

void compare(const Statement &s) {
    count(s, 2);
    auto a = reg(s.operands[0]);
    if (is_immediate(s.operands[1])) {
        allowed(s.operands[0], a, true, false);
        auto n = nonnegative(s.operands[1], true);
        if (!(n <= 4095 || (n % 4096 == 0 && n / 4096 <= 4095)))
            bad(s.operands[1][0], "AArch64 cmp immediate must be 12 bits, optionally shifted by 12");
    } else {
        auto b = reg(s.operands[1]);
        equal_width(s.operands[1], a, b);
        allowed(s.operands[0], a, false, true);
        allowed(s.operands[1], b, false, true);
    }
}

void test_bits(const Statement &s) {
    count(s, 2);
    const auto source = reg(s.operands[0]);
    Statement alias = s;
    alias.name = "ands";
    Token zero = s.operands[0].front();
    zero.kind = TokenKind::reg;
    zero.text = source.width == 64 ? "@xzr" : "@wzr";
    alias.operands.insert(alias.operands.begin(), Operand{zero});
    logical(alias);
}

void reverse_bytes(const Statement &s) {
    count(s, 2);
    const auto destination = reg(s.operands[0]);
    const auto source = reg(s.operands[1]);
    equal_width(s.operands[1], destination, source);
    allowed(s.operands[0], destination, false, true);
    allowed(s.operands[1], source, false, true);
}

void loadstore(const Statement &s) {
    const bool byte = s.name == "ldrb" || s.name == "strb";
    if (s.operands.size() != 2 && !(byte && s.operands.size() == 3))
        fail(s.head, "SA_OPERAND_COUNT", "load/store requires two operands, or three for byte post-index");
    auto data = reg(s.operands[0]);
    allowed(s.operands[0], data, false, true);
    if (byte && data.width != 32)
        bad(s.operands[0].front(), "LDRB/STRB requires a W register");
    const auto &mem = s.operands[1];
    if (mem.size() < 3 || mem.front().text != "[" || mem.back().text != "]")
        bad(mem.front(), "expected [@base] or [@base, #offset]");
    Operand base{mem[1]};
    auto r = reg(base);
    if (r.width != 64 || r.cls == Register::Class::zr)
        bad(base.front(), "load/store base must be an X register or @sp");
    if (s.operands.size() == 3) {
        if (mem.size() != 3)
            bad(mem.front(), "post-index form requires [@base] before its offset");
        const auto offset = integer_tokens(s.operands[2], 0, true);
        if (offset.magnitude > (offset.negative ? 256u : 255u))
            bad(s.operands[2][0], "post-index offset must fit a signed 9-bit immediate");
        if (data.cls == Register::Class::general && data.index == r.index)
            bad(s.operands[0][0], "post-index base and data registers must be distinct");
        return;
    }
    if (mem.size() == 3) return;
    if (mem.size() < 6 || mem[2].text != ",")
        bad(mem.front(), "unsupported load/store address form");
    Operand offset(mem.begin() + 3, mem.end() - 1);
    auto n = nonnegative(offset, true);
    const unsigned size = byte ? 1u : static_cast<unsigned>(data.width / 8);
    if (n % size != 0 || n / size > 4095)
        bad(offset.front(), "load/store offset must be nonnegative, scaled by access size, and fit 12 bits");
}

void loadstore_pair(const Statement &s) {
    count(s, 3);
    const auto first = reg(s.operands[0]), second = reg(s.operands[1]);
    equal_width(s.operands[1], first, second);
    allowed(s.operands[0], first, false, true);
    allowed(s.operands[1], second, false, true);
    if (s.name == "ldp" && first.cls == Register::Class::general &&
        second.cls == Register::Class::general &&
        s.operands[0][0].text == s.operands[1][0].text)
        bad(s.operands[1][0], "LDP destinations must be distinct registers");
    const auto &mem = s.operands[2];
    if (mem.size() < 3 || mem.front().text != "[" || mem.back().text != "]")
        bad(mem.front(), "pair address must be [@base] or [@base, #offset]");
    Operand base{mem[1]};
    const auto address = reg(base);
    if (address.width != 64 || address.cls == Register::Class::zr)
        bad(base.front(), "pair base must be an X register or @sp");
    if (mem.size() == 3) return;
    if (mem.size() < 6 || mem[2].text != ",")
        bad(mem.front(), "unsupported pair address form");
    Operand offset(mem.begin() + 3, mem.end() - 1);
    const auto amount = integer_tokens(offset, 0, true);
    const auto size = static_cast<std::uint64_t>(first.width / 8);
    if (amount.magnitude % size ||
        amount.magnitude / size > (amount.negative ? 64u : 63u))
        bad(offset.front(), "pair offset must be a signed scaled 7-bit immediate");
}

void conditional_select(const Statement &s) {
    count(s, 4);
    const auto destination = reg(s.operands[0]);
    allowed(s.operands[0], destination, false, true);
    for (std::size_t i = 1; i < 3; ++i) {
        const auto source = reg(s.operands[i]);
        equal_width(s.operands[i], destination, source);
        allowed(s.operands[i], source, false, true);
    }
    static const std::set<std::string> conditions{
        "eq","ne","cs","cc","hs","lo","mi","pl","vs","vc","hi","ls","ge","lt","gt","le"};
    const auto &condition = s.operands[3];
    if (condition.size() != 1 || condition[0].kind != TokenKind::identifier ||
        !conditions.contains(condition[0].text))
        bad(condition.front(), "unsupported CSEL condition");
}

void move(const Statement &s) {
    count(s, 2);
    const auto d = reg(s.operands[0]);
    allowed(s.operands[0], d, false, true);
    if (is_immediate(s.operands[1])) {
        if (nonnegative(s.operands[1], true) > 65535)
            bad(s.operands[1].front(), "mov immediate must fit one 16-bit move-wide instruction");
    } else {
        const auto source = reg(s.operands[1]);
        allowed(s.operands[1], source, false, true);
        equal_width(s.operands[1], d, source);
    }
}

void adrp(const Statement &s) {
    count(s, 2);
    const auto d = reg(s.operands[0]);
    if (d.width != 64 || d.cls != Register::Class::general)
        bad(s.operands[0].front(), "adrp destination must be an X general-purpose register");
    const auto &symbol = s.operands[1];
    if (symbol.size() != 1 || symbol[0].kind != TokenKind::identifier ||
        !symbol[0].text.starts_with("__"))
        bad(symbol.front(), "adrp requires a linker symbol beginning with '__'");
}

void adr(const Statement &s, const std::set<std::string> &labels) {
    count(s, 2);
    const auto destination = reg(s.operands[0]);
    if (destination.width != 64 || destination.cls != Register::Class::general)
        bad(s.operands[0].front(), "ADR destination must be an X general-purpose register");
    const auto &symbol = s.operands[1];
    if (symbol.size() != 1 || symbol[0].kind != TokenKind::identifier ||
        (!symbol[0].text.starts_with("__") && !labels.contains(symbol[0].text)))
        bad(symbol.front(), "ADR requires a visible local label or linker symbol beginning with '__'");
}

bool symbol(const Operand &op) {
    return op.size() == 1 && op[0].kind == TokenKind::identifier;
}

void branch_label(const Operand &op, const std::set<std::string> &labels) {
    if (!symbol(op)) bad(op.front(), "branch target must be a local label");
    if (!labels.contains(op[0].text))
        fail(op[0], "SA_UNDEFINED_LABEL", "undefined branch target '" + op[0].text + "'");
}

void branch(const Statement &s, const std::set<std::string> &labels) {
    if (s.name == "b" || s.name == "bl") {
        count(s, 1); branch_label(s.operands[0], labels); return;
    }
    if (s.name.starts_with("b.")) {
        static const std::set<std::string> conditions{
            "eq","ne","cs","cc","hs","lo","mi","pl","vs","vc","hi","ls","ge","lt","gt","le"};
        if (!conditions.contains(s.name.substr(2)))
            fail(s.head, "SA_UNSUPPORTED_FORM", "unsupported branch condition");
        count(s, 1); branch_label(s.operands[0], labels); return;
    }
    if (s.name == "tbz" || s.name == "tbnz") {
        count(s, 3);
        const auto r = reg(s.operands[0]);
        allowed(s.operands[0], r, false, true);
        const auto bit = nonnegative(s.operands[1], true);
        if (bit >= static_cast<unsigned>(r.width))
            bad(s.operands[1][0], "test bit must be smaller than the register width");
        branch_label(s.operands[2], labels);
        return;
    }
    count(s, 2);
    auto r = reg(s.operands[0]);
    allowed(s.operands[0], r, false, true);
    branch_label(s.operands[1], labels);
}

void checked_string(const Operand &op) {
    if (op.size() != 1 || op[0].kind != TokenKind::string)
        bad(op.front(), "expected quoted string");
    const auto &s = op[0].text;
    for (std::size_t i = 1; i + 1 < s.size(); ++i) {
        if (s[i] != '\\') continue;
        ++i;
        if (i + 1 >= s.size()) bad(op[0], "invalid string escape");
        if (std::string_view("\\\"nrt0").find(s[i]) != std::string_view::npos) continue;
        if (s[i] == 'x' && i + 2 < s.size() - 1) {
            auto hex = [](char c) { return (c >= '0' && c <= '9') ||
                                           (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
            if (hex(s[i + 1]) && hex(s[i + 2])) { i += 2; continue; }
        }
        bad(op[0], "unsupported string escape");
    }
}

void data_integer(const Operand &op, unsigned bits) {
    auto n = integer_tokens(op, 0, false);
    const std::uint64_t max_unsigned = bits == 64 ? std::numeric_limits<std::uint64_t>::max()
                                                  : (std::uint64_t{1} << bits) - 1;
    const std::uint64_t max_negative = std::uint64_t{1} << (bits - 1);
    if ((n.negative && n.magnitude > max_negative) ||
        (!n.negative && n.magnitude > max_unsigned))
        bad(op.front(), "data value does not fit directive width");
}

void directive(const Statement &s) {
    const auto &n = s.name;
    if (n == ".section" || n == ".pushsection") {
        if (s.operands.size() != 1 && s.operands.size() != 2)
            fail(s.head, "SA_OPERAND_COUNT", n + " requires a name and optional flags");
        const auto &op = s.operands[0];
        if (op.size() < 2 || op[0].text != ".") bad(op.front(), "expected section name such as .text");
        for (std::size_t i = 1; i < op.size(); ++i)
            if ((i % 2 == 1 && op[i].kind != TokenKind::identifier) ||
                (i % 2 == 0 && op[i].text != "."))
                bad(op[i], "invalid section name");
        if (op.size() % 2 != 0) bad(op.back(), "invalid section name");
        if (s.operands.size() == 2) {
            const auto &flags = s.operands[1];
            if (flags.size() != 1 || flags[0].kind != TokenKind::string ||
                (flags[0].text != "\"a\"" && flags[0].text != "\"ax\"" &&
                 flags[0].text != "\"aw\""))
                bad(flags.front(), "supported section flags are \"a\", \"ax\", and \"aw\"");
        }
    } else if (n == ".popsection") {
        count(s, 0);
    } else if (n == ".purgem") {
        count(s, 1);
        if (!symbol(s.operands[0])) bad(s.operands[0].front(), "expected GAS macro name");
    } else if (n == ".global" || n == ".local" || n == ".weak") {
        if (s.operands.empty()) fail(s.head, "SA_OPERAND_COUNT", "directive requires a symbol");
        for (const auto &op : s.operands)
            if (!symbol(op)) bad(op.front(), "expected symbol name");
    } else if (n == ".type") {
        count(s, 2);
        if (!symbol(s.operands[0])) bad(s.operands[0].front(), "expected symbol name");
        const auto &op = s.operands[1];
        if (op.size() != 2 || op[0].text != "%" ||
            (op[1].text != "function" && op[1].text != "object"))
            bad(op.front(), "expected %function or %object");
    } else if (n == ".size") {
        count(s, 2);
        if (!symbol(s.operands[0])) bad(s.operands[0].front(), "expected symbol name");
        nonnegative(s.operands[1], false);
    } else if (n == ".balign") {
        count(s, 1);
        auto v = nonnegative(s.operands[0], false);
        if (v == 0 || v > 65536 || (v & (v - 1)))
            bad(s.operands[0].front(), "alignment must be a power of two from 1 to 65536");
    } else if (n == ".p2align") {
        count(s, 1);
        if (nonnegative(s.operands[0], false) > 16)
            bad(s.operands[0].front(), ".p2align exponent must be from 0 to 16");
    } else if (n == ".space") {
        count(s, 1);
        auto v = nonnegative(s.operands[0], false);
        if (v > 1048576) bad(s.operands[0].front(), ".space accepts at most 1048576 bytes");
    } else if (n == ".ascii" || n == ".asciz") {
        if (s.operands.empty()) fail(s.head, "SA_OPERAND_COUNT", "directive requires a string");
        for (const auto &op : s.operands) checked_string(op);
    } else if (n == ".byte" || n == ".hword" || n == ".word" || n == ".quad") {
        if (s.operands.empty()) fail(s.head, "SA_OPERAND_COUNT", "directive requires a value");
        unsigned bits = n == ".byte" ? 8 : n == ".hword" ? 16 : n == ".word" ? 32 : 64;
        for (const auto &op : s.operands) data_integer(op, bits);
    } else {
        fail(s.head, "SA_UNSUPPORTED_DIRECTIVE", "unsupported GAS directive '" + n + "'");
    }
}

} // namespace

void validate_aarch64(const std::vector<Statement> &statements, int target_el) {
    std::set<std::string> labels;
    std::vector<Token> section_stack;
    for (const auto &s : statements) {
        if (s.kind != Statement::Kind::label) continue;
        if (!labels.insert(s.name).second)
            fail(s.head, "SA_DUPLICATE_LABEL", "duplicate label '" + s.name + "'");
    }
    for (const auto &s : statements) {
        if (s.kind == Statement::Kind::label || s.kind == Statement::Kind::gas_raw) continue;
        if (s.kind == Statement::Kind::directive) {
            directive(s);
            if (s.name == ".pushsection") section_stack.push_back(s.head);
            if (s.name == ".popsection") {
                if (section_stack.empty())
                    fail(s.head, "SA_SECTION_STACK", ".popsection has no matching .pushsection");
                section_stack.pop_back();
            }
            continue;
        }
        if (s.name == "add" || s.name == "sub") addsub(s);
        else if (s.name == "adds" || s.name == "subs") addsub(s, true);
        else if (s.name == "and" || s.name == "orr" || s.name == "eor" ||
                 s.name == "ands" || s.name == "bic") logical(s);
        else if (s.name == "cmp") compare(s);
        else if (s.name == "tst") test_bits(s);
        else if (s.name == "rev") reverse_bytes(s);
        else if (s.name == "mrs" || s.name == "msr") system_transfer(s, target_el);
        else if (s.name == "movz" || s.name == "movk" || s.name == "movn") move_wide(s);
        else if (s.name == "ubfx") bitfield_extract(s);
        else if (s.name == "lsl" || s.name == "lsr") shift(s);
        else if (s.name == "csel") conditional_select(s);
        else if (s.name == "mov") move(s);
        else if (s.name == "adrp") adrp(s);
        else if (s.name == "adr") adr(s, labels);
        else if (s.name == "isb" || s.name == "dsb" || s.name == "dmb") barrier(s);
        else if (s.name == "wfi") count(s, 0);
        else if (s.name == "ldr" || s.name == "str" ||
                 s.name == "ldrb" || s.name == "strb") loadstore(s);
        else if (s.name == "ldp" || s.name == "stp") loadstore_pair(s);
        else if (s.name == "b" || s.name == "bl" || s.name.starts_with("b.") ||
                 s.name == "cbz" || s.name == "cbnz" ||
                 s.name == "tbz" || s.name == "tbnz") branch(s, labels);
        else if (s.name == "ret") count(s, 0);
        else fail(s.head, "SA_UNSUPPORTED_INSTRUCTION", "unsupported AArch64 instruction '" + s.name + "'");
    }
    if (!section_stack.empty())
        fail(section_stack.back(), "SA_SECTION_STACK", ".pushsection has no matching .popsection");
}

} // namespace sa
