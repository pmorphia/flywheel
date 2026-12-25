#include "flywheel/frontend.hpp"
#include <algorithm>
#include <set>
#include <sstream>

namespace fw {
namespace {
struct Block {
    std::string kind; // "block", "interface", "match", "case", or "runif"
    int depth;        // delimiter depth of the opening line; deeper lines are continuations
};
// Index of the ')' matching the '(' at `open` within one line's tokens, or npos.
size_t closing(const std::vector<const Token *> &line, size_t open) {
    int depth = 0;
    for (size_t i = open; i < line.size(); ++i) {
        if (line[i]->kind != "op")
            continue;
        if (line[i]->text == "(")
            ++depth;
        else if (line[i]->text == ")" && --depth == 0)
            return i;
    }
    return std::string::npos;
}
// True when the line ends with the header of a block lambda: function(...) [returns T]
bool opensLambda(const std::vector<const Token *> &line, int &depth) {
    for (size_t i = 0; i + 1 < line.size(); ++i) {
        if (line[i]->text != "function" || line[i]->kind != "id" || line[i + 1]->text != "(")
            continue;
        auto end = closing(line, i + 1);
        if (end == std::string::npos)
            return false;
        size_t next = end + 1;
        bool arrow = false;
        for (size_t k = next; k < line.size(); ++k)
            if (line[k]->text == "=>" && line[k]->kind == "op")
                arrow = true;
        if (arrow)
            continue;
        if (next == line.size() || line[next]->text == "returns") {
            depth = line[i]->depth;
            return true;
        }
    }
    return false;
}
// Whether a `{` seems to open a block rather than a map or set, judged by the token before it.
bool blockBrace(const std::vector<Token> &tokens, size_t i) {
    if (tokens[i].kind != "op" || tokens[i].text != "{")
        return false;
    while (i > 0 && tokens[i - 1].kind == "nl")
        --i;
    if (i == 0)
        return false;
    auto &before = tokens[i - 1];
    static const std::set<std::string> operators = {"return", "in", "and", "or", "not", "otherwise",
                                                    "if", "unless", "while", "match", "case",
                                                    "throw", "with", "assert", "which", "is"};
    if (before.kind == "id")
        return !operators.count(before.text);
    return before.kind != "op" || before.text == ")" || before.text == "]" || before.text == "}" ||
           before.text == "?" || before.text == ">";
}
} // namespace
std::string format(const std::string &source) {
    bool crlf = source.find("\r\n") != std::string::npos;
    std::string text;
    for (char c : source)
        if (c != '\r')
            text += c;
    auto tokens = lex(text);
    std::vector<std::string> lines;
    {
        std::string line;
        std::istringstream in(text);
        while (std::getline(in, line))
            lines.push_back(line);
    }
    size_t count = lines.size();
    std::vector<std::vector<const Token *>> byLine(count + 2);
    std::vector<bool> inside(count + 2, false), endsInside(count + 2, false),
        continued(count + 2, false);
    const Token *previous = nullptr;
    for (auto &t : tokens) {
        if (t.kind == "eof")
            break;
        if (t.kind == "nl") {
            previous = &t;
            continue;
        }
        auto line = static_cast<size_t>(t.loc.line);
        if (line <= count) {
            if (byLine[line].empty() && previous && previous->kind != "nl" &&
                previous->loc.line < t.loc.line)
                continued[line] = true; // joined by '\' or a trailing operator
            byLine[line].push_back(&t);
        }
        auto newlines = static_cast<size_t>(std::count(t.text.begin(), t.text.end(), '\n'));
        if ((t.kind == "string" || t.kind == "markup") && newlines) {
            endsInside[line] = true;
            for (size_t k = 1; k <= newlines && line + k <= count; ++k) {
                inside[line + k] = true;
                if (k < newlines)
                    endsInside[line + k] = true;
            }
        }
        previous = &t;
    }
    std::vector<std::string> out;
    auto finished = [&] {
        while (!out.empty() && out.back().empty())
            out.pop_back();
        std::string result;
        for (auto &l : out)
            result += l + (crlf ? "\r\n" : "\n");
        return result;
    };
    auto trim = [](const std::string &s, bool right) {
        auto begin = s.find_first_not_of(" \t");
        if (begin == std::string::npos)
            return std::string();
        auto end = right ? s.find_last_not_of(" \t") + 1 : s.size();
        return s.substr(begin, end - begin);
    };
    auto indent = [](size_t level) { return std::string(level * 4, ' '); };
    // The parser knows the lines of every block. A source it cannot read is indented by the words
    // that start its lines instead, or left alone when it has blocks in braces.
    Parser parser(tokens);
    parser.deferUnits = true;
    try {
        parser.parse();
    } catch (const Error &) {
    }
    if (parser.complete) {
        std::vector<std::vector<const BodyLines *>> opening(count + 2);
        for (auto &[at, body] : parser.bodies)
            if (body.open >= 1 && body.close > body.open && static_cast<size_t>(body.open) <= count)
                opening[static_cast<size_t>(body.open)].push_back(&body);
        std::vector<const BodyLines *> open; // innermost last
        // The line a body in braces is indented from: where its statement or function starts, when
        // the `{` stands on a later line of a wrapped header.
        auto front = [&](size_t n) {
            auto t = byLine[n].front();
            bool opens = t->kind == "op" && (t->text == "(" || t->text == "[" || t->text == "{");
            return t->depth - (opens ? 1 : 0); // an opening delimiter carries the depth inside it
        };
        auto openedAt = [&](const BodyLines *b) {
            auto n = static_cast<size_t>(b->open);
            if (b->braces)
                while (n > 1 && (byLine[n].empty() || continued[n] || front(n) >= b->depth))
                    --n;
            return n;
        };
        // The later lines of these headers are indented twice, apart from the body.
        auto wideHeader = [&](size_t n) {
            auto &line = byLine[n];
            static const std::set<std::string> words = {"class", "interface", "struct", "while",
                                                        "for", "constructor"};
            for (size_t i = 0; i < line.size() && line[i]->kind == "id"; ++i) {
                if (words.count(line[i]->text))
                    return true;
                if (line[i]->text == "function")
                    return i + 1 < line.size() && line[i + 1]->kind == "id";
            }
            return false;
        };
        bool wide = false;
        // The indentation of each line: by its blocks, and with a continuation's extra level.
        std::vector<size_t> levels(count + 2, 0), indents(count + 2, 0);
        int lastDepth = 0;
        for (size_t n = 1; n <= count; ++n) {
            const BodyLines *closed = nullptr; // the outermost body this line's first word closes
            auto here = static_cast<int>(n);
            while (!open.empty() && (open.back()->close < here ||
                                     (open.back()->close == here && open.back()->closerFirst))) {
                if (open.back()->close == here)
                    closed = open.back();
                open.pop_back();
            }
            auto &line = byLine[n];
            auto inner = open.empty() ? nullptr : open.back();
            size_t level = !inner ? 0 : (inner->braces ? indents : levels)[openedAt(inner)] + 1;
            size_t extra = 0;
            if (inside[n])
                out.push_back(lines[n - 1]); // inside a multi-line string or markup literal
            else if (line.empty()) {
                auto content = trim(lines[n - 1], true);
                extra = lastDepth > (inner ? inner->depth : 0) ? 1 : 0;
                out.push_back(content.empty() ? std::string() : indent(level + extra) + content);
            } else {
                if (closed && closed->braces)
                    level = indents[openedAt(closed)];
                else {
                    int base = closed ? closed->depth : inner ? inner->depth : 0;
                    if (closed)
                        level = levels[openedAt(closed)];
                    extra = front(n) > base || continued[n] ? 1 : 0;
                }
                if (!extra)
                    wide = closed ? !closed->braces && byLine[n].front()->text == "else" : wideHeader(n);
                else if (wide)
                    ++extra;
                out.push_back(indent(level + extra) + trim(lines[n - 1], !endsInside[n]));
                lastDepth = line.back()->depth;
            }
            levels[n] = level;
            indents[n] = level + extra;
            for (auto *body : opening[n])
                open.push_back(body);
        }
        return finished();
    }
    for (size_t i = 0; i < tokens.size(); ++i)
        if (blockBrace(tokens, i))
            return source;
    std::vector<Block> stack;
    int lastDepth = 0;
    for (size_t n = 1; n <= count; ++n) {
        auto &raw = lines[n - 1];
        if (inside[n]) {
            out.push_back(raw); // inside a multi-line string or markup literal
            continue;
        }
        auto &line = byLine[n];
        auto content = trim(raw, !endsInside[n]);
        if (line.empty()) {
            // Blank and comment-only lines follow the surrounding block. A pending
            // `if ... run` chain opens no block.
            size_t open = stack.size() - (!stack.empty() && stack.back().kind == "runif" ? 1 : 0);
            out.push_back(content.empty()
                              ? std::string()
                              : indent(open + (lastDepth > (stack.empty() ? 0 : stack.back().depth))) +
                                    content);
            continue;
        }
        size_t first = 0;
        while (first + 1 < line.size() &&
               (line[first]->text == "public" || line[first]->text == "private" ||
                line[first]->text == "protected" || line[first]->text == "static" ||
                line[first]->text == "readonly"))
            ++first;
        // Decorators come before `function name` or `class name` on the line.
        for (size_t i = first + 1; i + 1 < line.size(); ++i)
            if ((line[i]->text == "function" || line[i]->text == "class") && line[i]->kind == "id" &&
                line[i + 1]->kind == "id" && line[i]->depth == line[first]->depth &&
                line[first]->kind == "id" && line[first]->text != "function" &&
                line[first]->text != "class" && line[first]->text != "return" &&
                line[first]->text != "var" && line[first]->text != "const") {
                first = i;
                break;
            }
        auto &keyword = line[first]->text;
        bool isKeyword = line[first]->kind == "id";
        // `if/while/for/when ... run call` and `else run call` hold their one call on the line
        // itself: no block, no `end`.
        bool runs = false;
        if (isKeyword && line.back()->text != "do")
            for (size_t i = first + 1; i + 1 < line.size() && !runs; ++i)
                runs = line[i]->kind == "id" && line[i]->text == "run" &&
                       line[i]->depth == line[first]->depth;
        // An `if ... run` chain continues only with `else ... run`.
        if (!stack.empty() && stack.back().kind == "runif" &&
            !(isKeyword && keyword == "else" && runs))
            stack.pop_back();
        size_t level = stack.size();
        int closed = -1; // delimiter depth of the block an `end` closes
        if (isKeyword && keyword == "end" && !stack.empty()) {
            if (stack.back().kind == "case")
                stack.pop_back();
            if (!stack.empty()) {
                closed = stack.back().depth;
                stack.pop_back();
            }
            level = stack.size();
        } else if (isKeyword && (keyword == "else" || keyword == "case") && !stack.empty() &&
                   stack.back().kind == "case") {
            stack.pop_back();
            level = stack.size();
            stack.push_back({"case", line[first]->depth});
        } else if (isKeyword && keyword == "case" && !stack.empty() &&
                   stack.back().kind == "match") {
            level = stack.size();
            stack.push_back({"case", line[first]->depth});
        } else if (isKeyword && (keyword == "else" || keyword == "catch" || keyword == "finally"))
            level = stack.empty() ? 0 : stack.size() - 1;
        int base = closed >= 0 ? closed : stack.empty() ? 0 : stack.back().depth;
        // An opening delimiter carries the depth inside it; the line itself starts one level out.
        auto front = line.front();
        bool opens = front->kind == "op" &&
                     (front->text == "(" || front->text == "[" || front->text == "{");
        size_t extra = (front->depth - (opens ? 1 : 0) > base ? 1 : 0) + (continued[n] ? 1 : 0);
        out.push_back(indent(level + extra) + content);
        lastDepth = line.back()->depth;
        auto depth = line[first]->depth;
        if (!isKeyword || keyword == "end" || keyword == "case") {
            // closes or continues an existing block
        } else if (keyword == "else" && runs) {
            // `else run call` ends the chain; `else if condition run call` continues it.
            if (!stack.empty())
                stack.pop_back();
            if (first + 1 < line.size() &&
                (line[first + 1]->text == "if" || line[first + 1]->text == "unless"))
                stack.push_back({"runif", depth});
        } else if ((keyword == "if" || keyword == "unless" || keyword == "when") && runs)
            stack.push_back({"runif", depth});
        else if ((keyword == "while" || keyword == "for") && runs) {
            // one call, no block
        } else if (keyword == "match")
            stack.push_back({"match", depth});
        else if (keyword == "class" || keyword == "enum" || keyword == "elements" ||
                 keyword == "while" || keyword == "for" || keyword == "try" ||
                 (keyword == "struct" && line.size() == first + 2 && line[first + 1]->kind == "id"))
            stack.push_back({"block", depth});
        else if (keyword == "interface")
            stack.push_back({"interface", depth});
        else if ((keyword == "constructor" || keyword == "destructor") &&
                 (first + 1 == line.size() || line[first + 1]->text == "(" ||
                  line[first + 1]->kind == "id"))
            stack.push_back({"block", depth});
        else if (keyword == "function" && first + 1 < line.size() && line[first + 1]->kind == "id" &&
                 (stack.empty() || stack.back().kind != "interface"))
            stack.push_back({"block", depth});
        else if ((keyword == "if" || keyword == "unless") && line.back()->text == "do")
            stack.push_back({"block", depth});
        else if (keyword == "when" && line.size() > first + 1 && line.back()->text == "do")
            stack.push_back({"block", depth}); // `when condition do` ... `end`
        else if (keyword == "defer" && first + 2 < line.size() && line[first + 1]->text == "when" &&
                 line.back()->text == "do")
            stack.push_back({"block", depth}); // `defer when condition do` ... `end`
        else if (keyword == "defer" && first + 1 == line.size())
            stack.push_back({"block", depth}); // `defer` alone opens a block ending in `end`
        // A match expression later on the line (`string s = match x`, `return match x`) opens
        // its cases like a match statement, unless its `end` is on the same line.
        if (!(isKeyword && keyword == "match"))
            for (size_t i = first + 1; i < line.size(); ++i)
                if (line[i]->kind == "id" && line[i]->text == "match") {
                    bool ends = false;
                    for (size_t k = i + 1; k < line.size(); ++k)
                        ends = ends || (line[k]->kind == "id" && line[k]->text == "end");
                    if (!ends)
                        stack.push_back({"match", line[i]->depth});
                    break;
                }
        int lambdaDepth = 0;
        if (!(isKeyword && keyword == "function" && first + 1 < line.size() &&
              line[first + 1]->kind == "id") &&
            opensLambda(line, lambdaDepth))
            stack.push_back({"block", lambdaDepth});
    }
    return finished();
}
} // namespace fw
