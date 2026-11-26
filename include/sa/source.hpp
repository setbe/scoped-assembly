#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace sa {

enum class TokenKind { identifier, reg, number, string, punctuation, gas_raw };

struct SourcePoint {
    std::string path;
    std::size_t line;
    std::size_t column;
};

struct ExpansionFrame {
    std::string kind;
    std::string name;
    SourcePoint call;
    SourcePoint definition;
};

struct RelatedLocation {
    std::string message;
    std::string path;
    std::size_t line;
    std::size_t column;
    std::size_t length;
};

struct Token {
    TokenKind kind;
    std::string text;
    std::size_t line;
    std::size_t column;
    std::string path = {};
    std::size_t layout_column = 0;
    bool generated = false;
    std::string expansion_trace = {};
    bool internal_name = false;
    std::vector<ExpansionFrame> expansion_frames = {};
    bool included = false;
};

struct Diagnostic : std::runtime_error {
    std::string id;
    std::size_t line;
    std::size_t column;
    std::string path;
    std::size_t length;
    std::string expansion_trace;
    std::vector<ExpansionFrame> expansion_frames;
    std::vector<RelatedLocation> related;

    Diagnostic(std::string id, std::size_t line, std::size_t column,
               std::string message, std::string path = {},
               std::size_t length = 1, std::string expansion_trace = {},
               std::vector<ExpansionFrame> expansion_frames = {},
               std::vector<RelatedLocation> related = {});
};

[[noreturn]] void fail(const Token &at, std::string id, std::string message);
[[noreturn]] void fail_related(const Token &at, std::string id, std::string message,
                               RelatedLocation related);
std::vector<Token> lex(std::string_view source, std::string path = {});

} // namespace sa
