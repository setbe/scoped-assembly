#include "sa/includes.hpp"
#include "sa/parser.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <string>

namespace sa {
namespace {

constexpr std::size_t max_depth = 64;
constexpr std::size_t max_tokens = 1000000;

std::filesystem::path identity(const std::filesystem::path &path) {
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(path, error);
    return error ? path : canonical;
}

std::vector<Token> expand(const std::vector<Token> &tokens,
                          const std::filesystem::path &file,
                          std::vector<std::filesystem::path> &stack,
                          std::set<std::filesystem::path> &imported_headers,
                          std::vector<Token> &header_tokens,
                          std::size_t offset, std::size_t &total,
                          std::vector<std::filesystem::path> *dependencies) {
    std::vector<Token> result;
    const bool pure_header = file.extension() == ".sah";
    bool source_header = true;
    std::set<std::string> contracts;
    for (std::size_t i = 0; i < tokens.size();) {
        const std::size_t first = i;
        while (i < tokens.size() && tokens[i].text != "\n") ++i;
        const std::size_t end = i;
        if (i < tokens.size()) ++i;
        if (first < end && tokens[first].text == "extern") {
            if (!source_header)
                fail(tokens[first], "SA_EXTERN_POSITION", "extern contracts must precede other statements in their source file");
            if (end - first != 3 ||
                (tokens[first + 1].text != "u32" && tokens[first + 1].text != "u64") ||
                tokens[first + 2].kind != TokenKind::identifier)
                fail(tokens[first], "SA_EXTERN_DECL", "expected 'extern u32|u64 name'");
            if (!contracts.insert(tokens[first + 2].text).second)
                fail(tokens[first + 2], "SA_EXTERN_REDECLARED", "duplicate extern contract");
        } else if (first < end) {
            source_header = false;
        }
        if (first + 1 < end && tokens[first].text == "#" &&
            tokens[first + 1].kind == TokenKind::identifier) {
            const Token &at = tokens[first];
            if (end - first != 3 || tokens[first + 1].text != "include" ||
                tokens[first + 2].kind != TokenKind::string)
                fail(at, "SA_INCLUDE_SYNTAX", "expected #include \"file.sa\" or #include \"file.sah\" on its own line");
            const std::string &quoted = tokens[first + 2].text;
            const std::string name = quoted.substr(1, quoted.size() - 2);
            const auto extension = std::filesystem::path(name).extension();
            if (name.empty() || name.find('\\') != std::string::npos ||
                std::filesystem::path(name).is_absolute() ||
                (extension != ".sa" && extension != ".sah"))
                fail(tokens[first + 2], "SA_INCLUDE_SYNTAX", "include requires a relative .sa or .sah path without escapes");
            if (pure_header && extension != ".sah")
                fail(at, "SA_HEADER_INCLUDE", ".sah files may include only other .sah files");
            const auto child = std::filesystem::absolute(file.parent_path() / name).lexically_normal();
            const auto key = identity(child);
            if (std::find(stack.begin(), stack.end(), key) != stack.end())
                fail(at, "SA_INCLUDE_CYCLE", "cyclic include of '" + child.string() + "'");
            if (extension == ".sah" && imported_headers.contains(key)) continue;
            if (stack.size() >= max_depth)
                fail(at, "SA_INCLUDE_DEPTH", "include nesting exceeds 64 files");
            std::ifstream in(child, std::ios::binary);
            if (!in) fail(at, "SA_INCLUDE_OPEN", "cannot open include '" + child.string() + "'");
            const std::string source(std::istreambuf_iterator<char>{in}, {});
            if (in.bad()) fail(at, "SA_INCLUDE_OPEN", "failed while reading include '" + child.string() + "'");
            if (dependencies && std::find(dependencies->begin(), dependencies->end(), child) == dependencies->end())
                dependencies->push_back(child);
            if (extension == ".sah") imported_headers.insert(key);
            stack.push_back(key);
            auto nested = expand(lex(source, child.string()), child, stack, imported_headers,
                                 header_tokens, extension == ".sah" ? 0 : offset + at.column - 1,
                                 total, dependencies);
            stack.pop_back();
            auto &destination = extension == ".sah" ? header_tokens : result;
            destination.insert(destination.end(), std::make_move_iterator(nested.begin()),
                               std::make_move_iterator(nested.end()));
        } else {
            for (std::size_t j = first; j < i; ++j) {
                Token token = tokens[j];
                token.layout_column = token.column + offset;
                token.included = stack.size() > 1;
                result.push_back(std::move(token));
                if (++total > max_tokens)
                    fail(tokens[first], "SA_INCLUDE_BUDGET", "expanded source exceeds one million tokens");
            }
        }
    }
    return result;
}

} // namespace

std::vector<Token> expand_includes(const std::vector<Token> &tokens,
                                   const std::filesystem::path &source_path,
                                   std::vector<std::filesystem::path> *dependencies) {
    const auto absolute = std::filesystem::absolute(source_path).lexically_normal();
    std::vector<std::filesystem::path> stack{identity(absolute)};
    std::set<std::filesystem::path> imported_headers;
    std::vector<Token> header_tokens;
    if (dependencies) {
        dependencies->clear();
        dependencies->push_back(absolute);
    }
    std::size_t total = 0;
    auto program_tokens = expand(tokens, absolute, stack, imported_headers,
                                 header_tokens, 0, total, dependencies);
    if (absolute.extension() == ".sah") {
        header_tokens.insert(header_tokens.end(), std::make_move_iterator(program_tokens.begin()),
                             std::make_move_iterator(program_tokens.end()));
        program_tokens.clear();
    }
    for (const auto &statement : parse(header_tokens)) {
        if (statement.kind != Statement::Kind::const_decl &&
            statement.kind != Statement::Kind::struct_decl &&
            statement.kind != Statement::Kind::bits_decl &&
            statement.kind != Statement::Kind::assert_decl &&
            statement.kind != Statement::Kind::macro_decl)
            fail(statement.head, "SA_HEADER_CONTENT",
                 ".sah files may contain only const, struct, bits, assert, SA macro definitions, comments, and .sah includes");
    }
    header_tokens.insert(header_tokens.end(), std::make_move_iterator(program_tokens.begin()),
                         std::make_move_iterator(program_tokens.end()));
    return header_tokens;
}

} // namespace sa
