#include "sa/source.hpp"

#include <cctype>
#include <utility>

namespace sa {

Diagnostic::Diagnostic(std::string code, std::size_t row, std::size_t col,
                       std::string message, std::string source_path,
                       std::size_t source_length, std::string trace,
                       std::vector<ExpansionFrame> frames,
                       std::vector<RelatedLocation> related_locations)
    : std::runtime_error(std::move(message)), id(std::move(code)), line(row),
      column(col), path(std::move(source_path)), length(source_length),
      expansion_trace(std::move(trace)), expansion_frames(std::move(frames)),
      related(std::move(related_locations)) {}

[[noreturn]] void fail(const Token &at, std::string id, std::string message) {
    throw Diagnostic(std::move(id), at.line, at.column, std::move(message), at.path,
                     at.text.empty() ? 1 : at.text.size(), at.expansion_trace,
                     at.expansion_frames);
}

[[noreturn]] void fail_related(const Token &at, std::string id, std::string message,
                               RelatedLocation related) {
    throw Diagnostic(std::move(id), at.line, at.column, std::move(message), at.path,
                     at.text.empty() ? 1 : at.text.size(), at.expansion_trace,
                     at.expansion_frames, {std::move(related)});
}

static bool initial(unsigned char c) {
    return std::isalpha(c) || c == '_';
}

static bool later(unsigned char c) {
    return std::isalnum(c) || c == '_';
}

static bool gas_directive_line(std::string_view line, std::string_view directive) {
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string_view::npos) return false;
    line.remove_prefix(first);
    return line.starts_with(directive) &&
           (line.size() == directive.size() || line[directive.size()] == ' ' ||
            line[directive.size()] == '\t');
}

static void validate_utf8(std::string_view source, const std::string &path) {
    std::size_t line = 1, column = 1;
    for (std::size_t i = 0; i < source.size();) {
        const auto c = static_cast<unsigned char>(source[i]);
        if (c < 0x80) {
            if (c == '\n') { ++line; column = 1; } else { ++column; }
            ++i;
            continue;
        }
        unsigned count = c >= 0xC2 && c <= 0xDF ? 2 :
                         c >= 0xE0 && c <= 0xEF ? 3 :
                         c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        if (!count || i + count > source.size())
            throw Diagnostic("SA_INVALID_UTF8", line, column, "invalid UTF-8 source", path);
        for (unsigned j = 1; j < count; ++j) {
            const auto d = static_cast<unsigned char>(source[i + j]);
            if ((d & 0xC0) != 0x80 ||
                (j == 1 && ((c == 0xE0 && d < 0xA0) ||
                            (c == 0xED && d >= 0xA0) ||
                            (c == 0xF0 && d < 0x90) ||
                            (c == 0xF4 && d >= 0x90))))
                throw Diagnostic("SA_INVALID_UTF8", line, column, "invalid UTF-8 source", path);
        }
        i += count;
        column += count;
    }
}

static std::string strip_block_comments(std::string_view source, const std::string &path) {
    std::string cleaned(source);
    bool quoted = false, line_comment = false, block_comment = false;
    std::size_t line = 1, column = 1, opener_line = 0, opener_column = 0;
    for (std::size_t i = 0; i < source.size(); ++i) {
        const char c = source[i];
        const char next = i + 1 < source.size() ? source[i + 1] : '\0';
        if (block_comment) {
            if (c == '*' && next == '/') {
                cleaned[i] = ' ';
                cleaned[i + 1] = ' ';
                ++i;
                column += 2;
                block_comment = false;
                continue;
            }
            if (c != '\n' && c != '\r') cleaned[i] = ' ';
        } else if (line_comment) {
            if (c == '\n') line_comment = false;
        } else if (quoted) {
            if (c == '\\' && i + 1 < source.size()) {
                ++i;
                column += 2;
                continue;
            }
            if (c == '"') quoted = false;
        } else if (c == '"') {
            quoted = true;
        } else if (c == '/' && next == '/') {
            line_comment = true;
            ++i;
            column += 2;
            continue;
        } else if (c == '/' && next == '*') {
            opener_line = line;
            opener_column = column;
            cleaned[i] = ' ';
            cleaned[i + 1] = ' ';
            ++i;
            column += 2;
            block_comment = true;
            continue;
        }
        if (c == '\n') { ++line; column = 1; }
        else if (c != '\r') ++column;
    }
    if (block_comment)
        throw Diagnostic("SA_UNTERMINATED_COMMENT", opener_line, opener_column,
                         "unterminated block comment", path, 2);
    return cleaned;
}

