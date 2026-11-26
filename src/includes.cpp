#include "sa/includes.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <string>

namespace sa {
namespace {

constexpr std::size_t max_depth = 64;
constexpr std::size_t max_tokens = 1000000;

std::vector<Token> expand(const std::vector<Token> &tokens,
                          const std::filesystem::path &file,
                          std::vector<std::filesystem::path> &stack,
                          std::size_t offset, std::size_t &total,
                          std::vector<std::filesystem::path> *dependencies) {
    std::vector<Token> result;
    bool header = true;
    std::set<std::string> contracts;
    for (std::size_t i = 0; i < tokens.size();) {
        const std::size_t first = i;
        while (i < tokens.size() && tokens[i].text != "\n") ++i;
        const std::size_t end = i;
        if (i < tokens.size()) ++i;
        if (first < end && tokens[first].text == "extern") {
            if (!header)
                fail(tokens[first], "SA_EXTERN_POSITION", "extern contracts must precede other statements in their source file");
            if (end - first != 3 ||
                (tokens[first + 1].text != "u32" && tokens[first + 1].text != "u64") ||
                tokens[first + 2].kind != TokenKind::identifier)
                fail(tokens[first], "SA_EXTERN_DECL", "expected 'extern u32|u64 name'");
            if (!contracts.insert(tokens[first + 2].text).second)
                fail(tokens[first + 2], "SA_EXTERN_REDECLARED", "duplicate extern contract");
        } else if (first < end) {
            header = false;
        }
        if (first + 1 < end && tokens[first].text == "#" &&
            tokens[first + 1].kind == TokenKind::identifier) {
            const Token &at = tokens[first];
            if (end - first != 3 || tokens[first + 1].text != "include" ||
                tokens[first + 2].kind != TokenKind::string)
                fail(at, "SA_INCLUDE_SYNTAX", "expected #include \"file.sa\" on its own line");
            const std::string &quoted = tokens[first + 2].text;
            const std::string name = quoted.substr(1, quoted.size() - 2);
            if (name.empty() || name.find('\\') != std::string::npos ||
                std::filesystem::path(name).is_absolute() ||
                std::filesystem::path(name).extension() != ".sa")
                fail(tokens[first + 2], "SA_INCLUDE_SYNTAX", "include requires a relative .sa path without escapes");
            const auto child = std::filesystem::absolute(file.parent_path() / name).lexically_normal();
            if (stack.size() >= max_depth)
                fail(at, "SA_INCLUDE_DEPTH", "include nesting exceeds 64 files");
            if (std::find(stack.begin(), stack.end(), child) != stack.end())
                fail(at, "SA_INCLUDE_CYCLE", "cyclic include of '" + child.string() + "'");
            std::ifstream in(child, std::ios::binary);
            if (!in) fail(at, "SA_INCLUDE_OPEN", "cannot open include '" + child.string() + "'");
            const std::string source(std::istreambuf_iterator<char>{in}, {});
            if (in.bad()) fail(at, "SA_INCLUDE_OPEN", "failed while reading include '" + child.string() + "'");
            if (dependencies && std::find(dependencies->begin(), dependencies->end(), child) == dependencies->end())
                dependencies->push_back(child);
            stack.push_back(child);
            auto nested = expand(lex(source, child.string()), child, stack,
                                 offset + at.column - 1, total, dependencies);
            stack.pop_back();
            result.insert(result.end(), std::make_move_iterator(nested.begin()),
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
    std::vector<std::filesystem::path> stack{absolute};
    if (dependencies) {
        dependencies->clear();
        dependencies->push_back(absolute);
    }
    std::size_t total = 0;
    return expand(tokens, absolute, stack, 0, total, dependencies);
}

} // namespace sa
