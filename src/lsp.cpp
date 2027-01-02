// A small Language Server Protocol implementation: diagnostics from the compiler's semantic
// check and whole-document formatting. Messages are JSON-RPC over stdin/stdout.
#include "flywheel/frontend.hpp"
#include "flywheel/jvm.hpp"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <regex>
#include <set>
#include <iostream>
#include <memory>
#include <sstream>
#include <variant>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <poll.h>
#endif

namespace fw {
namespace {
struct Json;
using JsonPtr = std::shared_ptr<Json>;
struct Json {
    std::variant<std::nullptr_t, bool, double, std::string, std::vector<JsonPtr>,
                 std::map<std::string, JsonPtr>>
        value;
    const Json *get(const std::string &key) const {
        auto object = std::get_if<std::map<std::string, JsonPtr>>(&value);
        if (!object)
            return nullptr;
        auto it = object->find(key);
        return it == object->end() ? nullptr : it->second.get();
    }
    std::string text() const {
        auto s = std::get_if<std::string>(&value);
        return s ? *s : "";
    }
};
class Reader {
    const std::string &s;
    size_t p = 0;
    void space() {
        while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p])))
            ++p;
    }
    std::string string() {
        std::string out;
        ++p;
        while (p < s.size() && s[p] != '"') {
            char c = s[p++];
            if (c != '\\') {
                out += c;
                continue;
            }
            char e = s[p++];
            switch (e) {
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            case 'r':
                out += '\r';
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'u': {
                unsigned v = std::stoul(s.substr(p, 4), nullptr, 16);
                p += 4;
                if (v >= 0xd800 && v <= 0xdbff && s.compare(p, 2, "\\u") == 0) {
                    unsigned low = std::stoul(s.substr(p + 2, 4), nullptr, 16);
                    p += 6;
                    v = 0x10000 + ((v - 0xd800) << 10) + (low - 0xdc00);
                }
                if (v < 0x80)
                    out += char(v);
                else if (v < 0x800) {
                    out += char(0xc0 | (v >> 6));
                    out += char(0x80 | (v & 63));
                } else if (v < 0x10000) {
                    out += char(0xe0 | (v >> 12));
                    out += char(0x80 | ((v >> 6) & 63));
                    out += char(0x80 | (v & 63));
                } else {
                    out += char(0xf0 | (v >> 18));
                    out += char(0x80 | ((v >> 12) & 63));
                    out += char(0x80 | ((v >> 6) & 63));
                    out += char(0x80 | (v & 63));
                }
                break;
            }
            default:
                out += e;
            }
        }
        ++p;
        return out;
    }

  public:
    explicit Reader(const std::string &s) : s(s) {}
    JsonPtr value() {
        space();
        auto out = std::make_shared<Json>();
        if (p >= s.size())
            throw std::runtime_error("unexpected end of JSON");
        char c = s[p];
        if (c == '{') {
            ++p;
            std::map<std::string, JsonPtr> object;
            space();
            if (s[p] == '}')
                ++p;
            else
                for (;;) {
                    space();
                    auto key = string();
                    space();
                    ++p; // ':'
                    object[key] = value();
                    space();
                    if (s[p++] == '}')
                        break;
                }
            out->value = std::move(object);
        } else if (c == '[') {
            ++p;
            std::vector<JsonPtr> array;
            space();
            if (s[p] == ']')
                ++p;
            else
                for (;;) {
                    array.push_back(value());
                    space();
                    if (s[p++] == ']')
                        break;
                }
            out->value = std::move(array);
        } else if (c == '"')
            out->value = string();
        else if (s.compare(p, 4, "true") == 0) {
            p += 4;
            out->value = true;
        } else if (s.compare(p, 5, "false") == 0) {
            p += 5;
            out->value = false;
        } else if (s.compare(p, 4, "null") == 0) {
            p += 4;
            out->value = nullptr;
        } else {
            size_t used = 0;
            out->value = std::stod(s.substr(p), &used);
            p += used;
        }
        return out;
    }
};
std::string quote(const std::string &s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\')
            out += '\\', out += char(c);
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\t')
            out += "\\t";
        else if (c < 32) {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
            out += buffer;
        } else
            out += char(c);
    }
    return out + '"';
}
// The raw JSON text of a request id (number or string), echoed in the response.
std::string idText(const Json *id) {
    if (!id)
        return "null";
    if (auto n = std::get_if<double>(&id->value)) {
        std::ostringstream out;
        out << static_cast<long long>(*n);
        return out.str();
    }
    return quote(id->text());
}
void send(const std::string &body) {
    std::cout << "Content-Length: " << body.size() << "\r\n\r\n" << body << std::flush;
}
std::string pathOf(const std::string &uri) {
    std::string path = uri.rfind("file://", 0) == 0 ? uri.substr(7) : uri;
    std::string out;
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '%' && i + 2 < path.size()) {
            out += static_cast<char>(std::stoi(path.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else
            out += path[i];
    }
#ifdef _WIN32
    if (out.size() > 2 && out[0] == '/' && out[2] == ':')
        out.erase(0, 1);
#endif
    return out;
}
std::string canonical(const std::string &path) {
    std::error_code ec;
    auto result = std::filesystem::weakly_canonical(path, ec);
    return ec ? path : result.string();
}
std::string range(int line, int column, int endLine, int endColumn) {
    return "{\"start\":{\"line\":" + std::to_string(line) + ",\"character\":" +
           std::to_string(column) + "},\"end\":{\"line\":" + std::to_string(endLine) +
           ",\"character\":" + std::to_string(endColumn) + "}}";
}
// A syntactic index of a source file for navigation: declarations from the parser and
// identifier tokens from the lexer (including identifiers inside string interpolations).
struct Symbol {
    std::string name, kind, container; // kind: function, class, interface, enum, field,
                                        // method, member, variable, parameter, import
    int line = 0, column = 0;           // the name token, 1-based (byte column)
    std::string signature;              // the declaration's source line
    std::string file;
};
// A completion item. `from` (a 1-based byte column on the cursor's line, 0 for the word at the
// cursor) is where the replaced text starts; `edit` is text inserted at the start of `editLine`
// (0-based), such as an import the item needs.
struct Completion {
    std::string label, kind, detail, documentation, insert, sort = "5", edit;
    int editLine = 0, from = 0;
    bool snippet = false, retrigger = false;
};
struct Scope {
    int line = 0;          // where the function or method starts
    std::string owner;     // class of a method
    std::vector<Symbol> locals;
};
struct FileIndex {
    std::string path, text;
    std::vector<std::string> lines;
    std::vector<Token> tokens;
    std::vector<Symbol> globals;            // top-level declarations
    std::map<std::string, std::vector<Symbol>> members; // class/enum -> fields, methods, members
    std::vector<Scope> scopes;              // functions and methods, by start line
    std::map<std::string, std::string> imports; // alias -> module name
    std::set<std::string> wildcards, privateNames;
    bool parsed = false;
    std::filesystem::file_time_type modified{}; // of a file read from disk
    std::vector<Span> bareCalls;                // calls written without parentheses
};
std::string trimmed(const std::string &line) {
    auto a = line.find_first_not_of(" \t");
    if (a == std::string::npos)
        return "";
    auto b = line.find_last_not_of(" \t\r");
    return line.substr(a, b - a + 1);
}
// Identifier tokens of a source, adding those inside `{...}` of string literals.
std::vector<Token> navigationTokens(const std::string &text) {
    std::vector<Token> out;
    std::vector<Token> tokens;
    try {
        tokens = lex(text);
    } catch (const Error &) {
        return out;
    }
    auto names = keywordNames(tokens);
    for (auto &t : tokens) {
        out.push_back(t);
        if (t.kind != "string")
            continue;
        for (size_t i = 0; i < t.text.size(); ++i) {
            if (t.text[i] == '{' && i + 1 < t.text.size() && t.text[i + 1] == '{') {
                ++i;
                continue;
            }
            // `{` before whitespace is a literal brace, not an interpolation.
            if (t.text[i] != '{' || i + 1 == t.text.size() ||
                std::isspace(static_cast<unsigned char>(t.text[i + 1])))
                continue;
            size_t depth = 1, j = i + 1;
            while (j < t.text.size() && depth) {
                depth += t.text[j] == '{' ? 1 : t.text[j] == '}' ? -1 : 0;
                ++j;
            }
            try {
                for (auto inner : lex(t.text.substr(i + 1, j - i - 2), names)) {
                    if (inner.kind == "eof" || inner.kind == "nl")
                        continue;
                    inner.loc.line = t.loc.line;
                    inner.loc.column = t.loc.column + 1 + static_cast<int>(i) + inner.loc.column;
                    out.push_back(inner);
                }
            } catch (const Error &) {
            }
            i = j - 1;
        }
    }
    return out;
}
class Navigator {
    std::map<std::string, std::string> overlay; // canonical path -> open document text
    std::map<std::string, FileIndex> files;
    std::map<std::string, FileIndex> stale; // the last index with declarations, per open file
    std::string canonicalPath(const std::string &path) {
        if (path.rfind("/<flywheel>/", 0) == 0)
            return path;
        std::error_code ec;
        auto result = std::filesystem::weakly_canonical(path, ec);
        return ec ? path : result.string();
    }
    // The first identifier token `name` at or after `loc`.
    std::pair<int, int> nameAt(FileIndex &f, const std::string &name, Location loc) {
        for (auto &t : f.tokens)
            if (t.kind == "id" && t.text == name &&
                (t.loc.line > loc.line || (t.loc.line == loc.line && t.loc.column >= loc.column)))
                return {t.loc.line, t.loc.column};
        return {loc.line, loc.column};
    }
    Symbol symbol(FileIndex &f, const std::string &name, const std::string &kind, Location loc,
                  const std::string &container = "") {
        Symbol s;
        s.name = name;
        s.kind = kind;
        s.container = container;
        s.file = f.path;
        std::tie(s.line, s.column) = nameAt(f, name, loc);
        if (s.line >= 1 && s.line <= static_cast<int>(f.lines.size()))
            s.signature = trimmed(f.lines[s.line - 1]);
        return s;
    }
    void locals(FileIndex &f, Scope &scope, const std::vector<SP> &body) {
        for (auto &sp : body) {
            auto &st = *sp;
            if (st.kind == "declare" && st.name.rfind("$", 0) != 0 && st.name.rfind("__fw", 0) != 0)
                scope.locals.push_back(symbol(f, st.name, "variable", st.loc));
            if (st.kind == "for") {
                scope.locals.push_back(symbol(f, st.name, "variable", st.loc));
                if (!st.op.empty())
                    scope.locals.push_back(symbol(f, st.op, "variable", st.loc));
            }
            for (size_t i = 0; i < st.catchNames.size(); ++i)
                if (!st.catchNames[i].empty())
                    scope.locals.push_back(symbol(f, st.catchNames[i], "variable", st.loc));
            locals(f, scope, st.body);
            locals(f, scope, st.other);
            locals(f, scope, st.finalizer);
            for (auto &c : st.catches)
                locals(f, scope, c);
            std::function<void(const Expr &)> lambdas = [&](const Expr &e) {
                if (e.lambda) {
                    for (auto &param : e.lambda->params)
                        scope.locals.push_back(symbol(f, param.name, "parameter", param.loc));
                    locals(f, scope, e.lambda->body);
                }
                for (auto &a : e.args)
                    if (a)
                        lambdas(*a);
            };
            if (st.expr)
                lambdas(*st.expr);
            if (st.target)
                lambdas(*st.target);
        }
    }
    void function(FileIndex &f, const Function &fn, const std::string &owner) {
        Scope scope;
        scope.line = fn.loc.line;
        scope.owner = owner;
        for (auto &param : fn.params)
            scope.locals.push_back(symbol(f, param.name, "parameter", param.loc));
        locals(f, scope, fn.body);
        f.scopes.push_back(std::move(scope));
    }

  public:
    void open(const std::string &path, const std::string &text) {
        auto key = canonicalPath(path);
        overlay[key] = text;
        if (auto it = files.find(key); it != files.end()) {
            if (!it->second.globals.empty() || !it->second.scopes.empty())
                stale[key] = std::move(it->second);
            files.erase(it);
        }
    }
    void close(const std::string &path) {
        overlay.erase(canonicalPath(path));
        files.erase(canonicalPath(path));
    }
    FileIndex *index(const std::string &rawPath) {
        auto path = canonicalPath(rawPath);
        auto existing = files.find(path);
        if (existing != files.end()) {
            // A file read from disk is read again when it has changed since.
            std::error_code ec;
            if (overlay.count(path) || path.rfind("/<flywheel>/", 0) == 0 ||
                std::filesystem::last_write_time(path, ec) == existing->second.modified || ec)
                return existing->second.parsed ? &existing->second : nullptr;
            files.erase(existing);
        }
        auto &f = files[path];
        f.path = path;
        if (auto it = overlay.find(path); it != overlay.end())
            f.text = it->second;
        else if (path.rfind("/<flywheel>/lib/", 0) == 0) {
            auto name = std::filesystem::path(path).stem().string();
            if (!libraryModules().count(name))
                return nullptr;
            f.text = libraryModules().at(name);
        } else {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return nullptr;
            std::error_code ec;
            f.modified = std::filesystem::last_write_time(path, ec);
            std::stringstream buffer;
            buffer << in.rdbuf();
            f.text = buffer.str();
        }
        std::istringstream lines(f.text);
        std::string line;
        while (std::getline(lines, line))
            f.lines.push_back(line);
        f.tokens = navigationTokens(f.text);
        // A document being edited often does not parse: blank the line of each error (up to a
        // few) and parse again, so that completion and navigation see the rest of the file.
        Program program;
        bool parsed = false;
        auto text = f.text;
        for (int attempt = 0; attempt < 6 && !parsed; ++attempt) {
            try {
                program = Parser(lex(text)).parse();
                parsed = true;
            } catch (const Error &e) {
                int line = e.loc.line;
                if (line < 1)
                    break;
                size_t at = 0;
                for (int n = 1; n < line && at != std::string::npos; ++n)
                    at = text.find('\n', at) == std::string::npos ? std::string::npos : text.find('\n', at) + 1;
                if (at == std::string::npos || at >= text.size())
                    break;
                auto stop = text.find('\n', at);
                auto content = text.substr(at, stop == std::string::npos ? std::string::npos : stop - at);
                if (trimmed(content).empty())
                    break;
                // An opening line (`if x do`, `function f`) keeps its block balanced as `do`.
                auto first = trimmed(content);
                bool opens = std::regex_search(first, std::regex(R"(^(\w+\s+)*(function|class|struct|interface|enum|if|unless|while|for|match|try|constructor)\b|\bdo\s*$)"));
                text.replace(at, content.size(), opens ? "if true do" : "");
            }
        }
        if (!parsed) {
            // Keep the tokens so that text-based navigation still works while editing, and the
            // declarations of the last version that parsed.
            f.parsed = true;
            if (auto old = stale.find(path); old != stale.end()) {
                f.globals = old->second.globals;
                f.members = old->second.members;
                f.scopes = old->second.scopes;
                f.imports = old->second.imports;
                f.wildcards = old->second.wildcards;
                f.privateNames = old->second.privateNames;
            }
            return &f;
        }
        f.parsed = true;
        f.bareCalls = program.bareCalls;
        f.imports = program.imports;
        f.wildcards = program.wildcards;
        f.privateNames = program.privateNames;
        for (auto &[alias, name] : program.imports)
            if (alias.find('$') == std::string::npos)
                f.globals.push_back(symbol(f, alias, "import", program.importLocations.at(alias)));
        for (auto &fn : program.functions) {
            f.globals.push_back(symbol(f, fn.name, "function", fn.loc));
            function(f, fn, "");
        }
        for (auto &c : program.classes) {
            if (c.name.rfind("__fw", 0) == 0)
                continue; // hidden quantity classes (src/units.cpp)
            if (!c.variantOf.empty()) {
                auto member = c.name.substr(c.variantOf.size() + 1);
                auto &list = f.members[c.variantOf];
                list.push_back(symbol(f, member, "member", c.loc, c.variantOf));
                for (auto &field : c.fields)
                    f.members[c.name].push_back(symbol(f, field.name, "field", field.loc, c.name));
                continue;
            }
            f.globals.push_back(symbol(f, c.name, c.isInterface ? "interface" : "class", c.loc));
            for (auto &field : c.fields)
                f.members[c.name].push_back(symbol(f, field.name, "field", field.loc, c.name));
            for (auto &m : c.methods) {
                if (m.name.rfind("operator", 0) == 0)
                    continue;
                f.members[c.name].push_back(symbol(f, m.name, "method", m.loc, c.name));
                function(f, m, c.name);
            }
        }
        for (auto &en : program.enums) {
            f.globals.push_back(symbol(f, en.name, "enum", en.loc));
            auto loc = en.loc;
            for (auto &m : en.members) {
                auto s = symbol(f, m, "member", loc, en.name);
                f.members[en.name].push_back(s);
                loc = {s.line, s.column + 1, ""};
            }
        }
        for (auto &[name, e] : program.components)
            f.globals.push_back(symbol(f, name, "component", e->loc));
        for (auto &st : program.body)
            if (st->kind == "declare" && st->name.rfind("$", 0) != 0 &&
                st->name.rfind("__fw", 0) != 0) // generated by reactive and unit lowering
                f.globals.push_back(symbol(f, st->name, st->op == "const" ? "constant" : "variable", st->loc));
        std::sort(f.scopes.begin(), f.scopes.end(), [](auto &a, auto &b) { return a.line < b.line; });
        return &f;
    }
    // The file a module import refers to, as the compiler would resolve it ("" if native).
    std::string modulePath(FileIndex &f, const std::string &module) {
        auto relative = module;
        std::replace(relative.begin(), relative.end(), '.', '/');
        auto directory = std::filesystem::path(f.path).parent_path();
        for (auto extension : {".fw", ".fly"}) {
            auto candidate = directory / (relative + extension);
            if (overlay.count(canonicalPath(candidate.string())) || std::filesystem::is_regular_file(candidate))
                return canonicalPath(candidate.string());
        }
        try {
            auto packages = packageRoots(f.path);
            auto head = module.substr(0, module.find('.'));
            if (packages.count(head)) {
                auto rest = module.find('.') == std::string::npos ? packageMain(packages.at(head), head)
                                                                  : relative.substr(head.size() + 1) + ".fw";
                return canonicalPath((std::filesystem::path(packages.at(head)) / rest).string());
            }
        } catch (const std::exception &) {
        }
        if (libraryModules().count(module))
            return "/<flywheel>/lib/" + module + ".fw";
        return "";
    }
    const Token *tokenAt(FileIndex &f, int line, int column, size_t *position = nullptr) {
        for (size_t i = 0; i < f.tokens.size(); ++i) {
            auto &t = f.tokens[i];
            if (t.loc.line == line && t.kind == "id" && column >= t.loc.column &&
                column <= t.loc.column + static_cast<int>(t.text.size())) {
                if (position)
                    *position = i;
                return &t;
            }
        }
        return nullptr;
    }
    const Scope *scopeAt(FileIndex &f, int line) {
        const Scope *found = nullptr;
        for (auto &s : f.scopes)
            if (s.line <= line)
                found = &s;
        // A function's scope ends where the next top-level declaration begins.
        if (found)
            for (auto &g : f.globals)
                if (g.line > found->line && g.line <= line && g.kind != "import")
                    return nullptr;
        return found;
    }
    std::optional<Symbol> member(FileIndex &f, const std::string &type, const std::string &name) {
        auto it = f.members.find(type);
        if (it != f.members.end())
            for (auto &m : it->second)
                if (m.name == name)
                    return m;
        return std::nullopt;
    }
    std::optional<Symbol> global(FileIndex &f, const std::string &name, int depth = 0) {
        for (auto &g : f.globals)
            if (g.name == name && g.kind != "import")
                return g;
        if (depth < 3)
            for (auto &alias : f.wildcards)
                if (auto module = index(modulePath(f, f.imports.at(alias))))
                    if (auto found = global(*module, name, depth + 1); found && !module->privateNames.count(name))
                        return found;
        for (auto &g : f.globals)
            if (g.name == name)
                return g;
        return std::nullopt;
    }
    // The declaration that the identifier at (line, column) refers to.
    std::optional<Symbol> definition(const std::string &path, int line, int column) {
        auto f = index(path);
        if (!f)
            return std::nullopt;
        size_t i;
        auto t = tokenAt(*f, line, column, &i);
        if (!t)
            return std::nullopt;
        auto name = t->text;
        auto scope = scopeAt(*f, line);
        bool afterDot = i >= 1 && f->tokens[i - 1].text == "." && f->tokens[i - 1].loc.line == t->loc.line;
        if (i >= 2 && afterDot && f->tokens[i - 2].text == "this" && scope && !scope->owner.empty())
            return member(*f, scope->owner, name);
        if (afterDot && i >= 2) {
            auto &receiver = f->tokens[i - 2];
            if (receiver.kind == "id" && f->imports.count(receiver.text)) {
                if (auto module = index(modulePath(*f, f->imports.at(receiver.text))))
                    return global(*module, name);
                return std::nullopt;
            }
            if (receiver.kind == "id" && f->members.count(receiver.text))
                if (auto found = member(*f, receiver.text, name))
                    return found;
            // An instance member: look for a field or method with this name in any class.
            for (auto &[type, list] : f->members)
                for (auto &m : list)
                    if (m.name == name && m.kind != "member")
                        return m;
            for (auto &[alias, module] : f->imports)
                if (auto other = index(modulePath(*f, module)))
                    for (auto &[type, list] : other->members)
                        for (auto &m : list)
                            if (m.name == name && m.kind != "member")
                                return m;
            return std::nullopt;
        }
        if (scope) {
            const Symbol *best = nullptr;
            for (auto &l : scope->locals)
                if (l.name == name && (l.line < line || (l.line == line && l.column <= column)))
                    if (!best || l.line > best->line || (l.line == best->line && l.column > best->column))
                        best = &l;
            if (best)
                return *best;
        }
        return global(*f, name);
    }
    // Every identifier token (in open documents and the declaring file) that refers to `target`.
    std::vector<Symbol> references(const Symbol &target) {
        std::set<std::string> paths;
        for (auto &[path, text] : overlay)
            paths.insert(path);
        paths.insert(target.file);
        std::vector<Symbol> out;
        for (auto &path : paths) {
            auto f = index(path);
            if (!f)
                continue;
            for (auto &t : f->tokens) {
                if (t.kind != "id" || t.text != target.name)
                    continue;
                auto d = definition(path, t.loc.line, t.loc.column);
                if (d && d->file == target.file && d->line == target.line && d->column == target.column) {
                    Symbol s = target;
                    s.file = path;
                    s.line = t.loc.line;
                    s.column = t.loc.column;
                    out.push_back(s);
                }
            }
        }
        return out;
    }
    // Documentation comment lines directly above a declaration.
    std::string documentation(const Symbol &s) {
        auto f = index(s.file);
        if (!f)
            return "";
        std::vector<std::string> comment;
        for (int n = s.line - 1; n >= 1; --n) {
            auto line = trimmed(f->lines[n - 1]);
            if (line.empty() || line[0] != '#')
                break;
            line = line.substr(1);
            if (!line.empty() && line[0] == ' ')
                line = line.substr(1);
            comment.insert(comment.begin(), line);
        }
        std::string out;
        for (auto &l : comment)
            out += l + "\n";
        return out;
    }
    // Names visible at a position, for completion. The text before the cursor picks the kind of
    // suggestion: modules after `import`, files in path strings, tags after `<`, members after
    // `.` (typed by the receiver's declaration where it can be read), and otherwise the locals,
    // globals, keywords, built-ins, modules that are not imported yet (with an import edit), and
    // whole-line templates such as `__page__` and `__window__`.
    std::vector<Completion> completions(const std::string &path, int line, int column) {
        std::vector<Completion> out;
        auto f = index(path);
        if (!f)
            return out;
        std::string text = line >= 1 && line <= static_cast<int>(f->lines.size()) ? f->lines[line - 1] : "";
        if (!text.empty() && text.back() == '\r')
            text.pop_back();
        std::string prefix = text.substr(0, std::min(text.size(), static_cast<size_t>(std::max(0, column - 1))));
        auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; };
        size_t end = prefix.size();
        while (end > 0 && word(prefix[end - 1]))
            --end;
        auto before = prefix.substr(0, end);
        auto add = [&](std::vector<Completion> &list, std::string label, std::string kind,
                       std::string detail = "", std::string sort = "5") {
            Completion c;
            c.label = std::move(label);
            c.kind = std::move(kind);
            c.detail = detail.empty() ? c.kind : std::move(detail);
            c.sort = std::move(sort);
            list.push_back(std::move(c));
            return &list.back();
        };
        // Comments and strings: nothing, except file paths in strings that name files.
        char quote = 0;
        size_t quoteAt = 0;
        bool comment = false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            char c = prefix[i];
            if (quote) {
                if (c == '\\')
                    ++i;
                else if (c == quote)
                    quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
                quoteAt = i;
            } else if (c == '#') {
                comment = true;
                break;
            }
        }
        if (comment)
            return out;
        auto stripped = trimmed(prefix);
        if (quote) {
            auto inside = prefix.substr(quoteAt + 1);
            auto lead = trimmed(prefix.substr(0, quoteAt));
            static const std::regex pathCall(
                R"((^|\W)(import|fs\.\w+|io\.open|flywheel\.\w+|sqlite\.open|json\.(load|parse_file)|csv\.\w+|toml\.\w+|yaml\.\w+|xml\.\w+|markdown\.\w+|web\.static|\w+\.load|open|read|load)\s*\(?\s*(\w+\s*,\s*)?$)");
            bool pathy = std::regex_search(lead, pathCall) || inside.rfind("./", 0) == 0 ||
                         inside.rfind("../", 0) == 0 || inside.rfind("/", 0) == 0 ||
                         inside.find('/') != std::string::npos;
            if (pathy && inside.find('{') == std::string::npos)
                pathCompletions(*f, inside, static_cast<int>(prefix.size() - inside.size() + inside.rfind('/') + 1 + 1), out,
                      lead.rfind("import", 0) == 0);
            return out;
        }
        // `import name`, `import package.module`, `from` lists.
        static const std::regex importLine(R"(^\s*(public\s+)?import\s+(.*)$)");
        std::smatch m;
        if (std::regex_match(prefix, m, importLine)) {
            auto list = m[2].str();
            auto start = list.find_last_of(", ");
            auto partial = start == std::string::npos ? list : list.substr(start + 1);
            if (partial.find(' ') == std::string::npos && (list.find(" as ") == std::string::npos ||
                                                          start != std::string::npos))
                modules(*f, partial, static_cast<int>(prefix.size() - partial.size() + partial.rfind('.') + 1 + 1), out);
            return out;
        }
        // Markup tags: `<di`, `<html.`, `</`.
        static const std::regex tagOpen(R"((^|[\s=(,\[{>])<(/?)([A-Za-z_][\w.:-]*)?$)");
        if (std::regex_search(prefix, m, tagOpen)) {
            tags(*f, prefix, m[2].length() > 0, m[3].str(), line, static_cast<int>(prefix.size() - m[3].length() + 1), out);
            return out;
        }
        if (!before.empty() && before.back() == '.') {
            members(*f, before.substr(0, before.size() - 1), line, column, out);
            return out;
        }
        auto scope = scopeAt(*f, line);
        std::set<std::string> seen;
        if (scope)
            for (auto it = scope->locals.rbegin(); it != scope->locals.rend(); ++it)
                if ((it->line < line || (it->line == line && it->column < column - static_cast<int>(prefix.size() - end))) &&
                    seen.insert(it->name).second)
                    add(out, it->name, it->kind, it->signature, it->kind == "parameter" ? "0" : "0");
        for (auto &g : f->globals) {
            if (g.kind == "import") {
                if (seen.insert(g.name).second)
                    add(out, g.name, "module", "import " + f->imports[g.name], "2");
                continue;
            }
            // Top-level variables are visible after their declaration, functions everywhere.
            if ((g.kind == "variable" || g.kind == "constant") && !scope && g.line >= line)
                continue;
            if (seen.insert(g.name).second) {
                auto c = add(out, g.name, g.kind, g.signature, "1");
                c->documentation = documentation(g);
            }
        }
        // Public names of `import module.*`.
        for (auto &alias : f->wildcards)
            if (f->imports.count(alias))
                if (auto other = index(modulePath(*f, f->imports.at(alias))))
                    for (auto &g : other->globals)
                        if (g.kind != "import" && !other->privateNames.count(g.name) && seen.insert(g.name).second)
                            add(out, g.name, g.kind, g.signature + "  (" + f->imports.at(alias) + ")", "2");
        for (auto name : {"print", "input", "len", "typeof", "string", "int", "double", "float",
                          "bool", "char", "assert", "range"})
            if (seen.insert(name).second)
                add(out, name, "function", "built-in", "3");
        for (auto keyword : {"function", "class", "struct", "interface", "enum", "var", "const", "if",
                             "unless", "else", "end", "while", "for", "in", "do", "return",
                             "match", "case", "try", "catch", "finally", "throw", "defer",
                             "import", "extend", "self", "public", "private", "protected", "static", "readonly",
                             "constructor", "destructor", "this", "super", "spawn", "true",
                             "false", "null", "component", "returns", "extends", "implements",
                             "and", "or", "not", "otherwise", "break", "continue", "is", "as",
                             "which", "when", "run", "reactive", "computed", "with", "then",
                             "error", "docs", "unitns", "unit", "unitconv"})
            if (seen.insert(keyword).second)
                add(out, keyword, "keyword", "keyword", "4");
        // Built-in names (Compiler::builtinName in compiler.cpp).
        for (auto name : {"__file__", "__dir__", "__line__", "__args__", "__version__",
                          "__flywheel__", "__impl__", "__os__", "__arch__"})
            if (seen.insert(name).second)
                add(out, name, "constant", "built-in name", "4");
        // The built-in types of the prelude (stdlib/fw/_prelude.fw).
        for (auto name : {"vector2", "vector3", "vector4", "slice"})
            if (seen.insert(name).second)
                add(out, name, "class", "built-in type", "3");
        // Modules that are not imported yet: accepting one adds its import.
        auto importEdit = [&](const std::string &module) {
            int at = 0;
            for (auto &g : f->globals)
                if (g.kind == "import")
                    at = std::max(at, g.line);
            return std::make_pair(at, "import " + module + "\n");
        };
        std::set<std::string> imported;
        for (auto &[alias, module] : f->imports)
            imported.insert(module);
        for (auto &module : moduleNames())
            if (!imported.count(module) && seen.insert(module).second) {
                auto c = add(out, module, "module", "import " + module + " (adds the import)", "6");
                std::tie(c->editLine, c->edit) = importEdit(module);
            }
        // Whole-line templates, at the start of a statement.
        if (trimmed(before).empty()) {
            auto has = [&](const std::string &module, bool wildcard) {
                for (auto &[alias, name] : f->imports)
                    if (name == module && (!wildcard || f->wildcards.count(alias)))
                        return true;
                return false;
            };
            struct Template {
                const char *label, *detail, *body, *module;
                bool wildcard;
            };
            static const Template templates[] = {
                {"__page__", "an HTML page (adds import html.*)",
                 "<html>\n    <head>\n        <title>${1:Title}</title>\n    </head>\n    <body>\n        $0\n    </body>\n</html>",
                 "html", true},
                {"__window__", "a desktop window (adds import desktop)",
                 "var window = desktop.window($1)\nwindow.load <>\n    $0\n</>\nwindow.run",
                 "desktop", false},
                {"__server__", "a web server (adds import web and html.*)",
                 "function ${1:home} returns element\n    return <h1>${2:Hello}</h1>\nend\nprint web.serve(\"/\", ${1:home}, ${3:8080})\nweb.wait\n$0",
                 "web", false},
                {"__main__", "a main function and its call",
                 "function main returns void\n    $0\nend\nmain", "", false},
                {"__class__", "a class with a constructor",
                 "class ${1:Name}\n    ${2:int} ${3:value}\n    constructor(${2:int} ${3:value})\n        this.${3:value} = ${3:value}\n    end\n    $0\nend",
                 "", false},
                {"__test__", "a test function (adds import testing)",
                 "function test_${1:name} returns void\n    testing.assert_equal(${2:actual}, ${3:expected})\nend$0",
                 "testing", false},
                {"__cli__", "a command-line program (adds import cli)",
                 "var app = cli.app(\"${1:name}\", \"${2:what it does}\")\napp.flag(\"verbose\", \"v\", \"print more\")\nvar options = app.parse()\n$0",
                 "cli", false},
                {"__try__", "try / catch / finally",
                 "try\n    $1\ncatch ${2:Error} ${3:e}\n    print ${3:e}\nfinally\n    $0\nend", "", false},
                {"__for__", "a for loop over a range",
                 "for ${1:i} in ${2:0}..<${3:10} do\n    $0\nend", "", false},
                {"__match__", "a match statement",
                 "match ${1:value}\n    case ${2:pattern} do\n        $3\n    else do\n        $0\nend", "", false},
            };
            auto indent = prefix.substr(0, prefix.find_first_not_of(" \t") == std::string::npos ? prefix.size() : prefix.find_first_not_of(" \t"));
            for (auto &t : templates) {
                std::string body = t.body;
                for (size_t p = 0; (p = body.find('\n', p)) != std::string::npos; p += 1 + indent.size())
                    body.insert(p + 1, indent);
                auto c = add(out, t.label, "snippet", t.detail, "7");
                c->from = static_cast<int>(indent.size()) + 1; // the whole `__name` typed so far
                c->insert = body;
                c->snippet = true;
                c->documentation = "```flywheel\n" + std::regex_replace(std::string(t.body), std::regex(R"(\$\{\d+:([^}]*)\}|\$\d)"), "$1") + "\n```";
                if (*t.module && !has(t.module, t.wildcard)) {
                    std::string imports = std::string("import ") + t.module + (t.wildcard ? ".*" : "") + "\n";
                    if (std::string(t.label) == "__server__" && !has("html", true))
                        imports += "import html.*\n";
                    std::tie(c->editLine, c->edit) = importEdit("");
                    c->edit = imports;
                }
            }
        }
        return out;
    }
    // Every module name an import can use without a path: native and library modules.
    static const std::vector<std::string> &moduleNames() {
        static const std::vector<std::string> names = [] {
            std::set<std::string> all = {"collections", "compress", "crypto", "desktop", "encoding",
                                         "flywheel", "fs", "gc", "hot", "html", "io", "json", "math",
                                         "net", "os", "regex", "sqlite", "svg", "testing", "thread",
                                         "time", "toml", "uuid", "web", "yaml", "ffi"};
            for (auto &[name, source] : libraryModules())
                if (!name.empty() && name[0] != '_')
                    all.insert(name);
            return std::vector<std::string>(all.begin(), all.end());
        }();
        return names;
    }
    // Module completions after `import`: `partial` is the dotted name typed so far.
    void modules(FileIndex &f, const std::string &partial, int from, std::vector<Completion> &out) {
        auto dot = partial.rfind('.');
        auto head = dot == std::string::npos ? std::string() : partial.substr(0, dot);
        std::set<std::string> seen;
        auto item = [&](const std::string &label, const std::string &kind, const std::string &detail,
                        const std::string &sort) {
            if (label.empty() || !seen.insert(label).second)
                return;
            Completion c;
            c.label = label;
            c.kind = kind;
            c.detail = detail;
            c.sort = sort;
            c.from = from;
            out.push_back(c);
        };
        auto identifier = [](const std::string &s) {
            if (s.empty() || std::isdigit(static_cast<unsigned char>(s[0])))
                return false;
            for (unsigned char c : s)
                if (!(std::isalnum(c) || c == '_' || c >= 0x80))
                    return false;
            return true;
        };
        auto listDirectory = [&](const std::filesystem::path &directory, const std::string &sort) {
            std::error_code ec;
            for (auto it = std::filesystem::directory_iterator(directory, ec);
                 !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
                auto name = it->path().filename().string();
                if (name.empty() || name[0] == '.')
                    continue;
                if (it->is_directory(ec)) {
                    if (identifier(name))
                        item(name, "folder", "folder", sort);
                } else {
                    auto extension = it->path().extension().string();
                    auto stem = it->path().stem().string();
                    if ((extension == ".fw" || extension == ".fly") && identifier(stem) &&
                        canonicalPath(it->path().string()) != f.path)
                        item(stem, "file", "module " + it->path().filename().string(), sort);
                }
            }
        };
        auto directory = std::filesystem::path(f.path).parent_path();
        std::map<std::string, std::string> packages;
        try {
            packages = packageRoots(f.path);
        } catch (const std::exception &) {
        }
        if (head.empty()) {
            listDirectory(directory, "0");
            for (auto &[name, root] : packages)
                item(name, "module", "package " + root, "1");
            for (auto &module : moduleNames())
                item(module, "module", libraryModules().count(module) ? "library module" : "native module", "2");
            return;
        }
        auto relative = head;
        std::replace(relative.begin(), relative.end(), '.', '/');
        listDirectory(directory / relative, "0");
        auto top = head.substr(0, head.find('.'));
        if (packages.count(top))
            listDirectory(std::filesystem::path(packages.at(top)) /
                              (head.size() > top.size() ? relative.substr(top.size() + 1) : ""),
                          "1");
        if (head == "html" || head == "svg")
            item("*", "keyword", "every " + head + " tag", "0");
        else
            item("*", "keyword", "every public name of " + head, "3");
    }
    // File and folder completions inside a string, relative to the document's folder.
    void pathCompletions(FileIndex &f, const std::string &inside, int from, std::vector<Completion> &out, bool sources) {
        auto slash = inside.rfind('/');
        auto folder = slash == std::string::npos ? std::string() : inside.substr(0, slash + 1);
        std::filesystem::path base = std::filesystem::path(f.path).parent_path();
        std::filesystem::path directory = !folder.empty() && folder[0] == '/' ? std::filesystem::path(folder)
                                          : folder.rfind("~/", 0) == 0 && std::getenv("HOME")
                                              ? std::filesystem::path(std::getenv("HOME")) / folder.substr(2)
                                              : base / folder;
        std::error_code ec;
        size_t count = 0;
        for (auto it = std::filesystem::directory_iterator(directory, ec);
             !ec && it != std::filesystem::directory_iterator() && count < 500; it.increment(ec), ++count) {
            auto name = it->path().filename().string();
            bool hidden = !name.empty() && name[0] == '.';
            auto typed = slash == std::string::npos ? inside : inside.substr(slash + 1);
            if (hidden && (typed.empty() || typed[0] != '.'))
                continue;
            bool isDirectory = it->is_directory(ec);
            auto extension = it->path().extension().string();
            Completion c;
            c.label = name + (isDirectory ? "/" : "");
            c.kind = isDirectory ? "folder" : "file";
            c.detail = isDirectory ? "folder" : "file";
            c.sort = isDirectory ? "1" : sources && (extension == ".fw" || extension == ".fly") ? "0" : "2";
            c.from = from;
            if (isDirectory)
                c.retrigger = true;
            out.push_back(c);
        }
    }
    // Tag completions after `<` (or `</`), with `typed` the name so far.
    void tags(FileIndex &f, const std::string &prefix, bool closing, const std::string &typed, int line,
              int from, std::vector<Completion> &out) {
        auto item = [&](const std::string &label, const std::string &detail, const std::string &sort,
                        const std::string &insert = "") {
            Completion c;
            c.label = label;
            c.kind = "tag";
            c.detail = detail;
            c.sort = sort;
            c.from = from;
            c.insert = insert;
            out.push_back(c);
        };
        if (closing) {
            // The innermost element still open above the cursor.
            std::vector<std::string> open;
            static const std::regex tag(R"(<(/?)([A-Za-z_][\w.:-]*)?([^<>]*?)(/?)>)");
            std::string text;
            for (int n = 1; n < line && n <= static_cast<int>(f.lines.size()); ++n)
                text += f.lines[n - 1] + "\n";
            text += prefix.substr(0, prefix.size() - typed.size() - 2);
            for (std::sregex_iterator it(text.begin(), text.end(), tag), last; it != last; ++it) {
                auto name = (*it)[2].str();
                static const std::set<std::string> voids = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "param", "source", "track", "wbr"};
                auto bare = name.rfind("html.", 0) == 0 ? name.substr(5) : name;
                if ((*it)[4].length() || voids.count(bare) || name.rfind("vector", 0) == 0)
                    continue;
                if ((*it)[1].length()) {
                    auto found = std::find(open.rbegin(), open.rend(), name);
                    if (found != open.rend())
                        open.erase(std::next(found).base(), open.end());
                } else
                    open.push_back(name);
            }
            if (!open.empty())
                item(open.back(), "closes <" + open.back() + ">", "0", open.back() + ">");
            return;
        }
        static const std::vector<std::string> htmlTags = {
            "a", "abbr", "address", "article", "aside", "audio", "b", "blockquote", "body", "br",
            "button", "canvas", "caption", "code", "col", "data", "datalist", "dd", "details",
            "dialog", "div", "dl", "dt", "em", "fieldset", "figcaption", "figure", "footer", "form",
            "h1", "h2", "h3", "h4", "h5", "h6", "head", "header", "hr", "html", "i", "iframe",
            "img", "input", "kbd", "label", "legend", "li", "link", "main", "mark", "menu", "meta",
            "meter", "nav", "noscript", "ol", "optgroup", "option", "output", "p", "picture", "pre",
            "progress", "q", "s", "samp", "script", "section", "select", "slot", "small", "source",
            "span", "strong", "style", "sub", "summary", "sup", "table", "tbody", "td", "template",
            "textarea", "tfoot", "th", "thead", "time", "title", "tr", "u", "ul", "var", "video"};
        static const std::vector<std::string> svgTags = {
            "svg", "g", "path", "circle", "ellipse", "line", "polyline", "polygon", "rect", "text",
            "tspan", "defs", "use", "symbol", "linearGradient", "radialGradient", "stop",
            "clipPath", "mask", "pattern", "image", "title", "marker"};
        for (auto &[alias, module] : f.imports) {
            if (module != "html" && module != "svg") {
                if (auto other = index(modulePath(f, module)))
                    for (auto &g : other->globals)
                        if (g.kind == "component" && !other->privateNames.count(g.name))
                            item(f.wildcards.count(alias) ? g.name : alias + "." + g.name,
                                 "component from " + module, "0");
                continue;
            }
            auto &set = module == "html" ? htmlTags : svgTags;
            for (auto &t : set)
                item(f.wildcards.count(alias) ? t : alias + "." + t, module + " tag", "1");
        }
        for (auto &g : f.globals)
            if (g.kind == "component")
                item(g.name, "component", "0");
        for (auto name : {"vector2", "vector3", "vector4"})
            item(name, "vector", "2");
    }
    // Member completions after `receiver.`.
    void members(FileIndex &f, const std::string &before, int line, int column, std::vector<Completion> &out) {
        std::set<std::string> seen;
        auto item = [&](const std::string &label, const std::string &kind, const std::string &detail,
                        const std::string &sort = "1") {
            if (!seen.insert(label).second)
                return;
            Completion c;
            c.label = label;
            c.kind = kind;
            c.detail = detail;
            c.sort = sort;
            out.push_back(c);
        };
        size_t start = before.size();
        auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; };
        while (start > 0 && word(before[start - 1]))
            --start;
        auto receiver = before.substr(start);
        bool chained = start > 0 && before[start - 1] == '.';
        auto classMembers = [&](const std::string &type, bool statics) {
            // A class or enum of this file, or `module.Type` of an imported module.
            FileIndex *owner = &f;
            auto name = type;
            if (auto dot = type.find('.'); dot != std::string::npos && f.imports.count(type.substr(0, dot))) {
                owner = index(modulePath(f, f.imports.at(type.substr(0, dot))));
                name = type.substr(dot + 1);
            }
            if (!owner || !owner->members.count(name)) {
                for (auto &[alias, module] : f.imports)
                    if (f.wildcards.count(alias))
                        if (auto other = index(modulePath(f, module)); other && other->members.count(name)) {
                            owner = other;
                            break;
                        }
                if (!owner || !owner->members.count(name))
                    return false;
            }
            for (auto &m : owner->members.at(name))
                if (statics == (m.kind == "member") || !statics)
                    item(m.name, m.kind, m.signature, m.kind == "field" ? "0" : "1");
            return true;
        };
        auto builtin = [&](const std::string &type) {
            static const std::map<std::string, std::vector<std::string>> table = {
                {"string", {"length", "upper", "lower", "trim", "trim_start", "trim_end", "split",
                            "lines", "chars", "find", "find_last", "contains", "starts_with",
                            "ends_with", "count", "replace", "pad_start", "pad_end", "reverse",
                            "repeat", "is_empty", "slice", "join"}},
                {"array", {"length", "push", "pop", "insert", "remove_at", "remove", "clear",
                           "extend", "sort", "reverse", "slice", "index_of", "contains", "copy",
                           "join", "map", "filter", "reduce", "any", "all", "each", "freeze",
                           "is_frozen"}},
                {"map", {"length", "keys", "values", "remove", "clear", "freeze", "is_frozen"}},
                {"element", {"render", "query", "query_all", "children", "text_content",
                             "inner_html", "outer_html", "get_attribute", "set_attribute",
                             "has_attribute", "append", "remove", "closest", "matches"}},
                {"desktop.window", {"load", "run", "bind", "eval", "on_frame", "close", "title"}},
                {"number", {"abs", "to_string"}}};
            if (auto it = table.find(type); it != table.end()) {
                for (auto &name : it->second)
                    item(name, name == "length" || name == "title" ? "field" : "method", type, "1");
                return true;
            }
            return false;
        };
        if (!chained && receiver == "this") {
            if (auto scope = scopeAt(f, line); scope && !scope->owner.empty() && classMembers(scope->owner, false))
                return;
        }
        if (!chained && f.imports.count(receiver)) {
            auto module = f.imports.at(receiver);
            if (auto other = index(modulePath(f, module))) {
                for (auto &g : other->globals)
                    if (g.kind != "import" && !other->privateNames.count(g.name))
                        item(g.name, g.kind, g.signature, "1");
            } else {
                for (auto &name : nativeMembers(module))
                    item(name, std::isupper(static_cast<unsigned char>(name[0])) ? "constant" : "function",
                         module + "." + name, "1");
                if (module == "html" || module == "svg")
                    item("*", "keyword", "tags", "9");
            }
            return;
        }
        if (!chained && f.members.count(receiver) && classMembers(receiver, true))
            return;
        // A literal or a variable with a declaration we can read.
        std::string type;
        auto tail = trimmed(before.substr(0, start));
        if (receiver.empty() && !tail.empty())
            type = tail.back() == '"' || tail.back() == '\'' ? "string" : tail.back() == ']' ? "array" : tail.back() == '}' ? "map" : "";
        if (!chained && !receiver.empty() && type.empty())
            type = typeOf(f, receiver, line, column);
        if (!type.empty() && (classMembers(type, false) || builtin(type)))
            return;
        for (auto &[t, list] : f.members)
            for (auto &m : list)
                if (m.kind != "member")
                    item(m.name, m.kind, m.signature, "1");
        for (auto type : {"string", "array", "map"})
            builtin(type);
    }
    // The declared or evident type of a variable visible at (line, column): a class name
    // (`Point`, `geo.Point`), `string`, `array`, `map`, `element`, `desktop.window`, or "".
    std::string typeOf(FileIndex &f, const std::string &name, int line, int column) {
        const Symbol *found = nullptr;
        if (auto scope = scopeAt(f, line))
            for (auto &l : scope->locals)
                if (l.name == name && (l.line < line || (l.line == line && l.column < column)))
                    if (!found || l.line >= found->line)
                        found = &l;
        if (!found)
            for (auto &g : f.globals)
                if (g.name == name && (g.kind == "variable" || g.kind == "constant"))
                    found = &g;
        if (!found)
            return "";
        auto text = found->signature;
        std::smatch m;
        auto typeName = [&](std::string t) -> std::string {
            while (!t.empty() && t.back() == '?')
                t.pop_back();
            if (t.size() > 2 && t.compare(t.size() - 2, 2, "[]") == 0)
                return "array";
            if (t.rfind("map<", 0) == 0 || t.rfind("set<", 0) == 0)
                return "map";
            if (t.rfind("array<", 0) == 0)
                return "array";
            if (t == "fragment")
                return "element";
            return t;
        };
        // `Type name` (a declaration or a parameter), then `var name = initializer`.
        std::regex typed("(^|[(,]\\s*|^\\s*(public|private|readonly|static|const)\\s+)([A-Za-z_][\\w.]*(<[^=()]*>)?(\\[\\])*\\??)\\s+" +
                         name + "\\b");
        if (std::regex_search(text, m, typed) && m[3].str() != "var" && m[3].str() != "const" &&
            m[3].str() != "function" && m[3].str() != "for")
            return typeName(m[3].str());
        std::regex initialized("\\b(var|const)\\s+" + name + "\\s*=\\s*(.*)$");
        if (!std::regex_search(text, m, initialized))
            return "";
        auto value = m[2].str();
        if (value.empty())
            return "";
        if (value[0] == '"' || value[0] == '\'')
            return "string";
        if (value[0] == '[')
            return "array";
        if (value[0] == '{')
            return "map";
        if (value[0] == '<')
            return value.rfind("<vector", 0) == 0 ? value.substr(1, 7) : "element";
        static const std::regex call(R"(^([A-Za-z_][\w.]*)\s*(\(|"|$|\s))");
        if (std::regex_search(value, m, call)) {
            auto callee = m[1].str();
            if (auto dot = callee.find('.'); dot != std::string::npos && f.imports.count(callee.substr(0, dot))) {
                auto module = f.imports.at(callee.substr(0, dot));
                auto member = callee.substr(dot + 1);
                if (module == "desktop" && (member == "window" || member == "Window"))
                    return "desktop.window";
                return callee;
            }
            if (f.members.count(callee))
                return callee;
            // A function with a declared class result.
            for (auto &g : f.globals)
                if (g.name == callee && g.kind == "function") {
                    static const std::regex returns(R"(\breturns\s+([A-Za-z_][\w.]*(\[\])?))");
                    if (std::regex_search(g.signature, m, returns))
                        return typeName(m[1].str());
                }
            return callee;
        }
        return "";
    }
    static std::vector<std::string> nativeMembers(const std::string &module) {
        static const std::map<std::string, std::vector<std::string>> table = {
            {"fs", {"exists", "is_dir", "is_file", "read", "write", "append", "try_read", "size",
                    "list", "walk", "mkdir", "copy", "move", "remove", "remove_all", "join",
                    "basename", "dirname", "extension", "stem", "absolute", "normalize", "cwd",
                    "temp_dir"}},
            {"time", {"monotonic", "sleep", "now", "format", "format_local", "parse", "date",
                      "local_date", "from_date", "delay", "sleep_ms", "millis", "elapsed",
                      "unix", "today", "clock", "timestamp"}},
            {"regex", {"matches", "contains", "find", "find_all", "groups", "replace", "split"}},
            {"json", {"parse", "encode", "decode", "stringify", "get", "at", "has", "length",
                      "keys", "items", "is_null", "kind", "as_string", "as_int", "as_double",
                      "as_bool", "load", "loads", "dump", "dumps"}},
            {"flywheel", {"run", "desktop", "serve", "debug", "export"}},
            {"math", {"sqrt", "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "hypot",
                      "exp", "log", "log10", "log2", "pow", "floor", "ceil", "round", "trunc",
                      "abs", "min", "max", "clamp", "random", "random_int", "seed", "is_nan",
                      "is_finite", "PI", "TAU", "E", "INF", "NAN"}},
            {"os", {"env", "args", "exit", "run", "process", "pipeline", "shell", "command", "start", "alive", "wait", "kill", "pid"}},
            {"io", {"write", "write_error", "read_line", "read_all", "open"}},
            {"net", {"resolve", "connect", "listen", "udp"}},
            {"thread", {"spawn", "channel", "mutex", "cores"}},
            {"web", {"serve", "route", "static", "tls", "text", "html", "json", "redirect",
                     "workers", "wait", "get", "post", "put", "patch", "delete", "head",
                     "fetch"}},
            {"html", {"render", "parse", "query", "query_all", "get_by_id", "closest",
                      "matches", "children", "text_content", "inner_html", "outer_html"}},
            {"testing", {"assert", "assert_equal", "fail", "expect_error", "live_objects"}},
            {"crypto", {"sha256", "sha1", "md5", "sha256_bytes", "hmac_sha256", "hmac_sha1",
                        "random_bytes", "random_hex", "random_int", "token", "secure_equal"}},
            {"encoding", {"base64_encode", "base64_decode", "base64url_encode",
                          "base64url_decode", "hex_encode", "hex_decode", "url_encode",
                          "url_decode", "form_encode", "form_decode", "xor", "byte_length",
                          "byte_at", "byte_slice", "byte"}},
            {"ffi", {"open", "symbol", "call", "string", "close"}},
            {"desktop", {"window", "run", "quit"}},
            {"svg", {"render", "parse", "query", "query_all"}},
            {"uuid", {"v4", "v7", "is_valid"}},
            {"compress", {"gzip", "gunzip", "zlib", "unzlib", "deflate", "inflate", "crc32",
                          "zip", "unzip"}},
            {"sqlite", {"open"}},
            {"toml", {"parse"}},
            {"yaml", {"parse"}},
            {"gc", {"collect", "pending", "pause", "resume", "paused", "step", "threshold"}},
            {"hot", {"reload", "enabled"}},
            {"collections", {"range"}}};
        auto it = table.find(module);
        return it == table.end() ? std::vector<std::string>{} : it->second;
    }
    // Top-level declarations and class members, for the outline view.
    std::vector<Symbol> outline(const std::string &path) {
        std::vector<Symbol> out;
        auto f = index(path);
        if (!f)
            return out;
        for (auto &g : f->globals)
            if (g.kind != "import") {
                out.push_back(g);
                if (f->members.count(g.name))
                    for (auto &m : f->members.at(g.name))
                        out.push_back(m);
            }
        std::stable_sort(out.begin(), out.end(), [](auto &a, auto &b) { return a.line < b.line; });
        return out;
    }
};
std::string uriOf(const std::string &path) {
    std::string out = "file://";
#ifdef _WIN32
    out += "/";
#endif
    for (unsigned char c : path) {
        if (std::isalnum(c) || std::strchr("/-_.~:", c))
            out += static_cast<char>(c);
        else if (c == '\\')
            out += '/';
        else {
            char buffer[4];
            std::snprintf(buffer, sizeof buffer, "%%%02X", c);
            out += buffer;
        }
    }
    return out;
}
// LSP positions count UTF-16 code units; the index uses 1-based byte columns.
int byteColumn(const std::string &line, int utf16) {
    size_t i = 0;
    for (int units = 0; i < line.size() && units < utf16;) {
        auto c = static_cast<unsigned char>(line[i]);
        size_t width = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        units += width == 4 ? 2 : 1;
        i += width;
    }
    return static_cast<int>(i) + 1;
}
int utf16Column(const std::string &line, int byte) {
    int units = 0;
    for (size_t i = 0; i + 1 < static_cast<size_t>(byte) && i < line.size();) {
        auto c = static_cast<unsigned char>(line[i]);
        size_t width = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        units += width == 4 ? 2 : 1;
        i += width;
    }
    return units;
}
struct Server {
    std::map<std::string, std::string> documents; // uri -> text
    std::set<std::string> dirty;                  // documents changed since they were checked
    void checkDirty() {
        auto pending = std::move(dirty);
        dirty.clear();
        for (auto &uri : pending)
            if (documents.count(uri))
                diagnose(uri);
    }
    Navigator navigator;
    std::string lineText(const std::string &path, int line) {
        auto f = navigator.index(path);
        if (!f || line < 1 || line > static_cast<int>(f->lines.size()))
            return "";
        return f->lines[line - 1];
    }
    std::string location(const Symbol &s) {
        auto text = lineText(s.file, s.line);
        int start = utf16Column(text, s.column);
        return "{\"uri\":" + quote(uriOf(s.file)) + ",\"range\":" +
               range(s.line - 1, start, s.line - 1, start + utf16Column(s.name, static_cast<int>(s.name.size()) + 1)) + "}";
    }
    // The (line, column) of the import in `path` whose module is `target` or imports it,
    // directly or through other modules; (1, 1) if none does.
    std::pair<int, int> importLeadingTo(const std::string &path, const std::string &target) {
        auto f = navigator.index(path);
        if (!f)
            return {1, 1};
        std::set<std::string> seen = {canonical(path)};
        std::function<bool(const std::string &)> reaches = [&](const std::string &module) {
            if (module.empty() || !seen.insert(module).second)
                return false;
            if (module == target)
                return true;
            auto m = navigator.index(module);
            if (!m)
                return false;
            for (auto &[alias, name] : m->imports)
                if (reaches(navigator.modulePath(*m, name)))
                    return true;
            return false;
        };
        for (auto &s : f->globals)
            if (s.kind == "import" && f->imports.count(s.name) &&
                reaches(navigator.modulePath(*f, f->imports.at(s.name))))
                return {s.line, s.column};
        return {1, 1};
    }
    void diagnose(const std::string &uri) {
        std::string diagnostics;
        auto path = pathOf(uri);
        std::map<std::string, std::string> overlay;
        for (auto &[openUri, text] : documents)
            overlay[canonical(pathOf(openUri))] = text;
        auto add = [&](int line, int column, const std::string &message, int severity = 1) {
            line = std::max(0, line - 1);
            column = std::max(0, column - 1);
            diagnostics += (diagnostics.empty() ? "" : ",") + std::string("{\"range\":") +
                           range(line, column, line, column + 1) +
                           ",\"severity\":" + std::to_string(severity) +
                           ",\"source\":\"flywheel\",\"message\":" + quote(message) + "}";
        };
        std::vector<Error> warnings;
        try {
            auto program = loadProgram(path, overlay);
            Options options;
            options.entry = "check"; // like `flywheel --check`: markup may be returned at top level
            options.warnings = &warnings;
            if (program.javaClasses.empty())
                compile(program, path, options);
            else // `import java`: a program for --jar
                checkJar(program, path, options, true);
            for (auto &w : warnings)
                if (w.loc.file.empty() || canonical(w.loc.file) == canonical(path))
                    add(w.loc.line, w.loc.column, w.what(), 2);
        } catch (const Error &e) {
            if (e.loc.file.empty() || canonical(e.loc.file) == canonical(path))
                add(e.loc.line, e.loc.column, e.what());
            else {
                // An error inside an imported module: show it on the import that leads there.
                auto at = importLeadingTo(path, canonical(e.loc.file));
                add(at.first, at.second,
                    "in " + e.loc.file + ":" + std::to_string(e.loc.line) + ": " + e.what());
            }
        } catch (const std::exception &e) {
            add(1, 1, e.what());
        }
        send("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{"
             "\"uri\":" +
             quote(uri) + ",\"diagnostics\":[" + diagnostics + "]}}");
    }
    // Returns false after `exit`.
    bool handle(const Json &message) {
        auto method = message.get("method") ? message.get("method")->text() : "";
        auto id = message.get("id");
        auto params = message.get("params");
        auto reply = [&](const std::string &result) {
            send("{\"jsonrpc\":\"2.0\",\"id\":" + idText(id) + ",\"result\":" + result + "}");
        };
        auto document = [&]() -> const Json * {
            return params ? params->get("textDocument") : nullptr;
        };
        // The document position of a request, as (path, 1-based line, 1-based byte column).
        auto position = [&](std::string &path, int &line, int &column) {
            auto p = params ? params->get("position") : nullptr;
            if (!document() || !p)
                return false;
            path = pathOf(document()->get("uri")->text());
            line = static_cast<int>(std::get<double>(p->get("line")->value)) + 1;
            column = byteColumn(lineText(path, line),
                                static_cast<int>(std::get<double>(p->get("character")->value)));
            return true;
        };
        std::string path;
        int line = 0, column = 0;
        if (method == "initialize")
            reply("{\"capabilities\":{\"textDocumentSync\":1,\"documentFormattingProvider\":true,"
                  "\"hoverProvider\":true,\"definitionProvider\":true,\"referencesProvider\":true,"
                  "\"renameProvider\":true,\"documentSymbolProvider\":true,"
                  "\"completionProvider\":{\"triggerCharacters\":[\".\",\"/\",\"<\",\"\\\"\"]}},"
                  "\"serverInfo\":{\"name\":\"flywheel\",\"version\":\"" FW_VERSION "\"}}");
        else if (method == "shutdown")
            reply("null");
        else if (method == "exit")
            return false;
        else if (method == "textDocument/didOpen" && document()) {
            auto uri = document()->get("uri")->text();
            documents[uri] = document()->get("text")->text();
            navigator.open(pathOf(uri), documents[uri]);
            diagnose(uri);
        } else if (method == "textDocument/didChange" && document()) {
            auto uri = document()->get("uri")->text();
            if (auto changes = params->get("contentChanges"))
                if (auto list = std::get_if<std::vector<JsonPtr>>(&changes->value);
                    list && !list->empty())
                    documents[uri] = list->back()->get("text")->text();
            navigator.open(pathOf(uri), documents[uri]);
            // Checking compiles the program: it waits until typing pauses (see languageServer),
            // so completion and hover answer at once.
            dirty.insert(uri);
        } else if (method == "textDocument/didSave" && document())
            dirty.insert(document()->get("uri")->text());
        else if (method == "textDocument/didClose" && document()) {
            auto uri = document()->get("uri")->text();
            documents.erase(uri);
            dirty.erase(uri);
            navigator.close(pathOf(uri));
            send("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{"
                 "\"uri\":" +
                 quote(uri) + ",\"diagnostics\":[]}}");
        } else if (method == "textDocument/formatting" && document()) {
            auto &text = documents[document()->get("uri")->text()];
            std::string edits = "[]";
            try {
                auto formatted = format(text);
                if (formatted != text) {
                    int lines = static_cast<int>(std::count(text.begin(), text.end(), '\n'));
                    edits = "[{\"range\":" + range(0, 0, lines + 1, 0) +
                            ",\"newText\":" + quote(formatted) + "}]";
                }
            } catch (const std::exception &) {
            }
            reply(edits);
        } else if (method == "textDocument/definition" && position(path, line, column)) {
            auto found = navigator.definition(path, line, column);
            reply(found && found->file.rfind("/<flywheel>/", 0) != 0 ? location(*found) : "null");
        } else if (method == "textDocument/hover" && position(path, line, column)) {
            auto found = navigator.definition(path, line, column);
            if (!found) {
                reply("null");
                return true;
            }
            auto text = "```flywheel\n" + found->signature + "\n```";
            auto docs = navigator.documentation(*found);
            if (!docs.empty())
                text += "\n\n" + docs;
            if (!found->container.empty())
                text += "\n\n*" + found->kind + " of " + found->container + "*";
            reply("{\"contents\":{\"kind\":\"markdown\",\"value\":" + quote(text) + "}}");
        } else if (method == "textDocument/references" && position(path, line, column)) {
            std::string out;
            if (auto found = navigator.definition(path, line, column))
                for (auto &r : navigator.references(*found))
                    out += (out.empty() ? "" : ",") + location(r);
            reply("[" + out + "]");
        } else if (method == "textDocument/rename" && position(path, line, column)) {
            auto newName = params->get("newName") ? params->get("newName")->text() : "";
            auto found = navigator.definition(path, line, column);
            bool valid = !newName.empty() && (std::isalpha(static_cast<unsigned char>(newName[0])) || newName[0] == '_');
            for (unsigned char c : newName)
                valid = valid && (std::isalnum(c) || c == '_' || c >= 0x80);
            if (!found || !valid || found->file.rfind("/<flywheel>/", 0) == 0) {
                send("{\"jsonrpc\":\"2.0\",\"id\":" + idText(id) +
                     ",\"error\":{\"code\":-32602,\"message\":" +
                     quote(!found ? "nothing to rename here" : !valid ? "invalid name" : "library names cannot be renamed") + "}}");
                return true;
            }
            std::map<std::string, std::string> edits;
            for (auto &r : navigator.references(*found)) {
                auto text = lineText(r.file, r.line);
                int start = utf16Column(text, r.column);
                auto &list = edits[uriOf(r.file)];
                list += (list.empty() ? "" : ",") + std::string("{\"range\":") +
                        range(r.line - 1, start, r.line - 1, start + utf16Column(r.name, static_cast<int>(r.name.size()) + 1)) +
                        ",\"newText\":" + quote(newName) + "}";
            }
            std::string changes;
            for (auto &[uri, list] : edits)
                changes += (changes.empty() ? "" : ",") + quote(uri) + ":[" + list + "]";
            reply("{\"changes\":{" + changes + "}}");
        } else if (method == "textDocument/completion" && position(path, line, column)) {
            static const std::map<std::string, int> kinds = {
                {"method", 2},    {"function", 3}, {"field", 5},     {"variable", 6},
                {"parameter", 6}, {"class", 7},    {"interface", 8}, {"import", 9},
                {"module", 9},    {"tag", 10},     {"enum", 13},     {"keyword", 14},
                {"snippet", 15},  {"file", 17},    {"folder", 19},   {"member", 20},
                {"constant", 21}, {"component", 7}};
            std::string items;
            auto text = lineText(path, line);
            for (auto &c : navigator.completions(path, line, column)) {
                auto k = kinds.count(c.kind) ? kinds.at(c.kind) : 1;
                std::string item = "{\"label\":" + quote(c.label) + ",\"kind\":" + std::to_string(k) +
                                   ",\"detail\":" + quote(c.detail) + ",\"sortText\":" + quote(c.sort + c.label);
                if (!c.documentation.empty())
                    item += ",\"documentation\":{\"kind\":\"markdown\",\"value\":" + quote(c.documentation) + "}";
                auto insert = c.insert.empty() ? c.label : c.insert;
                if (c.snippet)
                    item += ",\"insertTextFormat\":2";
                if (c.from > 0)
                    item += ",\"textEdit\":{\"range\":" +
                            range(line - 1, utf16Column(text, c.from), line - 1, utf16Column(text, column)) +
                            ",\"newText\":" + quote(insert) + "}";
                else if (!c.insert.empty())
                    item += ",\"insertText\":" + quote(insert);
                if (!c.edit.empty())
                    item += ",\"additionalTextEdits\":[{\"range\":" + range(c.editLine, 0, c.editLine, 0) +
                            ",\"newText\":" + quote(c.edit) + "}]";
                if (c.retrigger)
                    item += ",\"command\":{\"title\":\"\",\"command\":\"editor.action.triggerSuggest\"}";
                items += (items.empty() ? "" : ",") + item + "}";
            }
            reply("{\"isIncomplete\":false,\"items\":[" + items + "]}");
        } else if ((method == "textDocument/inlayHint" || method == "flywheel/bareCalls") && document()) {
            // Calls written without parentheses. inlayHint shows `(` before the first argument and
            // `)` after the last; flywheel/bareCalls gives each call's callee end, first argument,
            // and end, for editors that draw the parentheses themselves.
            auto file = pathOf(document()->get("uri")->text());
            int first = 0, last = 1 << 30;
            if (auto r = params->get("range")) {
                first = static_cast<int>(std::get<double>(r->get("start")->get("line")->value));
                last = static_cast<int>(std::get<double>(r->get("end")->get("line")->value));
            }
            std::string out;
            if (auto f = navigator.index(file))
                for (auto &span : f->bareCalls) {
                    if (span.sline - 1 < first || span.sline - 1 > last || span.eline <= 0)
                        continue;
                    auto text = lineText(file, span.sline);
                    int argument = span.scol;
                    while (argument - 1 < static_cast<int>(text.size()) && (text[argument - 1] == ' ' || text[argument - 1] == '\t'))
                        ++argument;
                    auto endText = lineText(file, span.eline);
                    auto at = [&](int line, const std::string &t, int column) {
                        return "{\"line\":" + std::to_string(line - 1) + ",\"character\":" + std::to_string(utf16Column(t, column)) + "}";
                    };
                    if (method == "flywheel/bareCalls")
                        out += (out.empty() ? "" : ",") + std::string("{\"callee\":") + at(span.sline, text, span.scol) +
                               ",\"argument\":" + at(span.sline, text, argument) + ",\"end\":" + at(span.eline, endText, span.ecol) + "}";
                    else
                        out += (out.empty() ? "" : ",") + std::string("{\"position\":") + at(span.sline, text, argument) +
                               ",\"label\":\"(\"},{\"position\":" + at(span.eline, endText, span.ecol) + ",\"label\":\")\"}";
                }
            reply("[" + out + "]");
        } else if (method == "textDocument/documentSymbol" && document()) {
            static const std::map<std::string, int> kinds = {
                {"class", 5},     {"method", 6},  {"field", 8},     {"enum", 10},
                {"interface", 11}, {"function", 12}, {"variable", 13}, {"constant", 14},
                {"member", 22},   {"component", 5}};
            std::string out;
            for (auto &sym : navigator.outline(pathOf(document()->get("uri")->text()))) {
                out += (out.empty() ? "" : ",") + std::string("{\"name\":") + quote(sym.name) +
                       ",\"kind\":" + std::to_string(kinds.count(sym.kind) ? kinds.at(sym.kind) : 13) +
                       ",\"location\":" + location(sym) +
                       (sym.container.empty() ? "" : ",\"containerName\":" + quote(sym.container)) + "}";
            }
            reply("[" + out + "]");
        } else if (id && !method.empty())
            send("{\"jsonrpc\":\"2.0\",\"id\":" + idText(id) +
                 ",\"error\":{\"code\":-32601,\"message\":\"method not supported\"}}");
        return true;
    }
};
} // namespace
// Whether a message arrives on stdin within `milliseconds`.
bool inputWithin(int milliseconds) {
    if (std::cin.rdbuf()->in_avail() > 0)
        return true;
#ifdef _WIN32
    auto handle = GetStdHandle(STD_INPUT_HANDLE);
    for (int waited = 0;; waited += 10) {
        DWORD available = 0;
        if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr))
            return true; // not a pipe: read as before
        if (available > 0)
            return true;
        if (waited >= milliseconds)
            return false;
        Sleep(10);
    }
#else
    pollfd descriptor{0, POLLIN, 0};
    return poll(&descriptor, 1, milliseconds) != 0;
#endif
}
int languageServer() {
    std::ios::sync_with_stdio(false);
    Server server;
    std::string line;
    while (true) {
        // Changed documents are checked once no message has come for a moment.
        if (!server.dirty.empty() && !inputWithin(250))
            server.checkDirty();
        size_t length = 0;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.empty())
                break;
            if (line.rfind("Content-Length:", 0) == 0)
                length = std::stoul(line.substr(15));
        }
        if (!std::cin || !length)
            return 0;
        std::string body(length, '\0');
        std::cin.read(body.data(), static_cast<std::streamsize>(length));
        try {
            auto message = Reader(body).value();
            if (!server.handle(*message))
                return 0;
        } catch (const std::exception &e) {
            std::cerr << "flywheel --lsp: " << e.what() << '\n';
        }
    }
}
} // namespace fw
