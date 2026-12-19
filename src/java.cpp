#include "flywheel/java.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <sstream>

namespace fw {
namespace fs = std::filesystem;
std::string slashes(std::string name) {
    std::replace(name.begin(), name.end(), '.', '/');
    return name;
}
std::string dots(std::string name) {
    std::replace(name.begin(), name.end(), '/', '.');
    return name;
}
std::vector<std::string> javaParameters(const std::string &descriptor) {
    std::vector<std::string> out;
    for (size_t i = 1; i < descriptor.size() && descriptor[i] != ')';) {
        size_t start = i;
        while (descriptor[i] == '[')
            ++i;
        i = descriptor[i] == 'L' ? descriptor.find(';', i) + 1 : i + 1;
        out.push_back(descriptor.substr(start, i - start));
    }
    return out;
}
std::string javaResult(const std::string &descriptor) {
    return descriptor.substr(descriptor.find(')') + 1);
}
std::string javaType(const std::string &d) {
    switch (d[0]) {
    case 'V':
        return "void";
    case 'B':
    case 'S':
    case 'I':
    case 'J':
        return "i64";
    case 'F':
        return "float";
    case 'D':
        return "double";
    case 'Z':
        return "bool";
    case 'C':
        return "char";
    case 'L':
        return d == "Ljava/lang/String;" ? "string" : javaPrefix + dots(d.substr(1, d.size() - 2));
    default: // an array
        return javaPrefix + dots(d);
    }
}
namespace {
std::string trim(const std::string &s) {
    auto a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
// Drops type arguments: "java.util.Map<K, V>" -> "java.util.Map".
std::string erase(const std::string &s) {
    std::string out;
    int depth = 0;
    for (char c : s) {
        if (c == '<')
            ++depth;
        if (!depth)
            out += c;
        if (c == '>')
            --depth;
    }
    return out;
}
} // namespace

std::string JavaClasses::tool() {
#ifdef _WIN32
    const std::string name = "javap.exe";
#else
    const std::string name = "javap";
#endif
    if (auto home = std::getenv("JAVA_HOME"); home && *home) {
        auto path = fs::path(home) / "bin" / name;
        if (fs::exists(path))
            return path.string();
    }
    if (auto found = llvm::sys::findProgramByName("javap"))
        return *found;
    throw std::runtime_error("import java needs a JDK: `javap` is not in JAVA_HOME or on PATH");
}
void JavaClasses::parse(const std::string &text) {
    std::istringstream in(text);
    std::string line, member;
    JavaClass *current = nullptr;
    std::string name;
    while (std::getline(in, line)) {
        line = trim(line);
        if (!line.empty() && line.back() == '{') {
            auto header = erase(line.substr(0, line.size() - 1));
            std::replace(header.begin(), header.end(), ',', ' ');
            std::istringstream words(header);
            std::string word;
            JavaClass c;
            name.clear();
            bool naming = false;
            while (words >> word) {
                if (word == "class" || word == "interface") {
                    c.isInterface = word == "interface";
                    naming = true;
                } else if (word == "abstract")
                    c.isAbstract = true;
                else if (naming) {
                    name = word;
                    naming = false;
                } else if (word == "permits")
                    break;
                else if (!name.empty() && word != "extends" && word != "implements")
                    c.supers.push_back(slashes(word));
            }
            current = &(known[slashes(name)] = std::move(c)).value();
        } else if (current && line.rfind("descriptor: ", 0) == 0) {
            JavaMember m;
            m.owner = slashes(name);
            m.descriptor = line.substr(12);
            m.isField = m.descriptor[0] != '(';
            m.onInterface = current->isInterface;
            auto head = erase(member.substr(0, member.find(m.isField ? ';' : '(')));
            m.isStatic = (" " + head).find(" static ") != std::string::npos;
            m.name = head.substr(head.rfind(' ') + 1);
            if (m.name == name)
                m.name = "<init>";
            current->members.push_back(std::move(m));
        } else
            member = line;
    }
}
void JavaClasses::load(const std::vector<std::string> &names) {
    std::vector<std::string> args = {tool(), "-s", "-public"};
    if (!classpath.empty())
        args.insert(args.end(), {"-classpath", classpath});
    for (auto &name : names) {
        known.emplace(slashes(name), std::nullopt); // until javap describes it
        args.push_back(dots(name));
    }
    llvm::SmallString<128> log;
    if (llvm::sys::fs::createTemporaryFile("flywheel-java", "txt", log))
        throw std::runtime_error("cannot create a temporary file");
    std::vector<llvm::StringRef> refs(args.begin(), args.end());
    std::optional<llvm::StringRef> redirects[] = {std::nullopt, llvm::StringRef(log),
                                                  llvm::StringRef("")};
    std::string error;
    llvm::sys::ExecuteAndWait(args[0], refs, std::nullopt, redirects, 0, 0, &error);
    std::ostringstream text;
    text << std::ifstream(std::string(log), std::ios::binary).rdbuf();
    llvm::sys::fs::remove(log);
    if (!error.empty())
        throw std::runtime_error("cannot run javap: " + error);
    parse(text.str());
}

JavaClasses::JavaClasses(const std::map<std::string, Location> &imported, const std::string &classpath)
    : classpath(classpath) {
    std::vector<std::string> names;
    for (auto &[name, loc] : imported)
        names.push_back(name);
    if (!names.empty())
        load(names);
    for (auto &[name, loc] : imported)
        if (!known.at(slashes(name)))
            throw Error(loc, "Java class '" + name +
                                 "' not found in the JDK or on the classpath (`> classpath` "
                                 "in jar.cw)");
}
const JavaClass *JavaClasses::find(const std::string &internal) {
    if (!known.count(internal))
        load({internal});
    auto &c = known.at(internal);
    return c ? &*c : nullptr;
}
bool JavaClasses::extends(const std::string &name, const std::string &base) {
    if (name == base || base == "java/lang/Object")
        return true;
    auto c = find(name);
    if (!c)
        return false;
    auto supers = c->supers; // find() may move what it returned
    return std::any_of(supers.begin(), supers.end(),
                       [&](auto &s) { return extends(s, base); });
}
// Members named `member` of a class and everything it extends.
void JavaClasses::collect(const std::string &name, const std::string &member, bool field,
                          std::vector<JavaMember> &out) {
    auto found = find(name);
    if (!found)
        return;
    auto c = *found; // find() may move what it returned
    for (auto &m : c.members)
        if (m.name == member && m.isField == field &&
            std::none_of(out.begin(), out.end(), [&](auto &o) {
                return o.descriptor.substr(0, o.descriptor.find(')') + 1) ==
                       m.descriptor.substr(0, m.descriptor.find(')') + 1);
            }))
            out.push_back(m);
    if (member == "<init>")
        return;
    for (auto &s : c.supers)
        collect(s, member, field, out);
    if (c.isInterface && c.supers.empty())
        collect("java/lang/Object", member, field, out);
}
// How well a Flywheel value fits a Java parameter: lower is better, -1 does not fit.
int JavaClasses::fit(const std::string &from, const std::string &to) {
    bool object = to == "Ljava/lang/Object;";
    if (from == "i64")
        return to == "J"                                                ? 0
               : to == "I"                                              ? 1
               : to == "S" || to == "B"                                 ? 2
               : to == "D"                                              ? 3
               : to == "F"                                              ? 4
               : to == "Ljava/lang/Long;" || to == "Ljava/lang/Number;" ? 5
               : object                                                 ? 6
               : to == "Ljava/lang/Integer;"                            ? 7
                                                                        : -1;
    if (from == "float")
        return to == "F" ? 0 : to == "D" ? 1 : to == "Ljava/lang/Float;" ? 5 : object ? 6 : -1;
    if (from == "double")
        return to == "D"                                                  ? 0
               : to == "F"                                                ? 2
               : to == "Ljava/lang/Double;" || to == "Ljava/lang/Number;" ? 5
               : object                                                   ? 6
                                                                          : -1;
    if (from == "bool")
        return to == "Z" ? 0 : to == "Ljava/lang/Boolean;" ? 5 : object ? 6 : -1;
    if (from == "char")
        return to == "C" ? 0 : to == "I" ? 2 : to == "Ljava/lang/Character;" ? 5 : object ? 6 : -1;
    if (from == "null")
        return to[0] == 'L' || to[0] == '[' ? 1 : -1;
    if (from == "string")
        return to == "Ljava/lang/String;" ? 0 : to == "Ljava/lang/CharSequence;" ? 1 : object ? 2 : -1;
    if (from.rfind(javaPrefix + "[", 0) == 0)
        return slashes(from.substr(javaPrefix.size())) == to ? 0 : object ? 2 : -1;
    if (from.rfind(javaPrefix, 0) != 0 || to[0] != 'L')
        return -1;
    auto name = slashes(from.substr(javaPrefix.size())), target = to.substr(1, to.size() - 2);
    return name == target ? 0 : object ? 2 : extends(name, target) ? 1 : -1;
}
namespace {
std::string shownType(const std::string &name) {
    auto shown = name;
    for (size_t at = 0; (at = shown.find(javaPrefix)) != std::string::npos;)
        shown.erase(at, javaPrefix.size());
    for (size_t at = 0; (at = shown.find("i64")) != std::string::npos;)
        shown.replace(at, 3, "int");
    return shown;
}
} // namespace
JavaMember JavaClasses::choose(const Location &loc, const std::string &internal,
                               const std::string &name, const std::vector<std::string> &arguments,
                               bool object) {
    auto c = find(internal);
    if (!c)
        throw Error(loc, "Java class '" + dots(internal) + "' not found");
    bool constructs = name == "<init>";
    auto what = constructs ? dots(internal) : dots(internal) + "." + name;
    if (constructs && (c->isAbstract || c->isInterface))
        throw Error(loc, "Java class '" + dots(internal) + "' is abstract");
    std::vector<JavaMember> members;
    collect(internal, name, false, members);
    std::vector<const JavaMember *> best;
    int bestScore = 0;
    bool named = false, other = false;
    std::string choices;
    for (auto &m : members) {
        if (!constructs && m.isStatic == object) {
            other = true;
            continue;
        }
        named = true;
        choices += "\n  " + what + m.descriptor.substr(0, m.descriptor.find(')') + 1);
        auto parameters = javaParameters(m.descriptor);
        if (parameters.size() != arguments.size())
            continue;
        int score = 0;
        for (size_t i = 0; i < parameters.size() && score >= 0; ++i) {
            int f = fit(arguments[i], parameters[i]);
            score = f < 0 ? -1 : score + f;
        }
        if (score < 0 || (!best.empty() && score > bestScore))
            continue;
        if (best.empty() || score < bestScore)
            best.clear();
        bestScore = score;
        best.push_back(&m);
    }
    if (!named && other)
        throw Error(loc, object ? what + " is static; call it on the class"
                                : what + " is an instance method; call it on an object");
    if (!named)
        throw Error(loc, constructs ? "Java class '" + what + "' has no public constructor"
                                    : "Java class '" + dots(internal) + "' has no public " +
                                          (object ? "" : "static ") + "method '" + name + "'");
    if (best.size() > 1) {
        // As in Java, the overload whose parameters are all at least as specific wins.
        for (auto m : best) {
            auto mine = javaParameters(m->descriptor);
            if (std::all_of(best.begin(), best.end(), [&](auto o) {
                    auto theirs = javaParameters(o->descriptor);
                    for (size_t i = 0; i < mine.size(); ++i)
                        if (mine[i] != theirs[i] && fit(javaType(mine[i]), theirs[i]) < 0)
                            return false;
                    return true;
                })) {
                best = {m};
                break;
            }
        }
    }
    if (best.size() != 1) {
        std::string given;
        for (auto &a : arguments)
            given += (given.empty() ? "" : ", ") + shownType(a);
        throw Error(loc, (best.empty() ? "no " : "more than one ") + what + " fits (" + given +
                             "); there is:" + choices);
    }
    auto chosen = *best[0];
    if (!chosen.isStatic && !constructs && !c->isInterface && chosen.owner != "java/lang/Object" &&
        !chosen.onInterface)
        chosen.owner = internal;
    return chosen;
}
JavaMember JavaClasses::field(const Location &loc, const std::string &internal,
                              const std::string &name, bool object) {
    std::vector<JavaMember> members;
    collect(internal, name, true, members);
    for (auto &m : members)
        if (m.isStatic != object)
            return m;
    throw Error(loc, "Java class '" + dots(internal) + "' has no public " +
                         (object ? "" : "static ") + "field '" + name + "'");
}
} // namespace fw
