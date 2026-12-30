// Native imports of Swift, Fortran, Go, and JavaScript (see src/native.cpp for how native imports
// work, and for the other languages).
#include "native.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <llvm/Support/Base64.h>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace fw::native {
namespace fs = std::filesystem;
namespace {
std::string lower(std::string s) {
    for (auto &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string trim(const std::string &s) {
    auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return "";
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}
std::vector<std::string> slice(const std::vector<std::string> &t, size_t from, size_t to) {
    return {t.begin() + static_cast<ptrdiff_t>(from), t.begin() + static_cast<ptrdiff_t>(to)};
}
std::string kindOf(const ForeignFunction &f, size_t i) {
    return f.nativeParams[i].substr(0, f.nativeParams[i].find('|'));
}
std::string spelledOf(const ForeignFunction &f, size_t i) {
    return f.nativeParams[i].substr(f.nativeParams[i].find('|') + 1);
}
void write(const fs::path &path, const std::string &text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
    if (!out.flush())
        throw std::runtime_error("cannot write " + path.string());
}
std::string sourceList(const std::vector<const ForeignModule *> &modules) {
    std::string sources;
    for (auto *m : modules)
        sources += (sources.empty() ? "" : ", ") + m->source;
    return sources;
}
void unixOnly(const char *language) {
#ifdef _WIN32
    throw std::runtime_error(std::string("importing ") + language +
                             " needs Linux or macOS (it is not supported on Windows)");
#else
    (void)language;
#endif
}
} // namespace
// --- Swift -----------------------------------------------------------------------------------
namespace {
std::string swiftType(std::vector<std::string> words, bool parameter, std::string &kind,
                      std::string &pointee) {
    if (!words.empty() && (words.back() == "?" || words.back() == "!") &&
        words[0].find("Pointer") != std::string::npos)
        words.pop_back();
    auto text = join(words, 0, words.size());
    static const std::map<std::string, std::string> scalars = {
        {"Int", "i64"},   {"Int8", "i8"},   {"Int16", "i16"},   {"Int32", "i32"},
        {"Int64", "i64"}, {"UInt", "u64"},  {"UInt8", "u8"},    {"UInt16", "u16"},
        {"UInt32", "u32"}, {"UInt64", "u64"}, {"CInt", "i32"},  {"Double", "double"},
        {"Float", "float"}, {"CGFloat", "double"}, {"Bool", "bool"}};
    if (auto found = scalars.find(text); found != scalars.end()) {
        kind = found->second == "double" || found->second == "float" ? "real"
               : found->second == "bool"                              ? "bool"
                                                                      : "int";
        return kind == "real" ? "double" : kind;
    }
    if (text == "String") {
        kind = "string";
        return "string";
    }
    if (!parameter && (text.empty() || text == "Void" || text == "()")) {
        kind = "void";
        return "void";
    }
    if (text == "UnsafeRawPointer" || text == "UnsafeMutableRawPointer" || text == "OpaquePointer") {
        kind = "pointer";
        pointee = text == "OpaquePointer" ? "" : "void";
        return "int";
    }
    if (words.size() == 4 && (words[0] == "UnsafePointer" || words[0] == "UnsafeMutablePointer")) {
        kind = "pointer";
        if (auto found = scalars.find(words[2]); found != scalars.end())
            pointee = found->second;
        return "int";
    }
    return "";
}
} // namespace
void scanSwift(const std::string &source, ForeignModule &m) {
    auto t = tokenize(source, "swift");
    for (size_t i = 0; i + 2 < t.size(); ++i) {
        if (t[i] == "{") {
            i = matching(t, i);
            continue;
        }
        if (t[i] != "func" || !isWord(t[i + 1]) || t[i + 2] != "(")
            continue; // operators and generic functions are not exposed
        bool ok = t[i + 1] != "main";
        for (size_t k = i; k-- > 0;) {
            if (t[k] == "private" || t[k] == "fileprivate" || t[k] == "MainActor")
                ok = false;
            else if (t[k] != "public" && t[k] != "internal" && t[k] != "@" &&
                     !(k > 0 && t[k - 1] == "@"))
                break;
        }
        ForeignFunction f;
        f.name = t[i + 1];
        auto close = matching(t, i + 2);
        size_t p = close + 1;
        std::string kind, pointee;
        bool throwing = false;
        while (p < t.size() && (t[p] == "async" || t[p] == "throws" || t[p] == "rethrows")) {
            if (t[p] == "async")
                ok = false;
            else
                throwing = true;
            ++p;
            if (p < t.size() && t[p] == "(") // throws(SomeError)
                p = matching(t, p) + 1;
        }
        std::vector<std::string> result;
        if (p < t.size() && t[p] == "->")
            for (++p; p < t.size() && t[p] != "{" && t[p] != "where"; ++p)
                result.push_back(t[p]);
        while (p < t.size() && t[p] != "{")
            ++p;
        if (p >= t.size())
            break;
        f.result = swiftType(result, false, kind, pointee);
        f.nativeResult = (throwing ? "!" : "") + kind;
        ok = ok && !f.result.empty();
        if (ok)
            for (auto [a, z] : commaSplit(t, i + 3, close)) {
                size_t colon = a;
                while (colon < z && t[colon] != ":")
                    ++colon;
                size_t end = colon;
                while (end < z && t[end] != "=") // a default value
                    ++end;
                std::string paramKind, element;
                auto type = colon < end
                                ? swiftType(slice(t, colon + 1, end), true, paramKind, element)
                                : "";
                if (type.empty()) {
                    ok = false;
                    break;
                }
                // "kind|label:type"; the label `_` is left out of the call.
                f.params.push_back(type);
                f.nativeParams.push_back(paramKind + "|" + (t[a] == "_" ? "" : t[a] + ": ") + "|" +
                                         join(t, colon + 1, end));
                f.pointees.push_back(element);
            }
        if (ok)
            m.functions.push_back(std::move(f));
        i = matching(t, p);
    }
}
std::string swiftShim(const ForeignModule &m) {
    std::string s = "#if canImport(Darwin)\nimport Darwin\n#elseif canImport(Glibc)\nimport Glibc\n"
                    "#elseif canImport(Musl)\nimport Musl\n#endif\n"
                    "@_silgen_name(\"fw_foreign_fail\")\n"
                    "func fw_foreign_fail(_ message: UnsafePointer<CChar>)\n";
    // CGFloat comes with the frameworks the source imports.
    for (auto &f : m.functions) {
        std::string all = f.nativeResult;
        for (auto &p : f.nativeParams)
            all += p;
        if (all.find("CGFloat") != std::string::npos) {
            s += "import Foundation\n";
            break;
        }
    }
    for (auto &f : m.functions) {
        std::string params, args;
        for (size_t i = 0; i < f.params.size(); ++i) {
            auto a = "fwArg" + std::to_string(i);
            auto kind = kindOf(f, i), rest = spelledOf(f, i);
            auto label = rest.substr(0, rest.find('|')), type = rest.substr(rest.find('|') + 1);
            params += (i ? ", _ " : "_ ") + a + ": " +
                      (kind == "string" ? "UnsafePointer<CChar>"
                       : kind == "real" ? "Double"
                                        : "Int64");
            args += (i ? ", " : "") + label;
            if (kind == "int")
                args += type + "(truncatingIfNeeded: " + a + ")";
            else if (kind == "real")
                args += type + "(" + a + ")";
            else if (kind == "bool")
                args += a + " != 0";
            else if (kind == "string")
                args += "String(cString: " + a + ")";
            else {
                bool optional = type.back() == '?' || type.back() == '!';
                args += (optional ? type.substr(0, type.size() - 1) : type) +
                        "(bitPattern: Int(" + a + "))" + (optional ? "" : "!");
            }
        }
        bool throwing = f.nativeResult[0] == '!';
        auto kind = f.nativeResult.substr(throwing ? 1 : 0);
        auto call = (throwing ? "try " : "") + f.name + "(" + args + ")";
        std::string result = kind == "string" ? "UnsafeMutablePointer<CChar>?"
                             : kind == "real" ? "Double"
                                              : "Int64";
        auto body = kind == "void"     ? call
                    : kind == "bool"   ? "return (" + call + ") ? 1 : 0"
                    : kind == "int"    ? "return Int64(truncatingIfNeeded: " + call + ")"
                    : kind == "real"   ? "return Double(" + call + ")"
                    : kind == "string" ? "return strdup(" + call + ")"
                                       : "return Int64(Int(bitPattern: " + call + "))";
        s += "@_cdecl(\"" + f.symbol + "\")\npublic func " + f.symbol + "(" + params + ")" +
             (kind == "void" ? "" : " -> " + result) + " {\n";
        if (throwing)
            s += "    do {\n        " + body +
                 "\n    } catch {\n        fw_foreign_fail(\"\\(error)\")\n" +
                 (kind == "void" ? "" : kind == "string" ? "        return nil\n" : "        return 0\n") +
                 "    }\n";
        else
            s += "    " + body + "\n";
        s += "}\n";
    }
    return s;
}
void buildSwift(const ForeignModule &m, const std::string &directory, const std::string &output,
                bool shared, const std::vector<std::string> &compileFlags,
                const std::vector<std::string> &linkFlags, ForeignBuild &build) {
    unixOnly("Swift");
    auto swiftc = requireTool({"swiftc"}, "Swift");
    auto flagsFile = fs::path(directory) / "link-flags.txt";
    if (!fs::exists(output)) {
        auto shim = fs::path(directory) / "flywheel-shim.swift";
        write(shim, m.shim);
        auto partial = output + ".partial";
        std::vector<std::string> args = {"-O", "-parse-as-library", "-module-name",
                                         "fw_swift_" + m.key, "-o", partial};
        if (shared) {
            args.push_back("-emit-library");
#ifdef __APPLE__
            // The runtime's functions are found in the process that loads the library.
            args.insert(args.end(), {"-Xlinker", "-undefined", "-Xlinker", "dynamic_lookup"});
#endif
        } else {
            args.insert(args.end(), {"-wmo", "-emit-object"});
#ifndef __APPLE__
            args.push_back("-static-stdlib");
#endif
        }
        args.insert(args.end(), compileFlags.begin(), compileFlags.end());
        args.insert(args.end(), {shim.string(), m.source});
        if (shared) {
            for (auto &flag : linkFlags)
                if (flag.rfind("-Wl,", 0) == 0) {
                    std::istringstream parts(flag.substr(4));
                    for (std::string part; std::getline(parts, part, ',');)
                        args.insert(args.end(), {"-Xlinker", part});
                } else
                    args.push_back(flag);
        }
        compileTool(swiftc, args, "Swift", m.source);
        if (!shared) {
            // What the program's own link must add for the Swift libraries, one flag to a line.
            std::string flags, info;
            if (runTool(swiftc, {"-print-target-info"}, info) != 0)
                throw std::runtime_error("cannot compile Swift source " + m.source +
                                         ": swiftc -print-target-info failed:\n" + info);
            auto field = [&](const std::string &name) {
                auto at = info.find("\"" + name + "\"");
                auto open = at == std::string::npos ? at : info.find('"', info.find(':', at));
                auto close = open == std::string::npos ? open : info.find('"', open + 1);
                return close == std::string::npos ? "" : info.substr(open + 1, close - open - 1);
            };
#ifdef __APPLE__
            // The objects name the libraries themselves.
            flags = "-L" + field("runtimeLibraryPaths") + "\n-L/usr/lib/swift\n";
#else
            auto libraries = fs::path(field("runtimeResourcePath")).parent_path() / "swift_static" / "linux";
            auto triple = field("triple");
            auto start = libraries / triple.substr(0, triple.find('-')) / "swiftrt.o";
            if (!fs::exists(start))
                throw std::runtime_error("cannot compile Swift source " + m.source +
                                         ": the toolchain has no static libraries (" +
                                         start.string() + " is missing)");
            auto list = partial + ".autolink";
            // Beside swiftc in the toolchain, though perhaps only swiftc itself is on PATH.
            auto beside = fs::path(field("runtimeResourcePath")).parent_path().parent_path() / "bin" /
                          "swift-autolink-extract";
            compileTool(requireTool({"swift-autolink-extract", beside.string()}, "Swift"), {partial, "-o", list},
                        "Swift", m.source);
            flags = start.string() + "\n-L" + libraries.string() + "\n-Wl,--start-group\n" +
                    readText(list) + "\n-Wl,--end-group\n-lstdc++\n-lm\n";
            fs::remove(list);
#endif
            write(flagsFile, flags);
        }
        fs::rename(partial, output);
    }
    if (!shared) {
        std::istringstream lines(readText(flagsFile.string()));
        std::vector<std::string> flags;
        for (std::string line; std::getline(lines, line);)
            if (!line.empty())
                flags.push_back(line);
        // Modules that need the same libraries share one group of them.
        if (std::search(build.flags.begin(), build.flags.end(), flags.begin(), flags.end()) ==
            build.flags.end()) {
            for (auto &flag : flags)
                if (flag.size() > 2 && flag.compare(flag.size() - 2, 2, ".o") == 0)
                    addOnce(build.inputs, flag);
                else
                    build.flags.push_back(flag);
        }
    }
}
// --- Fortran ---------------------------------------------------------------------------------
// Procedures with bind(C), in free-form source. Arguments are passed by reference unless they have
// the `value` attribute, so the C shim passes the address of a copy, or of an array's elements.
namespace {
struct FortranStatement {
    std::vector<std::string> raw, t; // as written, and in lower case
};
std::vector<FortranStatement> fortranStatements(const std::string &source) {
    std::vector<FortranStatement> out;
    FortranStatement current;
    auto flush = [&] {
        if (!current.t.empty())
            out.push_back(std::move(current));
        current = {};
    };
    std::istringstream lines(source);
    for (std::string line; std::getline(lines, line);) {
        size_t p = line.find_first_not_of(" \t\r");
        if (p == std::string::npos || line[p] == '#' || line[p] == '!')
            continue; // blank, preprocessor, and comment lines do not end a continued statement
        bool continued = false;
        if (line[p] == '&')
            ++p;
        while (p < line.size()) {
            char c = line[p];
            auto u = static_cast<unsigned char>(c);
            if (c == '!')
                break;
            if (std::isspace(u)) {
                ++p;
                continue;
            }
            continued = c == '&';
            if (continued) {
                ++p;
                continue;
            }
            if (c == ';') {
                flush();
                ++p;
                continue;
            }
            size_t q = p + 1;
            if (c == '\'' || c == '"') {
                while (q < line.size() && line[q] != c)
                    ++q;
                q = std::min(q + 1, line.size());
            } else if (std::isalnum(u) || c == '_') {
                while (q < line.size() && (std::isalnum(static_cast<unsigned char>(line[q])) ||
                                           line[q] == '_' || (std::isdigit(u) && line[q] == '.')))
                    ++q;
            } else if (line.compare(p, 2, "::") == 0 || line.compare(p, 2, "=>") == 0)
                q = p + 2;
            current.raw.push_back(line.substr(p, q - p));
            current.t.push_back(lower(current.raw.back()));
            p = q;
        }
        if (!continued)
            flush();
    }
    flush();
    return out;
}
// A declared entity: its C type ("double", "char", "void *"), and how it is passed.
struct FortranEntity {
    std::string type, intent;
    bool value = false, array = false, usable = true;
};
using FortranKinds = std::map<std::string, std::string>; // names that stand for a kind
// The C type of a type-spec (tokens [0, end) of a statement), or "".
std::string fortranType(const std::vector<std::string> &t, size_t &end, const FortranKinds &kinds) {
    end = 1;
    auto base = t[0];
    if (base == "double" && t.size() > 1 && t[1] == "precision") {
        end = 2;
        return "double";
    }
    if (base == "doubleprecision")
        return "double";
    std::string kind;
    if (t.size() > 1 && t[1] == "(") {
        auto close = matching(t, 1);
        if (close >= t.size())
            return "";
        for (auto [a, z] : commaSplit(t, 2, close)) {
            auto part = join(t, a, z);
            if (part.rfind("len=", 0) == 0) {
                if (part != "len=1")
                    return "";
            } else
                kind = part.rfind("kind=", 0) == 0 ? part.substr(5) : part;
        }
        end = close + 1;
    }
    for (int hops = 0; hops < 8 && kinds.count(kind); ++hops)
        kind = kinds.at(kind);
    static const std::map<std::string, std::string> integers = {
        {"", "int"},           {"c_int", "int"},          {"c_short", "short"},
        {"c_long", "long"},    {"c_long_long", "long long"}, {"c_signed_char", "signed char"},
        {"c_size_t", "size_t"}, {"c_int8_t", "int8_t"},   {"c_int16_t", "int16_t"},
        {"c_int32_t", "int32_t"}, {"c_int64_t", "int64_t"}, {"c_intptr_t", "intptr_t"},
        {"int8", "int8_t"},    {"int16", "int16_t"},      {"int32", "int32_t"},
        {"int64", "int64_t"},  {"1", "int8_t"},           {"2", "int16_t"},
        {"4", "int32_t"},      {"8", "int64_t"}};
    static const std::map<std::string, std::string> reals = {
        {"", "float"},    {"c_float", "float"},   {"real32", "float"},  {"4", "float"},
        {"c_double", "double"}, {"real64", "double"}, {"8", "double"},
        {"kind(1.0d0)", "double"}, {"kind(1.d0)", "double"}, {"kind(0.0d0)", "double"},
        {"kind(0.d0)", "double"}};
    auto look = [&](const std::map<std::string, std::string> &types) {
        auto found = types.find(kind);
        return found == types.end() ? std::string() : found->second;
    };
    if (base == "integer")
        return look(integers);
    if (base == "real")
        return look(reals);
    if (base == "logical")
        return kind == "c_bool" ? "bool" : "";
    if (base == "character")
        return kind.empty() || kind == "c_char" || kind == "1" ? "char" : "";
    if (base == "type")
        return kind == "c_ptr" ? "void *" : "";
    return "";
}
bool fortranTypeWord(const std::string &word) {
    return word == "integer" || word == "real" || word == "double" || word == "doubleprecision" ||
           word == "logical" || word == "character" || word == "type" || word == "complex";
}
// `type, attributes :: name, name(shape)`: records the entities it declares.
void fortranDeclaration(const std::vector<std::string> &t, const FortranKinds &kinds,
                        std::map<std::string, FortranEntity> &entities) {
    auto colons = static_cast<size_t>(std::find(t.begin(), t.end(), "::") - t.begin());
    if (colons == t.size() || !fortranTypeWord(t[0]))
        return;
    size_t end = 0;
    FortranEntity common;
    common.type = fortranType(t, end, kinds);
    auto shape = [&](FortranEntity &e, size_t open) {
        e.array = true;
        auto close = matching(t, open);
        // An assumed shape (`:`) needs an array descriptor, which C arrays do not have.
        for (size_t k = open; k < close && k < t.size(); ++k)
            if (t[k] == ":")
                e.usable = false;
    };
    for (auto [a, z] : commaSplit(t, std::min(end, colons), colons)) {
        if (a == z)
            continue;
        if (t[a] == "value")
            common.value = true;
        else if (t[a] == "intent" && z - a >= 4)
            common.intent = join(t, a + 2, z - 1);
        else if (t[a] == "dimension" && z - a >= 3)
            shape(common, a + 1);
        else if (t[a] == "optional" || t[a] == "allocatable" || t[a] == "pointer")
            common.usable = false;
    }
    for (auto [a, z] : commaSplit(t, colons + 1, t.size())) {
        if (a == z)
            continue;
        auto e = common;
        if (z - a >= 3 && t[a + 1] == "(")
            shape(e, a + 1);
        entities[t[a]] = e;
    }
}
} // namespace
void scanFortran(const std::string &source, ForeignModule &m) {
    auto statements = fortranStatements(source);
    FortranKinds kinds;
    int interfaces = 0;
    for (size_t s = 0; s < statements.size(); ++s) {
        auto &t = statements[s].t;
        auto &raw = statements[s].raw;
        if (t[0] == "program" && t.size() == 2)
            throw std::runtime_error(m.source + " holds a main program (`program " + raw[1] +
                                     "`); an imported Fortran file has a module or procedures only");
        if (t[0] == "interface" || (t[0] == "abstract" && t.size() > 1 && t[1] == "interface"))
            ++interfaces;
        else if (t[0] == "endinterface" || (t[0] == "end" && t.size() > 1 && t[1] == "interface"))
            --interfaces;
        if (interfaces > 0)
            continue; // these declare procedures of other languages
        // use iso_c_binding, only: dp => c_double
        if (t[0] == "use")
            for (size_t k = 1; k + 1 < t.size(); ++k)
                if (t[k] == "=>")
                    kinds[t[k - 1]] = t[k + 1];
        // integer, parameter :: dp = c_double
        if (t[0] == "integer" && std::find(t.begin(), t.end(), "parameter") != t.end()) {
            auto colons = static_cast<size_t>(std::find(t.begin(), t.end(), "::") - t.begin());
            if (colons < t.size())
                for (auto [a, z] : commaSplit(t, colons + 1, t.size()))
                    if (z - a >= 3 && t[a + 1] == "=")
                        kinds[t[a]] = join(t, a + 2, z);
        }
        size_t at = 0;
        while (at < t.size() && t[at] != "function" && t[at] != "subroutine")
            ++at;
        if (t[0] == "end" || at + 2 >= t.size() || t[at + 2] != "(" ||
            std::find(t.begin(), t.begin() + static_cast<ptrdiff_t>(at), "=") !=
                t.begin() + static_cast<ptrdiff_t>(at))
            continue;
        bool function = t[at] == "function";
        auto close = matching(t, at + 2);
        // bind(C [, name="symbol"]) and result(name), in either order
        bool bound = false, ok = true;
        std::string symbol = t[at + 1], resultName = t[at + 1];
        for (size_t k = close + 1; k + 1 < t.size() && t[k + 1] == "("; k = matching(t, k + 1) + 1) {
            auto end = matching(t, k + 1);
            if (t[k] == "result" && k + 2 < t.size())
                resultName = t[k + 2];
            else if (t[k] == "bind" && k + 2 < t.size() && t[k + 2] == "c") {
                bound = true;
                if (k + 6 < t.size() && t[k + 4] == "name") {
                    auto &text = raw[k + 6];
                    symbol = trim(text.size() > 2 && end == k + 7 ? text.substr(1, text.size() - 2) : "");
                }
            }
        }
        // The statements up to the procedure's end (or `contains`) declare its arguments.
        std::map<std::string, FortranEntity> entities;
        auto local = kinds;
        for (size_t k = s + 1; k < statements.size(); ++k) {
            auto &d = statements[k].t;
            if (d[0] == "contains" || d[0] == "end" || d[0] == "endfunction" || d[0] == "endsubroutine")
                break;
            if (d[0] == "use")
                for (size_t n = 1; n + 1 < d.size(); ++n)
                    if (d[n] == "=>")
                        local[d[n - 1]] = d[n + 1];
            fortranDeclaration(d, local, entities);
        }
        if (!bound || symbol.empty() || symbol == "main")
            continue;
        ForeignFunction f;
        f.name = raw[at + 1];
        f.result = "void";
        f.nativeResult = "void";
        auto flyType = [](const std::string &type) -> std::string {
            return type == "float" || type == "double" ? "double"
                   : type == "bool"                    ? "bool"
                                                       : "int";
        };
        if (function) {
            std::string type;
            if (auto found = entities.find(resultName); found != entities.end())
                type = found->second.array ? "" : found->second.type;
            else // real(c_double) function area(r) bind(C)
                for (size_t k = 0; k < at && type.empty(); ++k)
                    if (fortranTypeWord(t[k])) {
                        size_t end = 0;
                        type = fortranType(slice(t, k, at), end, local);
                    }
            ok = !type.empty() && type != "char";
            f.nativeResult = type;
            f.result = flyType(type);
        }
        for (auto [a, z] : commaSplit(t, at + 3, close)) {
            auto found = entities.find(join(t, a, z));
            if (!ok || found == entities.end() || !found->second.usable || found->second.type.empty()) {
                ok = false;
                break;
            }
            auto &e = found->second;
            bool in = e.intent == "in";
            std::string kind, type = flyType(e.type), pointee;
            if (e.type == "void *") {
                ok = e.value && !e.array; // a C pointer: a handle
                kind = "value";
                pointee = "void";
            } else if (e.type == "char" && !e.array)
                ok = false;
            else if (e.type == "char" && in) {
                kind = "string";
                type = "string";
            } else if (e.value && !e.array)
                kind = "value";
            else if (e.array || e.intent == "out" || e.intent == "inout") {
                kind = in ? "const" : "pointer";
                type = "int";
                pointee = scalarType(e.type);
            } else
                kind = "reference"; // the procedure reads a copy
            f.params.push_back(type);
            f.nativeParams.push_back(kind + "|" + e.type);
            f.pointees.push_back(pointee);
        }
        if (ok) {
            f.nativeResult += "|" + symbol;
            m.functions.push_back(std::move(f));
        }
    }
}
std::string fortranShim(const ForeignModule &m) {
    std::string s = "#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n";
    for (auto &f : m.functions) {
        auto bar = f.nativeResult.find('|');
        auto result = f.nativeResult.substr(0, bar), symbol = f.nativeResult.substr(bar + 1);
        std::string declared, params, copies, args;
        for (size_t i = 0; i < f.params.size(); ++i) {
            auto kind = kindOf(f, i), type = spelledOf(f, i), a = "a" + std::to_string(i);
            auto comma = i ? ", " : "";
            auto constant = kind == "const" || kind == "string" || kind == "reference";
            auto native = (constant ? "const " : "") + type + (kind == "value" ? "" : " *");
            declared += comma + native;
            params += comma + std::string(kind == "string"         ? "const char *"
                                          : f.params[i] == "double" ? "double "
                                                                    : "int64_t ") + a;
            auto cast = type == "void *" ? "(void *)(intptr_t)" + a
                        : type == "bool" ? a + " != 0"
                                         : "(" + type + ")" + a;
            if (kind == "reference") {
                copies += "    const " + type + " c" + std::to_string(i) + " = " + cast + ";\n";
                args += comma + std::string("&c") + std::to_string(i);
            } else if (kind == "value")
                args += comma + cast;
            else if (kind == "string")
                args += comma + a;
            else
                args += comma + ("(" + native + ")(intptr_t)") + a;
        }
        auto abi = f.result == "void" ? "void" : f.result == "double" ? "double" : "int64_t";
        auto none = [](const std::string &list) { return list.empty() ? std::string("void") : list; };
        s += "extern " + result + " " + symbol + "(" + none(declared) + ");\n" + abi + " " + f.symbol +
             "(" + none(params) + ") {\n" + copies + "    " +
             (result == "void"     ? ""
              : result == "bool"   ? "return "
              : result == "void *" ? "return (int64_t)(intptr_t)"
                                   : std::string("return (") + abi + ")") +
             symbol + "(" + args + ")" + (result == "bool" ? " ? 1 : 0" : "") + ";\n}\n";
    }
    return s;
}
void buildFortran(const ForeignModule &m, const std::string &directory, const std::string &output,
                  bool shared, const std::vector<std::string> &compileFlags,
                  const std::vector<std::string> &linkFlags, ForeignBuild &build) {
    unixOnly("Fortran");
    auto fortran = requireTool({"gfortran"}, "Fortran");
    // The shim is `output` in a static build, and the Fortran object goes beside it.
    auto folder = fs::path(directory);
    auto object = (folder / "source.o").string(), shimObject = (folder / "shim.o").string();
    if (!fs::exists(output) || (!shared && !fs::exists(object))) {
        auto shim = folder / "shim.c";
        write(shim, m.shim);
        std::vector<std::string> args = {"-O2", "-fPIC", "-ffree-form", "-ffree-line-length-none",
                                         "-J" + directory,
                                         "-I" + fs::path(m.source).parent_path().string()};
        args.insert(args.end(), compileFlags.begin(), compileFlags.end());
        args.insert(args.end(), {"-x", "f95-cpp-input", "-c", m.source, "-o", object + ".partial"});
        compileTool(fortran, args, "Fortran", m.source);
        fs::rename(object + ".partial", object);
        compileTool(FW_CXX, {"-x", "c", "-O2", "-fPIC", "-w", "-c", shim.string(), "-o",
                             shimObject + ".partial"},
                    "Fortran", m.source);
        if (shared) {
            fs::rename(shimObject + ".partial", shimObject);
            args = {"-shared", "-o", output + ".partial", shimObject, object};
#ifndef __APPLE__
            args.push_back("-Wl,-Bsymbolic");
#endif
            args.insert(args.end(), linkFlags.begin(), linkFlags.end());
            compileTool(fortran, args, "Fortran", m.source);
            fs::rename(output + ".partial", output);
        } else
            fs::rename(shimObject + ".partial", output);
    }
    if (!shared) {
        build.inputs.push_back(object);
#ifdef __APPLE__
        auto library = "libgfortran.dylib";
#else
        auto library = "libgfortran.so";
#endif
        std::string found;
        if (runTool(fortran, {std::string("-print-file-name=") + library}, found) == 0) {
            auto folder = fs::path(trim(found)).parent_path();
            if (!folder.empty())
                addOnce(build.flags, "-L" + fs::weakly_canonical(folder).string());
        }
        addOnce(build.flags, "-lgfortran");
        addOnce(build.flags, "-lm");
    }
}
// --- Go --------------------------------------------------------------------------------------
namespace {
std::string goType(const std::string &text, bool parameter, std::string &kind) {
    static const std::set<std::string> integers = {
        "int",  "int8",   "int16",  "int32",  "int64", "uint",
        "uint8", "uint16", "uint32", "uint64", "byte",  "rune", "uintptr"};
    if (integers.count(text))
        return kind = "int";
    if (text == "float32" || text == "float64") {
        kind = "real";
        return "double";
    }
    if (text == "bool" || text == "string")
        return kind = text;
    if (!parameter && text.empty())
        return kind = "void";
    return "";
}
} // namespace
void scanGo(const std::string &source, ForeignModule &m) {
    auto t = tokenize(source, "go");
    for (size_t i = 0; i + 2 < t.size(); ++i) {
        if (t[i] == "{" || t[i] == "(") {
            i = matching(t, i);
            continue;
        }
        if (t[i] != "func" || !isWord(t[i + 1]) || t[i + 2] != "(")
            continue; // methods and generic functions
        ForeignFunction f;
        f.name = t[i + 1];
        // Go exports names that begin with a capital letter.
        bool ok = std::isupper(static_cast<unsigned char>(f.name[0]));
        auto close = matching(t, i + 2);
        size_t p = close + 1;
        std::vector<std::string> results;
        if (p < t.size() && t[p] == "(") {
            auto end = matching(t, p);
            for (auto [a, z] : commaSplit(t, p + 1, end))
                results.push_back(z - a > 1 && isWord(t[a]) && isWord(t[a + 1]) ? join(t, a + 1, z)
                                                                              : join(t, a, z));
            p = end + 1;
        } else if (p < t.size() && t[p] != "{") {
            auto from = p;
            while (p < t.size() && t[p] != "{")
                ++p;
            results.push_back(join(t, from, p));
        }
        while (p < t.size() && t[p] != "{")
            ++p;
        bool fails = !results.empty() && results.back() == "error";
        if (fails)
            results.pop_back();
        std::string kind;
        f.result = results.size() > 1 ? "" : goType(results.empty() ? "" : results[0], false, kind);
        f.nativeResult = (fails ? "!" : "") + kind;
        ok = ok && !f.result.empty();
        // `a, b int`: a name alone has the type of the next parameter.
        auto parts = commaSplit(t, i + 3, close);
        std::string type;
        for (size_t k = parts.size(); ok && k-- > 0;) {
            auto [a, z] = parts[k];
            if (z - a > 1)
                type = join(t, a + 1, z);
            std::string paramKind;
            auto fly = goType(type, true, paramKind);
            ok = !fly.empty();
            f.params.insert(f.params.begin(), fly);
            f.nativeParams.insert(f.nativeParams.begin(), paramKind + "|" + type);
        }
        if (ok)
            m.functions.push_back(std::move(f));
        if (p < t.size())
            i = matching(t, p);
    }
}
namespace {
// The exported C functions of the modules, each a package fwgo/m0, fwgo/m1, ...
std::string goShim(const std::vector<const ForeignModule *> &modules) {
    std::string imports, body;
    for (size_t n = 0; n < modules.size(); ++n) {
        auto package = "m" + std::to_string(n);
        imports += "\t" + package + " \"fwgo/" + package + "\"\n";
        for (auto &f : modules[n]->functions) {
            std::string params, args;
            for (size_t i = 0; i < f.params.size(); ++i) {
                auto a = "a" + std::to_string(i);
                auto kind = kindOf(f, i);
                params += (i ? ", " : "") + a +
                          (kind == "string" ? " *C.char"
                           : kind == "real" ? " C.double"
                                            : " C.int64_t");
                args += (i ? ", " : "") + (kind == "string" ? "C.GoString(" + a + ")"
                                           : kind == "bool" ? a + " != 0"
                                                            : spelledOf(f, i) + "(" + a + ")");
            }
            bool fails = f.nativeResult[0] == '!';
            auto kind = f.nativeResult.substr(fails ? 1 : 0);
            auto call = package + "." + f.name + "(" + args + ")";
            body += "//export " + f.symbol + "\nfunc " + f.symbol + "(" + params + ")" +
                    (kind == "void"     ? ""
                     : kind == "string" ? " (result *C.char)"
                     : kind == "real"   ? " (result C.double)"
                                        : " (result C.int64_t)") +
                    " {\n\tdefer fwRecover()\n\t";
            if (kind == "void")
                body += fails ? "if err := " + call + "; err != nil {\n\t\tfwFail(err)\n\t}\n"
                              : call + "\n";
            else {
                body += (fails ? "v, err := " : "v := ") + call + "\n";
                if (fails)
                    body += "\tif err != nil {\n\t\tfwFail(err)\n\t\treturn\n\t}\n";
                body += kind == "bool"     ? "\tif v {\n\t\tresult = 1\n\t}\n"
                        : kind == "string" ? "\tresult = C.CString(v)\n"
                        : kind == "real"   ? "\tresult = C.double(v)\n"
                                           : "\tresult = C.int64_t(v)\n";
                body += "\treturn\n";
            }
            body += "}\n";
        }
    }
    return "package main\n\n/*\n#include <stdint.h>\n#include <stdlib.h>\n"
           "void fw_foreign_fail(const char *message);\n*/\nimport \"C\"\n\nimport (\n\t\"fmt\"\n"
           "\t\"unsafe\"\n" + imports + ")\n\n"
           "func fwFail(what any) {\n\tmessage := C.CString(fmt.Sprint(what))\n"
           "\tC.fw_foreign_fail(message)\n\tC.free(unsafe.Pointer(message))\n}\n"
           "// A panic becomes a Flywheel NativeError.\n"
           "func fwRecover() {\n\tif what := recover(); what != nil {\n\t\tfwFail(what)\n\t}\n}\n"
           "func main() {}\n" + body;
}
// The source with its package renamed: `package main` could not be imported.
std::string goPackage(const std::string &source, const std::string &name) {
    size_t p = 0;
    while (p < source.size()) {
        if (std::isspace(static_cast<unsigned char>(source[p])))
            ++p;
        else if (source.compare(p, 2, "//") == 0)
            p = std::min(source.find('\n', p), source.size());
        else if (source.compare(p, 2, "/*") == 0) {
            auto end = source.find("*/", p);
            p = end == std::string::npos ? source.size() : end + 2;
        } else
            break;
    }
    if (source.compare(p, 7, "package") != 0)
        return source; // the Go compiler reports what is wrong
    auto from = source.find_first_not_of(" \t", p + 7);
    if (from == std::string::npos)
        return source;
    auto to = from;
    while (to < source.size() && (std::isalnum(static_cast<unsigned char>(source[to])) || source[to] == '_'))
        ++to;
    return source.substr(0, from) + name + source.substr(to);
}
} // namespace
void buildGo(const std::vector<const ForeignModule *> &modules, bool shared, ForeignBuild &build) {
    if (modules.empty())
        return;
    unixOnly("Go");
    auto shim = goShim(modules);
    std::string all = shim;
    std::vector<std::string> sources;
    for (size_t n = 0; n < modules.size(); ++n) {
        sources.push_back(goPackage(readText(modules[n]->source), "m" + std::to_string(n)));
        all += "|" + modules[n]->source + "|" + sources.back();
    }
    auto directory = fs::path(cacheDirectory("native")) / ("go-" + contentHash(all).substr(0, 16));
    auto library = directory / (shared ? "libshim.so" : "libshim.a");
    build.inputs.push_back(library.string());
    if (!shared)
#ifdef __APPLE__
        for (auto flag : {"-lresolv", "-framework", "CoreFoundation", "-framework", "Security"})
            build.flags.push_back(flag);
#else
        for (auto flag : {"-lpthread", "-lresolv"})
            addOnce(build.flags, flag);
#endif
    if (fs::exists(library))
        return;
    auto go = requireTool({"go"}, "Go");
    // The module's language version is the toolchain's: "go1.27.4" -> "1.27".
    std::string version;
    if (runTool(go, {"env", "GOVERSION"}, version) != 0)
        throw std::runtime_error("cannot run go: " + version);
    auto digits = version.find_first_of("0123456789");
    auto dot = version.find('.', digits);
    auto end = dot;
    while (end != std::string::npos && end + 1 < version.size() &&
           std::isdigit(static_cast<unsigned char>(version[end + 1])))
        ++end;
    if (dot == std::string::npos)
        throw std::runtime_error("cannot tell the version of go from `go env GOVERSION`: " + version);
    auto work = directory / (shared ? "shared" : "static");
    for (size_t n = 0; n < modules.size(); ++n) {
        auto package = work / ("m" + std::to_string(n));
        fs::create_directories(package);
        // //line makes the compiler's messages name the original file.
        write(package / "source.go", "//line " + modules[n]->source + ":1\n" + sources[n]);
    }
    write(work / "go.mod", "module fwgo\n\ngo " + version.substr(digits, end + 1 - digits) + "\n");
    write(work / "shim.go", shim);
    auto partial = library.string() + ".partial";
    std::string output;
    if (runTool(go, {"build", "-C", work.string(), "-buildvcs=false", "-trimpath",
                     shared ? "-buildmode=c-shared" : "-buildmode=c-archive", "-o", partial, "."},
                output) != 0)
        throw std::runtime_error("cannot compile Go source " + sourceList(modules) + ":\n" + output);
    fs::rename(partial, library);
}
// --- JavaScript ------------------------------------------------------------------------------
// For --web only. The module is an ES module that the page imports before main() starts, from a
// data: URL inside the program's own .js file, so nothing about it depends on where the page is
// served. An Emscripten library has one function per exposed export; a function that returns a
// promise suspends the program (Asyncify) until the promise settles.
namespace {
struct JsToken {
    std::string text; // strings keep their quotes; a doc comment is whole
    size_t start, end;
};
// Tokens of JavaScript or TypeScript declarations. Doc comments (/** ... */) are kept.
std::vector<JsToken> jsTokens(const std::string &s) {
    std::vector<JsToken> out;
    std::vector<size_t> templates; // brace depth at which each open ${ ends
    size_t depth = 0;
    auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' ||
               static_cast<unsigned char>(c) >= 0x80;
    };
    // Reads template text from p to the closing ` or to ${; returns the position after it.
    auto templateText = [&](size_t p) {
        while (p < s.size()) {
            if (s[p] == '\\')
                p += 2;
            else if (s[p] == '`')
                return p + 1;
            else if (s.compare(p, 2, "${") == 0) {
                templates.push_back(depth);
                return p + 2;
            } else
                ++p;
        }
        return s.size();
    };
    for (size_t p = 0; p < s.size();) {
        char c = s[p];
        size_t q = p + 1;
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++p;
            continue;
        }
        if (s.compare(p, 2, "//") == 0 || (p == 0 && s.compare(0, 2, "#!") == 0)) {
            p = std::min(s.find('\n', p), s.size());
            continue;
        }
        if (s.compare(p, 2, "/*") == 0) {
            auto end = s.find("*/", p + 2);
            q = end == std::string::npos ? s.size() : end + 2;
            if (s.compare(p, 3, "/**") == 0 && q - p > 4)
                out.push_back({s.substr(p, q - p), p, q});
            p = q;
            continue;
        }
        if (c == '"' || c == '\'') {
            while (q < s.size() && s[q] != c && s[q] != '\n')
                q += s[q] == '\\' ? 2 : 1;
            q = std::min(q + 1, s.size());
        } else if (c == '`') {
            q = templateText(q);
            out.push_back({"``", p, q});
            p = q;
            continue;
        } else if (c == '}' && !templates.empty() && templates.back() == depth) {
            templates.pop_back();
            p = templateText(q);
            continue;
        } else if (word(c)) {
            while (q < s.size() && word(s[q]))
                ++q;
        } else if (c == '/') {
            // A regular expression, unless a value came before, which it would divide.
            static const std::set<std::string> before = {"return", "typeof", "case", "in", "of",
                                                         "do", "else", "void", "delete", "await",
                                                         "yield", "throw", "new", "instanceof"};
            auto last = out.empty() ? std::string() : out.back().text;
            bool value = !last.empty() && !before.count(last) && last.rfind("/**", 0) != 0 &&
                         (word(last.back()) || last == ")" || last == "]" || last == "}" ||
                          last.back() == '"' || last.back() == '\'' || last.back() == '`');
            if (!value) {
                bool set = false;
                while (q < s.size() && s[q] != '\n' && (s[q] != '/' || set)) {
                    if (s[q] == '\\')
                        ++q;
                    else if (s[q] == '[')
                        set = true;
                    else if (s[q] == ']')
                        set = false;
                    ++q;
                }
                q = std::min(q + 1, s.size());
                while (q < s.size() && word(s[q]))
                    ++q;
                out.push_back({"''", p, q});
                p = q;
                continue;
            }
        } else if (s.compare(p, 2, "=>") == 0)
            q = p + 2;
        else if (s.compare(p, 3, "...") == 0)
            q = p + 3;
        if (c == '{')
            ++depth;
        else if (c == '}' && depth)
            --depth;
        out.push_back({s.substr(p, q - p), p, q});
        p = q;
    }
    return out;
}
// "number" -> double; `kind` is how the value converts, with "promise " before what a promise
// resolves to.
std::string jsType(std::string text, bool parameter, std::string &kind) {
    text.erase(std::remove_if(text.begin(), text.end(),
                              [](char c) { return std::isspace(static_cast<unsigned char>(c)); }),
               text.end());
    if (!parameter && text.rfind("Promise<", 0) == 0 && text.back() == '>') {
        auto type = jsType(text.substr(8, text.size() - 9), false, kind);
        if (kind.rfind("promise ", 0) == 0)
            return "";
        kind = "promise " + kind;
        return type;
    }
    if (text == "number") {
        kind = "number";
        return "double";
    }
    if (text == "int" || text == "integer") {
        kind = "integer";
        return "int";
    }
    if (text == "bigint") {
        kind = "bigint";
        return "int";
    }
    if (text == "boolean" || text == "bool") {
        kind = "boolean";
        return "bool";
    }
    if (text == "string") {
        kind = "string";
        return "string";
    }
    if (!parameter && (text.empty() || text == "void" || text == "undefined")) {
        kind = "void";
        return "void";
    }
    return "";
}
struct JsDeclaration {
    std::vector<std::string> names, types; // parameters; a type is "" when it is not known
    std::string result, doc;
    bool usable = true, async = false, resultKnown = false;
};
// @param {number} x, @param {string} [name=default], and @returns {Promise<string>}
void readJsDoc(JsDeclaration &d) {
    d.types.assign(d.names.size(), "");
    auto &doc = d.doc;
    d.resultKnown = !doc.empty();
    for (size_t at = doc.find('@'); at != std::string::npos; at = doc.find('@', at + 1)) {
        size_t p = at + 1;
        while (p < doc.size() && std::isalpha(static_cast<unsigned char>(doc[p])))
            ++p;
        auto tag = doc.substr(at + 1, p - at - 1);
        if (tag != "param" && tag != "arg" && tag != "argument" && tag != "returns" && tag != "return")
            continue;
        p = doc.find_first_not_of(" \t", p);
        if (p == std::string::npos || doc[p] != '{')
            continue;
        size_t open = p;
        for (int depth = 0; p < doc.size(); ++p)
            if (doc[p] == '{')
                ++depth;
            else if (doc[p] == '}' && --depth == 0)
                break;
        if (p >= doc.size())
            break;
        auto type = doc.substr(open + 1, p - open - 1);
        if (tag == "returns" || tag == "return") {
            d.result = type;
            continue;
        }
        p = doc.find_first_not_of(" \t[", p + 1);
        if (p == std::string::npos)
            break;
        auto name = doc.substr(p, doc.find_first_of(" \t\r\n=]*.-", p) - p);
        for (size_t i = 0; i < d.names.size(); ++i)
            if (d.names[i] == name && d.types[i].empty())
                d.types[i] = trim(type);
    }
}
} // namespace
void scanJavaScript(const std::string &source, const std::string &path, ForeignModule &m) {
    // Types come from name.d.ts (name.d.mts) beside the source, else from its JSDoc comments.
    auto typings = fs::path(path).replace_extension(
        fs::path(path).extension() == ".mjs" ? ".d.mts" : ".d.ts");
    bool typed = fs::is_regular_file(typings);
    auto tokens = jsTokens(typed ? readText(typings.string()) : source);
    std::vector<std::string> t;
    for (auto &token : tokens)
        t.push_back(token.text);
    std::map<std::string, JsDeclaration> declared;
    std::vector<std::pair<std::string, std::string>> exported; // name outside, name inside
    // Parameters between `open` and its closing parenthesis.
    auto parameters = [&](JsDeclaration &d, size_t open) {
        auto close = matching(t, open);
        for (auto [a, z] : commaSplit(t, open + 1, std::min(close, t.size()))) {
            while (a < z && t[a].rfind("/**", 0) == 0)
                ++a;
            if (a == z)
                continue; // a trailing comma
            if (t[a] == "..." || t[a] == "{" || t[a] == "[")
                d.usable = false;
            d.names.push_back(t[a]);
            size_t colon = a + 1;
            if (colon < z && t[colon] == "?")
                ++colon;
            d.types.push_back(typed && colon < z && t[colon] == ":" ? join(t, colon + 1, z) : "");
        }
        return close;
    };
    // A TypeScript type from `from` to the end of the statement.
    auto typeUntilEnd = [&](size_t from, size_t &end) {
        int depth = 0;
        for (end = from; end < t.size(); ++end) {
            if (t[end] == "<" || t[end] == "(" || t[end] == "{" || t[end] == "[")
                ++depth;
            else if (t[end] == ">" || t[end] == ")" || t[end] == "}" || t[end] == "]")
                --depth;
            else if (depth == 0 && end > from &&
                     (t[end] == ";" || t[end] == "export" || t[end] == "declare" ||
                      t[end].rfind("/**", 0) == 0))
                break;
        }
        return join(t, from, end);
    };
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == "{" || t[i] == "(" || t[i] == "[") {
            i = matching(t, i);
            continue;
        }
        size_t p = i;
        bool visible = t[p] == "export";
        if (visible)
            ++p;
        if (p < t.size() && t[p] == "declare")
            ++p;
        if (p >= t.size())
            break;
        if (visible && t[p] == "{") {
            auto close = matching(t, p);
            if (close + 1 < t.size() && t[close + 1] == "from" && !typed) {
                i = close + 1; // another module's functions, whose types are not read
                continue;
            }
            for (auto [a, z] : commaSplit(t, p + 1, std::min(close, t.size())))
                if (z - a == 1)
                    exported.emplace_back(t[a], t[a]);
                else if (z - a == 3 && t[a + 1] == "as")
                    exported.emplace_back(t[a + 2], t[a]);
            i = close;
            continue;
        }
        JsDeclaration d;
        if (i > 0 && t[i - 1].rfind("/**", 0) == 0)
            d.doc = t[i - 1];
        bool async = t[p] == "async";
        if (async)
            ++p;
        std::string name;
        size_t end = p;
        if (p + 2 < t.size() && t[p] == "function" && isWord(t[p + 1]) && t[p + 2] == "(") {
            name = t[p + 1];
            end = parameters(d, p + 2);
            if (typed) {
                if (end + 1 < t.size() && t[end + 1] == ":") {
                    d.result = typeUntilEnd(end + 2, end);
                    d.resultKnown = true;
                }
            } else if (end + 1 < t.size() && t[end + 1] == "{")
                end = matching(t, end + 1);
        } else if (p + 3 < t.size() && (t[p] == "const" || t[p] == "let" || t[p] == "var") &&
                   isWord(t[p + 1]) && t[p + 2] == (typed ? ":" : "=")) {
            // export const f = (a, b) => ...; in declarations, export const f: (a: T) => R;
            size_t at = p + 3;
            if (!typed && t[at] == "async") {
                async = true;
                ++at;
            }
            if (!typed && at < t.size() && t[at] == "function")
                ++at;
            if (at < t.size() && t[at] == "(") {
                end = parameters(d, at);
                if (end + 1 < t.size() && (t[end + 1] == "=>" || (!typed && t[end + 1] == "{"))) {
                    name = t[p + 1];
                    if (typed) {
                        d.result = typeUntilEnd(end + 2, end);
                        d.resultKnown = true;
                    }
                }
            } else if (!typed && at + 1 < t.size() && isWord(t[at]) && t[at + 1] == "=>") {
                name = t[p + 1];
                d.names = {t[at]};
                end = at + 1;
            }
        }
        if (name.empty())
            continue;
        d.async = async;
        if (!typed)
            readJsDoc(d);
        if (visible)
            exported.emplace_back(name, name);
        declared.emplace(name, std::move(d));
        i = std::max(i, std::min(end, t.size()) - 1);
    }
    for (auto &[name, inside] : exported) {
        auto found = declared.find(inside);
        if (found == declared.end() || !found->second.usable || !found->second.resultKnown)
            continue;
        auto &d = found->second;
        ForeignFunction f;
        f.name = name;
        std::string kind;
        f.result = jsType(d.result, false, kind);
        if (d.async && kind.rfind("promise ", 0) != 0)
            kind = "promise " + kind;
        f.nativeResult = kind;
        bool ok = !f.result.empty();
        for (auto &type : d.types) {
            std::string paramKind;
            auto fly = jsType(type, true, paramKind);
            ok = ok && !fly.empty();
            f.params.push_back(fly);
            f.nativeParams.push_back(paramKind + "|" + type);
        }
        if (ok)
            m.functions.push_back(std::move(f));
    }
}
namespace {
// A module as a data: URL, with the modules it imports by relative path inside it the same way.
std::string jsDataUrl(const fs::path &path, std::vector<fs::path> &open,
                      std::map<std::string, std::string> &done) {
    auto file = fs::weakly_canonical(path);
    if (auto known = done.find(file.string()); known != done.end())
        return known->second;
    if (std::find(open.begin(), open.end(), file) != open.end())
        throw std::runtime_error("JavaScript modules import each other in a circle at " +
                                 file.string() + "; `import js` cannot load them");
    auto text = readText(file.string());
    std::string type = "application/json";
    if (file.extension() != ".json") {
        type = "text/javascript";
        open.push_back(file);
        std::string out;
        size_t copied = 0;
        auto t = jsTokens(text);
        for (size_t i = 1; i < t.size(); ++i) {
            char quote = t[i].text[0];
            if ((quote != '"' && quote != '\'') || t[i].text.size() < 4)
                continue;
            auto &before = t[i - 1].text;
            bool specifier = before == "from" || before == "import" ||
                             (before == "(" && i > 1 && t[i - 2].text == "import");
            auto name = t[i].text.substr(1, t[i].text.size() - 2);
            if (!specifier || (name.rfind("./", 0) != 0 && name.rfind("../", 0) != 0))
                continue;
            auto target = file.parent_path() / name;
            if (!fs::is_regular_file(target))
                throw std::runtime_error("JavaScript module '" + name + "' not found (imported by " +
                                         file.string() + ")");
            out += text.substr(copied, t[i].start - copied) + '"' + jsDataUrl(target, open, done) + '"';
            copied = t[i].end;
        }
        text = out + text.substr(copied);
        open.pop_back();
    }
    return done[file.string()] = "data:" + type + ";charset=utf-8;base64," + llvm::encodeBase64(text);
}
// Shared by the functions of every imported module.
const char *jsLibrary = R"js(addToLibrary({
  $fwJsCall: (key, name, args) => {
    var module = Module['fwModules'][key];
    if (module.fwFailed) throw module.fwFailed;
    if (typeof module[name] != 'function') throw new Error(name + ' is not a function of the JavaScript module');
    return module[name](...args);
  },
  $fwJsFail__deps: ['$stringToNewUTF8', 'fw_foreign_fail', 'free'],
  $fwJsFail: (error) => {
    var message = '';
    try { message = String((error && error.message) || error); } catch (e) {}
    var text = stringToNewUTF8(message);
    _fw_foreign_fail(text);
    _free(text);
  },
  $fwJsWide: '{ value: 0n }',
  $fwJsResult__deps: ['$stringToNewUTF8'],
  $fwJsResult: (kind, name, value) => {
    var wrong = (what) => new TypeError(name + ' returned ' + (value === null ? 'null' : what || typeof value) + ', not ' + kind);
    if (value && typeof value.then == 'function')
      throw new TypeError(name + ' returned a promise; declare its result as Promise<' + kind + '>');
    switch (kind) {
      case 'number':
        if (typeof value != 'number') throw wrong();
        return value;
      case 'integer':
      case 'bigint':
        if (typeof value == 'number' ? !Number.isInteger(value) : typeof value != 'bigint') throw wrong(typeof value == 'number' ? String(value) : '');
        value = BigInt(value);
        if (BigInt.asIntN(64, value) != value) throw new RangeError(name + ' returned ' + value + ', which does not fit in int');
        return value;
      case 'boolean':
        if (typeof value != 'boolean') throw wrong();
        return value ? 1n : 0n;
      case 'string':
        if (typeof value != 'string') throw wrong();
        return stringToNewUTF8(value);
    }
  },
});
)js";
} // namespace
void javaScriptShim(const std::string &path, ForeignModule &m) {
    std::vector<fs::path> open;
    std::map<std::string, std::string> done;
    auto url = jsDataUrl(path, open, done);
    auto file = fs::path(path).filename().string();
    std::string title;
    for (char c : file)
        title += c == '\'' || c == '\\' ? '_' : c;
    m.script = "(function () {\n"
               "  var modules = Module['fwModules'] = Module['fwModules'] || {};\n"
               "  Module['preRun'] = [].concat(Module['preRun'] || [], function () {\n"
               "    var id = 'import js " + m.key + "';\n"
               "    addRunDependency(id);\n"
               "    fwLog('loading JavaScript module', '" + title + "');\n"
               "    import('" + url + "').then(function (module) {\n"
               "      modules['" + m.key + "'] = module;\n"
               "    }, function (error) {\n"
               "      fwLog('cannot load JavaScript module', '" + title + "', error);\n"
               "      modules['" + m.key + "'] = { fwFailed: new Error('cannot load " + title +
               ": ' + ((error && error.message) || error)) };\n"
               "    }).then(function () { removeRunDependency(id); });\n"
               "  });\n})();\n";
    m.shim = "addToLibrary({\n";
    for (auto &f : m.functions) {
        bool promise = f.nativeResult.rfind("promise ", 0) == 0;
        auto kind = promise ? f.nativeResult.substr(8) : f.nativeResult;
        auto letter = [](const std::string &type) {
            return type == "void" ? 'v' : type == "double" ? 'd' : type == "string" ? 'p' : 'j';
        };
        std::string signature(1, letter(f.result)), params, args;
        for (size_t i = 0; i < f.params.size(); ++i) {
            signature += letter(f.params[i]);
            auto a = "a" + std::to_string(i);
            auto paramKind = kindOf(f, i);
            params += (i ? ", " : "") + a;
            args += (i ? ", " : "") + (paramKind == "string"    ? "UTF8ToString(" + a + ")"
                                       : paramKind == "boolean" ? a + " != 0n"
                                       : paramKind == "integer" ? "Number(" + a + ")"
                                                                : a);
        }
        std::string zero = f.result == "void" ? "" : f.result == "double" || f.result == "string" ? " 0" : " 0n";
        auto call = "fwJsCall('" + m.key + "', '" + f.name + "', args)";
        auto result = "fwJsResult('" + kind + "', '" + f.name + "', " + (promise ? "await " : "") + call + ")";
        m.shim += "  " + f.symbol + "__sig: '" + signature + "',\n  " + f.symbol +
                  "__deps: ['$fwJsCall', '$fwJsFail', '$fwJsResult', '$UTF8ToString'" +
                  (promise ? ", '$Asyncify', '$fwJsWide'" : "") + "],\n  " + f.symbol + ": function(" + params + ") {\n";
        // The arguments are read before anything waits: their memory is the caller's.
        if (promise) {
            // Asyncify calls this again when it resumes, for the result. It also returns the last
            // result while it unwinds, to a caller of any type, so a 64-bit one is kept apart.
            bool wide = zero == " 0n";
            m.shim += "    var args = Asyncify.state == 0 ? [" + args + "] : [];\n    " +
                      (wide || f.result == "void" ? "" : "return ") + "Asyncify.handleAsync(async () => {\n"
                      "      try {\n        " + (wide ? "fwJsWide.value = " : "return ") + result + ";\n"
                      "      } catch (error) {\n        fwJsFail(error);\n        " +
                      (wide ? "fwJsWide.value =" : "return") + zero + ";\n      }\n" +
                      (wide ? "      return 0;\n" : "") + "    });\n" +
                      (wide ? "    return fwJsWide.value;\n" : "");
        }
        else
            m.shim += "    var args = [" + args + "];\n    try {\n      return " + result +
                      ";\n    } catch (error) {\n      fwJsFail(error);\n      return" + zero +
                      ";\n    }\n";
        m.shim += "  },\n";
    }
    m.shim += "});\n";
}
void buildJavaScript(const std::vector<const ForeignModule *> &modules, ForeignBuild &build) {
    if (modules.empty())
        return;
    auto root = fs::path(cacheDirectory("native"));
    auto place = [&](const fs::path &directory, const char *name, const std::string &text) {
        auto file = directory / name;
        if (!fs::exists(file)) {
            fs::create_directories(directory);
            write(file.string() + ".partial", text);
            fs::rename(file.string() + ".partial", file);
        }
        return file.string();
    };
    std::string suspending;
    build.flags.push_back("--js-library=" +
                          place(root / ("web-js-" + contentHash(jsLibrary).substr(0, 16)), "library.js", jsLibrary));
    for (auto *m : modules) {
        auto directory = root / ("web-js-" + m->key);
        build.flags.push_back("--js-library=" + place(directory, "functions.js", m->shim));
        build.flags.push_back("--pre-js=" + place(directory, "load.js", m->script));
        for (auto &f : m->functions)
            if (f.nativeResult.rfind("promise ", 0) == 0)
                suspending += (suspending.empty() ? "" : ",") + f.symbol;
    }
    build.flags.push_back("-sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE=$addRunDependency,$removeRunDependency");
    if (!suspending.empty())
        build.flags.push_back("-sASYNCIFY_IMPORTS=" + suspending);
}
} // namespace fw::native