std::vector<Token> lex(std::string_view source, std::string path) {
    validate_utf8(source, path);
    const std::string cleaned = strip_block_comments(source, path);
    source = cleaned;
    std::vector<Token> result;
    std::size_t line = 1, column = 1;
    bool at_line_start = true;
    unsigned gas_macro_depth = 0;
    Token gas_macro_start{TokenKind::gas_raw, "", 1, 1, path};
    for (std::size_t i = 0; i < source.size();) {
        if (at_line_start) {
            const auto end = source.find('\n', i);
            const auto stop = end == std::string_view::npos ? source.size() : end;
            auto raw = source.substr(i, stop - i);
            if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);
            const bool begin = gas_directive_line(raw, ".macro");
            const bool finish = gas_directive_line(raw, ".endm");
            if (gas_macro_depth || begin) {
                if (begin) {
                    if (!gas_macro_depth)
                        gas_macro_start = {TokenKind::gas_raw, ".macro", line, 1, path};
                    ++gas_macro_depth;
                }
                result.push_back({TokenKind::gas_raw, std::string(raw), line, 1, path});
                result.push_back({TokenKind::punctuation, "\n", line, raw.size() + 1, path});
                if (finish && --gas_macro_depth == 0) gas_macro_start.text.clear();
                i = stop == source.size() ? stop : stop + 1;
                ++line;
                column = 1;
                at_line_start = true;
                continue;
            }
        }
        const char c = source[i];
        if (c == '\n') {
            result.push_back({TokenKind::punctuation, "\n", line, column, path});
            ++i; ++line; column = 1; at_line_start = true;
            continue;
        }
        if (c == '\r') {
            if (i + 1 < source.size() && source[i + 1] == '\n') { ++i; continue; }
            throw Diagnostic("SA_INVALID_CHARACTER", line, column, "bare carriage return", path);
        }
        if (c == '\t')
            throw Diagnostic("SA_INVALID_INDENT", line, column, "tabs are not allowed", path);
        if (c == ' ') { ++i; ++column; continue; }
        if (c == '/' && i + 1 < source.size() && source[i + 1] == '/') {
            while (i < source.size() && source[i] != '\n') { ++i; ++column; }
            continue;
        }
        if (at_line_start && (column - 1) % 4 != 0)
            throw Diagnostic("SA_INVALID_INDENT", line, column,
                             "indentation must use groups of four spaces", path);
        at_line_start = false;
        const std::size_t start = i, start_column = column;
        TokenKind kind;
        if (c == '@') {
            ++i;
            if (i == source.size() || !initial(static_cast<unsigned char>(source[i])))
                throw Diagnostic("SA_INVALID_REGISTER", line, column, "expected register name after '@'", path);
            while (i < source.size() && later(static_cast<unsigned char>(source[i]))) ++i;
            kind = TokenKind::reg;
        } else if (c == '.' && i + 1 < source.size() && source[i + 1] == 'L') {
            i += 2;
            while (i < source.size() && later(static_cast<unsigned char>(source[i]))) ++i;
            kind = TokenKind::identifier;
        } else if (initial(static_cast<unsigned char>(c))) {
            while (i < source.size() && later(static_cast<unsigned char>(source[i]))) ++i;
            kind = TokenKind::identifier;
        } else if (std::isdigit(static_cast<unsigned char>(c))) {
            while (i < source.size() && later(static_cast<unsigned char>(source[i]))) ++i;
            kind = TokenKind::number;
        } else if (c == '"') {
            ++i;
            bool closed = false;
            while (i < source.size() && source[i] != '\n') {
                if (source[i] == '\\' && i + 1 < source.size() && source[i + 1] != '\n') {
                    i += 2; continue;
                }
                if (source[i++] == '"') { closed = true; break; }
            }
            if (!closed)
                throw Diagnostic("SA_UNTERMINATED_STRING", line, column, "unterminated string literal", path);
            kind = TokenKind::string;
        } else if (std::string_view(".,:[](){}#!%+-*/<>&|^~=").find(c) != std::string_view::npos) {
            ++i;
            kind = TokenKind::punctuation;
        } else {
            throw Diagnostic("SA_INVALID_CHARACTER", line, column,
                             "invalid character in SA source", path);
        }
        column += i - start;
        result.push_back({kind, std::string(source.substr(start, i - start)), line, start_column, path});
    }
    if (gas_macro_depth)
        fail(gas_macro_start, "SA_GAS_MACRO_SYNTAX", "missing .endm for GAS macro");
    if (result.empty() || result.back().text != "\n")
        result.push_back({TokenKind::punctuation, "\n", line, column, path});
    return result;
}

} // namespace sa
