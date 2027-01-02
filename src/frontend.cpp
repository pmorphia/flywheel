#include "flywheel/frontend.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <regex>
#include <set>

namespace fw {
namespace {
bool start(unsigned char c) {
    return std::isalpha(c) || c == '_';
}
std::string lowered(std::string s) {
    for (char &c : s)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return s;
}
bool part(unsigned char c) {
    return std::isalnum(c) || c == '_';
}
// Decodes the UTF-8 scalar at p (source is validated before tokenization).
unsigned scalarAt(const std::string &s, size_t p, size_t &length) {
    auto c = static_cast<unsigned char>(s[p]);
    length = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    unsigned value = length == 1 ? c : c & (0x3f >> (length - 1));
    for (size_t i = 1; i < length && p + i < s.size(); ++i)
        value = (value << 6) | (static_cast<unsigned char>(s[p + i]) & 63);
    return value;
}
// Identifiers may use non-ASCII letters. Punctuation, symbol, and emoji blocks are rejected;
// spellings are compared by exact UTF-8 bytes (no normalization).
bool letterScalar(unsigned v) {
    if (v < 0x80)
        return std::isalpha(static_cast<int>(v)) || v == '_';
    return !(v <= 0xbf || v == 0xd7 || v == 0xf7 || (v >= 0x2000 && v <= 0x2bff) ||
             (v >= 0x3000 && v <= 0x303f) || (v >= 0xfe30 && v <= 0xfe4f) ||
             (v >= 0xff00 && v <= 0xff20) || (v >= 0x1f000 && v <= 0x1faff));
}
size_t identifierEnd(const std::string &s, size_t p) {
    while (p < s.size()) {
        size_t length;
        auto v = scalarAt(s, p, length);
        if (!(letterScalar(v) || (v < 0x80 && std::isdigit(static_cast<int>(v)))))
            break;
        p += length;
    }
    return p;
}
// A tag header also starts an argument after a callable, where '<' could otherwise
// be a comparison. Inspect only the header prefix, never search ahead for a closing
// tag: a later markup statement must not change how 'a <b' is tokenized.
bool markupArgumentStart(const std::string &source, size_t p) {
    ++p; // '<'
    if (p == source.size())
        return false;
    if (source[p] == '>')
        return true; // fragment
    if (!start(source[p]))
        return false;
    auto name = [&] {
        while (p < source.size() &&
               (part(source[p]) || source[p] == '-' || source[p] == ':' || source[p] == '.'))
            ++p;
    };
    auto space = [&] {
        while (p < source.size() && std::isspace(static_cast<unsigned char>(source[p])))
            ++p;
    };
    size_t tagBegin = p;
    name();
    auto tag = source.substr(tagBegin, p - tagBegin);
    space();
    if (p == source.size())
        return false;
    if (source[p] == '>' || source.compare(p, 2, "/>") == 0)
        return true;
    // A vector with its components in order: `<vector3 1 2 3>`, `<vector2 {x} -1>`.
    if ((tag == "vector2" || tag == "vector3" || tag == "vector4") &&
        (source[p] == '{' || source[p] == '-' || source[p] == '+' || source[p] == '.' ||
         std::isdigit(static_cast<unsigned char>(source[p]))))
        return true;
    // Attributes: one with a value (`<a href=...`), or valueless ones up to the end of the tag
    // (`<input disabled>`, `<option selected value=2>`). Operator keywords keep
    // `print a <b and c> d` a comparison.
    while (p < source.size() && start(source[p])) {
        size_t begin = p;
        name();
        static const std::set<std::string> operators = {"and", "or", "not", "in", "is", "as"};
        if (operators.count(lowered(source.substr(begin, p - begin))))
            return false;
        space();
        if (p < source.size() &&
            (source[p] == '=' || source[p] == '>' || source.compare(p, 2, "/>") == 0))
            return true;
    }
    return false;
}
size_t quotedEnd(const std::string &s, size_t p, char quote = '"');
// In string and markup text, a brace beside whitespace is literal so CSS and JavaScript read
// naturally: `{name}` interpolates, `{ name }` is the text "{ name }". `{` is literal when
// whitespace follows it; a `}` outside an interpolation is literal when whitespace (or either
// end of the text) touches it.
bool literalOpen(const std::string &s, size_t p) {
    return s[p] == '{' && (p + 1 >= s.size() || std::isspace(static_cast<unsigned char>(s[p + 1])));
}
bool literalClose(const std::string &s, size_t p) {
    return s[p] == '}' && (p == 0 || p + 1 >= s.size() ||
                           std::isspace(static_cast<unsigned char>(s[p - 1])) ||
                           std::isspace(static_cast<unsigned char>(s[p + 1])));
}
size_t braceEnd(const std::string &s, size_t p) {
    int depth = 1;
    for (++p; p < s.size(); ++p) {
        if (s[p] == '"')
            p = quotedEnd(s, p);
        else if (s[p] == '{')
            ++depth;
        else if (s[p] == '}' && --depth == 0)
            return p;
    }
    throw Error({}, "unterminated interpolation");
}
size_t quotedEnd(const std::string &s, size_t p, char quote) {
    for (++p; p < s.size(); ++p) {
        if (s[p] == '\\') {
            ++p;
            continue;
        }
        if (s[p] == '{' && p + 1 < s.size() && s[p + 1] == '{') {
            ++p;
            continue;
        }
        if (s[p] == '{' && !literalOpen(s, p)) {
            p = braceEnd(s, p);
            continue;
        }
        if (s[p] == quote)
            return p;
    }
    throw Error({}, "unterminated string");
}
// HTML void elements: `<br>` and `<input type="text">` need no `/>` or closing tag.
bool htmlVoidTag(const std::string &name) {
    // `<html.br>` (after `import html`) is the same void element as `<br>`.
    const std::string &tag = name.rfind("html.", 0) == 0 ? name.substr(5) : name;
    static const std::set<std::string> tags = {"area", "base", "br",    "col",    "embed",
                                               "hr",   "img",  "input", "link",   "meta",
                                               "param", "source", "track", "wbr"};
    return tags.count(tag) > 0;
}
// Void components (`void component Icon = ...`) are used like HTML void elements: `<Icon>` needs
// no `/>` or closing tag. Markup is delimited while lexing, before declarations are parsed, so the
// lexer finds the names with a scan of the source. Nested lexers (embedded expressions inside
// markup) see the names of the source being parsed through `ambientVoidComponents`.
thread_local std::set<std::string> ambientVoidComponents;
thread_local const std::set<std::string> *lexingVoidComponents = nullptr;
bool identifierPart(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
std::set<std::string> scanVoidComponents(const std::string &s) {
    std::set<std::string> out;
    auto lower = lowered(s); // keywords are read in any case
    for (size_t p = lower.find("void"); p != std::string::npos; p = lower.find("void", p + 4)) {
        if (p > 0 && identifierPart(s[p - 1]))
            continue;
        size_t q = p + 4, gap = q;
        while (q < s.size() && (s[q] == ' ' || s[q] == '\t'))
            ++q;
        if (q == gap || lower.compare(q, 9, "component") != 0)
            continue;
        q += 9;
        gap = q;
        while (q < s.size() && (s[q] == ' ' || s[q] == '\t'))
            ++q;
        size_t begin = q;
        while (q < s.size() && identifierPart(s[q]))
            ++q;
        if (begin > gap && q > begin)
            out.insert(s.substr(begin, q - begin));
    }
    return out;
}
// `<vector3 x=1 y=2 z=3>` is a vector value, written like a void element.
bool vectorTag(const std::string &tag) {
    return tag == "vector2" || tag == "vector3" || tag == "vector4";
}
bool voidTag(const std::string &tag) {
    return htmlVoidTag(tag) || vectorTag(tag) || ambientVoidComponents.count(tag) ||
           (lexingVoidComponents && lexingVoidComponents->count(tag));
}
// The position after the '-->' closing the '<!--' comment at p. Markup comments are dropped,
// as html.parse drops them; their contents are never interpolated.
size_t markupCommentEnd(const std::string &s, size_t p) {
    auto end = s.find("-->", p + 4);
    if (end == std::string::npos)
        throw Error({}, "unterminated markup comment: expected '-->'");
    return end + 3;
}
size_t markupEnd(const std::string &s, size_t p) {
    // Open tags, innermost last. A closing tag closes the innermost open element of its name,
    // and with it the elements opened inside that were never closed (`<conf key="a">` inside
    // `<heading>...</heading>`); the parser and checker decide whether that was allowed.
    std::vector<std::string> open;
    int depth = 0;
    for (; p < s.size(); ++p) {
        if (s[p] == '{' && p + 1 < s.size() && s[p + 1] == '{') {
            ++p;
            continue;
        }
        if (s[p] == '{' && !literalOpen(s, p)) {
            p = braceEnd(s, p);
            continue;
        }
        if (s[p] != '<')
            continue;
        if (s.compare(p, 4, "<!--") == 0) {
            p = markupCommentEnd(s, p) - 1;
            continue;
        }
        bool closing = p + 1 < s.size() && s[p + 1] == '/';
        size_t q = p + 1;
        for (; q < s.size() && s[q] != '>'; ++q) {
            if (s[q] == '"' || (s[q] == '\'' && !closing))
                q = quotedEnd(s, q, s[q]);
            else if (s[q] == '{')
                q = braceEnd(s, q);
        }
        if (q == s.size())
            break;
        size_t nameEnd = closing ? p + 2 : p + 1;
        while (nameEnd < q && (part(s[nameEnd]) || s[nameEnd] == '-' || s[nameEnd] == ':' || s[nameEnd] == '.'))
            ++nameEnd;
        if (closing) {
            auto tag = s.substr(p + 2, nameEnd - p - 2);
            auto it = std::find(open.rbegin(), open.rend(), tag);
            if (it != open.rend() && !tag.empty())
                open.erase(std::next(it).base(), open.end());
            else if (!open.empty())
                open.pop_back();
            depth = static_cast<int>(open.size());
        } else if ((q == 0 || s[q - 1] != '/') && !voidTag(s.substr(p + 1, nameEnd - p - 1))) {
            open.push_back(s.substr(p + 1, nameEnd - p - 1));
            ++depth;
        }
        if (depth == 0)
            return q;
        p = q;
    }
    if (!open.empty() && !open.back().empty())
        throw Error({}, "unterminated markup literal: <" + open.back() +
                            "> is never closed; close it with </" + open.back() +
                            ">, or write <" + open.back() +
                            " /> (a void component declared in another module needs '/>')");
    throw Error({}, "unterminated markup literal");
}
// Validates the JSON text of a `<json>...</json>` literal; returns an error description or "".
std::string jsonProblem(const std::string &s) {
    size_t p = 0;
    std::function<std::string(int)> value;
    auto space = [&] {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r'))
            ++p;
    };
    auto string = [&]() -> std::string {
        for (++p; p < s.size(); ++p) {
            auto c = static_cast<unsigned char>(s[p]);
            if (c == '"') {
                ++p;
                return "";
            }
            if (c < 0x20)
                return "control character in string";
            if (c == '\\') {
                if (++p == s.size())
                    break;
                if (s[p] == 'u') {
                    for (int i = 0; i < 4; ++i)
                        if (++p >= s.size() || !std::isxdigit(static_cast<unsigned char>(s[p])))
                            return "invalid \\u escape";
                } else if (std::string("\"\\/bfnrt").find(s[p]) == std::string::npos)
                    return "invalid escape in string";
            }
        }
        return "unterminated string";
    };
    value = [&](int depth) -> std::string {
        if (depth > 512)
            return "nesting is too deep";
        space();
        if (p == s.size())
            return "expected a value";
        char c = s[p];
        if (c == '{' || c == '[') {
            char close = c == '{' ? '}' : ']';
            ++p;
            space();
            if (p < s.size() && s[p] == close) {
                ++p;
                return "";
            }
            while (true) {
                space();
                if (c == '{') {
                    if (p == s.size() || s[p] != '"')
                        return "expected a string key";
                    if (auto problem = string(); !problem.empty())
                        return problem;
                    space();
                    if (p == s.size() || s[p] != ':')
                        return "expected ':' after key";
                    ++p;
                }
                if (auto problem = value(depth + 1); !problem.empty())
                    return problem;
                space();
                if (p < s.size() && s[p] == ',') {
                    ++p;
                    continue;
                }
                if (p < s.size() && s[p] == close) {
                    ++p;
                    return "";
                }
                return std::string("expected ',' or '") + close + "'";
            }
        }
        if (c == '"')
            return string();
        for (const char *word : {"true", "false", "null"})
            if (s.compare(p, std::strlen(word), word) == 0) {
                p += std::strlen(word);
                return "";
            }
        size_t begin = p;
        if (s[p] == '-')
            ++p;
        auto digits = [&] {
            size_t start = p;
            while (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p])))
                ++p;
            return p > start;
        };
        if (p < s.size() && s[p] == '0')
            ++p;
        else if (!digits())
            return p == begin ? "unexpected character '" + std::string(1, c) + "'"
                              : "invalid number";
        if (p < s.size() && s[p] == '.') {
            ++p;
            if (!digits())
                return "invalid number";
        }
        if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
            ++p;
            if (p < s.size() && (s[p] == '+' || s[p] == '-'))
                ++p;
            if (!digits())
                return "invalid number";
        }
        return "";
    };
    auto problem = value(0);
    space();
    if (problem.empty() && p != s.size())
        problem = "unexpected text after the value";
    return problem;
}
EP node(std::string kind, std::string text, Location l) {
    auto e = std::make_unique<Expr>();
    e->kind = std::move(kind);
    e->text = std::move(text);
    e->loc = l;
    return e;
}
int precedence(const std::string &s) {
    if (s == "or")
        return 1;
    if (s == "and")
        return 2;
    if (s == "==" || s == "!=")
        return 3;
    if (s == "<" || s == ">" || s == "<=" || s == ">=" || s == "in" || s == "is")
        return 4;
    // `a:b` (a slice, or a class's `operator :`) binds looser than everything but comparisons,
    // so `start otherwise 0 : n - 1` is `(start otherwise 0):(n - 1)`.
    if (s == ":")
        return 5;
    if (s == "as")
        return 10;
    if (s == "otherwise")
        return 6;
    if (s == ".." || s == "..<")
        return 7;
    if (s == "+" || s == "-")
        return 8;
    if (s == "*" || s == "/" || s == "//" || s == "%")
        return 9;
    // `a ** b`: binds tighter than unary minus on its left (-2 ** 2 is -4), right associative.
    if (s == "**")
        return 11;
    return 0;
}
// Sets a parser flag for a scope and restores it afterwards.
struct FlagScope {
    int &flag;
    int saved;
    FlagScope(int &f, int value) : flag(f), saved(f) { flag = value; }
    ~FlagScope() { flag = saved; }
};
bool comparison(const std::string &s) {
    return s == "==" || s == "!=" || s == "<" || s == ">" || s == "<=" || s == ">=";
}
void utf8(std::string &out, unsigned value, Location l) {
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
        throw Error(l, "invalid Unicode scalar");
    if (value < 0x80)
        out += char(value);
    else if (value < 0x800) {
        out += char(0xc0 | (value >> 6));
        out += char(0x80 | (value & 63));
    } else if (value < 0x10000) {
        out += char(0xe0 | (value >> 12));
        out += char(0x80 | ((value >> 6) & 63));
        out += char(0x80 | (value & 63));
    } else {
        out += char(0xf0 | (value >> 18));
        out += char(0x80 | ((value >> 12) & 63));
        out += char(0x80 | ((value >> 6) & 63));
        out += char(0x80 | (value & 63));
    }
}
std::string entities(const std::string &text, Location l) {
    std::string out;
    for (size_t p = 0; p < text.size(); ++p) {
        if (text[p] != '&') {
            out += text[p];
            continue;
        }
        auto end = text.find(';', p);
        if (end == std::string::npos)
            throw Error(l, "markup '&' must begin an entity (use &amp;)");
        auto name = text.substr(p + 1, end - p - 1);
        if (name == "amp")
            out += '&';
        else if (name == "lt")
            out += '<';
        else if (name == "gt")
            out += '>';
        else if (name == "quot")
            out += '"';
        else if (name == "apos")
            out += '\'';
        else if (name.size() > 1 && name[0] == '#') {
            try {
                size_t used = 0;
                bool hex = name.size() > 2 && name[1] == 'x';
                auto digits = name.substr(hex ? 2 : 1);
                auto v = std::stoul(digits, &used, hex ? 16 : 10);
                if (used != digits.size())
                    throw std::runtime_error("entity");
                utf8(out, unsigned(v), l);
            } catch (const Error &) {
                throw;
            } catch (...) {
                throw Error(l, "invalid numeric entity");
            }
        } else
            throw Error(l, "unknown markup entity '&" + name + ";'");
        p = end;
    }
    return out;
}
// The reserved words. They are read in any case (`If`, `ELSE`); see keywordNames for the
// capitalized names that stay names.
const std::set<std::string> &reservedWords() {
    static const std::set<std::string> words = {
        "import",  "as",      "var",  "const", "class",    "function", "component",
        "returns", "return",  "if",   "else",     "while",    "do",
        "for",     "in",      "end",  "break", "continue", "try",      "catch",
        "finally", "throw",   "this", "attr",  "true",     "false",    "null",
        "void", "weak",  "and",      "or",       "not",
        "enum",    "interface", "extends", "implements", "match", "case", "super", "is", "which",
        "elements", "defer", "unless", "otherwise"};
    return words;
}
// Words that are keywords only where one is expected (`run`, `when`, `struct`, ...).
const std::set<std::string> &softWords() {
    static const std::set<std::string> words = {
        "run", "when", "with", "spawn", "assert", "reactive", "computed", "struct", "error",
        "unitns", "unit", "unitconv", "constructor", "destructor", "operator", "public", "private",
        "protected", "static", "readonly"};
    return words;
}
bool capitalized(const std::string &s) {
    return std::any_of(s.begin(), s.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
}
std::vector<Token> lexTokens(const std::string &source, const std::set<std::string> &names);
} // namespace
// Keywords are read in any case, but a program may have names that differ from a keyword only in
// case: `class Match`, `const int END = 3`, `import java net.x.Component`. A capitalized spelling
// that stands anywhere in the file where only a name can (declared, imported, after `returns` or
// `extends`, before `=`, ...) is that name in the whole file.
std::set<std::string> keywordNames(const std::vector<Token> &tokens) {
    std::set<std::string> names;
    static const std::set<std::string> declares = {"class", "struct", "interface", "enum", "function",
                                                   "component", "extends", "implements"};
    static const std::set<std::string> types = {"returns", "as", "is"};
    // These stand after `returns`, `as`, and `is`, or in an argument list, as keywords.
    static const std::set<std::string> values = {"true", "false", "null", "this", "super", "not",
                                                 "void", "function", "weak", "attr"};
    // Keywords that make likely type names: `Match m = ...`, `Component c)`, `Match[] all`.
    static const std::set<std::string> nouns = {"class", "component", "match", "function",
                                                "interface", "enum", "elements", "case"};
    bool importing = false;
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        auto &t = tokens[i];
        if (t.kind == "nl")
            importing = importing && t.depth > 0;
        if (t.kind != "id")
            continue;
        auto word = lowered(t.text);
        const Token *before = i ? &tokens[i - 1] : nullptr;
        if (word == "import" && (!before || before->kind == "nl" || lowered(before->text) == "public")) {
            importing = true;
            continue;
        }
        if (word == t.text || (!reservedWords().count(word) && !softWords().count(word)) ||
            (before && before->kind == "op" && before->text == "." && !importing))
            continue;
        auto op = [&](size_t n, const char *text) {
            return i + n < tokens.size() && tokens[i + n].kind == "op" && tokens[i + n].text == text;
        };
        bool value = values.count(word) > 0;
        bool named = importing && word != "as";
        if (before && before->kind == "id")
            named = named || declares.count(lowered(before->text)) ||
                    (!value && types.count(lowered(before->text)));
        named = named || op(1, "=");
        // `end)` closes a function in an argument list; `int END)` is a parameter.
        named = named || (!value && (word != "end" || (before && before->kind == "id")) &&
                          (op(1, ",") || op(1, ")") || op(1, "]")));
        named = named || (op(1, ".") && !tokens[i + 1].spaced && word != "this" && word != "super" &&
                          tokens[i + 2].kind == "id" && !tokens[i + 2].spaced);
        named = named || (op(1, "?") && !tokens[i + 1].spaced);
        if (nouns.count(word))
            named = named || (op(1, "[") && !tokens[i + 1].spaced) ||
                    (tokens[i + 1].kind == "id" &&
                     ((op(2, "=") && word != "component") || op(2, ",") || op(2, ")")));
        if (named)
            names.insert(t.text);
    }
    return names;
}
std::vector<Token> lex(const std::string &source, const std::set<std::string> &names) {
    auto tokens = lexTokens(source, names);
    bool variants = false;
    for (auto &t : tokens)
        variants = variants || (t.kind == "id" && capitalized(t.text) && reservedWords().count(lowered(t.text)));
    if (!variants)
        return tokens;
    auto all = keywordNames(tokens);
    if (!std::includes(names.begin(), names.end(), all.begin(), all.end())) {
        // A name does not continue a line or start markup as the keyword would.
        all.insert(names.begin(), names.end());
        tokens = lexTokens(source, all);
    } else
        all = names;
    for (size_t i = 0; i < tokens.size(); ++i) {
        auto &t = tokens[i];
        // A member keeps its spelling: `Key.End`.
        if (t.kind != "id" || !capitalized(t.text) || all.count(t.text) ||
            (i && tokens[i - 1].kind == "op" && tokens[i - 1].text == "."))
            continue;
        if (auto word = lowered(t.text); reservedWords().count(word))
            t.text = word;
    }
    return tokens;
}
namespace {
std::vector<Token> lexTokens(const std::string &source, const std::set<std::string> &names) {
    // CRLF line ends (files saved on Windows) read as LF, so multi-line strings and markup
    // text hold "\n" wherever the file was written. Lines and columns stay the same.
    if (source.find("\r\n") != std::string::npos) {
        std::string lf;
        lf.reserve(source.size());
        for (size_t i = 0; i < source.size(); ++i)
            if (!(source[i] == '\r' && i + 1 < source.size() && source[i + 1] == '\n'))
                lf += source[i];
        return lexTokens(lf, names);
    }
    auto voids = scanVoidComponents(source);
    struct Restore {
        const std::set<std::string> *saved;
        ~Restore() { lexingVoidComponents = saved; }
    } restore{lexingVoidComponents};
    lexingVoidComponents = &voids;
    // Validate UTF-8 before tokenization; identifier spelling is ASCII in this prototype.
    for (size_t i = 0; i < source.size();) {
        auto c = static_cast<unsigned char>(source[i++]);
        if (c < 0x80)
            continue;
        unsigned n = c >= 0xc2 && c <= 0xdf   ? 1
                     : c >= 0xe0 && c <= 0xef ? 2
                     : c >= 0xf0 && c <= 0xf4 ? 3
                                              : 99;
        if (n == 99 || i + n > source.size())
            throw Error({}, "source is not valid UTF-8");
        unsigned scalar = c & ((1u << (6 - n)) - 1);
        unsigned count = n;
        while (n--) {
            auto d = static_cast<unsigned char>(source[i++]);
            if ((d & 0xc0) != 0x80)
                throw Error({}, "source is not valid UTF-8");
            scalar = (scalar << 6) | (d & 63);
        }
        if ((count == 2 && scalar < 0x800) || (count == 3 && scalar < 0x10000) ||
            scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff))
            throw Error({}, "source is not valid UTF-8");
    }
    std::vector<Token> out;
    Location loc;
    size_t p = 0;
    int group = 0;
    bool expected = true;
    auto advance = [&](size_t end) {
        while (p < end) {
            if (source[p++] == '\n') {
                ++loc.line;
                loc.column = 1;
            } else
                ++loc.column;
        }
    };
    // A token's word: a keyword in lower case, however it is written.
    auto word = [&](const Token &t) {
        if (t.kind != "id" || names.count(t.text) || !capitalized(t.text))
            return t.text;
        auto lower = lowered(t.text);
        return reservedWords().count(lower) ? lower : t.text;
    };
    auto emit = [&](std::string kind, std::string text, size_t end) {
        bool spaced = p == 0 || std::isspace(static_cast<unsigned char>(source[p - 1]));
        out.push_back({std::move(text), std::move(kind), loc, group, spaced});
        advance(end);
        out.back().endLine = loc.line;
        out.back().endColumn = loc.column;
    };
    while (p < source.size()) {
        char c = source[p];
        if (c == ' ' || c == '\t' || c == '\r') {
            advance(p + 1);
            continue;
        }
        if (c == '#') {
            auto e = source.find('\n', p);
            advance(e == std::string::npos ? source.size() : e);
            continue;
        }
        if (c == '\\') {
            // Explicit continuation: a backslash ending the line joins it with the next one.
            auto e = source.find_first_not_of(" \t\r", p + 1);
            if (e != std::string::npos && source[e] == '#')
                e = source.find('\n', e);
            if (e == std::string::npos || source[e] != '\n')
                throw Error(loc, "'\\' continues a line only at the end of the line");
            advance(e + 1);
            continue;
        }
        if (c == '\n' || c == ';') {
            // A line ending in a binary operator, comma, or '=' continues on the next line.
            // Inside brackets that matters for the block bodies they may hold.
            if (c == '\n' && !out.empty()) {
                auto &last = out.back();
                auto text = word(last);
                static const std::set<std::string> joins = {
                    "+",  "-",  "*",  "/",  "//", "%",  "==", "!=", "<=", ">=", "=",  "+=",
                    "-=", "*=", "/=", "//=", "%=", "..", "..<", ",",  "=>", "**", "**=", ".="};
                bool wildcard = last.text == "*" && out.size() > 1 &&
                                (out[out.size() - 2].text == "." || out[out.size() - 2].text == ":");
                if ((last.kind == "op" && joins.count(last.text) && !wildcard) ||
                    (last.kind == "id" &&
                     (text == "and" || text == "or" || text == "otherwise"))) {
                    advance(p + 1);
                    continue;
                }
            }
            // Grouped newlines are kept with their depth; the parser ignores them except
            // inside a lambda body that starts at that depth.
            if (!group)
                expected = true;
            emit("nl", "\n", p + 1);
            continue;
        }
        if (c == '\'') {
            // Character literal: one Unicode scalar or one string escape.
            size_t e = p + 1;
            if (e < source.size() && source[e] == '\\') {
                if (e + 1 < source.size() && source[e + 1] == 'u') {
                    auto close = source.find('}', e);
                    e = close == std::string::npos ? source.size() : close + 1;
                } else
                    e += 2;
            } else if (e < source.size() && source[e] != '\'' && source[e] != '\n') {
                size_t length;
                scalarAt(source, e, length);
                e += length;
            }
            if (e >= source.size() || source[e] != '\'' || e == p + 1)
                throw Error(loc, "character literals hold exactly one character, such as 'a'");
            emit("char", source.substr(p + 1, e - p - 1), e + 1);
            expected = false;
            continue;
        }
        if (c == '"') {
            auto end = quotedEnd(source, p);
            emit("string", source.substr(p + 1, end - p - 1), end + 1);
            expected = false;
            continue;
        }
        // '<' directly after an identifier (no space) opens type arguments, never markup.
        bool adjacent = p > 0 && !out.empty() && out.back().kind == "id" &&
                        (part(static_cast<unsigned char>(source[p - 1])) ||
                         static_cast<unsigned char>(source[p - 1]) >= 0x80);
        bool genericType = adjacent || (!out.empty() && out.back().kind == "id" &&
                                        (out.back().text == "array" || out.back().text == "tuple" ||
                                         out.back().text == "map" || out.back().text == "set" ||
                                         out.back().text == "Result" || out.back().text == "weak"));
        // <json>...</json> holds raw JSON text: braces and quotes inside are JSON, not markup.
        if (c == '<' && !genericType && source.compare(p, 6, "<json>") == 0 &&
            (expected || markupArgumentStart(source, p))) {
            auto close = source.find("</json>", p + 6);
            if (close == std::string::npos)
                throw Error(loc, "unterminated <json> literal: expected </json>");
            emit("json", source.substr(p + 6, close - p - 6), close + 7);
            expected = false;
            continue;
        }
        if (c == '<' && !genericType && (expected || markupArgumentStart(source, p)) &&
            p + 1 < source.size() && (start(source[p + 1]) || source[p + 1] == '>')) {
            size_t end;
            try {
                end = markupEnd(source, p);
            } catch (Error &e) {
                e.loc = loc; // markupEnd reports no position of its own
                throw;
            }
            emit("markup", source.substr(p, end - p + 1), end + 1);
            expected = false;
            continue;
        }
        size_t scalarLength;
        if (letterScalar(scalarAt(source, p, scalarLength))) {
            size_t e = identifierEnd(source, p);
            auto s = source.substr(p, e - p);
            emit("id", s, e);
            s = word(out.back());
            expected = s == "return" || s == "do" || s == "and" || s == "or" ||
                       s == "not" || s == "in";
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t e = p;
            while (e < source.size() && std::isdigit(static_cast<unsigned char>(source[e])))
                ++e;
            bool real = false;
            if (e + 1 < source.size() && source[e] == '.' &&
                std::isdigit(static_cast<unsigned char>(source[e + 1]))) {
                real = true;
                ++e;
                while (e < source.size() && std::isdigit(static_cast<unsigned char>(source[e])))
                    ++e;
            }
            // An exponent needs digits (1e5, 2E-3); otherwise `e` starts a unit (5eV).
            auto exponent = [&] {
                size_t d = e + 1;
                if (d < source.size() && (source[d] == '+' || source[d] == '-'))
                    ++d;
                return d < source.size() && std::isdigit(static_cast<unsigned char>(source[d]));
            };
            if (e < source.size() && (source[e] == 'e' || source[e] == 'E') && exponent()) {
                real = true;
                ++e;
                if (e < source.size() && (source[e] == '+' || source[e] == '-'))
                    ++e;
                auto begin = e;
                while (e < source.size() && std::isdigit(static_cast<unsigned char>(source[e])))
                    ++e;
                if (e == begin)
                    throw Error(loc, "expected exponent digits");
            }
            emit(real ? "real" : "int", source.substr(p, e - p), e);
            expected = false;
            continue;
        }
        std::string op(1, c);
        // `x++` and `x--` (after a name, `)` or `]`, ending the statement) and `++x` / `--x`
        // (starting a statement) are increments; elsewhere `--` stays two minus signs (`a--b`).
        if ((c == '+' || c == '-') && p + 1 < source.size() && source[p + 1] == c) {
            auto after = p + 2 < source.size() ? source[p + 2] : '\n';
            bool ends = after == ' ' || after == '\t' || after == '\r' || after == '\n' ||
                        after == ';' || after == '#' || after == '}';
            bool postfix = !out.empty() && !expected && ends && p > 0 &&
                           source[p - 1] != ' ' && source[p - 1] != '\t' &&
                           (out.back().kind == "id" || out.back().text == ")" ||
                            out.back().text == "]");
            bool prefix = (out.empty() || out.back().kind == "nl" || word(out.back()) == "do" ||
                           word(out.back()) == "else" ||
                           (out.back().kind == "op" && out.back().text == "{")) &&
                          p + 2 < source.size() && letterScalar(static_cast<unsigned char>(after));
            if (postfix || prefix) {
                emit("op", std::string(2, c), p + 2);
                expected = false;
                continue;
            }
        }
        if (source.compare(p, 3, "//=") == 0)
            op = "//=";
        else if (source.compare(p, 3, "**=") == 0)
            op = "**=";
        else if (p + 1 < source.size()) {
            auto two = source.substr(p, 2);
            if (two == "==" || two == "!=" || two == "<=" || two == ">=" || two == "+=" ||
                two == "-=" || two == "*=" || two == "/=" || two == "%=" || two == "//" ||
                two == ".." || two == "=>" || two == "??" || two == ".=" || two == "**")
                op = two;
        }
        // `a..<b` is a half-open range, but `a..<vector2 1 2>` is `..` before a vector: `..<`
        // takes integers, and a vector tag after it can only start markup.
        if (op == ".." && p + 2 < source.size() && source[p + 2] == '<') {
            bool vector = source.compare(p + 3, 6, "vector") == 0 && p + 10 < source.size() &&
                          source[p + 9] >= '2' && source[p + 9] <= '4' &&
                          (std::isspace(static_cast<unsigned char>(source[p + 10])) ||
                           source[p + 10] == '>' || source[p + 10] == '/');
            if (!vector)
                op = "..<";
        }
        if (std::string("+-*/%=!<>()[]{}.,?:@").find(c) == std::string::npos)
            throw Error(loc, "invalid character");
        if (c == '(' || c == '[' || c == '{')
            ++group;
        if (c == ')' || c == ']' || c == '}') {
            if (--group < 0)
                throw Error(loc, "unmatched closing delimiter");
        }
        emit("op", op, p + op.size());
        expected = c != ')' && c != ']' && c != '}';
    }
    if (group)
        throw Error(loc, "unclosed delimiter");
    out.push_back({"", "eof", loc});
    return out;
}
} // namespace
size_t Parser::index(size_t n) {
    int active = bodyDepths.empty() ? 0 : bodyDepths.back();
    size_t i = pos;
    while (true) {
        while (i + 1 < tokens.size() && tokens[i].kind == "nl" && tokens[i].depth != active)
            ++i;
        if (n == 0 || i + 1 >= tokens.size())
            return i;
        --n;
        ++i;
    }
}
Token &Parser::peek(size_t n) {
    return tokens[index(n)];
}
Token Parser::take() {
    auto i = index(0);
    auto t = tokens[i];
    pos = t.kind == "eof" ? i : i + 1;
    return t;
}
bool Parser::accept(const std::string &s) {
    if (peek().text == s && peek().kind != "string" && peek().kind != "markup" &&
        peek().kind != "json") {
        take();
        return true;
    }
    return false;
}
Token Parser::expect(const std::string &s) {
    if (peek().text != s || peek().kind == "string" || peek().kind == "markup" ||
        peek().kind == "json")
        throw Error(peek().loc, "expected '" + s + "', got '" + peek().text + "'");
    return take();
}
Token Parser::identifier() {
    auto t = take();
    if (t.kind != "id" || reservedWords().count(t.text))
        throw Error(t.loc, "expected identifier");
    return t;
}
void Parser::newlines() {
    while (peek().kind == "nl")
        take();
}
// The end of a statement: a line end, or the `}` closing the block it is in.
bool Parser::ends(size_t n) {
    auto &t = peek(n);
    return t.kind == "nl" || t.kind == "eof" || (t.kind == "op" && t.text == "}");
}
bool Parser::opensBraces(size_t n) {
    return peek(n).kind == "op" && peek(n).text == "{";
}
// A soft keyword, in any case unless the program has a name spelled that way.
bool Parser::soft(const std::string &word, size_t n) {
    auto &t = peek(n);
    return t.kind == "id" &&
           (t.text == word || (t.text.size() == word.size() && lowered(t.text) == word && !names.count(t.text)));
}
void Parser::finish() {
    if (!ends())
        throw Error(peek().loc, "expected end of statement, got '" + peek().text + "'");
    newlines();
}
std::string Parser::type() {
    std::string r;
    if (accept("[")) {
        r = "[" + type();
        while (accept(","))
            r += "," + type();
        expect("]");
        r += "]";
    } else if (accept("(")) {
        // Parentheses group a type, so suffixes can apply to a function type:
        // (function() returns int)[] is an array of functions.
        r = type();
        expect(")");
    } else if (peek().text == "function" && peek(1).text == "(") {
        // function(A, B) returns R is stored as function<R,A,B>.
        take();
        take();
        std::vector<std::string> params;
        if (!accept(")")) {
            do {
                params.push_back(type());
            } while (accept(","));
            expect(")");
        }
        r = "function<" + (accept("returns") ? type() : std::string("void"));
        for (auto &param : params)
            r += "," + param;
        return r + ">";
    } else {
        auto t = take();
        if (t.kind != "id")
            throw Error(t.loc, "expected type");
        r = t.text;
        while (accept("."))
            r += "." + identifier().text;
        if (accept("<")) {
            r += "<" + type();
            while (accept(","))
                r += "," + type();
            expect(">");
            r += ">";
        }
    }
    // A unit type: int[time], float[metric_length], u8[time], ...: a number in a unit
    // namespace. Integer types name the namespace's integer quantity class and float/double its
    // floating-point class (see src/units.cpp). Other builtin types are kept as an invalid
    // quantity name so the compiler can say that units apply only to numbers.
    static const std::set<std::string> integers = {"int", "i8",  "i16", "i32", "i64",
                                                   "u8",  "u16", "u32", "u64"};
    static const std::set<std::string> others = {"string", "bool", "char", "void", "element",
                                                 "fragment"};
    // A namespace from an imported module may be qualified: float[metric.length].
    bool qualified = peek(2).text == "." && peek(3).kind == "id" && peek(4).text == "]";
    if ((integers.count(r) || r == "float" || r == "double" || others.count(r)) &&
        peek().text == "[" && peek(1).kind == "id" && (peek(2).text == "]" || qualified)) {
        take();
        std::string module;
        if (qualified) {
            module = identifier().text + ".";
            take();
        }
        auto ns = identifier().text;
        take();
        r = module + "__fwu_" + ns + "__" +
            (integers.count(r) ? "int" : r == "float" || r == "double" ? "double" : r);
    }
    while (true) {
        if (accept("?"))
            r += '?';
        else if (accept("[")) {
            expect("]");
            r += "[]";
        } else
            break;
    }
    return r;
}
std::string Parser::markupName() {
    auto first = take();
    if (first.kind != "id")
        throw Error(first.loc, "expected a tag or attribute name");
    std::string name = first.text;
    // Names continue across '-', ':' and identifier tokens written without spaces.
    while (!peek().spaced && (peek().text == "-" || peek().text == ":") &&
           !tokens[index(1)].spaced && tokens[index(1)].kind == "id") {
        name += take().text;
        name += take().text;
    }
    return name;
}
std::vector<std::string> Parser::typeParameters(std::map<std::string, std::string> *bounds) {
    std::vector<std::string> names;
    if (!accept("<"))
        return names;
    do {
        names.push_back(identifier().text);
        // `T implements Comparable`, `T extends Shape`, or `T is numeric` (also `comparable`,
        // `hashable`) constrains the type argument.
        if (accept("implements") || accept("extends") || accept("is")) {
            auto bound = type();
            if (bounds)
                (*bounds)[names.back()] = bound;
        }
    } while (accept(","));
    expect(">");
    return names;
}
bool Parser::aliasDeclaration() {
    if (peek().kind != "id" || peek(1).kind != "id" || peek(2).text != "/" || peek(2).kind != "op" ||
        peek(3).kind != "id" || peek(4).text != "=")
        return false;
    if (peek().text == "var" || peek().text == "const")
        throw Error(peek().loc, "negated aliases need the bool type: bool " + peek(1).text + "/" +
                                    peek(3).text + " = ...");
    if (peek().text != "bool")
        throw Error(peek().loc, "negated aliases (name/negated) are only for bool, such as "
                                "bool enabled/disabled = true");
    return true;
}
bool Parser::typedDeclaration() {
    if (peek().text == "this" || peek().text == "attr" || peek().text == "super")
        return false;
    size_t i = pos;
    try {
        type();
        bool yes = peek().kind == "id" && peek(1).text == "=";
        pos = i;
        return yes;
    } catch (...) {
        pos = i;
        return false;
    }
}
namespace {
// Expressions inside a string or markup are parsed from that text alone: their positions are
// moved to where the text sits in the file.
void relocate(Expr &e, int lines, int columns) {
    if (e.loc.line == 1)
        e.loc.column += columns;
    e.loc.line += lines;
    if (e.span.eline) {
        if (e.span.sline == 1)
            e.span.scol += columns;
        if (e.span.eline == 1)
            e.span.ecol += columns;
        e.span.sline += lines;
        e.span.eline += lines;
    }
    for (auto &a : e.args)
        if (a)
            relocate(*a, lines, columns);
}
// `n` covers `first` through the last token taken.
void spanAfter(Parser &parser, Expr &n, const Expr &first) {
    if (first.span.eline)
        parser.spanFrom(n, first.span.sline, first.span.scol);
    else
        parser.spanFrom(n, first.loc.line, first.loc.column);
}
} // namespace
EP Parser::stringExpr(const Token &t) {
    auto result = node("interpolate", "", t.loc);
    std::string text;
    auto flush = [&] {
        if (!text.empty()) {
            result->args.push_back(node("string", text, t.loc));
            text.clear();
        }
    };
    for (size_t p = 0; p < t.text.size(); ++p) {
        char c = t.text[p];
        if (c == '\\') {
            if (++p == t.text.size())
                throw Error(t.loc, "incomplete escape");
            switch (t.text[p]) {
            case 'n':
                text += '\n';
                break;
            case 'r':
                text += '\r';
                break;
            case 't':
                text += '\t';
                break;
            case '\\':
                text += '\\';
                break;
            case '"':
                text += '"';
                break;
            case 'u': {
                if (++p == t.text.size() || t.text[p] != '{')
                    throw Error(t.loc, "expected \\u{HEX}");
                auto e = t.text.find('}', p);
                if (e == std::string::npos)
                    throw Error(t.loc, "incomplete Unicode escape");
                auto hex = t.text.substr(p + 1, e - p - 1);
                try {
                    size_t n;
                    auto v = std::stoul(hex, &n, 16);
                    if (n != hex.size() || v > 0x10ffff)
                        throw std::runtime_error("scalar");
                    utf8(text, unsigned(v), t.loc);
                } catch (...) {
                    throw Error(t.loc, "invalid Unicode escape");
                }
                p = e;
                break;
            }
            default:
                throw Error(t.loc, "unknown string escape");
            }
            continue;
        }
        if ((c == '{' || c == '}') && p + 1 < t.text.size() && t.text[p + 1] == c) {
            text += c;
            ++p;
            continue;
        }
        if (literalOpen(t.text, p) || literalClose(t.text, p)) {
            text += c;
            continue;
        }
        if (c == '{') {
            flush();
            auto e = braceEnd(t.text, p);
            auto inner = t.text.substr(p + 1, e - p - 1);
            // `{value:spec}` formats with a spec such as `.2f` or `>8`: the first ':' outside
            // brackets, braces, and quotes starts it.
            std::string spec;
            int depth = 0;
            char quote = 0;
            for (size_t i = 0; i < inner.size(); ++i) {
                char d = inner[i];
                if (quote) {
                    if (d == '\\')
                        ++i;
                    else if (d == quote)
                        quote = 0;
                } else if (d == '"' || d == '\'')
                    quote = d;
                else if (d == '(' || d == '[' || d == '{')
                    ++depth;
                else if (d == ')' || d == ']' || d == '}')
                    --depth;
                else if (d == ':' && depth == 0) {
                    spec = inner.substr(i + 1);
                    inner.resize(i);
                    break;
                }
            }
            Parser sub(lex(inner, names));
            sub.names.insert(names.begin(), names.end());
            auto value = sub.expression();
            if (sub.peek().kind != "eof")
                throw Error(t.loc, "invalid interpolation expression");
            usesPrelude = usesPrelude || sub.usesPrelude;
            {
                // string literals keep their raw text: the expression's place in the file
                int line = t.loc.line, column = t.loc.column + 1 + static_cast<int>(p + 1);
                for (size_t q = 0; q <= p; ++q)
                    if (t.text[q] == '\n') {
                        ++line;
                        column = static_cast<int>(p - q) + 1;
                    }
                relocate(*value, line - 1, column - 1);
            }
            if (!spec.empty() || inner.size() < e - p - 1) {
                auto formatted = node("format", spec, t.loc);
                formatted->args.push_back(std::move(value));
                value = std::move(formatted);
            }
            result->args.push_back(std::move(value));
            p = e;
        } else if (c == '}')
            throw Error(t.loc, "literal '}' must be doubled or set off by whitespace");
        else
            text += c;
    }
    flush();
    if (result->args.empty())
        return node("string", "", t.loc);
    if (result->args.size() == 1 && result->args[0]->kind == "string")
        return std::move(result->args[0]);
    return result;
}
EP Parser::markup() {
    auto token = take();
    auto saved = ambientVoidComponents;
    struct Restore {
        std::set<std::string> &target, saved;
        ~Restore() { target = std::move(saved); }
    } restore{ambientVoidComponents, saved};
    ambientVoidComponents.insert(voidComponents.begin(), voidComponents.end());
    const auto &s = token.text;
    size_t p = 0;
    auto space = [&] {
        while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p])))
            ++p;
    };
    auto name = [&]() {
        size_t begin = p;
        while (p < s.size() && (part(s[p]) || s[p] == '-' || s[p] == ':' || s[p] == '.'))
            ++p;
        if (begin == p)
            throw Error(token.loc, "expected markup name");
        return s.substr(begin, p - begin);
    };
    auto embedded = [&]() {
        auto end = braceEnd(s, p);
        Parser sub(lex(s.substr(p + 1, end - p - 1), names));
        sub.names.insert(names.begin(), names.end());
        auto value = sub.expression();
        if (sub.peek().kind != "eof")
            throw Error(token.loc, "invalid markup interpolation");
        usesPrelude = usesPrelude || sub.usesPrelude;
        {
            int line = token.loc.line, column = token.loc.column + static_cast<int>(p + 1);
            for (size_t q = 0; q <= p; ++q)
                if (s[q] == '\n') {
                    ++line;
                    column = static_cast<int>(p - q) + 1;
                }
            relocate(*value, line - 1, column - 1);
        }
        p = end + 1;
        return value;
    };
    std::vector<std::string> ancestors; // tags of the elements enclosing the one being read
    std::function<EP()> element = [&]() -> EP {
        if (p >= s.size() || s[p++] != '<')
            throw Error(token.loc, "expected opening tag");
        std::string tag;
        if (p < s.size() && s[p] != '>')
            tag = name();
        auto e = node("element", tag, token.loc);
        space();
        while (p < s.size() && s[p] != '>' && s[p] != '/') {
            // A vector's components may be given in order: <vector3 1 2.5 {z}>. They are kept
            // under the name "" and assigned to x, y, z, w below.
            if (vectorTag(tag) &&
                (s[p] == '{' || s[p] == '-' || s[p] == '+' || s[p] == '.' ||
                 std::isdigit(static_cast<unsigned char>(s[p])))) {
                EP value;
                if (s[p] == '{')
                    value = embedded();
                else {
                    size_t begin = p;
                    while (p < s.size() && !std::isspace(static_cast<unsigned char>(s[p])) &&
                           s[p] != '>' && s.compare(p, 2, "/>") != 0)
                        ++p;
                    value = node("string", s.substr(begin, p - begin), token.loc);
                }
                e->names.push_back("");
                e->args.push_back(std::move(value));
                space();
                continue;
            }
            auto a = name();
            if (std::find(e->names.begin(), e->names.end(), a) != e->names.end())
                throw Error(token.loc, "duplicate attribute '" + a + "'");
            space();
            EP value;
            if (p == s.size() || s[p] != '=') {
                // A valueless attribute, as in HTML: <input disabled> is disabled="" (a true
                // boolean attribute). `outer` marks the value as written without one.
                e->names.push_back(a);
                e->args.push_back(node("string", "", token.loc));
                e->args.back()->outer = true;
                continue;
            }
            ++p;
            space();
            if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                auto end = quotedEnd(s, p, s[p]);
                value = stringExpr({s.substr(p + 1, end - p - 1), "string", token.loc});
                if (value->kind == "string")
                    value->text = entities(value->text, token.loc);
                else if (value->kind == "interpolate")
                    for (auto &part : value->args)
                        if (part->kind == "string")
                            part->text = entities(part->text, token.loc);
                p = end + 1;
            } else if (p < s.size() && s[p] == '{')
                value = embedded();
            else {
                // An unquoted value runs to whitespace or the end of the tag, as in HTML.
                size_t begin = p;
                while (p < s.size() && !std::isspace(static_cast<unsigned char>(s[p])) &&
                       s[p] != '>' && s.compare(p, 2, "/>") != 0) {
                    if (s[p] == '"' || s[p] == '\'' || s[p] == '<' || s[p] == '=' || s[p] == '`' ||
                        s[p] == '{' || s[p] == '}')
                        throw Error(token.loc, "unquoted attribute values cannot contain " +
                                                   std::string(1, s[p]) + "; quote the value");
                    ++p;
                }
                if (begin == p)
                    throw Error(token.loc, "attribute '" + a + "' needs a value after '='");
                value = node("string", entities(s.substr(begin, p - begin), token.loc), token.loc);
            }
            e->names.push_back(a);
            e->args.push_back(std::move(value));
            space();
        }
        if (p < s.size() && s[p] == '/') {
            ++p;
            if (p == s.size() || s[p++] != '>')
                throw Error(token.loc, "expected '/>'");
            return e;
        }
        if (p == s.size() || s[p++] != '>')
            throw Error(token.loc, "expected '>'");
        if (voidTag(tag))
            return e;
        std::string text;
        auto flush = [&] {
            if (!text.empty()) {
                bool indentation = text.find('\n') != std::string::npos &&
                                   text.find_first_not_of(" \r\n\t") == std::string::npos;
                if (!indentation)
                    e->args.push_back(node("string", entities(text, token.loc), token.loc));
                text.clear();
            }
        };
        while (p < s.size()) {
            if (s.compare(p, 4, "<!--") == 0) {
                // Text on both sides of a comment joins, so no flush.
                p = markupCommentEnd(s, p);
                continue;
            }
            if (s.compare(p, 2, "</") == 0) {
                flush();
                size_t start = p;
                p += 2;
                std::string close;
                if (p < s.size() && s[p] != '>')
                    close = name();
                space();
                if (p == s.size() || s[p++] != '>')
                    throw Error(token.loc, "expected closing '>'");
                if (close != tag) {
                    // The closing tag of an enclosing element ends this one too, as in HTML.
                    if (!tag.empty() && !close.empty() &&
                        std::find(ancestors.begin(), ancestors.end(), close) != ancestors.end()) {
                        e->implicitClose = true;
                        p = start;
                        return e;
                    }
                    throw Error(token.loc, "mismatched closing tag: expected </" + tag +
                                               ">, got </" + close + ">");
                }
                return e;
            }
            if (s[p] == '<') {
                flush();
                ancestors.push_back(tag);
                e->args.push_back(element());
                ancestors.pop_back();
            } else if ((s[p] == '{' || s[p] == '}') && p + 1 < s.size() && s[p + 1] == s[p]) {
                text += s[p];
                p += 2;
            } else if (literalOpen(s, p) || literalClose(s, p)) {
                text += s[p++];
            } else if (s[p] == '{') {
                flush();
                e->args.push_back(embedded());
            } else if (s[p] == '}')
                throw Error(token.loc, "literal '}' must be doubled or set off by whitespace");
            else
                text += s[p++];
        }
        throw Error(token.loc, "missing closing tag");
    };
    auto e = element();
    if (p != s.size())
        throw Error(token.loc, "unexpected text after markup");
    if (vectorTag(e->text)) {
        // `<vector2 x=1 y={n}>` is the call vector2(x=1, y=n), and `<vector3 1 2.5 {z}>` gives
        // the components in order. Unquoted and quoted values are numbers (1, -2, 0.5, 1e3);
        // `{expression}` passes any expression.
        auto call = node("call", "", token.loc);
        call->args.push_back(node("name", e->text, token.loc));
        static const std::string axes = "xyzw";
        static const std::regex numeral(R"([+-]?(\d+(\.\d+)?|\.\d+)([eE][+-]?\d+)?)");
        size_t dimensions = static_cast<size_t>(e->text.back() - '0');
        size_t position = 0;
        for (size_t i = 0; i < e->names.size(); ++i) {
            auto &attribute = e->names[i];
            auto &value = e->args[i];
            if (attribute.empty()) {
                if (position >= dimensions)
                    throw Error(token.loc, "<" + e->text + "> takes at most " +
                                               std::to_string(dimensions) + " components");
                attribute = std::string(1, axes[position++]);
            }
            if (attribute.size() != 1 || axes.find(attribute[0]) >= dimensions)
                throw Error(token.loc, e->text + " has the components " + axes.substr(0, dimensions) +
                                           ", not '" + attribute + "'");
            if (value->kind == "string") {
                auto text = value->text;
                if (value->outer || !std::regex_match(text, numeral))
                    throw Error(token.loc, "<" + e->text + "> component '" + attribute +
                                               "' must be a number or {expression}, such as " +
                                               attribute + "=3 or " + attribute + "=1.5");
                size_t digits = text[0] == '-' || text[0] == '+' ? 1 : 0;
                auto body = text.substr(digits);
                if (body[0] == '.')
                    body = "0" + body;
                bool real = body.find_first_of(".eE") != std::string::npos;
                auto number = node(real ? "real" : "int", body, token.loc);
                if (text[0] == '-') {
                    auto negative = node("unary", "-", token.loc);
                    negative->args.push_back(std::move(number));
                    number = std::move(negative);
                }
                value = std::move(number);
            }
            auto named = node("named", attribute, token.loc);
            named->args.push_back(std::move(value));
            call->args.push_back(std::move(named));
        }
        if (e->args.size() > e->names.size())
            throw Error(token.loc, "<" + e->text + "> is a value and holds no children");
        return call;
    }
    return e;
}
void Parser::spanFrom(Expr &e, int line, int column) {
    if (pos == 0)
        return;
    auto &last = tokens[pos - 1];
    if (last.kind == "nl" || last.kind == "eof" || !last.endLine)
        return;
    e.span = {line, column, last.endLine, last.endColumn};
}
EP Parser::prefix() {
    auto t = peek();
    auto e = prefixInner();
    if (e && !e->span.eline)
        spanFrom(*e, t.loc.line, t.loc.column);
    return e;
}
EP Parser::prefixInner() {
    auto t = peek();
    EP e;
    if (t.kind == "markup")
        e = markup();
    else if (t.kind == "json") {
        take();
        if (auto problem = jsonProblem(t.text); !problem.empty())
            throw Error(t.loc, "invalid JSON in <json> literal: " + problem);
        e = node("json", t.text, t.loc);
    } else if (t.kind == "string") {
        take();
        e = stringExpr(t);
    } else if (whichDepth > 0 && t.kind == "op" && t.text == "." && peek(1).kind == "id") {
        // `.name` inside a `which` condition reads a member of the item being tested.
        e = node("name", "$which", t.loc);
    } else if (whichDepth > 0 && ((t.kind == "op" && (comparison(t.text) || t.text == "*" ||
                                                     t.text == "/" || t.text == "//" ||
                                                     t.text == "%")) ||
                                  (t.kind == "id" && (t.text == "in" || t.text == "is")))) {
        // A condition that starts with an operator compares the item: `which > 10`.
        return node("name", "$which", t.loc);
    } else if (t.kind == "int" || t.kind == "real") {
        take();
        e = node(t.kind, t.text, t.loc);
        // A quantity literal: a number with a unit right after it, 100m, 0.32km, 15time.s.
        static const std::set<std::string> keywords = {
            "and", "or", "not", "in", "is", "as", "do", "else", "end", "which", "with",
            "returns", "if", "for", "while", "true", "false", "null", "otherwise"};
        if (peek().kind == "id" && !peek().spaced && !keywords.count(peek().text)) {
            auto unit = take().text;
            if (peek().text == "." && !peek().spaced && peek(1).kind == "id" && !peek(1).spaced) {
                take();
                unit += "." + take().text;
            }
            auto quantity = node("unitlit", unit, t.loc);
            quantity->args.push_back(std::move(e));
            e = std::move(quantity);
        }
    } else if (t.kind == "char") {
        take();
        auto text = stringExpr({t.text, "string", t.loc});
        if (text->kind != "string" || text->text.empty())
            throw Error(t.loc, "character literals cannot interpolate");
        size_t length;
        scalarAt(text->text, 0, length);
        if (length != text->text.size())
            throw Error(t.loc, "character literals hold exactly one character, such as 'a'");
        e = node("char", text->text, t.loc);
    } else if (accept("true") || accept("false"))
        e = node("bool", t.text, t.loc);
    else if (accept("null"))
        e = node("null", "", t.loc);
    else if (accept("-") || accept("+") || accept("not")) {
        e = node("unary", t.text, t.loc);
        e->args.push_back(expression(t.text == "not" ? 2 : 10));
        return e;
    } else if (accept("(")) {
        FlagScope fresh(colonStop, 0);
        e = expression();
        expect(")");
        e->grouped = true;
    } else if (accept("[")) {
        FlagScope fresh(colonStop, 0);
        e = node("array", "", t.loc);
        if (!accept("]")) {
            do {
                e->args.push_back(expression());
            } while (accept(","));
            expect("]");
        }
    } else if (accept("{")) {
        // {k: v, ...} is a map literal and {a, b, ...} a set literal; {} is an empty map or set.
        e = node("map", "", t.loc);
        FlagScope fresh(colonStop, 0);
        auto key = [&] {
            FlagScope keys(colonStop, 1); // `{a: b}` is a map entry, not the slice a:b
            return expression();
        };
        if (!accept("}")) {
            e->args.push_back(key());
            if (!accept(":"))
                e->kind = "set";
            else
                e->args.push_back(expression());
            while (accept(",")) {
                e->args.push_back(e->kind == "map" ? key() : expression());
                if (e->kind == "map") {
                    expect(":");
                    e->args.push_back(expression());
                }
            }
            expect("}");
        }
    } else if (t.kind == "id" && t.text == "inst" && peek(1).kind == "id" &&
               peek(1).loc.line == t.loc.line) {
        throw Error(t.loc, "'inst' was removed: write this." + peek(1).text);
    } else if (accept("attr")) {
        e = node(t.text, identifier().text, t.loc);
    } else if (accept("this")) {
        // `this.name` reads a field or binds a method of the receiver (dispatching
        // dynamically); `this` alone is the receiver itself.
        if (peek().text == "." && peek(1).kind == "id") {
            take();
            auto m = identifier();
            e = node("inst", m.text, m.loc);
        } else
            e = node("this", "", t.loc);
    } else if (accept("super")) {
        e = node("super", "", t.loc);
        if (peek().text == "." && peek(1).kind == "id") {
            // super.constructor(...) runs a base class's constructor; super.Base.name picks
            // the base class explicitly.
            take();
            auto m = identifier();
            if (m.text == "init")
                throw Error(m.loc, "constructors are called with super.constructor(...)");
            auto n = node("member", m.text == "constructor" ? "init" : m.text, m.loc);
            n->args.push_back(std::move(e));
            e = std::move(n);
            // super.Base.member names the base class explicitly; the compiler tells it apart
            // from a member of a field. Its `constructor` is the base constructor.
            if (peek().text == "." && peek(1).text == "constructor") {
                take();
                auto c = take();
                auto outer = node("member", "init", c.loc);
                outer->args.push_back(std::move(e));
                e = std::move(outer);
            }
        }
    } else if (soft("spawn") && peek(1).kind == "id" &&
               peek(1).loc.line == t.loc.line) {
        e = spawn();
    } else if (t.kind == "id" && t.text == "function" && peek(1).text == "(") {
        e = lambda();
    } else if (t.kind == "id" && t.text == "match") {
        e = matchExpression();
    } else if (t.kind == "id" && t.text == "weak" && peek(1).text == "(") {
        take();
        e = node("name", "weak", t.loc);
    } else if (t.kind == "id") {
        static const std::set<std::string> structural = {
            "function", "class", "component", "import",   "returns",
            "return",   "if",    "else",     "while",  "do",      "for",
            "in",       "end",   "break",     "continue", "try",    "catch",   "finally",
            "throw",    "as",    "void",      "weak",     "and",    "or",      "enum",
            "interface", "extends", "implements", "case",  "is", "which", "unless", "otherwise"};
        if (structural.count(t.text))
            throw Error(t.loc, "unexpected keyword '" + t.text + "' in expression");
        take();
        static const std::set<std::string> builtinGenerics = {"array", "tuple", "map",
                                                              "set",   "Result", "weak"};
        e = node("name", t.text + typeArguments(builtinGenerics.count(t.text) > 0), t.loc);
    } else
        throw Error(t.loc, "expected expression, got '" + t.text + "'");
    if (e && !e->span.eline)
        spanFrom(*e, t.loc.line, t.loc.column);
    while (true) {
        if (accept(".")) {
            auto m = identifier();
            auto n = node("member", m.text + typeArguments(), m.loc);
            n->args.push_back(std::move(e));
            e = std::move(n);
        } else if (accept("(")) {
            FlagScope fresh(colonStop, 0);
            auto n = node("call", "", t.loc);
            n->args.push_back(std::move(e));
            if (!accept(")")) {
                do {
                    n->args.push_back(callArgument());
                    if (n->args.back()->kind != "named" && n->args.size() > 2 &&
                        n->args[n->args.size() - 2]->kind == "named")
                        throw Error(n->args.back()->loc,
                                    "positional arguments come before named ones (name=value)");
                } while (accept(","));
                expect(")");
            }
            e = std::move(n);
        } else if (accept("[")) {
            FlagScope fresh(colonStop, 0);
            auto n = node("index", "", t.loc);
            n->args.push_back(std::move(e));
            n->args.push_back(subscript());
            expect("]");
            e = std::move(n);
        } else
            break;
        spanFrom(*e, t.loc.line, t.loc.column);
    }
    return e;
}
// `name<T, U>` written without a space before '<' supplies type arguments. Parsing is speculative:
// `i<n do` is still a comparison because `n do` is not a type argument list.
std::string Parser::typeArguments(bool allowSpace) {
    if (peek().text != "<" || (peek().spaced && !allowSpace) || peek().kind != "op")
        return "";
    auto saved = pos;
    try {
        take();
        std::string out = "<" + type();
        while (accept(","))
            out += "," + type();
        expect(">");
        return out + ">";
    } catch (const Error &) {
        pos = saved;
        return "";
    }
}
// `items which condition` keeps the items for which the condition holds. It binds looser than
// every other operator and chains left to right: `xs which > 1 which < 9`.
EP Parser::expression(int level) {
    auto e = operators(prefix(), level);
    while (level == 0 && peek().kind == "id" && peek().text == "which") {
        e = which(std::move(e));
        spanAfter(*this, *e, *e->args[0]);
    }
    // `x if condition else y`: the lowest precedence, right associative.
    if (level == 0 && !noTernary && peek().kind == "id" && peek().text == "if") {
        auto t = take();
        auto n = node("ternary", "", t.loc);
        noTernary = true;
        EP condition;
        try {
            condition = expression();
        } catch (...) {
            noTernary = false;
            throw;
        }
        noTernary = false;
        if (peek().text != "else" || peek().kind != "id")
            throw Error(peek().loc, "'x if condition' needs 'else': x if condition else y");
        take();
        n->args.push_back(std::move(condition));
        n->args.push_back(std::move(e));
        n->args.push_back(expression());
        spanAfter(*this, *n, *n->args[1]);
        e = std::move(n);
    }
    return e;
}
EP Parser::which(EP sequence) {
    auto t = take();
    auto f = std::make_shared<Function>();
    f->loc = t.loc;
    f->name = "lambda";
    Param item;
    item.name = "$which"; // typed from the sequence's item type by the compiler
    item.loc = t.loc;
    f->params.push_back(std::move(item));
    auto r = std::make_unique<Stmt>();
    r->kind = "return";
    r->loc = peek().loc;
    if (peek().kind == "eof" || peek().kind == "nl" || peek().text == "which")
        throw Error(peek().loc, "'which' expects a condition, such as 'which .age >= 18' or 'which > 10'");
    ++whichDepth;
    try {
        r->expr = operators(prefix(), 0);
    } catch (...) {
        --whichDepth;
        throw;
    }
    --whichDepth;
    f->body.push_back(std::move(r));
    auto fn = node("lambda", "", t.loc);
    fn->lambda = std::move(f);
    auto n = node("which", "", t.loc);
    n->args.push_back(std::move(sequence));
    n->args.push_back(std::move(fn));
    return n;
}
// `name=value` in a call's parentheses passes a named argument: `vector3(x=1, y=2, z=3)`.
EP Parser::callArgument() {
    if (peek().kind == "id" && peek(1).kind == "op" && peek(1).text == "=") {
        auto name = take();
        take();
        auto n = node("named", name.text, name.loc);
        n->args.push_back(expression());
        return n;
    }
    return expression();
}
// `x[i]`, or a slice: `x[a:b]`, `x[a:b:step]`, with any part left out (`x[:3]`, `x[2:]`,
// `x[::-1]`). A slice is a "slice" node of three parts, "omitted" where none was written.
EP Parser::subscript() {
    auto loc = peek().loc;
    auto part = [&]() -> EP {
        if (peek().text == ":" || peek().text == "]")
            return node("omitted", "", peek().loc);
        FlagScope parts(colonStop, 1);
        return expression();
    };
    auto first = part();
    if (peek().text != ":" || peek().kind != "op") {
        if (first->kind == "omitted")
            throw Error(loc, "expected an index");
        return first;
    }
    usesPrelude = true;
    auto n = node("slice", "", loc);
    n->args.push_back(std::move(first));
    take();
    n->args.push_back(part());
    if (peek().text == ":" && peek().kind == "op") {
        take();
        n->args.push_back(part());
    } else
        n->args.push_back(node("omitted", "", loc));
    return n;
}
EP Parser::operators(EP e, int level) {
    if (peek().kind == "op" && peek().text == "??")
        throw Error(peek().loc, "'?\?' was renamed to 'otherwise': write 'a otherwise b'");
    while ((peek().kind == "op" || peek().kind == "id") && precedence(peek().text) > level &&
           !(colonStop && peek().kind == "op" && peek().text == ":")) {
        if (peek().text == "is" || peek().text == "as") {
            // x is Type tests a runtime class; x as Type is a checked downcast.
            auto op = take();
            auto n = node(op.text, type(), op.loc);
            n->args.push_back(std::move(e));
            spanAfter(*this, *n, *n->args[0]);
            e = std::move(n);
            continue;
        }
        auto op = take();
        // a < b <= c chains as a < b and b <= c, evaluating b once.
        if (comparison(op.text) && !e->grouped && (e->kind == "binary" || e->kind == "chain") &&
            comparison(e->kind == "chain" ? e->names.back() : e->text) &&
            precedence(e->kind == "chain" ? e->names.back() : e->text) == precedence(op.text)) {
            if (e->kind == "binary") {
                e->kind = "chain";
                e->names.push_back(e->text);
            }
            e->names.push_back(op.text);
            e->args.push_back(expression(precedence(op.text)));
            spanAfter(*this, *e, *e);
            continue;
        }
        if (op.text == ":" || op.text == "**")
            usesPrelude = true;
        // `a otherwise b` is the null fallback, internally the binary operator "??".
        auto n = node("binary", op.text == "otherwise" ? "??" : op.text, op.loc);
        n->args.push_back(std::move(e));
        n->args.push_back(expression(precedence(op.text) - (op.text == "**" ? 1 : 0)));
        spanAfter(*this, *n, *n->args[0]);
        if (peek().kind == "op" && peek().text == "??")
            throw Error(peek().loc, "'?\?' was renamed to 'otherwise': write 'a otherwise b'");
        e = std::move(n);
    }
    return e;
}
EP Parser::outer() {
    if (soft("spawn") && peek(1).kind == "id" &&
        peek(1).loc.line == peek().loc.line) {
        auto e = expression();
        e->outer = true;
        return e;
    }
    // A known callable followed by a unary sign starts an outer call, not subtraction.
    bool callable = peek().text == "print" || declaredCallables.count(peek().text) > 0;
    EP e;
    // `name[i]` (no space before '[') indexes; `print [1, 2]` passes an array.
    // A sign starts an argument only when attached to it: `f -7` calls, `n - 7` subtracts.
    auto attachedSign = [&](size_t n) {
        return (peek(n).text == "-" || peek(n).text == "+") && peek(n).spaced &&
               !peek(n + 1).spaced;
    };
    // The callee: a name, or a dotted path written without spaces (`time.sleep`, `obj.run`).
    size_t width = 1;
    if (peek().kind == "id")
        while (peek(width).text == "." && !peek(width).spaced && peek(width + 1).kind == "id" &&
               !peek(width + 1).spaced)
            width += 2;
    // `print (1+2)*3` passes `(1+2)*3`: a spaced '(' whose group is followed by a binary operator,
    // or by `.` or `[` written against it, opens the argument rather than an argument list, so
    // `time.sleep (delay in s).value` passes `(delay in s).value`. `print (a, b)` and
    // `print(1+2)*3` are calls.
    auto groupedOperand = [&] {
        if (peek(width).text != "(" || !peek(width).spaced || peek(width).kind == "string" ||
            peek(width).kind == "markup")
            return false;
        int depth = 0;
        for (size_t n = width;; ++n) {
            const auto &t = peek(n);
            if (t.kind == "eof")
                return false;
            if (t.kind == "string" || t.kind == "char" || t.kind == "markup")
                continue;
            if (t.text == "(" || t.text == "[" || t.text == "{")
                ++depth;
            else if ((t.text == ")" || t.text == "]" || t.text == "}") && --depth == 0) {
                const auto &next = peek(n + 1);
                if ((next.text == "." || next.text == "[") && !next.spaced)
                    return true;
                return (next.kind == "op" || next.kind == "id") && precedence(next.text) > 0;
            }
        }
    };
    bool grouped = (callable || width > 1) && groupedOperand();
    if (grouped && width > 1) {
        auto t = take();
        e = node("name", t.text, t.loc);
        while (peek().text == "." && !peek().spaced && width > 1) {
            take();
            auto field = take();
            auto m = node("member", field.text, field.loc);
            m->args.push_back(std::move(e));
            e = std::move(m);
            width -= 2;
        }
    } else if (callable && (attachedSign(1) || peek(1).text == "not" || grouped ||
                            (peek(1).text == "[" && peek(1).spaced))) {
        auto t = take();
        e = node("name", t.text, t.loc);
    } else
        e = expression();
    auto k = peek().kind;
    if ((e->kind == "name" || e->kind == "member") &&
        ((k == "id" && peek().text != "else") || k == "int" || k == "real" || k == "string" || k == "char" || k == "markup" ||
         peek().text == "[" || grouped || (callable && attachedSign(0)))) {
        auto n = node("call", "", e->loc);
        n->args.push_back(std::move(e));
        Span bare;
        if (pos > 0) {
            bare.sline = tokens[pos - 1].endLine;
            bare.scol = tokens[pos - 1].endColumn;
        }
        do {
            n->args.push_back(expression());
        } while (accept(","));
        if (pos > 0 && bare.sline > 0) {
            bare.eline = tokens[pos - 1].endLine;
            bare.ecol = tokens[pos - 1].endColumn;
            bareCalls.push_back(bare);
        }
        const auto &last = *n->args.back();
        if ((last.kind == "name" || last.kind == "member") &&
            !(peek().kind == "id" && peek().text == "else") &&
            (peek().kind == "id" || peek().kind == "int" || peek().kind == "real" ||
             peek().kind == "string" || peek().kind == "char" || peek().kind == "markup"))
            throw Error(peek().loc, "nested calls require parentheses around their arguments");
        e = std::move(n);
    }
    e->outer = true;
    return e;
}
// Moves past line ends to the `do`, `run`, or `{` that starts a body, when one follows.
bool Parser::toBody() {
    auto saved = pos;
    newlines();
    if ((peek().kind == "id" && peek().text == "do") || soft("run") || opensBraces())
        return true;
    pos = saved;
    return false;
}
// A block's body starts, after its header: with `{`, on this line or a later one, or with the end
// of the line, up to `end`. closeBody ends either.
Parser::Body Parser::openBody() {
    Body body;
    auto saved = pos;
    newlines();
    if (opensBraces()) {
        auto t = take();
        bodyDepths.push_back(t.depth); // line ends inside the braces count again
        body.braces = true;
        body.line = t.loc.line;
        body.depth = t.depth;
        body.key = {t.loc.line, t.loc.column};
        newlines();
        return body;
    }
    pos = saved;
    body.depth = bodyDepths.empty() ? 0 : bodyDepths.back();
    for (size_t i = pos; i-- > 0;)
        if (tokens[i].kind != "nl") {
            body.line = tokens[i].loc.line;
            body.key = {tokens[i].loc.line, tokens[i].loc.column};
            break;
        }
    finish();
    return body;
}
// Records the lines of a body, whose next token closes it, for the formatter.
void Parser::recordBody(const Body &body) {
    auto at = index(0);
    size_t before = at;
    while (before > 0 && tokens[before - 1].kind == "nl")
        --before;
    int previous = before > 0 ? tokens[before - 1].endLine : 0;
    bodies[body.key] = {body.line, tokens[at].loc.line, body.depth, body.braces,
                        previous < tokens[at].loc.line};
}
void Parser::closeBody(const Body &body) {
    recordBody(body);
    expect(body.braces ? "}" : "end");
    if (body.braces)
        bodyDepths.pop_back();
}
bool Parser::bodyEnds() {
    return peek().kind == "eof" || (peek().kind == "id" && peek().text == "end") ||
           (peek().kind == "op" && peek().text == "}");
}
// The body after `do` (up to `end` or a clause such as `else`, which the caller reads) or in
// braces, closing brace included. True when it was in braces.
bool Parser::doBody(std::vector<SP> &out, bool takesElse) {
    toBody();
    if (!opensBraces())
        expect("do");
    auto body = openBody();
    out = block(takesElse && !body.braces);
    if (body.braces)
        closeBody(body);
    else
        recordBody(body);
    return body.braces;
}
// Whether the `else` after a body that needs no `end` (`run call` or braces) belongs to its
// statement; takes the `else` if so. It may stand on a later line. There, inside an `if ... do`
// that can still take one, an `else` that opens with `do` is that outer statement's:
//     if a do
//         if b run f()
//     else do
//         g()
//     end
bool Parser::elseFollows(bool chain) {
    auto saved = pos;
    newlines();
    bool sameLine = pos == saved;
    if (peek().text == "else" && peek().kind == "id") {
        take();
        auto after = pos;
        newlines();
        bool conditional = peek().kind == "id" && (peek().text == "if" || peek().text == "unless");
        bool opensDo = false;
        if (elseOpen && !sameLine) {
            try {
                if (conditional) {
                    take();
                    newlines();
                    expression();
                }
                toBody();
                opensDo = !soft("run") && !opensBraces(); // `do`, or lines after a bare `else`
            } catch (const Error &) {
                opensDo = true;
            }
        }
        pos = after;
        if (!opensDo && (chain || !conditional))
            return true;
    }
    pos = saved;
    return false;
}
// What follows `else`: `if ...` (a chain), `run call`, or a body, through its `end` or `}`. With
// nothing else on its line, `else` needs no `do`.
void Parser::elseBody(std::vector<SP> &out, bool chain) {
    bool bare = peek().kind == "nl";
    auto after = pos;
    newlines();
    if (chain && peek().kind == "id" && (peek().text == "if" || peek().text == "unless")) {
        out.push_back(statement());
        return;
    }
    if (runs()) {
        out = runBody();
    } else if (bare && !opensBraces() && !(peek().kind == "id" && peek().text == "do")) {
        pos = after;
        auto body = openBody();
        out = block();
        closeBody(body);
    } else if (!doBody(out)) {
        expect("end");
    }
    finish();
}
// The body of `while`, `for`: `run call`, `do ... end`, or braces.
std::vector<SP> Parser::loopBody() {
    std::vector<SP> out;
    toBody();
    if (runs())
        out = runBody();
    else if (!doBody(out))
        expect("end");
    finish();
    return out;
}
std::vector<SP> Parser::block(bool takesElse, bool takesCatch) {
    FlagScope elses(elseOpen, takesElse), catches(catchOpen, takesCatch);
    std::vector<SP> out;
    newlines();
    while (!bodyEnds() && peek().text != "else" &&
           peek().text != "catch" && peek().text != "finally" && peek().text != "case") {
        out.push_back(statement());
        for (auto &extra : pending)
            out.push_back(std::move(extra));
        pending.clear();
    }
    // `defer` runs its statement when the enclosing block exits: the rest of the block becomes
    // the body of a try whose finally is the deferred statement. Later defers nest inside
    // earlier ones, so they run in reverse order.
    for (size_t i = out.size(); i-- > 0;) {
        if (out[i]->kind != "defer")
            continue;
        auto t = std::make_unique<Stmt>();
        t->kind = "try";
        t->loc = out[i]->loc;
        t->finalizer = std::move(out[i]->body);
        for (size_t j = i + 1; j < out.size(); ++j)
            t->body.push_back(std::move(out[j]));
        out.resize(i);
        out.push_back(std::move(t));
    }
    return out;
}
bool Parser::runs() {
    if (!soft("run"))
        return false;
    take();
    return true;
}
// `if/while/for/when ... run call`: the body is one function call, written after `run` with no
// `end`. It cannot be a keyword statement, a declaration, or an assignment.
std::vector<SP> Parser::runBody() {
    Body lines; // a call on the line after `run` is indented as a body
    lines.line = tokens[pos - 1].loc.line;
    lines.key = {lines.line, tokens[pos - 1].loc.column};
    lines.depth = bodyDepths.empty() ? 0 : bodyDepths.back();
    newlines();
    auto loc = peek().loc;
    static const std::string usage = "'run' expects a function call, such as 'run greet()'";
    if (ends())
        throw Error(loc, usage);
    if (peek().kind == "id") {
        static const std::set<std::string> keywords = {
            "import", "var",    "const",    "class",   "function", "component", "return",
            "if",     "else",     "while",   "do",       "for",       "end",
            "break",  "continue", "try",    "catch",   "finally",  "throw",     "match",
            "case",   "defer",  "when",     "reactive", "computed", "assert",
            "enum",   "interface", "unless"};
        if (keywords.count(peek().text) && !(peek().text == "function" && peek(1).text == "("))
            throw Error(loc, usage + ", not '" + peek().text + "'");
    }
    auto s = std::make_unique<Stmt>();
    s->loc = loc;
    s->kind = "expr";
    s->target = outer();
    if (peek().kind == "op" && (peek().text == "=" || peek().text == "+=" || peek().text == "-=" ||
                                peek().text == "*=" || peek().text == "/=" ||
                                peek().text == "//=" || peek().text == "%=" || peek().text == "**=" ||
                                peek().text == ".=" || peek().text == "++" || peek().text == "--"))
        throw Error(peek().loc, usage + "; assignments need 'do' ... 'end' or { ... }");
    // A bare name or member calls it with no arguments, as a statement does: `run main_loop`.
    auto &kind = s->target->kind;
    if (kind != "call" && !((kind == "name" || kind == "member") && !s->target->grouped))
        throw Error(loc, usage);
    if (loc.line > lines.line)
        bodies[lines.key] = {lines.line, tokens[pos - 1].endLine, lines.depth, false, false};
    std::vector<SP> body;
    body.push_back(std::move(s));
    return body;
}
// The bodies of `if` and `when`, after the condition: `do ...`, `{ ... }`, or `run call`, and the
// `else` with its own. Only `do` needs an `end`.
void Parser::ifBodies(Stmt &s, bool chain) {
    toBody();
    bool closed = true;
    if (runs())
        s.body = runBody();
    else
        closed = doBody(s.body, true);
    if (closed ? elseFollows(chain) : accept("else")) {
        elseBody(s.other, chain);
        return;
    }
    if (!closed)
        expect("end");
    finish();
}
SP Parser::statement() {
    auto first = peek();
    size_t start = pos;
    auto s = statementInner();
    // a statement's range is its first line (a block's header)
    if (s && !s->span.eline) {
        const Token *last = nullptr;
        for (size_t i = start; i < pos && i < tokens.size(); ++i) {
            if (tokens[i].kind == "nl" && tokens[i].loc.line >= first.loc.line)
                break;
            if (tokens[i].kind != "eof" && tokens[i].kind != "nl")
                last = &tokens[i];
        }
        if (last && last->endLine)
            s->span = {first.loc.line, first.loc.column, last->endLine, last->endColumn};
    }
    return s;
}
SP Parser::statementInner() {
    auto s = std::make_unique<Stmt>();
    s->loc = peek().loc;
    if (accept("throw")) {
        // `throw value`, `throw Type with "message"` (a class or error type, constructed with
        // the message), or `throw "Name" with "message"`: an error named by a string.
        s->kind = "throw";
        s->expr = expression();
        if (soft("with")) {
            take();
            s->op = "with";
            if (ends())
                throw Error(peek().loc, "'with' expects a message, such as throw BadInput with \"the input is bad\"");
            s->target = expression();
        } else if (!ends())
            throw Error(peek().loc, "expected 'with' before the message, such as throw \"Name\" with \"message\"");
        finish();
        return s;
    }
    if (soft("assert")) {
        // `assert condition "message"` (or `assert condition, "message"`) raises AssertionError
        // with the message when the condition is false. It becomes
        // `if not (condition) do throw AssertionError(message) end`.
        static const std::set<std::string> notKeyword = {"=",  "+=", "-=", "*=", "/=", "//=",
                                                         "%=", "**=", ".=", "++", "--", ".",
                                                         "[",  ")",  ","};
        if (!notKeyword.count(peek(1).text) || peek(1).kind != "op") {
            auto loc = take().loc;
            EP condition, message;
            auto saved = pos;
            if (peek().text == "(" && peek().kind == "op") {
                // assert(condition, "message")
                try {
                    take();
                    condition = expression();
                    if (accept(","))
                        message = expression();
                    expect(")");
                    if (!ends())
                        throw Error(peek().loc, "not a call");
                } catch (const Error &) {
                    pos = saved;
                    condition.reset();
                    message.reset();
                }
            }
            if (!condition) {
                condition = expression();
                if (!ends()) {
                    accept(",");
                    message = expression();
                }
            }
            finish();
            if (!message)
                message = node("string", "assertion failed", loc);
            auto negated = node("unary", "not", loc);
            condition->grouped = true;
            negated->args.push_back(std::move(condition));
            auto raise = std::make_unique<Stmt>();
            raise->kind = "throw";
            raise->loc = loc;
            raise->expr = node("call", "", loc);
            raise->expr->args.push_back(node("name", "AssertionError", loc));
            raise->expr->args.push_back(std::move(message));
            s->kind = "if";
            s->loc = loc;
            s->expr = std::move(negated);
            s->body.push_back(std::move(raise));
            return s;
        }
    }
    if (accept("try")) {
        s->kind = "try";
        bool closed = false; // the last part was in braces, so no `end` follows
        auto part = [&](std::vector<SP> &out, bool last) {
            auto body = openBody();
            out = block(false, !body.braces && !last);
            closed = body.braces;
            if (closed)
                closeBody(body);
            else
                recordBody(body);
        };
        // The next clause. After a complete `try` in braces, one on a later line belongs to an
        // enclosing `try` without braces unless it has braces itself.
        auto clause = [&](const char *word) {
            auto saved = pos;
            if (closed)
                newlines();
            bool sameLine = pos == saved;
            if (peek().kind == "id" && peek().text == word) {
                if (!closed || sameLine || !catchOpen || s->catches.empty())
                    return true;
                size_t n = 1;
                while (!ends(n) && !opensBraces(n))
                    ++n;
                while (peek(n).kind == "nl")
                    ++n;
                if (opensBraces(n))
                    return true;
            }
            pos = saved;
            return false;
        };
        part(s->body, false);
        bool catchAll = false;
        while (clause("catch")) {
            s->catchLocations.push_back(take().loc);
            if (catchAll)
                throw Error(peek().loc, "catch-all must be the last catch clause");
            auto saved = pos;
            std::string t, name;
            if (peek().kind == "string") {
                // catch "Name" [binding]: matches errors by type name, including errors thrown
                // with `throw "Name" with "message"`. The type is kept quoted for the compiler.
                auto quoted = take();
                if (quoted.text.empty() || quoted.text.find_first_of("{}\\\"") != std::string::npos)
                    throw Error(quoted.loc, "catch expects a plain error name such as \"ValueError\"");
                t = "\"" + quoted.text + "\"";
                name = peek().kind == "id" ? identifier().text : "$caught";
                if (quoted.text == "Error")
                    catchAll = true;
            } else {
                try {
                    t = type();
                    name = identifier().text;
                } catch (const Error &) {
                    pos = saved;
                    t = "Error";
                    name = identifier().text;
                }
                if (t == "Error")
                    catchAll = true;
            }
            s->catchTypes.push_back(t);
            s->catchNames.push_back(name);
            std::vector<SP> handler;
            part(handler, false);
            s->catches.push_back(std::move(handler));
        }
        if (clause("finally")) {
            take();
            part(s->finalizer, true);
        }
        if (s->catches.empty() && s->finalizer.empty())
            throw Error(s->loc, "try requires catch or finally");
        if (!closed)
            expect("end");
        finish();
        return s;
    }
    if (peek().kind == "id" && (peek().text == "if" || peek().text == "unless")) {
        // `unless condition` is `if not (condition)`.
        bool negated = take().text == "unless";
        s->kind = "if";
        newlines();
        s->expr = expression();
        if (negated) {
            auto n = node("unary", "not", s->expr->loc);
            n->args.push_back(std::move(s->expr));
            s->expr = std::move(n);
        }
        ifBodies(*s, true);
        return s;
    }
    if (accept("match")) {
        s->kind = "match";
        newlines();
        s->expr = expression();
        auto body = openBody();
        matchCases(*s, false);
        closeBody(body);
        finish();
        return s;
    }
    if (accept("while")) {
        s->kind = "while";
        newlines();
        s->expr = expression();
        s->body = loopBody();
        return s;
    }
    if (accept("for")) {
        s->kind = "for";
        newlines();
        if (peek().text == "(")
            throw Error(
                peek().loc,
                "use 'for item in items do'; parentheses are not allowed around the binding");
        s->name = identifier().text;
        if (accept(","))
            s->op = identifier().text; // for key, value in map / for index, item in array
        newlines();
        expect("in");
        newlines();
        s->expr = expression();
        s->body = loopBody();
        return s;
    }
    if (accept("defer")) {
        // `defer when condition do ... end`: a deferred when, checked between statements.
        if (soft("when")) {
            auto saved = pos;
            auto w = statement();
            if (w->kind == "when") {
                w->op = "defer";
                w->loc = s->loc;
                return w;
            }
            pos = saved;
        }
        s->kind = "defer";
        if (peek().kind == "nl" || opensBraces()) {
            auto body = openBody();
            s->body = block();
            closeBody(body);
            finish();
        } else {
            s->body.push_back(statement());
            for (auto &extra : pending)
                s->body.push_back(std::move(extra));
            pending.clear();
        }
        if (s->body.empty())
            throw Error(s->loc, "defer requires a statement");
        return s;
    }
    if (accept("return")) {
        s->kind = "return";
        if (!ends())
            s->expr = expression();
        finish();
        return s;
    }
    if (accept("break") || accept("continue")) {
        s->kind = tokens[pos - 1].text;
        finish();
        return s;
    }
    // `when condition do ... end` runs its body each time the condition becomes true, and an
    // `else do` body each time it becomes false again; the condition reads reactive or computed
    // variables, fields, and what the functions it calls read (see src/lower.cpp).
    if (soft("when")) {
        auto saved = pos;
        auto loc = take().loc;
        EP condition;
        try {
            newlines();
            if (peek().text != "do")
                condition = expression();
        } catch (const Error &) {
            condition.reset();
        }
        if (condition && toBody()) {
            s->kind = "when";
            s->loc = loc;
            s->expr = std::move(condition);
            ifBodies(*s, false);
            return s;
        }
        pos = saved;
    }
    // `reactive` and `computed` declarations: `reactive bool alive = true`,
    // `computed bool dead = not alive`.
    std::string declarationKind;
    if (soft("reactive") || soft("computed")) {
        auto saved = pos;
        auto keyword = take();
        keyword.text = lowered(keyword.text);
        if (peek().text == "const")
            throw Error(peek().loc, "'" + keyword.text + "' declarations cannot be const");
        if (peek().text == "var" || aliasDeclaration() || typedDeclaration())
            declarationKind = keyword.text;
        else
            pos = saved;
    }
    if (aliasDeclaration()) {
        // bool enabled/disabled = true: `disabled` reads and writes the negation of `enabled`.
        s->kind = "declare";
        s->op = declarationKind.empty() ? "var" : declarationKind;
        s->type = type();
        s->name = identifier().text;
        expect("/");
        auto negated = identifier();
        if (negated.text == s->name)
            throw Error(negated.loc, "a negated alias needs a different name");
        s->alias = negated.text;
        expect("=");
        s->expr = outer();
        finish();
        return s;
    }
    bool isconst = accept("const"), inferred = accept("var");
    if (!declarationKind.empty() && (peek().text == "(" || peek().text == "["))
        throw Error(peek().loc, "'" + declarationKind + "' declares one variable at a time");
    if ((isconst || inferred) && (peek().text == "(" || peek().text == "[")) {
        // var (a, b) = pair / var [x, y] = items: bind each element of a tuple or array to a
        // name; `_` skips an element.
        auto close = take().text == "(" ? ")" : "]";
        std::vector<Token> names;
        do {
            names.push_back(peek().text == "_" ? take() : identifier());
        } while (accept(","));
        expect(close);
        expect("=");
        auto temporary = "$destructured" + std::to_string(++temporaries);
        s->kind = "declare";
        s->op = "const";
        s->name = temporary;
        s->expr = outer();
        finish();
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i].text == "_")
                continue;
            auto d = std::make_unique<Stmt>();
            d->kind = "declare";
            d->op = isconst ? "const" : "var";
            d->name = names[i].text;
            d->loc = names[i].loc;
            auto index = node("index", "", names[i].loc);
            index->args.push_back(node("name", temporary, names[i].loc));
            index->args.push_back(node("int", std::to_string(i), names[i].loc));
            d->expr = std::move(index);
            pending.push_back(std::move(d));
        }
        // A length check: destructuring needs exactly as many elements as names.
        auto check = std::make_unique<Stmt>();
        check->kind = "destructure";
        check->name = temporary;
        check->loc = s->loc;
        check->op = std::to_string(names.size());
        pending.insert(pending.begin(), std::move(check));
        return s;
    }
    if (isconst || inferred || typedDeclaration()) {
        s->kind = "declare";
        s->op = isconst ? "const" : declarationKind.empty() ? "var" : declarationKind;
        if (!inferred && peek(1).text != "=")
            s->type = type();
        s->name = identifier().text;
        expect("=");
        s->expr = outer();
        finish();
        return s;
    }
    // `++x` / `--x` and `x++` / `x--` add or subtract 1: `x += 1`.
    auto increment = [&](const Token &op) {
        s->kind = "assign";
        s->op = op.text == "++" ? "+=" : "-=";
        s->expr = node("int", "1", op.loc);
    };
    if (peek().kind == "op" && (peek().text == "++" || peek().text == "--")) {
        auto op = take();
        s->target = outer();
        increment(op);
        finish();
        return s;
    }
    size_t targetStart = index(0);
    s->target = outer();
    if (peek().kind == "op" && (peek().text == "++" || peek().text == "--")) {
        increment(take());
    } else if (peek().kind == "op" && peek().text == ".=") {
        // `x .= f(a)` is `x = x.f(a)`: the target's tokens are read again before the member.
        size_t at = index(0);
        auto op = take();
        if (peek().kind != "id")
            throw Error(op.loc, "'.=' expects a member after it, such as 'name .= upper()'");
        std::vector<Token> copy;
        for (size_t i = targetStart; i < at; ++i)
            if (tokens[i].kind != "nl")
                copy.push_back(tokens[i]);
        Token dot = op;
        dot.text = ".";
        dot.spaced = false;
        copy.push_back(dot);
        tokens[index(0)].spaced = false;
        tokens.insert(tokens.begin() + static_cast<std::ptrdiff_t>(pos), copy.begin(), copy.end());
        s->kind = "assign";
        s->op = "=";
        s->expr = outer();
    } else if (peek().text == "=" || peek().text == "+=" || peek().text == "-=" ||
               peek().text == "*=" || peek().text == "/=" || peek().text == "//=" ||
               peek().text == "%=" || peek().text == "**=") {
        s->kind = "assign";
        s->op = take().text;
        s->expr = outer();
    } else
        s->kind = "expr";
    finish();
    return s;
}
// `spawn f(x)`, `spawn worker` (a zero-argument call), `spawn obj.method`, or
// `spawn function() ... end`: the call, arguments included, runs on a new thread. The value is
// the thread.task, which join() waits for.
EP Parser::spawn() {
    auto t = take();
    EP target;
    static const std::string usage =
        "'spawn' expects a function call or a function, such as 'spawn work(5)'";
    if (peek().text == "function" && peek(1).text == "(") {
        auto call = node("call", "", peek().loc);
        call->args.push_back(lambda());
        target = std::move(call);
    } else {
        static const std::set<std::string> keywords = {
            "import", "var", "const", "class", "return", "if", "else", "while", "do", "for",
            "end", "break", "continue", "try", "catch", "finally", "throw", "match", "case", "unless"};
        if (keywords.count(peek().text))
            throw Error(peek().loc, usage + ", not '" + peek().text + "'");
        target = outer(); // `spawn print "hi"`: parentheses are optional, as in statements
        if ((target->kind == "name" || target->kind == "member" || target->kind == "inst") &&
            !target->grouped) {
            auto call = node("call", "", target->loc);
            call->args.push_back(std::move(target));
            target = std::move(call);
        }
        if (target->kind != "call")
            throw Error(t.loc, usage);
    }
    auto f = std::make_shared<Function>();
    f->loc = t.loc;
    f->name = "lambda";
    auto r = std::make_unique<Stmt>();
    r->kind = "return";
    r->loc = target->loc;
    r->expr = std::move(target);
    f->body.push_back(std::move(r));
    auto e = node("spawn", "", t.loc);
    e->lambda = std::move(f);
    return e;
}
// The cases of a match, through its `end`. In a match expression (`arrows`) each case is
// `case pattern => value` and the else `else => value`: each value becomes a return in the
// body of the function the expression runs.
void Parser::matchCases(Stmt &s, bool arrows) {
    auto body = [&](bool last = false) {
        std::vector<SP> out;
        if (!arrows) {
            if (doBody(out, !last))
                newlines(); // the next case may follow on the same line
            return out;
        }
        expect("=>");
        auto r = std::make_unique<Stmt>();
        r->kind = "return";
        r->loc = peek().loc;
        r->expr = expression();
        out.push_back(std::move(r));
        if (ends())
            finish(); // or the next case follows on the same line
        else if (peek().text != "case" && peek().text != "else" && peek().text != "end")
            throw Error(peek().loc, "expected the next case or 'end', got '" + peek().text + "'");
        return out;
    };
    // The binding of a type pattern is followed by its guard or by what opens its body.
    auto opens = [&] {
        auto saved = pos;
        if (arrows)
            newlines();
        else
            toBody();
        bool yes = arrows ? peek().text == "=>"
                          : (peek().kind == "id" && peek().text == "do") || opensBraces();
        pos = saved;
        return yes;
    };
    while (accept("case")) {
        // A type pattern is `Type name`; anything else is a list of values to compare.
        auto saved = pos;
        std::string patternType, binding;
        try {
            patternType = type();
            binding = identifier().text;
            if (!opens() && peek().text != "if")
                throw Error(peek().loc, "pattern");
        } catch (const Error &) {
            pos = saved;
            patternType.clear();
            binding.clear();
        }
        std::vector<EP> values;
        if (patternType.empty()) {
            noTernary = true;
            try {
                do {
                    values.push_back(expression());
                } while (accept(","));
            } catch (...) {
                noTernary = false;
                throw;
            }
            noTernary = false;
        }
        s.catchTypes.push_back(patternType);
        s.catchNames.push_back(binding);
        s.patterns.push_back(std::move(values));
        s.guards.push_back(accept("if") ? expression() : nullptr);
        if (arrows)
            newlines();
        if (arrows && peek().text == "do")
            throw Error(peek().loc, "a match expression's cases are 'case pattern => value'; "
                                    "use a match statement for 'do' blocks");
        s.catches.push_back(body());
    }
    if (accept("else")) {
        s.op = "else";
        if (arrows && peek().text == "do")
            throw Error(peek().loc, "a match expression ends with 'else => value'");
        s.other = body(true);
    }
    if (s.catches.empty() && s.op.empty())
        throw Error(s.loc, "match requires at least one case");
}
// `match subject` ... `end` as an expression: the cases run in a function of no arguments
// that is called on the spot, so the value of the chosen case is its return value.
EP Parser::matchExpression() {
    auto t = expect("match");
    auto depths = bodyDepths.size();
    bodyDepths.push_back(t.depth);
    auto f = std::make_shared<Function>();
    f->loc = t.loc;
    f->name = "lambda";
    try {
        auto m = std::make_unique<Stmt>();
        m->kind = "match";
        m->loc = t.loc;
        newlines();
        m->expr = expression();
        Body body;
        if (peek().text == "case" || peek().text == "else") { // the cases follow on the same line
            body.depth = t.depth;
            body.line = tokens[pos - 1].loc.line;
            body.key = {body.line, tokens[pos - 1].loc.column};
        } else
            body = openBody();
        matchCases(*m, true);
        closeBody(body);
        f->body.push_back(std::move(m));
    } catch (...) {
        bodyDepths.resize(depths);
        throw;
    }
    bodyDepths.resize(depths);
    auto e = node("match", "", t.loc);
    e->lambda = std::move(f);
    return e;
}
// Access modifiers and `static` are soft keywords: they modify a declaration that follows on
// the same line, and are ordinary names elsewhere (`private = 3`).
bool Parser::modifierAhead() {
    auto &t = peek();
    return (soft("public") || soft("private") || soft("protected") || soft("static")) &&
           peek(1).kind == "id" && peek(1).loc.line == t.loc.line;
}
// Decorators precede a declaration on its line: `memoize function fib(int n) returns int`,
// `logged("db") register class Store`. Each is an expression; the nearest applies first.
std::vector<EP> Parser::decorators() {
    std::vector<EP> out;
    if (peek().kind != "id" || peek().text == "function" || peek().text == "class")
        return out;
    // Only when `function name` or `class name` follows later on the same line, outside
    // brackets.
    int depth = 0;
    bool found = false;
    for (size_t n = 0;; ++n) {
        auto &t = peek(n);
        if (t.kind == "nl" || t.kind == "eof")
            break;
        if (t.kind == "op" && (t.text == "(" || t.text == "[" || t.text == "{"))
            ++depth;
        else if (t.kind == "op" && (t.text == ")" || t.text == "]" || t.text == "}"))
            --depth;
        else if (depth == 0 && n > 0 && t.kind == "id" &&
                 (t.text == "function" || t.text == "class") && peek(n + 1).kind == "id") {
            found = true;
            break;
        } else if (depth == 0 && t.kind == "op" && t.text == "=")
            break;
    }
    if (!found)
        return out;
    while (peek().text != "function" && peek().text != "class") {
        if (peek().kind != "id")
            throw Error(peek().loc, "expected a decorator name before 'function' or 'class'");
        out.push_back(prefix());
    }
    return out;
}
EP Parser::lambda() {
    auto t = expect("function");
    auto f = std::make_shared<Function>();
    f->loc = t.loc;
    f->name = "lambda";
    expect("(");
    if (!accept(")")) {
        do {
            Param p;
            p.loc = peek().loc;
            p.type = type();
            p.name = identifier().text;
            if (peek().text == "=")
                throw Error(peek().loc, "lambda parameters cannot have defaults");
            f->params.push_back(std::move(p));
        } while (accept(","));
        expect(")");
    }
    if (accept("returns"))
        f->result = type();
    if (accept("=>")) {
        auto r = std::make_unique<Stmt>();
        r->kind = "return";
        r->loc = peek().loc;
        r->expr = expression();
        f->body.push_back(std::move(r));
    } else {
        auto depths = bodyDepths.size();
        bodyDepths.push_back(t.depth);
        try {
            auto body = openBody();
            f->body = block();
            closeBody(body);
        } catch (...) {
            bodyDepths.resize(depths);
            throw;
        }
        bodyDepths.resize(depths);
    }
    auto e = node("lambda", "", t.loc);
    e->lambda = std::move(f);
    return e;
}
Function Parser::function(const std::string &owner, bool signatureOnly,
                          const std::string &keyword) {
    auto t = keyword.empty() ? expect("function") : take();
    Function f;
    f.loc = t.loc;
    f.owner = owner;
    if (!keyword.empty()) {
        // `constructor(int x, int y)`, `constructor int x, int y`, or `constructor`; and
        // `destructor`, which takes nothing. Internally they are the methods init and $destroy.
        f.name = keyword == "constructor" ? "init" : "$destroy";
        f.result = "void";
        bool parens = accept("(");
        if (keyword == "destructor" && !(parens ? peek().text == ")" : ends() || opensBraces()))
            throw Error(peek().loc, "a destructor takes no parameters");
        if (parens ? !accept(")") : !ends() && !opensBraces()) {
            do {
                Param p;
                p.loc = peek().loc;
                p.type = type();
                p.name = identifier().text;
                if (accept("="))
                    p.value = expression();
                f.params.push_back(std::move(p));
            } while (accept(","));
            if (parens)
                expect(")");
        }
        if (peek().text == "returns")
            throw Error(peek().loc, keyword + "s cannot return a value");
        auto body = openBody();
        f.body = block();
        closeBody(body);
        finish();
        return f;
    }
    if (!owner.empty() && soft("operator") && peek(1).kind != "nl" &&
        peek(1).text != "(") {
        // Operator methods: `function operator +(Vec2 other) returns Vec2`, `operator []`
        // (index read) and `operator []=` (index write).
        take();
        auto op = take();
        static const std::set<std::string> overloadable = {"+", "-", "*", "/",  "//", "%",
                                                           "==", "<", "<=", ">", ">=", "[",
                                                           ":", "..", "**"};
        if (!overloadable.count(op.text))
            throw Error(op.loc, "operator '" + op.text + "' cannot be overloaded");
        f.name = "operator" + op.text;
        if (op.text == "[") {
            expect("]");
            f.name += "]";
            if (peek().text == "=" && !peek().spaced) {
                take();
                f.name += "=";
            }
        }
    } else
        f.name = identifier().text;
    if (!owner.empty() && f.name == "init")
        throw Error(f.loc, "constructors are declared with constructor(...) ... end, not "
                           "function init");
    f.typeParams = typeParameters(&f.typeBounds);
    // `function f(int x, int y) returns int` or, like constructors, without parentheses:
    // `function f int x, int y returns int`.
    bool parens = accept("(");
    if (parens ? !accept(")")
               : peek().text != "returns" && !ends() && !opensBraces()) {
        do {
            Param p;
            p.loc = peek().loc;
            p.type = type();
            if (peek().kind != "id" || peek().text == "returns")
                throw Error(peek().loc, "expected a parameter name after the type '" + p.type +
                                            "' (parameters are written `type name`)");
            p.name = identifier().text;
            if (accept("="))
                p.value = expression();
            f.params.push_back(std::move(p));
        } while (accept(","));
        if (parens)
            expect(")");
    }
    if (f.name == "operator-" && f.params.empty())
        f.name = "operator-()"; // unary minus
    if (f.name.rfind("operator", 0) == 0 && f.name != "operator-()") {
        size_t arity = f.name == "operator[]=" ? 2 : 1;
        if (f.params.size() != arity)
            throw Error(f.loc, f.name + " takes " + std::to_string(arity) + " parameter(s)");
    }
    if (accept("returns"))
        f.result = type();
    if (signatureOnly) {
        finish();
        f.abstract = true;
        if (f.result.empty())
            f.result = "void";
        return f;
    }
    auto body = openBody();
    f.body = block();
    closeBody(body);
    finish();
    return f;
}
Parser::Parser(std::vector<Token> t) : tokens(std::move(t)), voidComponents(ambientVoidComponents) {
    // The lexer left these spelled as written: names, not keywords.
    names = keywordNames(tokens);
    for (size_t i = 0; i + 1 < tokens.size(); ++i)
        if (tokens[i].text == "function" || tokens[i].text == "class" ||
            (tokens[i].kind == "id" && lowered(tokens[i].text) == "struct"))
            declaredCallables.insert(tokens[i + 1].text);
    for (size_t i = 0; i + 2 < tokens.size(); ++i)
        if (tokens[i].kind == "id" && tokens[i].text == "void" && tokens[i + 1].kind == "id" &&
            tokens[i + 1].text == "component" && tokens[i + 2].kind == "id")
            voidComponents.insert(tokens[i + 2].text);
    // The built-in vector and slice types live in a library module (stdlib/fw/_prelude.fw)
    // that a program loads only when it names them or writes a slice.
    for (auto &token : tokens)
        if ((token.kind == "id" && (token.text == "slice" || vectorTag(token.text))) ||
            (token.kind == "markup" && token.text.rfind("<vector", 0) == 0))
            usesPrelude = true;
}
// `extend` followed by a dotted path that ends the line.
std::string Parser::literalType(const Expr &value) {
    if (value.kind == "unary" && (value.text == "-" || value.text == "+"))
        return literalType(*value.args[0]);
    if (value.kind == "int")
        return "int";
    if (value.kind == "real")
        return "double";
    if (value.kind == "bool" || value.kind == "char")
        return value.kind;
    if (value.kind == "string" || value.kind == "interpolate")
        return "string";
    return "";
}
bool Parser::extendAhead() {
    if (!soft("extend") || peek(1).loc.line != peek().loc.line || !peek(1).spaced)
        return false;
    for (size_t i = 0; i + 1 < tokens.size(); ++i)
        if ((tokens[i].text == "function" || tokens[i].text == "var" || tokens[i].text == "const") &&
            tokens[i + 1].text == "extend")
            return false;
    size_t n = 1;
    while (peek(n).text == "." || peek(n).text == ".." || peek(n).text == "@")
        ++n;
    if (peek(n).kind != "id")
        return false;
    bool dotted = n > 1;
    for (++n; peek(n).text == "." && peek(n + 1).kind == "id"; n += 2)
        dotted = true;
    return dotted && (peek(n).kind == "nl" || peek(n).kind == "eof" || peek(n).text == ";");
}
void Parser::extension(Program &p) {
    Extension e;
    e.loc = take().loc;
    std::string prefix;
    while (peek().text == "." || peek().text == ".." || peek().text == "@")
        prefix += take().text;
    std::vector<std::string> parts = {identifier().text};
    while (accept("."))
        parts.push_back(identifier().text);
    if (parts.size() < 2)
        throw Error(e.loc, "extend needs a module and a class, such as `extend entity.Entity`");
    e.className = parts.back();
    parts.pop_back();
    std::string module = prefix;
    for (size_t i = 0; i < parts.size(); ++i)
        module += (i ? "." : "") + parts[i];
    auto index = std::to_string(p.extensions.size());
    e.alias = "extend$" + index;
    e.object = "extended$" + index;
    p.imports[e.alias] = module;
    p.importOrder.push_back(e.alias);
    p.importLocations[e.alias] = e.loc;
    // const extended$0 = extend$0.Class()
    auto constructor = node("member", e.className, e.loc);
    constructor->args.push_back(node("name", e.alias, e.loc));
    auto call = node("call", "", e.loc);
    call->args.push_back(std::move(constructor));
    auto declaration = std::make_unique<Stmt>();
    declaration->kind = "declare";
    declaration->op = "const";
    declaration->name = e.object;
    declaration->loc = e.loc;
    declaration->expr = std::move(call);
    p.body.push_back(std::move(declaration));
    p.extensions.push_back(std::move(e));
    finish();
}
Program Parser::parse() {
    Program p;
    newlines();
    while (peek().kind != "eof") {
        bool hidden = false, visible = false;
        if (modifierAhead()) {
            if (soft("protected") || soft("static"))
                throw Error(peek().loc, "'" + lowered(peek().text) + "' applies to class members");
            hidden = lowered(take().text) == "private";
            visible = !hidden;
        }
        auto decorations = decorators();
        if (!decorations.empty() && peek().text == "function") {
            // f = decorator(f): the declared function is renamed, and `f` becomes a constant
            // holding the decorated value, initialized where the declaration stands.
            auto f = function();
            auto name = f.name;
            if (!f.typeParams.empty())
                throw Error(f.loc, "generic functions cannot be decorated");
            f.name += "$undecorated";
            auto loc = f.loc;
            EP value = node("name", f.name, loc);
            for (size_t i = decorations.size(); i-- > 0;) {
                auto call = node("call", "", decorations[i]->loc);
                call->args.push_back(std::move(decorations[i]));
                call->args.push_back(std::move(value));
                value = std::move(call);
            }
            p.functions.push_back(std::move(f));
            auto d = std::make_unique<Stmt>();
            d->kind = "declare";
            d->op = "const";
            d->name = name;
            d->loc = loc;
            d->expr = std::move(value);
            p.body.push_back(std::move(d));
            if (hidden)
                p.privateNames.insert(name);
            continue;
        }
        size_t nf = p.functions.size(), nc = p.classes.size(), nb = p.body.size(),
               ne = p.enums.size();
        std::set<std::string> components;
        for (auto &[name, e] : p.components) {
            (void)e;
            components.insert(name);
        }
        // `extend module.path.Class`, before the file's own declarations and statements. `extend`
        // is a soft keyword: anywhere else, and in a file that declares the name, it is a name.
        if (!hidden && !visible && decorations.empty() && extendAhead() && p.functions.empty() &&
            p.classes.empty() && p.enums.empty() && p.components.empty() &&
            p.body.size() == p.extensions.size()) {
            extension(p);
            continue;
        }
        // `public import name.*` re-exports the module's public names: importers of this
        // module see them as its own (`ap.Vec2` for vecmath's Vec2).
        bool reexport = visible && peek().text == "import";
        if (hidden && peek().text == "import")
            throw Error(peek().loc, "visibility applies to declarations, not imports");
        if (accept("import")) {
            // Native sources: `import cxx name` (also `import++ name`), `import c name`,
            // `import rust name`, and so on (isForeignLanguage), and Java classes, `import java
            // a.b.Name`. A module named like a language is imported with a string: `import "c"`.
            std::string kind;
            if (peek().text == "++" && peek().kind == "op" && !peek().spaced) {
                take(); // `import++` lexes as an increment token
                kind = "cxx";
            } else if (peek().text == "+" && peek().kind == "op" && !peek().spaced &&
                peek(1).text == "+" && !peek(1).spaced) {
                take();
                take();
                kind = "cxx";
            } else if (isForeignLanguage(peek().text) &&
                       peek().kind == "id" && (peek(1).kind == "id" || peek(1).kind == "string") &&
                       peek(1).text != "as")
                kind = take().text;
            // One module: its name (dotted, a path, or relative: ".x", "..x.y", "@x.y"), the
            // name it is bound to, and whether it is a wildcard import.
            auto addImport = [&](std::string name, std::string alias, bool wildcard, bool path,
                                 Location nameLoc, bool aliased) {
                if (!kind.empty() && wildcard)
                    throw Error(nameLoc, "native imports cannot be wildcards");
                if (!aliased) {
                    if (path) {
                        // The file name without its extension: "https://x.org/lib/util.fw" is `util`.
                        auto base = name.substr(0, name.find_first_of("?#"));
                        while (!base.empty() && (base.back() == '/' || base.back() == '\\'))
                            base.pop_back();
                        base = base.substr(base.find_last_of("/\\") == std::string::npos
                                               ? 0
                                               : base.find_last_of("/\\") + 1);
                        alias = base.substr(0, base.find('.'));
                    } else
                        alias = name.substr(name.find_last_of(".@") == std::string::npos
                                                ? 0
                                                : name.find_last_of(".@") + 1);
                    if (!wildcard && (alias.empty() || identifierEnd(alias, 0) != alias.size() ||
                                      std::isdigit(static_cast<unsigned char>(alias[0]))))
                        throw Error(nameLoc, "cannot name the module imported from \"" + name +
                                                 "\"; add `as name`");
                }
                if (!kind.empty())
                    p.importKinds[alias] = kind;
                if (wildcard)
                    p.wildcards.insert(alias);
                if (reexport) {
                    if (!wildcard || !kind.empty())
                        throw Error(nameLoc, "`public import` re-exports a whole module: write "
                                             "`public import " + name + ".*`");
                    p.reexports.insert(alias);
                }
                if (wildcard && name == "html")
                    p.html = true;
                if (wildcard && name == "svg")
                    p.svg = true;
                // `import time.time` names the time unit namespace, which `import time` brings.
                if (!path && name == "time.time")
                    name = "time";
                // Importing the same module under the same name again changes nothing.
                if (p.imports.count(alias) && p.imports.at(alias) == name && !path &&
                    p.wildcards.count(alias) == static_cast<size_t>(wildcard))
                    return;
                if (p.imports.count(alias))
                    throw Error(peek().loc, "duplicate import '" + alias + "'");
                p.imports[alias] = name;
                p.importOrder.push_back(alias);
                p.importLocations[alias] = tokens[pos - 1].loc;
            };
            auto nameLoc = peek().loc;
            if (peek().kind == "string") {
                // `import "helpers"` is `import helpers`; a string can also name a file
                // (`import "lib/util.fw"`) or a URL (`import "https://example.com/util.fw"`).
                std::string name = take().text;
                bool wildcard = false;
                if (name.size() > 2 && name.compare(name.size() - 2, 2, ".*") == 0) {
                    wildcard = true;
                    name.resize(name.size() - 2);
                }
                bool dotted = !name.empty();
                for (size_t i = 0; i < name.size() && dotted; ++i) {
                    auto c = static_cast<unsigned char>(name[i]);
                    bool first = i == 0 || name[i - 1] == '.';
                    dotted = c >= 0x80 || std::isalpha(c) || c == '_' ||
                             (!first && (std::isdigit(c) || c == '.') &&
                              !(c == '.' && i + 1 == name.size()));
                }
                for (auto extension : {".fw", ".fly", ".c", ".h", ".cpp", ".cc", ".cxx", ".hpp",
                                       ".hh", ".hxx", ".rs", ".zig"}) {
                    auto n = std::strlen(extension);
                    if (name.size() > n && name.compare(name.size() - n, n, extension) == 0)
                        dotted = false;
                }
                if (!kind.empty() && kind != "java")
                    for (auto &extension : foreignExtensions(kind))
                        if (name.size() > extension.size() &&
                            name.compare(name.size() - extension.size(), extension.size(), extension) == 0)
                            dotted = false;
                bool path = !dotted;
                if (name.empty())
                    throw Error(nameLoc, "import needs a module name");
                if (path && wildcard)
                    throw Error(nameLoc, "wildcard imports need a module name, not a path");
                std::string alias;
                bool aliased = accept("as");
                if (aliased) {
                    if (wildcard)
                        throw Error(peek().loc, "wildcard imports cannot have an alias");
                    alias = identifier().text;
                }
                addImport(name, alias, wildcard, path, nameLoc, aliased);
            } else {
                // A leading `.` starts at the importing file's directory and each further dot
                // goes up one (`import ..shared.util`); `@` starts at the project root.
                std::string prefix;
                while (peek().kind == "op" && (peek().text == "." || peek().text == ".." ||
                                               peek().text == "@") &&
                       (prefix.empty() || !peek().spaced)) {
                    if (peek().text == "@" && !prefix.empty())
                        throw Error(peek().loc, "'@' (the project root) starts an import name");
                    prefix += take().text;
                    if (prefix[0] == '@' && peek().text == "." && !peek().spaced)
                        throw Error(peek().loc, "write `import @lib.util`, with no '.' after '@'");
                }
                // `import ui.{button, slider as s, theme.*}` imports several modules of ui.
                std::function<void(const std::string &)> entries = [&](const std::string &head) {
                    auto loc = peek().loc;
                    std::string name = head;
                    bool wildcard = false;
                    if (!(name.empty() || name.back() == '.' || name.back() == '@'))
                        throw Error(loc, "expected a module name");
                    name += identifier().text;
                    while (accept(".")) {
                        if (accept("*")) {
                            wildcard = true;
                            break;
                        }
                        if (accept("{")) {
                            do {
                                newlines();
                                if (peek().text == "}")
                                    break;
                                entries(name + ".");
                                newlines();
                            } while (accept(","));
                            expect("}");
                            return;
                        }
                        name += "." + identifier().text;
                    }
                    std::string alias;
                    bool aliased = accept("as");
                    if (aliased) {
                        if (wildcard)
                            throw Error(peek().loc, "wildcard imports cannot have an alias");
                        alias = identifier().text;
                    }
                    addImport(name, alias, wildcard, false, loc, aliased);
                };
                if (!prefix.empty() && accept("{")) {
                    do {
                        newlines();
                        if (peek().text == "}")
                            break;
                        entries(prefix);
                        newlines();
                    } while (accept(","));
                    expect("}");
                } else
                    entries(prefix);
            }
            finish();
        } else if (peek().text == "function" && peek(1).text != "(")
            p.functions.push_back(function());
        else if (accept("enum")) {
            Enum en;
            en.loc = peek().loc;
            en.name = identifier().text;
            auto body = openBody();
            // Members with fields (`Circle(double radius)`) make an enum with data.
            std::vector<std::vector<Param>> payloads;
            std::vector<Location> locations;
            bool data = false;
            while (!bodyEnds()) {
                auto member = identifier();
                if (std::find(en.members.begin(), en.members.end(), member.text) != en.members.end())
                    throw Error(member.loc, "duplicate enum member '" + member.text + "'");
                en.members.push_back(member.text);
                locations.push_back(member.loc);
                payloads.emplace_back();
                if (accept("(")) {
                    data = true;
                    if (!accept(")")) {
                        do {
                            Param field;
                            field.loc = peek().loc;
                            field.readonly = true;
                            field.type = type();
                            field.name = identifier().text;
                            if (accept("="))
                                field.value = expression();
                            for (auto &other : payloads.back())
                                if (other.name == field.name)
                                    throw Error(field.loc, "duplicate field '" + field.name + "'");
                            payloads.back().push_back(std::move(field));
                        } while (accept(","));
                        expect(")");
                    }
                }
                if (!accept(","))
                    finish();
                newlines();
            }
            if (en.members.empty())
                throw Error(en.loc, "enum requires at least one member");
            closeBody(body);
            finish();
            if (!data)
                p.enums.push_back(std::move(en));
            else {
                // The enum is a base class and each member a final subclass with readonly
                // fields, named Enum.Member.
                Class base;
                base.name = en.name;
                base.loc = en.loc;
                for (size_t i = 0; i < en.members.size(); ++i) {
                    Class variant;
                    variant.name = en.name + "." + en.members[i];
                    variant.loc = locations[i];
                    variant.bases.push_back(en.name);
                    variant.variantOf = en.name;
                    variant.fields = std::move(payloads[i]);
                    base.variants.push_back(variant.name);
                    p.classes.push_back(std::move(variant));
                }
                p.classes.push_back(std::move(base)); // last: it is the declared name
            }
        } else if (accept("elements")) {
            ElementFamily family;
            family.loc = peek().loc;
            family.name = identifier().text;
            auto body = openBody();
            while (!bodyEnds()) {
                auto location = peek().loc;
                auto tag = markupName();
                FamilyTag info;
                if (accept("void"))
                    info.isVoid = true;
                if (accept(":")) {
                    if (accept("*"))
                        info.anyAttribute = true;
                    else
                        do {
                            info.attributes.insert(markupName());
                        } while (accept(","));
                }
                if (!family.tags.emplace(tag, std::move(info)).second)
                    throw Error(location, "duplicate tag '" + tag + "' in element family");
                finish();
            }
            closeBody(body);
            finish();
            p.families.push_back(std::move(family));
        } else if (soft("unitns") && peek(1).kind == "id" &&
                   (peek(2).kind == "nl" || peek(2).kind == "eof" || peek(2).text == ";" ||
                    peek(2).text == "for")) {
            // unitns time: a unit namespace. Its units apply to every numeric type.
            take();
            UnitNamespace ns;
            ns.loc = peek().loc;
            ns.name = identifier().text;
            if (peek().text == "for")
                throw Error(peek().loc, "unitns takes only a name: write `unitns " + ns.name +
                                            "`; units apply to every numeric type");
            finish();
            for (auto &other : p.unitNamespaces)
                if (other.name == ns.name)
                    throw Error(ns.loc, "duplicate unit namespace '" + ns.name + "'");
            p.unitNamespaces.push_back(std::move(ns));
        } else if (soft("unit") && peek(1).kind == "id" &&
                   peek(2).text == "." && peek(3).kind == "id" && peek(4).text == "=") {
            // unit time.min = 60: the unit's size in the namespace's base unit (factor 1).
            take();
            auto nsToken = identifier();
            expect(".");
            auto unitToken = identifier();
            expect("=");
            std::string factor;
            auto number = [&] {
                auto n = take();
                if (n.kind != "int" && n.kind != "real")
                    throw Error(n.loc, "a unit's factor is a positive number, such as "
                                       "unit time.min = 60 or unit time.ms = 1/1000");
                return n.text;
            };
            factor = number();
            if (accept("/"))
                factor += "/" + number();
            finish();
            UnitNamespace *ns = nullptr;
            for (auto &candidate : p.unitNamespaces)
                if (candidate.name == nsToken.text)
                    ns = &candidate;
            if (!ns)
                throw Error(nsToken.loc, "unknown unit namespace '" + nsToken.text +
                                             "'; declare it first: unitns " + nsToken.text);
            if (std::find(ns->units.begin(), ns->units.end(), unitToken.text) != ns->units.end())
                throw Error(unitToken.loc, "duplicate unit '" + nsToken.text + "." +
                                               unitToken.text + "'");
            ns->units.push_back(unitToken.text);
            ns->factors.push_back(factor);
            ns->unitLocations.push_back(unitToken.loc);
        } else if (soft("unitconv") &&
                   (peek(1).kind == "int" || peek(1).kind == "real")) {
            // unitconv 1metric_length.m / 1time.s = 1metric_speed.mps
            UnitConversion c;
            c.loc = take().loc;
            auto quantity = [&](int k) {
                auto n = take();
                if (n.kind != "int" && n.kind != "real")
                    throw Error(n.loc, "unitconv relates quantities, such as "
                                       "unitconv 1metric_length.m / 1time.s = 1metric_speed.mps");
                c.amounts[k] = n.text;
                auto first = identifier();
                if (!accept("."))
                    throw Error(first.loc, "unitconv names units with their namespace, such as "
                                           "1time.s");
                c.namespaces[k] = first.text;
                c.units[k] = identifier().text;
                // 0.3048metric.length.m: a namespace of an imported module
                if (peek().text == "." && peek(1).kind == "id") {
                    take();
                    c.namespaces[k] += "." + c.units[k];
                    c.units[k] = identifier().text;
                }
            };
            quantity(0);
            if (peek().text == "=") {
                // unitconv 1length.ft = 0.3048metric.length.m
                take();
                c.op = "=";
                quantity(1);
            } else {
                if (peek().text != "*" && peek().text != "/")
                    throw Error(peek().loc, "unitconv expects * or /, or = to relate two "
                                            "namespaces that measure the same thing");
                c.op = take().text;
                quantity(1);
                expect("=");
                quantity(2);
            }
            finish();
            p.unitConversions.push_back(std::move(c));
        } else if (soft("error") && peek(1).kind == "id" &&
                   (peek(2).kind == "nl" || peek(2).kind == "eof" || peek(2).text == "(" ||
                    (peek(2).kind == "id" && lowered(peek(2).text) == "docs"))) {
            // `error Name` or `error Name(int status, ...)`: an error type. It is a class with
            // the given readonly fields and a trailing `string message = ""`, which
            // `throw Name with "message"` sets. `docs "link"` adds `string docs = "link"`, which
            // the report of an uncaught error shows.
            take();
            Class c;
            c.loc = peek().loc;
            c.name = identifier().text;
            if (accept("(") && !accept(")")) {
                do {
                    Param field;
                    field.loc = peek().loc;
                    field.readonly = true;
                    field.type = type();
                    field.name = identifier().text;
                    if (field.name == "message")
                        throw Error(field.loc, "error types already have a message field");
                    if (accept("="))
                        field.value = expression();
                    for (auto &other : c.fields)
                        if (other.name == field.name)
                            throw Error(field.loc, "duplicate field '" + field.name + "'");
                    c.fields.push_back(std::move(field));
                } while (accept(","));
                expect(")");
            }
            Param message;
            message.loc = c.loc;
            message.readonly = true;
            message.type = "string";
            message.name = "message";
            message.value = node("string", "", c.loc);
            c.fields.push_back(std::move(message));
            if (peek().kind == "id" && lowered(peek().text) == "docs") {
                Param docs;
                docs.loc = take().loc;
                for (auto &other : c.fields)
                    if (other.name == "docs")
                        throw Error(docs.loc, "an error type with docs already has a docs field");
                if (peek().kind != "string" || peek().text.empty() ||
                    peek().text.find_first_of("{}\\\"") != std::string::npos)
                    throw Error(peek().loc, "docs expects a link in quotes, such as docs "
                                            "\"https://example.com/errors/bad-input\"");
                docs.readonly = true;
                docs.type = "string";
                docs.name = "docs";
                docs.value = node("string", take().text, docs.loc);
                c.fields.push_back(std::move(docs));
            }
            finish();
            p.classes.push_back(std::move(c));
        } else if (!decorations.empty() && peek().text != "class") {
            throw Error(peek().loc, "decorators apply to functions and classes");
        } else if (peek().text == "class" || peek().text == "interface" ||
                   (soft("struct") && peek(1).kind == "id" &&
                    peek(1).loc.line == peek().loc.line &&
                    (peek(2).kind == "nl" || peek(2).kind == "eof" || opensBraces(2) || peek(2).text == "<" ||
                     peek(2).text == "extends" || peek(2).text == "implements"))) {
            // `struct` is a soft keyword: `struct Name` alone on a line declares a value type.
            Class c;
            auto keyword = lowered(take().text);
            c.isInterface = keyword == "interface";
            c.isStruct = keyword == "struct";
            c.loc = peek().loc;
            c.name = identifier().text;
            if (c.isStruct && peek().text == "<")
                throw Error(peek().loc, "generic structs are not supported; declare one struct "
                                        "per field type, or use a generic class");
            if (c.isStruct && (peek().text == "extends" || peek().text == "implements"))
                throw Error(peek().loc, "structs cannot extend classes or implement interfaces; "
                                        "use a class for that");
            if (!c.isStruct)
                c.typeParams = typeParameters(&c.typeBounds);
            if (!c.isInterface && !c.isStruct && accept("extends"))
                do {
                    c.bases.push_back(type());
                } while (accept(","));
            if (!c.isStruct && accept(c.isInterface ? "extends" : "implements"))
                do {
                    c.interfaces.push_back(type());
                } while (accept(","));
            auto body = openBody();
            std::vector<SP> statics; // static fields, initialized where the class is declared
            while (!bodyEnds()) {
                // Members are public unless marked `private` (visible only inside the class)
                // or `protected` (also in subclasses). The modifiers, `static`, `readonly`,
                // `constructor`, and `destructor` are soft keywords.
                auto modifier = peek();
                std::string access;
                bool isStatic = false, readonly = false;
                while (true) {
                    if (modifierAhead()) {
                        auto m = take();
                        m.text = lowered(m.text);
                        if (m.text == "static") {
                            if (isStatic)
                                throw Error(m.loc, "duplicate 'static'");
                            isStatic = true;
                        } else {
                            if (!access.empty())
                                throw Error(m.loc, "a member has one access modifier");
                            access = m.text;
                        }
                    } else if (soft("readonly") && peek(1).kind == "id" &&
                               peek(1).loc.line == peek().loc.line) {
                        take();
                        readonly = true;
                    } else
                        break;
                }
                if ((!access.empty() || readonly || isStatic) && c.isInterface)
                    throw Error(modifier.loc, "interface members cannot have modifiers");
                bool special = (soft("constructor") || soft("destructor")) &&
                               (ends(1) || opensBraces(1) ||
                                peek(1).text == "(" || peek(1).kind == "id");
                if (special && c.isInterface)
                    throw Error(peek().loc, "interfaces cannot declare " + peek().text + "s");
                if (special && c.isStruct)
                    throw Error(peek().loc,
                                "structs cannot declare " + peek().text +
                                    "s: a struct is built from its fields in order, such as " +
                                    c.name + "(1.0, 2.0); add a static function for other ways "
                                             "to build one");
                if (c.isStruct && (access == "private" || access == "protected" || readonly) &&
                    peek().text != "function")
                    throw Error(modifier.loc, "struct fields are public and assignable; '" +
                                                  (readonly ? std::string("readonly") : access) +
                                                  "' applies to class fields");
                if (special) {
                    if (readonly || isStatic)
                        throw Error(modifier.loc, "'" + std::string(readonly ? "readonly" : "static") +
                                                      "' does not apply to " + peek().text + "s");
                    auto keyword = lowered(peek().text);
                    auto f = function(c.name, false, keyword);
                    for (auto &m : c.methods)
                        if (m.name == f.name)
                            throw Error(f.loc, "class " + c.name + " already has a " + keyword);
                    if (keyword == "destructor" && !access.empty())
                        throw Error(modifier.loc, "destructors cannot have access modifiers");
                    f.isPrivate = access == "private";
                    f.isProtected = access == "protected";
                    c.methods.push_back(std::move(f));
                } else if (!c.isInterface && peek().kind == "id" && peek().text != "function" &&
                           peek(1).text == "function" && peek(1).kind == "id") {
                    throw Error(peek().loc, "decorators apply to top-level functions and classes");
                } else if (peek().text == "function" && peek(1).text != "(") {
                    if (readonly)
                        throw Error(modifier.loc, "readonly applies to fields");
                    auto f = function(c.name, c.isInterface);
                    f.isPrivate = access == "private";
                    f.isProtected = access == "protected";
                    if (isStatic) {
                        // A top-level function Class$name without a receiver.
                        if (!c.typeParams.empty() || !f.typeParams.empty())
                            throw Error(f.loc, "static methods of generic classes and generic "
                                               "static methods are not supported");
                        if (f.name.rfind("operator", 0) == 0)
                            throw Error(f.loc, "operators cannot be static");
                        f.owner.clear();
                        f.staticOf = c.name;
                        auto hidden = c.name + "$" + f.name;
                        if (p.statics.count(hidden))
                            throw Error(f.loc, "duplicate static member '" + f.name + "'");
                        p.statics[hidden] = {c.name, access};
                        f.name = hidden;
                        p.functions.push_back(std::move(f));
                    } else
                        c.methods.push_back(std::move(f));
                } else if (c.isInterface)
                    throw Error(peek().loc, "interfaces declare only function signatures");
                else if (isStatic) {
                    // A module global Class$name, initialized where the class is declared.
                    auto d = std::make_unique<Stmt>();
                    d->kind = "declare";
                    d->loc = peek().loc;
                    d->op = readonly || (peek().text == "const" && accept("const")) ? "const"
                                                                                     : "var";
                    if (peek().text == "var" && peek().kind == "id")
                        take();
                    else if (peek(1).text != "=")
                        d->type = type();
                    auto name = identifier();
                    if (!accept("="))
                        throw Error(name.loc, "static fields need an initial value, such as "
                                              "static int count = 0");
                    d->expr = expression();
                    finish();
                    auto hidden = c.name + "$" + name.text;
                    if (p.statics.count(hidden))
                        throw Error(name.loc, "duplicate static member '" + name.text + "'");
                    p.statics[hidden] = {c.name, access};
                    d->name = hidden;
                    statics.push_back(std::move(d));
                } else {
                    Param field;
                    field.loc = peek().loc;
                    field.isPrivate = access == "private";
                    field.isProtected = access == "protected";
                    field.readonly = readonly;
                    // `var name = literal` takes its type from the literal.
                    bool inferred = peek().text == "var" && peek().kind == "id" &&
                                    peek(1).kind == "id" && peek(2).text == "=";
                    if (inferred)
                        take();
                    else
                        field.type = type();
                    field.name = identifier().text;
                    if (accept("="))
                        field.value = expression();
                    if (inferred && (field.type = literalType(*field.value)).empty())
                        throw Error(field.loc, "a var field takes its type from a literal value; "
                                               "write the type of '" + field.name + "' instead");
                    c.fields.push_back(std::move(field));
                    finish();
                }
            }
            for (auto &d : statics)
                p.body.push_back(std::move(d));
            if (!decorations.empty()) {
                // A class decorator is called with the class reference where the class is
                // declared (for registration and similar effects); its result is discarded.
                auto name = c.name;
                for (size_t i = decorations.size(); i-- > 0;) {
                    auto call = node("call", "", decorations[i]->loc);
                    call->args.push_back(std::move(decorations[i]));
                    call->args.push_back(node("name", name, c.loc));
                    auto st = std::make_unique<Stmt>();
                    st->kind = "expr";
                    st->loc = call->loc;
                    st->target = std::move(call);
                    st->target->outer = true;
                    p.body.push_back(std::move(st));
                }
                decorations.clear();
            }
            closeBody(body);
            finish();
            p.classes.push_back(std::move(c));
        } else if ((peek().text == "component" && peek().kind == "id") ||
                   (peek().text == "void" && peek(1).text == "component" && peek(1).kind == "id")) {
            // `void component Name = ...` (`void` is a soft keyword here) declares a component
            // used like an HTML void element: `<Name attr={x}>`, with no children.
            bool isVoid = peek().text == "void";
            if (isVoid)
                take();
            take();
            auto n = identifier();
            expect("=");
            if (p.components.count(n.text))
                throw Error(n.loc, "duplicate component");
            p.components[n.text] = expression();
            if (isVoid) {
                p.voidComponents.insert(n.text);
                std::function<void(const Expr &)> noInner = [&](const Expr &e) {
                    if (e.kind == "attr" && e.text == "inner")
                        throw Error(n.loc, "void component " + n.text +
                                               " has no children; 'attr inner' is not available");
                    for (auto &a : e.args)
                        if (a)
                            noInner(*a);
                };
                noInner(*p.components[n.text]);
            }
            finish();
        } else {
            p.body.push_back(statement());
            if (p.body.back()->kind == "defer")
                throw Error(p.body.back()->loc, "defer must be inside a function or block");
            for (auto &extra : pending)
                p.body.push_back(std::move(extra));
            pending.clear();
        }
        std::string declared;
        if (p.classes.size() > nc)
            declared = p.classes.back().name;
        else if (p.functions.size() > nf)
            declared = p.functions.back().name;
        else if (p.enums.size() > ne)
            declared = p.enums.back().name;
        else if (p.body.size() > nb && p.body.back()->kind == "declare")
            declared = p.body.back()->name;
        else
            for (auto &[name, e] : p.components)
                if (!components.count(name))
                    declared = name;
        if ((hidden || visible) && declared.empty() && !reexport)
            throw Error(peek().loc, "visibility requires a declaration");
        if (hidden)
            p.privateNames.insert(declared);
    }
    complete = true;
    if (!deferUnits)
        lowerUnits(p);
    lowerReactive(p);
    p.usesPrelude = usesPrelude;
    std::sort(bareCalls.begin(), bareCalls.end(), [](const Span &a, const Span &b) {
        return std::tie(a.sline, a.scol, a.eline, a.ecol) < std::tie(b.sline, b.scol, b.eline, b.ecol);
    });
    for (auto &span : bareCalls)
        if (!p.bareCalls.empty() && p.bareCalls.back().sline == span.sline && p.bareCalls.back().scol == span.scol)
            p.bareCalls.back() = span; // a re-parse after backtracking: the last one stands
        else
            p.bareCalls.push_back(span);
    return p;
}
EP clone(const Expr &e) {
    auto out = std::make_unique<Expr>();
    out->kind = e.kind;
    out->text = e.text;
    out->grouped = e.grouped;
    out->outer = e.outer;
    out->implicitClose = e.implicitClose;
    out->loc = e.loc;
    out->span = e.span;
    out->names = e.names;
    for (auto &a : e.args)
        out->args.push_back(a ? clone(*a) : nullptr);
    if (e.lambda)
        out->lambda = std::make_shared<Function>(clone(*e.lambda));
    return out;
}
namespace {
std::vector<SP> cloneBody(const std::vector<SP> &body) {
    std::vector<SP> out;
    for (auto &s : body)
        out.push_back(clone(*s));
    return out;
}
std::vector<Param> cloneParams(const std::vector<Param> &params) {
    std::vector<Param> out;
    for (auto &p : params)
        out.push_back({p.name, p.type, p.value ? clone(*p.value) : nullptr, p.loc, p.isPrivate,
                       p.readonly, p.isProtected});
    return out;
}
} // namespace
SP clone(const Stmt &s) {
    auto out = std::make_unique<Stmt>();
    out->kind = s.kind;
    out->name = s.name;
    out->type = s.type;
    out->op = s.op;
    out->loc = s.loc;
    out->span = s.span;
    out->expr = s.expr ? clone(*s.expr) : nullptr;
    out->target = s.target ? clone(*s.target) : nullptr;
    out->body = cloneBody(s.body);
    out->other = cloneBody(s.other);
    out->finalizer = cloneBody(s.finalizer);
    out->alias = s.alias;
    out->catchTypes = s.catchTypes;
    out->catchNames = s.catchNames;
    out->catchLocations = s.catchLocations;
    for (auto &c : s.catches)
        out->catches.push_back(cloneBody(c));
    for (auto &values : s.patterns) {
        std::vector<EP> copy;
        for (auto &v : values)
            copy.push_back(clone(*v));
        out->patterns.push_back(std::move(copy));
    }
    for (auto &g : s.guards)
        out->guards.push_back(g ? clone(*g) : nullptr);
    return out;
}
Function clone(const Function &f) {
    Function out;
    out.name = f.name;
    out.result = f.result;
    out.owner = f.owner;
    out.loc = f.loc;
    out.params = cloneParams(f.params);
    out.body = cloneBody(f.body);
    out.abstract = f.abstract;
    out.isPrivate = f.isPrivate;
    out.isProtected = f.isProtected;
    out.staticOf = f.staticOf;
    out.typeParams = f.typeParams;
    out.typeBounds = f.typeBounds;
    out.foreign = f.foreign;
    return out;
}
Class clone(const Class &c) {
    Class out;
    out.name = c.name;
    out.bases = c.bases;
    out.loc = c.loc;
    out.fields = cloneParams(c.fields);
    for (auto &m : c.methods)
        out.methods.push_back(clone(m));
    out.interfaces = c.interfaces;
    out.typeParams = c.typeParams;
    out.typeBounds = c.typeBounds;
    out.isInterface = c.isInterface;
    out.isStruct = c.isStruct;
    out.variants = c.variants;
    out.variantOf = c.variantOf;
    return out;
}
} // namespace fw
