// flywheel --jar: a small second backend that writes Java bytecode (experimental).
//
// The native compiler types and emits LLVM IR in one pass, so nothing typed can be shared. This
// file has its own pipeline, for a subset of the language:
//
//   Typer       checks the merged Program and builds a typed tree (Node, Step)
//   Code        one method's bytecode: instructions, labels, stack depth, line numbers
//   Emitter     walks the typed tree into Code
//   ClassFile   the constant pool and the class file around the methods
//   writeJar    the zip (stored entries), with fabric.mod.json and the class
//
// The whole program becomes one class implementing net.fabricmc.api.ModInitializer: top-level
// statements are onInitialize(), functions are public static methods, and top-level variables are
// static fields. Java classes named by `import java a.b.C` are described by the JDK's javap.
#include "flywheel/jvm.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <optional>
#include <sstream>

namespace fw {
namespace {
namespace fs = std::filesystem;
const std::string javaPrefix = "$java$";
[[noreturn]] void unsupported(Location loc, const std::string &construct) {
    throw Error(loc, construct + " is not supported with --jar yet");
}
std::string slashes(std::string name) {
    std::replace(name.begin(), name.end(), '.', '/');
    return name;
}
std::string dots(std::string name) {
    std::replace(name.begin(), name.end(), '/', '.');
    return name;
}
std::string trim(const std::string &s) {
    auto a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
// Source names without the module loader's prefix: "$m1$greet" is `greet`.
std::string plainName(const std::string &name) {
    if (name.rfind("$m", 0) == 0)
        if (auto end = name.find('$', 2); end != std::string::npos)
            return name.substr(end + 1);
    return name;
}
bool fromLibrary(const Location &loc) {
    return fs::path(loc.file).generic_string().rfind("/<flywheel>/", 0) == 0;
}

// Types ------------------------------------------------------------------------------------------
struct Type {
    // Object is a Java class other than String. Other is a Java type Flywheel has no counterpart
    // for (an array, say): such a result can be dropped but not used.
    enum Kind { Void, Int, Float, Double, Bool, String, Object, Other } kind = Void;
    std::string name = {}; // Object: the internal class name (java/util/List); Other: the descriptor
    bool operator==(const Type &) const = default;
    bool number() const {
        return kind == Int || kind == Float || kind == Double;
    }
    int slots() const {
        if (kind == Other)
            return name == "J" || name == "D" ? 2 : 1;
        return kind == Void ? 0 : kind == Int || kind == Double ? 2 : 1;
    }
    std::string descriptor() const {
        switch (kind) {
        case Void:
            return "V";
        case Int:
            return "J";
        case Float:
            return "F";
        case Double:
            return "D";
        case Bool:
            return "Z";
        case String:
            return "Ljava/lang/String;";
        case Object:
            return "L" + name + ";";
        case Other:
            break;
        }
        return name;
    }
    std::string text() const {
        static const char *names[] = {"void", "int", "float", "double", "bool", "string"};
        return kind < Object ? names[kind] : dots(name);
    }
};
const Type Void{Type::Void}, Int{Type::Int}, Float{Type::Float}, Double{Type::Double},
    Bool{Type::Bool}, String{Type::String};
Type fromDescriptor(const std::string &d) {
    switch (d[0]) {
    case 'V':
        return Void;
    case 'B':
    case 'S':
    case 'I':
    case 'J':
        return Int;
    case 'F':
        return Float;
    case 'D':
        return Double;
    case 'Z':
        return Bool;
    case 'C':
        return String;
    case 'L':
        if (d == "Ljava/lang/String;")
            return String;
        return {Type::Object, d.substr(1, d.size() - 2)};
    default:
        return {Type::Other, d};
    }
}
// "(JLjava/lang/String;)V" -> J, Ljava/lang/String;
std::vector<std::string> parameters(const std::string &descriptor) {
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
std::string resultOf(const std::string &descriptor) {
    return descriptor.substr(descriptor.find(')') + 1);
}

// Java classes, described by javap ---------------------------------------------------------------
struct JavaMethod {
    std::string name, descriptor; // a constructor is named <init>
    bool isStatic = false;
};
struct JavaClass {
    bool isInterface = false, isAbstract = false;
    std::vector<std::string> supers; // internal names
    std::vector<JavaMethod> methods;
};
class JavaClasses {
    std::string classpath;
    std::map<std::string, std::optional<JavaClass>> known; // by internal name
    static std::string tool() {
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
    // Drops type arguments: "java.util.Map<K, V>" -> "java.util.Map".
    static std::string erase(const std::string &s) {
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
    void parse(const std::string &text) {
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
                    } else if (!name.empty() && word != "extends" && word != "implements" &&
                               word != "permits")
                        c.supers.push_back(slashes(word));
                }
                current = &(known[slashes(name)] = std::move(c)).value();
            } else if (current && line.rfind("descriptor: (", 0) == 0) {
                auto head = member.substr(0, member.find('('));
                JavaMethod m;
                m.isStatic = (" " + head).find(" static ") != std::string::npos;
                m.name = head.substr(head.rfind(' ') + 1);
                if (m.name == name)
                    m.name = "<init>";
                m.descriptor = line.substr(12);
                current->methods.push_back(std::move(m));
            } else
                member = line;
        }
    }
    void load(const std::vector<std::string> &names) {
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

  public:
    JavaClasses(const std::map<std::string, Location> &imported, const std::string &classpath)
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
    const JavaClass *find(const std::string &internal) {
        if (!known.count(internal))
            load({internal});
        auto &c = known.at(internal);
        return c ? &*c : nullptr;
    }
    bool extends(const std::string &name, const std::string &base) {
        if (name == base || base == "java/lang/Object")
            return true;
        auto c = find(name);
        if (!c)
            return false;
        auto supers = c->supers; // find() may move what it returned
        return std::any_of(supers.begin(), supers.end(),
                           [&](auto &s) { return extends(s, base); });
    }
};

// The typed tree ---------------------------------------------------------------------------------
enum class Op {
    Int, Real, Bool, Text, // constants
    Local, Field,          // reads
    Add, Subtract, Multiply, Divide, IntDivide, Remainder, Power, Negate,
    Compare, Chain, And, Or, Not, Choose,
    Cast,    // to `type`, or to the Java parameter descriptor in `descriptor`
    Concat,  // the text of every argument, joined
    Call,    // a function of the program
    Static, New // a Java method or constructor
};
struct Node;
using NP = std::unique_ptr<Node>;
struct Node {
    Op op;
    Type type;
    Location loc;
    std::vector<NP> args;
    int64_t integer = 0;
    double real = 0;
    int slot = 0;
    std::string text;              // Text, Compare's operator, Field/Call/Static's name
    std::string owner, descriptor; // Java calls
    std::vector<std::string> operators; // Chain
    std::vector<int> slots;             // Chain: where each middle operand is kept
};
struct Step {
    enum Kind { Evaluate, SetLocal, SetField, If, While, Range, Return, Break, Continue } kind;
    Location loc;
    NP value = {}, to = {}; // Range: from `value` to `to`
    int slot = 0, counter = 0;
    bool inclusive = false;
    std::string field = {};
    std::vector<Step> body = {}, other = {};
};
struct Method {
    const Function *source = nullptr;
    std::string name;
    std::vector<Type> params;
    Type result;
    std::vector<Step> body;
    int slots = 0;
    enum { Waiting, Checking, Done } state = Waiting;
    bool resultKnown = false;
};
struct Variable {
    Type type;
    std::string name; // the field
    int slot = 0;
    bool constant = false, known = false;
};

class Typer {
    Program &program;
    JavaClasses &java;
    std::map<std::string, const Function *> functions;
    Method *current = nullptr; // null while checking default arguments
    std::vector<std::map<std::string, Variable>> scopes;
    int loops = 0;

    static NP make(Op op, Type type, Location loc) {
        auto n = std::make_unique<Node>();
        n->op = op;
        n->type = std::move(type);
        n->loc = std::move(loc);
        return n;
    }
    static NP text(const std::string &s, Location loc) {
        auto n = make(Op::Text, String, std::move(loc));
        n->text = s;
        return n;
    }
    static NP cast(NP value, Type type) {
        auto n = make(Op::Cast, std::move(type), value->loc);
        n->args.push_back(std::move(value));
        return n;
    }
    Type type(const std::string &name, Location loc) {
        static const std::map<std::string, Type> types = {
            {"void", Void}, {"int", Int}, {"float", Float}, {"double", Double}, {"bool", Bool},
            {"string", String}};
        if (auto it = types.find(name); it != types.end())
            return it->second;
        if (name.rfind(javaPrefix, 0) == 0 && name.find_first_of("<[?") == std::string::npos) {
            auto c = slashes(name.substr(javaPrefix.size()));
            return c == "java/lang/String" ? String : Type{Type::Object, c};
        }
        auto shown = name.rfind(javaPrefix, 0) == 0 ? name.substr(javaPrefix.size()) : plainName(name);
        unsupported(loc, "the type '" + shown + "'");
    }
    int reserve(const Type &t) {
        int slot = current->slots;
        current->slots += t.slots();
        return slot;
    }
    Variable *lookup(const std::string &name) {
        for (size_t i = scopes.size(); i-- > 0;)
            if (auto it = scopes[i].find(name); it != scopes[i].end())
                return &it->second;
        auto it = globals.find(name);
        return it == globals.end() ? nullptr : &it->second;
    }
    // The value of a constant integer expression, which may become a float or double.
    static std::optional<int64_t> constant(const Node &n) {
        if (n.op == Op::Int)
            return n.integer;
        std::vector<int64_t> v;
        for (auto &a : n.args) {
            auto c = n.type == Int ? constant(*a) : std::nullopt;
            if (!c || std::abs(*c) > (int64_t{1} << 31)) // far from any overflow below
                return std::nullopt;
            v.push_back(*c);
        }
        switch (n.op) {
        case Op::Negate:
            return -v[0];
        case Op::Add:
            return v[0] + v[1];
        case Op::Subtract:
            return v[0] - v[1];
        case Op::Multiply:
            return v[0] * v[1];
        default:
            return std::nullopt;
        }
    }
    static bool widens(const Node &n, const Type &to) {
        if (n.type == Float && to == Double)
            return true;
        if (to != Float && to != Double)
            return false;
        auto c = constant(n);
        int bits = to == Float ? 24 : 53;
        return c && std::abs(*c) <= (int64_t{1} << bits);
    }
    NP coerce(NP n, const Type &to) {
        if (n->type == to)
            return n;
        if (widens(*n, to))
            return cast(std::move(n), to);
        if (n->type.kind == Type::Object && to.kind == Type::Object &&
            java.extends(n->type.name, to.name))
            return n;
        if (n->type.number() && to.number())
            throw Error(n->loc, "cannot implicitly convert " + n->type.text() + " to " + to.text() +
                                    "; use an explicit checked cast");
        throw Error(n->loc, "cannot convert " + n->type.text() + " to " + to.text());
    }
    // Brings two numbers to a common type, or reports that they have none.
    void balance(NP &a, NP &b, Location loc, const std::string &op) {
        if (!a->type.number() || !b->type.number())
            throw Error(loc, "operator '" + op + "' requires compatible numeric operands");
        if (a->type == b->type)
            return;
        if (widens(*a, b->type))
            a = cast(std::move(a), b->type);
        else if (widens(*b, a->type))
            b = cast(std::move(b), a->type);
        else
            throw Error(loc, "no lossless common numeric type; use an explicit cast");
    }
    void comparable(NP &a, NP &b, const std::string &op, Location loc) {
        bool equality = op == "==" || op == "!=";
        if (op != "<" && op != "<=" && op != ">" && op != ">=" && !equality)
            unsupported(loc, "the operator '" + op + "'");
        if (!equality && a->type == String && b->type == String)
            unsupported(loc, "ordering strings with '" + op + "'");
        if (equality && (a->type == b->type ||
                         (a->type.kind == Type::Object && b->type.kind == Type::Object)))
            return;
        balance(a, b, loc, op);
    }
    NP binary(const std::string &op, NP a, NP b, Location loc) {
        if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
            comparable(a, b, op, loc);
            auto n = make(Op::Compare, Bool, loc);
            n->text = op;
            n->args.push_back(std::move(a));
            n->args.push_back(std::move(b));
            return n;
        }
        static const std::map<std::string, Op> operations = {
            {"+", Op::Add},        {"-", Op::Subtract},   {"*", Op::Multiply}, {"/", Op::Divide},
            {"//", Op::IntDivide}, {"%", Op::Remainder}, {"**", Op::Power}};
        auto it = operations.find(op);
        if (it == operations.end())
            unsupported(loc, op == "??" ? "'otherwise'"
                             : op == ".." || op == "..<"
                                 ? "a range outside 'for'"
                                 : "the operator '" + op + "'");
        if (op == "+" && a->type == String && b->type == String) {
            auto n = make(Op::Concat, String, loc);
            n->args.push_back(std::move(a));
            n->args.push_back(std::move(b));
            return n;
        }
        if (op == "*" && (a->type == String || b->type == String))
            unsupported(loc, "repeating a string with '*'");
        if (a->type.number() && b->type.number() && op == "**" &&
            (a->type != Int || b->type != Int)) {
            a = a->type == Double ? std::move(a) : cast(std::move(a), Double);
            b = b->type == Double ? std::move(b) : cast(std::move(b), Double);
        }
        balance(a, b, loc, op);
        auto result = a->type;
        if (op == "/" && result == Int) {
            a = cast(std::move(a), Double);
            b = cast(std::move(b), Double);
            result = Double;
        }
        if (op == "//") {
            result = Int;
            if (a->type == Float) {
                a = cast(std::move(a), Double);
                b = cast(std::move(b), Double);
            }
        }
        auto n = make(it->second, result, loc);
        n->args.push_back(std::move(a));
        n->args.push_back(std::move(b));
        return n;
    }

    // Calls --------------------------------------------------------------------------------------
    // How well a Flywheel value fits a Java parameter: lower is better, -1 does not fit.
    int fit(const Type &from, const std::string &to) {
        if (from.descriptor() == to)
            return 0;
        bool object = to == "Ljava/lang/Object;";
        switch (from.kind) {
        case Type::Int:
            return to == "I"                                                  ? 1
                   : to == "D"                                                ? 3
                   : to == "F"                                                ? 4
                   : to == "Ljava/lang/Long;" || to == "Ljava/lang/Number;"   ? 5
                   : object                                                   ? 6
                                                                              : -1;
        case Type::Float:
            return to == "D" ? 1 : to == "Ljava/lang/Float;" ? 5 : object ? 6 : -1;
        case Type::Double:
            return to == "F"                                                  ? 2
                   : to == "Ljava/lang/Double;" || to == "Ljava/lang/Number;" ? 5
                   : object                                                   ? 6
                                                                              : -1;
        case Type::Bool:
            return to == "Ljava/lang/Boolean;" ? 5 : object ? 6 : -1;
        case Type::String:
            return to == "Ljava/lang/CharSequence;" ? 1 : object ? 2 : -1;
        case Type::Object:
            if (to[0] != 'L')
                return -1;
            return object ? 2 : java.extends(from.name, to.substr(1, to.size() - 2)) ? 1 : -1;
        default:
            return -1;
        }
    }
    NP javaCall(const Expr &e, const std::string &internal, const std::string &name,
                std::vector<NP> args) {
        auto c = java.find(internal);
        if (!c)
            throw Error(e.loc, "Java class '" + dots(internal) + "' not found");
        bool constructs = name == "<init>";
        auto what = constructs ? dots(internal) : dots(internal) + "." + name;
        if (constructs && (c->isAbstract || c->isInterface))
            throw Error(e.loc, "Java class '" + dots(internal) + "' is abstract");
        if (!constructs && c->isInterface)
            unsupported(e.loc, "calling a static method of the Java interface " + dots(internal));
        std::vector<const JavaMethod *> best;
        auto methods = c->methods;
        int bestScore = 0;
        bool named = false, instance = false;
        std::string choices;
        for (auto &m : methods) {
            if (m.name != name)
                continue;
            if (!constructs && !m.isStatic) {
                instance = true;
                continue;
            }
            named = true;
            choices += "\n  " + what + m.descriptor.substr(0, m.descriptor.find(')') + 1);
            auto params = parameters(m.descriptor);
            if (params.size() != args.size())
                continue;
            int score = 0;
            for (size_t i = 0; i < params.size() && score >= 0; ++i) {
                int f = fit(args[i]->type, params[i]);
                score = f < 0 ? -1 : score + f;
            }
            if (score < 0 || (!best.empty() && score > bestScore))
                continue;
            if (score < bestScore)
                best.clear();
            bestScore = score;
            best.push_back(&m);
        }
        if (!named && instance)
            unsupported(e.loc, "calling the instance method " + what);
        if (!named)
            throw Error(e.loc, constructs ? "Java class '" + what + "' has no public constructor"
                                          : "Java class '" + dots(internal) +
                                                "' has no public static method '" + name + "'");
        if (best.size() != 1) {
            std::string given;
            for (auto &a : args)
                given += (given.empty() ? "" : ", ") + a->type.text();
            throw Error(e.loc, (best.empty() ? "no " : "more than one ") + what + " fits (" + given +
                                   "); there is:" + choices);
        }
        auto &descriptor = best[0]->descriptor;
        auto n = make(constructs ? Op::New : Op::Static,
                      constructs ? Type{Type::Object, internal}
                                 : fromDescriptor(resultOf(descriptor)),
                      e.loc);
        n->owner = internal;
        n->text = name;
        n->descriptor = descriptor;
        auto params = parameters(descriptor);
        for (size_t i = 0; i < args.size(); ++i) {
            if (args[i]->type.descriptor() != params[i] && args[i]->type.kind <= Type::Bool) {
                auto passed = cast(std::move(args[i]), fromDescriptor(params[i]));
                passed->descriptor = params[i];
                args[i] = std::move(passed);
            }
            n->args.push_back(std::move(args[i]));
        }
        return n;
    }
    NP programCall(const Expr &e, const Function &f, size_t first) {
        if (fromLibrary(f.loc))
            unsupported(e.loc, "the library function '" + plainName(f.name) + "'");
        auto &m = method(f);
        if (!m.resultKnown) {
            if (m.state == Method::Checking)
                throw Error(e.loc, "recursive function '" + plainName(f.name) +
                                       "' needs a result type (returns T)");
            check(m);
        }
        auto n = make(Op::Call, m.result, e.loc);
        n->text = f.name;
        std::vector<const Expr *> given(f.params.size());
        for (size_t i = first; i < e.args.size(); ++i) {
            auto *a = e.args[i].get();
            size_t at = i - first;
            if (a->kind == "named") {
                for (at = 0; at < f.params.size() && f.params[at].name != a->text;)
                    ++at;
                if (at == f.params.size())
                    throw Error(a->loc, "'" + plainName(f.name) + "' has no parameter '" + a->text + "'");
                if (given[at])
                    throw Error(a->loc, "parameter '" + a->text + "' is given twice");
                a = a->args[0].get();
            } else if (at >= f.params.size())
                throw Error(a->loc, "'" + plainName(f.name) + "' takes " +
                                        std::to_string(f.params.size()) + " argument(s)");
            given[at] = a;
        }
        for (size_t i = 0; i < f.params.size(); ++i) {
            if (given[i]) {
                n->args.push_back(coerce(value(*given[i]), m.params[i]));
                continue;
            }
            if (!f.params[i].value)
                throw Error(e.loc, "'" + plainName(f.name) + "' needs an argument for '" +
                                       f.params[i].name + "'");
            auto hidden = std::move(scopes); // defaults see the module only
            scopes.clear();
            n->args.push_back(coerce(value(*f.params[i].value), m.params[i]));
            scopes = std::move(hidden);
        }
        return n;
    }
    NP convert(const Expr &e, const std::string &name) {
        if (e.args.size() != 2)
            throw Error(e.loc, name + " expects one value");
        auto v = value(*e.args[1]);
        if (name == "string") {
            auto n = make(Op::Concat, String, e.loc);
            n->args.push_back(std::move(v));
            return n;
        }
        auto to = type(name, e.loc);
        if (v->type == to)
            return v;
        if (!v->type.number() || !to.number())
            unsupported(e.loc, "casting " + v->type.text() + " to " + name);
        auto n = cast(std::move(v), to);
        n->loc = e.loc;
        return n;
    }
    NP print(const Expr &e) {
        if (e.args.size() < 2)
            throw Error(e.loc, "print expects at least one value");
        auto line = make(Op::Concat, String, e.loc);
        for (size_t i = 1; i < e.args.size(); ++i) {
            if (i > 1)
                line->args.push_back(text(" ", e.loc));
            line->args.push_back(value(*e.args[i]));
        }
        auto n = make(Op::Call, Void, e.loc);
        n->text = "print";
        n->args.push_back(std::move(line));
        return n;
    }
    // `e` is the call (its first argument the callee), or a bare callee that is a statement.
    NP call(const Expr &e) {
        auto &callee = e.kind == "call" ? *e.args[0] : e;
        size_t first = e.kind == "call" ? 1 : 0;
        auto count = e.kind == "call" ? e.args.size() : 0;
        auto javaArguments = [&] {
            std::vector<NP> out;
            for (size_t i = first; i < count; ++i) {
                if (e.args[i]->kind == "named")
                    unsupported(e.args[i]->loc, "a named argument of a Java method");
                out.push_back(value(*e.args[i]));
            }
            return out;
        };
        auto isJava = [](const Expr &x) {
            return x.kind == "name" && x.text.rfind(javaPrefix, 0) == 0;
        };
        if (callee.kind == "member") {
            auto &receiver = *callee.args[0];
            if (isJava(receiver))
                return javaCall(callee, slashes(receiver.text.substr(javaPrefix.size())), callee.text,
                                javaArguments());
            rejectNative(receiver);
            auto v = value(receiver);
            unsupported(callee.loc, v->type.kind == Type::Object
                                        ? "calling a method of a Java object ('" + callee.text + "')"
                                        : "the method '" + callee.text + "'");
        }
        if (callee.kind != "name")
            unsupported(callee.loc, "calling a value");
        if (isJava(callee))
            return javaCall(callee, slashes(callee.text.substr(javaPrefix.size())), "<init>",
                            javaArguments());
        auto &name = callee.text;
        if (lookup(name))
            unsupported(callee.loc, "calling a variable");
        if (auto f = functions.find(name); f != functions.end()) {
            static const Expr none;
            if (e.kind == "call")
                return programCall(e, *f->second, 1);
            auto n = std::make_unique<Expr>();
            n->kind = "call";
            n->loc = e.loc;
            return programCall(*n, *f->second, 0);
        }
        if (name == "print")
            return print(callee.loc.line && e.kind == "call" ? e : callee);
        if (name == "int" || name == "float" || name == "double" || name == "string" || name == "bool")
            return convert(e, name);
        static const std::set<std::string> builtins = {"input", "typeof", "range", "array", "map",
                                                       "set", "tuple", "char", "Error", "weak"};
        if (builtins.count(name.substr(0, name.find('<'))))
            unsupported(callee.loc, "'" + name + "'");
        if (name.find('<') != std::string::npos)
            unsupported(callee.loc, "a generic call");
        throw Error(callee.loc, "undeclared function '" + plainName(name) + "'");
    }
    void rejectNative(const Expr &e) {
        if (e.kind == "name" && e.text.rfind("$native$", 0) == 0)
            unsupported(e.loc, "the module '" + e.text.substr(8) + "'");
    }

    // Expressions --------------------------------------------------------------------------------
    NP value(const Expr &e) {
        auto n = expression(e);
        if (n->type == Void)
            throw Error(e.loc, "this call returns no value");
        if (n->type.kind == Type::Other)
            unsupported(e.loc, "a Java value of type " + n->type.text());
        return n;
    }
    NP condition(const Expr &e, const std::string &what) {
        auto n = value(e);
        if (n->type != Bool)
            throw Error(e.loc, what + " (no implicit truthiness)");
        return n;
    }
    NP expression(const Expr &e) {
        auto &k = e.kind;
        if (k == "int" || (k == "unary" && e.text == "-" && e.args[0]->kind == "int")) {
            auto digits = (k == "int" ? "" : "-") + (k == "int" ? e : *e.args[0]).text;
            auto n = make(Op::Int, Int, e.loc);
            auto end = digits.data() + digits.size();
            if (auto r = std::from_chars(digits.data(), end, n->integer);
                r.ec != std::errc() || r.ptr != end)
                unsupported(e.loc, "an integer outside the signed 64-bit range");
            return n;
        }
        if (k == "real") {
            auto n = make(Op::Real, Double, e.loc);
            n->real = std::strtod(e.text.c_str(), nullptr);
            if (!std::isfinite(n->real))
                throw Error(e.loc, "floating literal out of range");
            return n;
        }
        if (k == "bool") {
            auto n = make(Op::Bool, Bool, e.loc);
            n->integer = e.text == "true";
            return n;
        }
        if (k == "string")
            return text(e.text, e.loc);
        if (k == "interpolate") {
            auto n = make(Op::Concat, String, e.loc);
            for (auto &a : e.args)
                n->args.push_back(value(*a));
            return n;
        }
        if (k == "name") {
            rejectNative(e);
            if (auto v = lookup(e.text)) {
                if (!v->known)
                    throw Error(e.loc, "'" + plainName(e.text) +
                                           "' is used before its declaration gives it a type; "
                                           "declare the type (int x = ...)");
                auto n = make(v->name.empty() ? Op::Local : Op::Field, v->type, e.loc);
                n->slot = v->slot;
                n->text = v->name;
                return n;
            }
            if (functions.count(e.text))
                unsupported(e.loc, "using the function '" + plainName(e.text) + "' as a value");
            if (e.text.rfind(javaPrefix, 0) == 0)
                unsupported(e.loc, "using the Java class " + e.text.substr(javaPrefix.size()) +
                                       " as a value");
            if (e.text.rfind("__", 0) == 0 && e.text.size() > 4)
                unsupported(e.loc, "'" + e.text + "'");
            throw Error(e.loc, "undeclared identifier '" + plainName(e.text) +
                                   "'; declarations require var, const, or a type");
        }
        if (k == "call")
            return call(e);
        if (k == "member") {
            auto &receiver = *e.args[0];
            if (receiver.kind == "name" && receiver.text.rfind(javaPrefix, 0) == 0)
                unsupported(e.loc, "reading the Java field '" + e.text + "'");
            rejectNative(receiver);
            value(receiver);
            unsupported(e.loc, "the member '" + e.text + "'");
        }
        if (k == "unary") {
            if (e.text == "not") {
                auto n = make(Op::Not, Bool, e.loc);
                n->args.push_back(condition(*e.args[0], "'not' requires bool"));
                return n;
            }
            auto v = value(*e.args[0]);
            if (!v->type.number())
                throw Error(e.loc, "unary operator requires a number");
            if (e.text == "+")
                return v;
            auto n = make(Op::Negate, v->type, e.loc);
            n->args.push_back(std::move(v));
            return n;
        }
        if (k == "binary" && (e.text == "and" || e.text == "or")) {
            auto n = make(e.text == "and" ? Op::And : Op::Or, Bool, e.loc);
            for (auto &a : e.args)
                n->args.push_back(condition(*a, "'" + e.text + "' requires bool"));
            return n;
        }
        if (k == "binary") {
            auto a = value(*e.args[0]);
            auto b = value(*e.args[1]);
            return binary(e.text, std::move(a), std::move(b), e.loc);
        }
        if (k == "chain")
            return chain(e);
        if (k == "ternary") {
            auto n = make(Op::Choose, Void, e.loc);
            n->args.push_back(condition(*e.args[0], "the condition must be bool"));
            auto a = value(*e.args[1]), b = value(*e.args[2]);
            if (a->type != b->type) {
                if (widens(*a, b->type))
                    a = cast(std::move(a), b->type);
                else if (widens(*b, a->type))
                    b = cast(std::move(b), a->type);
                else
                    throw Error(e.loc, "the branches of 'x if condition else y' have different "
                                       "types, " + a->type.text() + " and " + b->type.text());
            }
            n->type = a->type;
            n->args.push_back(std::move(a));
            n->args.push_back(std::move(b));
            return n;
        }
        static const std::map<std::string, std::string> constructs = {
            {"char", "a character literal"}, {"null", "null"},          {"lambda", "a lambda"},
            {"array", "an array"},           {"map", "a map"},          {"set", "a set"},
            {"index", "indexing"},           {"slice", "a slice"},      {"unitlit", "a unit literal"},
            {"format", "a format spec"},     {"json", "a JSON literal"}, {"element", "markup"},
            {"fragment", "markup"},          {"inst", "'this'"}};
        auto it = constructs.find(k);
        unsupported(e.loc, it == constructs.end() ? "'" + k + "'" : it->second);
    }
    // a < b <= c evaluates b once: middle operands are kept in local slots.
    NP chain(const Expr &e) {
        auto n = make(Op::Chain, Bool, e.loc);
        n->operators = e.names;
        for (auto &a : e.args)
            n->args.push_back(value(*a));
        // All operands take one common type, so each is stored and compared as that type.
        auto widest = n->args[0]->type;
        for (auto &a : n->args)
            if (a->type == Double || (a->type == Float && widest == Int))
                widest = a->type;
        for (size_t i = 0; i < n->args.size(); ++i) {
            auto &a = n->args[i];
            if (a->type != widest && widens(*a, widest))
                a = cast(std::move(a), widest);
            if (i)
                comparable(n->args[i - 1], a, e.names[i - 1], e.loc);
        }
        for (size_t i = 1; i + 1 < n->args.size(); ++i)
            n->slots.push_back(reserve(n->args[i]->type));
        return n;
    }

    // Statements ---------------------------------------------------------------------------------
    // Conservative about loops, like the native compiler: `while true` does not count.
    static bool ends(const std::vector<Step> &body) {
        return std::any_of(body.begin(), body.end(), [](const Step &s) {
            return s.kind == Step::Return || (s.kind == Step::If && ends(s.body) && ends(s.other));
        });
    }
    std::vector<Step> block(const std::vector<SP> &body) {
        scopes.emplace_back();
        std::vector<Step> out;
        for (auto &s : body)
            statement(*s, out, false);
        scopes.pop_back();
        return out;
    }
    void store(Variable &v, NP value, std::vector<Step> &out, Location loc) {
        Step s{v.name.empty() ? Step::SetLocal : Step::SetField, std::move(loc)};
        s.slot = v.slot;
        s.field = v.name;
        s.value = std::move(value);
        out.push_back(std::move(s));
    }
    void statement(const Stmt &s, std::vector<Step> &out, bool global) {
        auto &k = s.kind;
        if (k == "declare") {
            if (!s.alias.empty() || s.op == "reactive" || s.op == "computed")
                unsupported(s.loc, "a reactive or aliased variable");
            if (!global && scopes.back().count(s.name))
                throw Error(s.loc, "'" + s.name + "' is already declared");
            auto v = value(*s.expr);
            if (!s.type.empty())
                v = coerce(std::move(v), type(s.type, s.loc));
            if (global) {
                auto &g = globals.at(s.name);
                g.type = v->type;
                g.known = true;
                store(g, std::move(v), out, s.loc);
            } else {
                Variable l;
                l.type = v->type;
                l.slot = reserve(l.type);
                l.constant = s.op == "const";
                l.known = true;
                store(l, std::move(v), out, s.loc);
                scopes.back()[s.name] = l;
            }
        } else if (k == "assign") {
            if (s.target->kind != "name") {
                unsupported(s.target->loc, s.target->kind == "index" ? "assigning to an element"
                                                                     : "assigning to a member");
            }
            auto v = lookup(s.target->text);
            auto read = value(*s.target); // reports undeclared names
            if (!v)
                unsupported(s.loc, "this assignment");
            if (v->constant)
                throw Error(s.loc, "cannot assign to const '" + plainName(s.target->text) + "'");
            auto right = value(*s.expr);
            if (s.op != "=")
                right = binary(s.op.substr(0, s.op.size() - 1), std::move(read), std::move(right), s.loc);
            auto type = v->type;
            store(*v, coerce(std::move(right), type), out, s.loc);
        } else if (k == "expr") {
            auto &e = *s.target;
            Step step{Step::Evaluate, s.loc};
            bool bare = (e.kind == "name" && !lookup(e.text)) || e.kind == "member";
            step.value = bare ? call(e) : expression(e);
            out.push_back(std::move(step));
        } else if (k == "if" || k == "while") {
            Step step{k == "if" ? Step::If : Step::While, s.loc};
            step.value = condition(*s.expr, k + " condition must be bool");
            loops += k == "while";
            step.body = block(s.body);
            loops -= k == "while";
            step.other = block(s.other);
            out.push_back(std::move(step));
        } else if (k == "for") {
            if (!s.op.empty())
                unsupported(s.loc, "'for' with two names");
            if (s.expr->kind != "binary" || (s.expr->text != ".." && s.expr->text != "..<"))
                unsupported(s.expr->loc, "'for' over anything but a range");
            Step step{Step::Range, s.loc};
            step.inclusive = s.expr->text == "..";
            step.value = coerce(value(*s.expr->args[0]), Int);
            step.to = coerce(value(*s.expr->args[1]), Int);
            step.counter = reserve(Int); // the count, then the limit
            reserve(Int);
            step.slot = reserve(Int);
            Variable item;
            item.type = Int;
            item.slot = step.slot;
            item.known = true;
            scopes.push_back({{s.name, item}});
            ++loops;
            step.body = block(s.body);
            --loops;
            scopes.pop_back();
            out.push_back(std::move(step));
        } else if (k == "break" || k == "continue") {
            if (!loops)
                throw Error(s.loc, k + " outside a loop");
            out.push_back(Step{k == "break" ? Step::Break : Step::Continue, s.loc});
        } else if (k == "return") {
            Step step{Step::Return, s.loc};
            if (!current->source && s.expr)
                unsupported(s.loc, "a top-level return with a value");
            if (s.expr) {
                auto v = value(*s.expr);
                if (!current->resultKnown) {
                    current->result = v->type;
                    current->resultKnown = true;
                }
                if (current->result == Void)
                    throw Error(s.loc, "void function cannot return a value");
                step.value = coerce(std::move(v), current->result);
            } else if (current->resultKnown && current->result != Void)
                throw Error(s.loc, "this function must return " + current->result.text());
            else
                current->resultKnown = true;
            out.push_back(std::move(step));
        } else
            unsupported(s.loc, k == "destructure" ? "destructuring" : "'" + k + "'");
    }

    Method &method(const Function &f) {
        return methods.at(f.name);
    }
    void check(Method &m) {
        if (m.state != Method::Waiting)
            return;
        m.state = Method::Checking;
        auto *outerMethod = current;
        auto outerScopes = std::move(scopes);
        auto outerLoops = loops;
        current = &m;
        scopes.clear();
        scopes.emplace_back();
        loops = 0;
        for (size_t i = 0; i < m.params.size(); ++i) {
            Variable v;
            v.type = m.params[i];
            v.slot = reserve(v.type);
            v.known = true;
            scopes.back()[m.source->params[i].name] = v;
        }
        m.body = block(m.source->body);
        m.resultKnown = true; // no `return` with a value: void
        if (m.result != Void && !ends(m.body))
            throw Error(m.source->loc, "non-void function '" + plainName(m.source->name) +
                                           "' must return on all paths");
        m.state = Method::Done;
        current = outerMethod;
        scopes = std::move(outerScopes);
        loops = outerLoops;
    }
    // Declarations of a kind the subset leaves out; the prelude and library modules are passed
    // over (using one is reported where it is used).
    void declarations() {
        static const std::map<std::string, std::string> languages = {
            {"c", "import c"}, {"cxx", "import cxx"}, {"rust", "import rust"}, {"zig", "import zig"}};
        for (auto &[name, loc] : program.importLocations) {
            if (auto it = languages.find(name); it != languages.end())
                unsupported(loc, "'" + it->second + "'");
            if (name.rfind("$native$", 0) == 0 && !fromLibrary(loc))
                unsupported(loc, "the module '" + name.substr(8) + "'");
        }
        for (auto &c : program.classes)
            if (!fromLibrary(c.loc) && c.name.find("__fwu_") == std::string::npos)
                unsupported(c.loc, (c.isInterface ? "the interface '" : c.isStruct ? "the struct '" : "the class '") +
                                       plainName(c.name) + "'");
        for (auto &e : program.enums)
            if (!fromLibrary(e.loc))
                unsupported(e.loc, "the enum '" + plainName(e.name) + "'");
        for (auto &u : program.unitNamespaces)
            if (!fromLibrary(u.loc))
                unsupported(u.loc, "a unit namespace");
        for (auto &[name, e] : program.components)
            if (!fromLibrary(e->loc))
                unsupported(e->loc, "the component '" + plainName(name) + "'");
        for (auto &f : program.families)
            if (!fromLibrary(f.loc))
                unsupported(f.loc, "an element family");
    }

  public:
    std::map<std::string, Variable> globals;
    std::map<std::string, Method> methods;
    Method main;
    Typer(Program &program, JavaClasses &java) : program(program), java(java) {}
    void run(const std::string &entry) {
        declarations();
        std::set<std::string> taken = {"onInitialize"};
        for (auto &f : program.functions) {
            functions[f.name] = &f;
            if (fromLibrary(f.loc))
                continue;
            if (!f.typeParams.empty())
                unsupported(f.loc, "the generic function '" + plainName(f.name) + "'");
            Method m;
            m.source = &f;
            // The entry file's functions keep their names; others are module$name.
            m.name = plainName(f.name);
            if (f.loc.file != entry)
                m.name = fs::path(f.loc.file).stem().string() + "$" + m.name;
            for (auto &c : m.name)
                if (std::string(".;[/<>").find(c) != std::string::npos)
                    c = '_';
            while (!taken.insert(m.name).second)
                m.name += "$";
            for (auto &p : f.params) {
                m.params.push_back(type(p.type, p.loc));
                if (m.params.back() == Void)
                    throw Error(p.loc, "a parameter cannot be void");
            }
            if (!f.result.empty()) {
                m.result = type(f.result, f.loc);
                m.resultKnown = true;
            }
            methods[f.name] = std::move(m);
        }
        for (auto &s : program.body)
            if (s->kind == "declare" && !fromLibrary(s->loc)) {
                Variable v;
                v.name = s->name;
                v.constant = s->op == "const";
                if (!s->type.empty()) {
                    v.type = type(s->type, s->loc);
                    v.known = true;
                }
                globals[s->name] = v;
            }
        main.name = "onInitialize";
        main.slots = 1; // this
        main.resultKnown = true;
        current = &main;
        scopes.emplace_back();
        for (auto &s : program.body)
            if (!fromLibrary(s->loc))
                statement(*s, main.body, true);
        scopes.clear();
        for (auto &[name, m] : methods)
            check(m);
    }
};

// Class files ------------------------------------------------------------------------------------
struct Bytes {
    std::string data;
    void u1(unsigned v) {
        data += static_cast<char>(v);
    }
    void u2(unsigned v) {
        u1(v >> 8);
        u1(v);
    }
    void u4(uint32_t v) {
        u2(v >> 16);
        u2(v & 0xffff);
    }
    void u8(uint64_t v) {
        u4(static_cast<uint32_t>(v >> 32));
        u4(static_cast<uint32_t>(v));
    }
};
// Java's "modified UTF-8": NUL is two bytes, and characters past U+FFFF are surrogate pairs.
std::string modifiedUtf8(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        auto c = static_cast<unsigned char>(s[i]);
        if (c == 0)
            out += "\xc0\x80";
        else if (c >= 0xf0 && i + 3 < s.size()) {
            auto low = [&](size_t n) { return static_cast<unsigned char>(s[i + n]) & 63u; };
            unsigned v = (((c & 7u) << 18) | (low(1) << 12) | (low(2) << 6) | low(3)) - 0x10000;
            for (unsigned half : {0xd800 + (v >> 10), 0xdc00 + (v & 0x3ff)}) {
                out += static_cast<char>(0xe0 | (half >> 12));
                out += static_cast<char>(0x80 | ((half >> 6) & 63));
                out += static_cast<char>(0x80 | (half & 63));
            }
            i += 3;
        } else
            out += s[i];
    }
    return out;
}
class ConstantPool {
    std::map<std::string, unsigned> entries; // by encoded entry
    unsigned add(const Bytes &entry, unsigned width = 1) {
        auto [it, added] = entries.emplace(entry.data, count);
        if (added) {
            bytes.data += entry.data;
            count += width;
            if (count > 0xffff)
                throw std::runtime_error("the program is too large for one Java class");
        }
        return it->second;
    }
    unsigned pair(unsigned tag, unsigned a, unsigned b) {
        Bytes e;
        e.u1(tag);
        e.u2(a);
        e.u2(b);
        return add(e);
    }
    unsigned name(unsigned tag, const std::string &s) {
        Bytes e;
        e.u1(tag);
        e.u2(utf8(s));
        return add(e);
    }

  public:
    Bytes bytes;
    unsigned count = 1;
    unsigned utf8(const std::string &s) {
        auto encoded = modifiedUtf8(s);
        if (encoded.size() > 0xffff)
            throw std::runtime_error("a string literal is longer than the 65535 bytes Java allows");
        Bytes e;
        e.u1(1);
        e.u2(static_cast<unsigned>(encoded.size()));
        e.data += encoded;
        return add(e);
    }
    unsigned type(const std::string &internal) {
        return name(7, internal);
    }
    unsigned string(const std::string &s) {
        return name(8, s);
    }
    unsigned integer(int64_t v) {
        Bytes e;
        e.u1(5);
        e.u8(static_cast<uint64_t>(v));
        return add(e, 2);
    }
    unsigned real(double v) {
        Bytes e;
        e.u1(6);
        e.u8(std::bit_cast<uint64_t>(v));
        return add(e, 2);
    }
    // tag 9: a field, 10: a method, 11: an interface method
    unsigned member(unsigned tag, const std::string &owner, const std::string &n,
                    const std::string &descriptor) {
        return pair(tag, type(owner), pair(12, utf8(n), utf8(descriptor)));
    }
};
// The opcodes used here.
namespace op {
enum : unsigned {
    iconst_0 = 3, iconst_1 = 4, lconst_0 = 9, lconst_1 = 10, bipush = 16, ldc_w = 19, ldc2_w = 20,
    iload = 21, lload = 22, fload = 23, dload = 24, aload = 25, istore = 54, lstore = 55,
    fstore = 56, dstore = 57, astore = 58, pop = 87, pop2 = 88, dup = 89, fadd = 98, dadd = 99,
    fsub = 102, dsub = 103, fmul = 106, dmul = 107, fdiv = 110, ddiv = 111, lrem = 113, frem = 114,
    drem = 115, fneg = 118, dneg = 119, lshr = 123, land = 127, l2i = 136, l2f = 137, l2d = 138,
    f2d = 141, d2l = 143, d2f = 144, lcmp = 148, fcmpl = 149, fcmpg = 150, dcmpl = 151,
    dcmpg = 152, ifeq = 153, ifne = 154, iflt = 155, ifge = 156, ifgt = 157, ifle = 158,
    if_icmpeq = 159, if_icmpne = 160, if_icmplt = 161, if_acmpeq = 165, if_acmpne = 166,
    go = 167, lreturn = 173, ireturn = 172, freturn = 174, dreturn = 175, areturn = 176, ret = 177,
    getstatic = 178, putstatic = 179, invokevirtual = 182, invokespecial = 183, invokestatic = 184,
    invokeinterface = 185, create = 187, athrow = 191, wide = 196
};
}
// One method's code. Code after a jump that nothing reaches is dropped, so every instruction
// written has a known stack depth.
class Code {
  public:
    struct Label {
        int at = -1, depth = -1;
        std::vector<int> jumps;
    };

  private:
    ConstantPool &pool;
    Bytes code, lines;
    int depth = 0, deepest = 0, lineCount = 0, lastLine = 0;
    bool live = true;
    void adjust(int by) {
        depth += by;
        deepest = std::max(deepest, depth);
    }
    void patch(int from, int to) {
        int distance = to - from;
        if (distance > 32767 || distance < -32768)
            throw std::runtime_error("a function is too large for a Java method");
        code.data[static_cast<size_t>(from) + 1] = static_cast<char>(distance >> 8);
        code.data[static_cast<size_t>(from) + 2] = static_cast<char>(distance);
    }

  public:
    explicit Code(ConstantPool &pool) : pool(pool) {}
    bool reachable() const {
        return live;
    }
    void line(int number) {
        if (!live || number <= 0 || number == lastLine || number > 0xffff)
            return;
        lastLine = number;
        ++lineCount;
        lines.u2(static_cast<unsigned>(code.data.size()));
        lines.u2(static_cast<unsigned>(number));
    }
    // An instruction without operands; `by` is how it changes the stack depth, in slots.
    void put(unsigned opcode, int by) {
        if (!live)
            return;
        code.u1(opcode);
        adjust(by);
        if ((opcode >= op::ireturn && opcode <= op::ret) || opcode == op::athrow)
            live = false;
    }
    void put2(unsigned opcode, unsigned operand, int by) {
        if (!live)
            return;
        code.u1(opcode);
        code.u2(operand);
        adjust(by);
    }
    void jump(unsigned opcode, Label &to, int by) {
        if (!live)
            return;
        auto from = static_cast<int>(code.data.size());
        code.u1(opcode);
        code.u2(0);
        adjust(by);
        to.depth = depth;
        if (to.at >= 0)
            patch(from, to.at);
        else
            to.jumps.push_back(from);
        if (opcode == op::go)
            live = false;
    }
    void bind(Label &label) {
        label.at = static_cast<int>(code.data.size());
        for (int from : label.jumps)
            patch(from, label.at);
        if (!label.jumps.empty()) {
            depth = label.depth;
            live = true;
            lastLine = 0;
        }
    }
    void local(unsigned opcode, int slot, int by) {
        if (!live)
            return;
        if (slot > 255) {
            code.u1(op::wide);
            code.u1(opcode);
            code.u2(static_cast<unsigned>(slot));
        } else {
            code.u1(opcode);
            code.u1(static_cast<unsigned>(slot));
        }
        adjust(by);
    }
    static size_t kind(const Type &t) { // the order of the typed load and store opcodes
        return t == Bool ? 0 : t == Int ? 1 : t == Float ? 2 : t == Double ? 3 : 4;
    }
    void load(const Type &t, int slot) {
        local(op::iload + static_cast<unsigned>(kind(t)), slot, t.slots());
    }
    void store(const Type &t, int slot) {
        local(op::istore + static_cast<unsigned>(kind(t)), slot, -t.slots());
    }
    void integer(int64_t v) {
        if (v == 0 || v == 1)
            put(v ? op::lconst_1 : op::lconst_0, 2);
        else
            put2(op::ldc2_w, pool.integer(v), 2);
    }
    void real(double v) {
        put2(op::ldc2_w, pool.real(v), 2);
    }
    void text(const std::string &s) {
        put2(op::ldc_w, pool.string(s), 1);
    }
    void small(int v) { // an int constant, -128..127
        if (!live)
            return;
        code.u1(op::bipush);
        code.u1(static_cast<unsigned>(v) & 0xff);
        adjust(1);
    }
    void field(unsigned opcode, const std::string &owner, const std::string &name, const Type &t) {
        put2(opcode, pool.member(9, owner, name, t.descriptor()),
             opcode == op::getstatic ? t.slots() : -t.slots());
    }
    void invoke(unsigned opcode, const std::string &owner, const std::string &name,
                const std::string &descriptor) {
        int taken = opcode == op::invokestatic ? 0 : 1;
        for (auto &p : parameters(descriptor))
            taken += p == "J" || p == "D" ? 2 : 1;
        auto result = resultOf(descriptor);
        int given = result == "V" ? 0 : result == "J" || result == "D" ? 2 : 1;
        put2(opcode, pool.member(opcode == op::invokeinterface ? 11 : 10, owner, name, descriptor),
             given - taken);
        if (live && opcode == op::invokeinterface) {
            code.u1(static_cast<unsigned>(taken));
            code.u1(0);
        }
    }
    void virtualCall(const std::string &owner, const std::string &name, const std::string &d) {
        invoke(op::invokevirtual, owner, name, d);
    }
    void staticCall(const std::string &owner, const std::string &name, const std::string &d) {
        invoke(op::invokestatic, owner, name, d);
    }
    void create(const std::string &type) {
        put2(op::create, pool.type(type), 1);
        put(op::dup, 1);
    }
    // The method_info structure. TODO: class files of version 51 and later must also carry a
    // StackMapTable (the type of every local and stack slot at each jump target); Code would
    // record the types that bind() sees, not just the depth.
    std::string method(unsigned access, const std::string &name, const std::string &descriptor,
                       int slots) {
        if (code.data.size() > 0xffff || slots > 0xffff)
            throw std::runtime_error("the function '" + name + "' is too large for a Java method");
        Bytes m;
        m.u2(access);
        m.u2(pool.utf8(name));
        m.u2(pool.utf8(descriptor));
        m.u2(1);
        m.u2(pool.utf8("Code"));
        auto lineBytes = lineCount ? 8 + lines.data.size() : 0;
        m.u4(static_cast<uint32_t>(12 + code.data.size() + lineBytes));
        m.u2(static_cast<unsigned>(deepest));
        m.u2(static_cast<unsigned>(slots));
        m.u4(static_cast<uint32_t>(code.data.size()));
        m.data += code.data;
        m.u2(0); // exception table
        m.u2(lineCount ? 1 : 0);
        if (lineCount) {
            m.u2(pool.utf8("LineNumberTable"));
            m.u4(static_cast<uint32_t>(2 + lines.data.size()));
            m.u2(static_cast<unsigned>(lineCount));
            m.data += lines.data;
        }
        return m.data;
    }
};

class Emitter {
    static constexpr const char *math = "java/lang/Math", *builder = "java/lang/StringBuilder",
                                *logger = "org/slf4j/Logger";
    Typer &typed;
    std::string self, id;
    ConstantPool pool;
    std::vector<std::string> methods;
    std::set<std::string> helpers; // runtime helpers the program uses, written as methods
    Code *code = nullptr;
    struct Loop {
        Code::Label next, done;
    };
    std::vector<Loop *> loops;

    static std::string descriptor(const Method &m) {
        std::string d = "(";
        for (auto &p : m.params)
            d += p.descriptor();
        return d + ")" + m.result.descriptor();
    }
    void help(const std::string &name, const std::string &d) {
        helpers.insert(name);
        code->staticCall(self, name, d);
    }
    // Compares two numbers or bools already on the stack, and jumps when the result is false.
    void jumpUnless(const std::string &o, const Type &t, Code::Label &to) {
        static const std::map<std::string, unsigned> inverse = {
            {"==", op::ifne}, {"!=", op::ifeq}, {"<", op::ifge},
            {"<=", op::ifgt}, {">", op::ifle},  {">=", op::iflt}};
        if (t == String) {
            code->staticCall("java/util/Objects", "equals",
                             "(Ljava/lang/Object;Ljava/lang/Object;)Z");
            code->jump(o == "==" ? op::ifeq : op::ifne, to, -1);
        } else if (t.kind == Type::Object)
            code->jump(o == "==" ? op::if_acmpne : op::if_acmpeq, to, -2);
        else if (t == Bool)
            code->jump(o == "==" ? op::if_icmpne : op::if_icmpeq, to, -2);
        else {
            // A comparison with NaN is false: the variant is picked so that it fails the test.
            bool less = o == "<" || o == "<=";
            if (t == Int)
                code->put(op::lcmp, -3);
            else if (t == Double)
                code->put(less ? op::dcmpg : op::dcmpl, -3);
            else
                code->put(less ? op::fcmpg : op::fcmpl, -1);
            code->jump(inverse.at(o), to, -1);
        }
    }
    // Evaluates a condition and jumps when it is false.
    void unless(const Node &n, Code::Label &to) {
        if (n.op == Op::Bool) {
            if (!n.integer)
                code->jump(op::go, to, 0);
        } else if (n.op == Op::And) {
            unless(*n.args[0], to);
            unless(*n.args[1], to);
        } else if (n.op == Op::Or) {
            Code::Label second, yes;
            unless(*n.args[0], second);
            code->jump(op::go, yes, 0);
            code->bind(second);
            unless(*n.args[1], to);
            code->bind(yes);
        } else if (n.op == Op::Not) {
            Code::Label yes;
            unless(*n.args[0], yes);
            code->jump(op::go, to, 0);
            code->bind(yes);
        } else if (n.op == Op::Compare) {
            value(*n.args[0]);
            value(*n.args[1]);
            jumpUnless(n.text, n.args[0]->type, to);
        } else if (n.op == Op::Chain) {
            value(*n.args[0]);
            for (size_t i = 1; i < n.args.size(); ++i) {
                auto &t = n.args[i]->type;
                value(*n.args[i]);
                bool middle = i + 1 < n.args.size();
                if (middle) {
                    code->store(t, n.slots[i - 1]);
                    code->load(t, n.slots[i - 1]);
                }
                jumpUnless(n.operators[i - 1], t, to);
                if (middle)
                    code->load(t, n.slots[i - 1]);
            }
        } else {
            value(n);
            code->jump(op::ifeq, to, -1);
        }
    }
    // Turns a value on the stack into a string builder's next part.
    void append(const Type &t) {
        std::string d = t.descriptor();
        if (t == Float)
            code->put(op::f2d, 1);
        if (t == Float || t == Double) {
            help("$real", "(D)Ljava/lang/String;");
            d = "Ljava/lang/String;";
        } else if (t.kind == Type::Object)
            d = "Ljava/lang/Object;";
        code->virtualCall(builder, "append", "(" + d + ")Ljava/lang/StringBuilder;");
    }
    void cast(const Node &n) {
        auto &from = n.args[0]->type;
        auto to = n.descriptor.empty() ? n.type.descriptor() : n.descriptor;
        if (from == Int) {
            if (to == "I")
                code->staticCall(math, "toIntExact", "(J)I");
            else if (to == "D")
                code->put(op::l2d, 0);
            else if (to == "F")
                code->put(op::l2f, -1);
        } else if (from == Double) {
            if (to == "F")
                code->put(op::d2f, -1);
            else if (to == "J")
                help("$int", "(D)J");
        } else if (from == Float) {
            if (to == "D" || to == "J")
                code->put(op::f2d, 1);
            if (to == "J")
                help("$int", "(D)J");
        }
        if (to[0] == 'L') { // boxed, for a Java parameter that takes objects
            static const std::map<Type::Kind, std::string> boxes = {{Type::Int, "java/lang/Long"},
                                                                    {Type::Float, "java/lang/Float"},
                                                                    {Type::Double, "java/lang/Double"},
                                                                    {Type::Bool, "java/lang/Boolean"}};
            auto &box = boxes.at(from.kind);
            code->staticCall(box, "valueOf", "(" + from.descriptor() + ")L" + box + ";");
        }
    }
    void arithmetic(const Node &n) {
        auto &t = n.args[0]->type;
        for (auto &a : n.args)
            value(*a);
        unsigned wide = t == Double; // the double opcode follows the float one
        int by = t == Double ? -2 : -1;
        switch (n.op) {
        case Op::Add:
            t == Int ? code->staticCall(math, "addExact", "(JJ)J") : code->put(op::fadd + wide, by);
            break;
        case Op::Subtract:
            t == Int ? code->staticCall(math, "subtractExact", "(JJ)J")
                     : code->put(op::fsub + wide, by);
            break;
        case Op::Multiply:
            t == Int ? code->staticCall(math, "multiplyExact", "(JJ)J")
                     : code->put(op::fmul + wide, by);
            break;
        case Op::Divide:
            code->put(op::fdiv + wide, by);
            break;
        case Op::Remainder:
            t == Int ? help("$rem", "(JJ)J") : code->put(op::frem + wide, by);
            break;
        case Op::IntDivide:
            if (t == Int)
                code->staticCall(math, "divideExact", "(JJ)J");
            else {
                code->put(op::ddiv, -2);
                help("$int", "(D)J");
            }
            break;
        case Op::Power:
            t == Int ? help("$pow", "(JJ)J") : code->staticCall(math, "pow", "(DD)D");
            break;
        default: // Negate
            t == Int ? code->staticCall(math, "negateExact", "(J)J") : code->put(op::fneg + wide, 0);
        }
    }
    void value(const Node &n) {
        switch (n.op) {
        case Op::Int:
            code->integer(n.integer);
            break;
        case Op::Real:
            code->real(n.real);
            break;
        case Op::Bool:
            code->put(n.integer ? op::iconst_1 : op::iconst_0, 1);
            break;
        case Op::Text:
            code->text(n.text);
            break;
        case Op::Local:
            code->load(n.type, n.slot);
            break;
        case Op::Field:
            code->field(op::getstatic, self, n.text, n.type);
            break;
        case Op::Compare:
        case Op::Chain:
        case Op::And:
        case Op::Or:
        case Op::Not: {
            Code::Label no, done;
            unless(n, no);
            code->put(op::iconst_1, 1);
            code->jump(op::go, done, 0);
            code->bind(no);
            code->put(op::iconst_0, 1);
            code->bind(done);
            break;
        }
        case Op::Choose: {
            Code::Label no, done;
            unless(*n.args[0], no);
            value(*n.args[1]);
            code->jump(op::go, done, 0);
            code->bind(no);
            value(*n.args[2]);
            code->bind(done);
            break;
        }
        case Op::Cast:
            value(*n.args[0]);
            cast(n);
            break;
        case Op::Concat:
            code->create(builder);
            code->invoke(op::invokespecial, builder, "<init>", "()V");
            for (auto &a : n.args) {
                value(*a);
                append(a->type);
            }
            code->virtualCall(builder, "toString", "()Ljava/lang/String;");
            break;
        case Op::Call:
            if (n.text == "print") {
                code->field(op::getstatic, self, "$log", {Type::Object, logger});
                value(*n.args[0]);
                code->invoke(op::invokeinterface, logger, "info", "(Ljava/lang/String;)V");
                break;
            }
            for (auto &a : n.args)
                value(*a);
            code->staticCall(self, typed.methods.at(n.text).name, descriptor(typed.methods.at(n.text)));
            break;
        case Op::New:
            code->create(n.owner);
            for (auto &a : n.args)
                value(*a);
            code->invoke(op::invokespecial, n.owner, "<init>", n.descriptor);
            break;
        case Op::Static: {
            for (auto &a : n.args)
                value(*a);
            code->staticCall(n.owner, n.text, n.descriptor);
            auto result = resultOf(n.descriptor);
            if (result == "I" || result == "S" || result == "B")
                code->put(133, 1); // i2l
            else if (result == "C")
                code->staticCall("java/lang/String", "valueOf", "(C)Ljava/lang/String;");
            break;
        }
        default:
            arithmetic(n);
        }
    }
    void steps(const std::vector<Step> &body, bool lines) {
        for (auto &s : body) {
            if (!code->reachable())
                return;
            if (lines)
                code->line(s.loc.line);
            step(s, lines);
        }
    }
    void step(const Step &s, bool lines) {
        switch (s.kind) {
        case Step::Evaluate:
            value(*s.value);
            if (auto n = s.value->type.slots())
                code->put(n == 2 ? op::pop2 : op::pop, -n);
            break;
        case Step::SetLocal:
            value(*s.value);
            code->store(s.value->type, s.slot);
            break;
        case Step::SetField:
            value(*s.value);
            code->field(op::putstatic, self, s.field, typed.globals.at(s.field).type);
            break;
        case Step::If: {
            Code::Label no, done;
            unless(*s.value, no);
            steps(s.body, lines);
            if (!s.other.empty())
                code->jump(op::go, done, 0);
            code->bind(no);
            steps(s.other, lines);
            code->bind(done);
            break;
        }
        case Step::While: {
            Loop loop;
            loops.push_back(&loop);
            code->bind(loop.next);
            unless(*s.value, loop.done);
            steps(s.body, lines);
            code->jump(op::go, loop.next, 0);
            code->bind(loop.done);
            loops.pop_back();
            break;
        }
        case Step::Range: {
            Loop loop;
            Code::Label top;
            int limit = s.counter + 2;
            loops.push_back(&loop);
            value(*s.value);
            code->store(Int, s.counter);
            value(*s.to);
            code->store(Int, limit);
            code->bind(top);
            code->load(Int, s.counter);
            code->load(Int, limit);
            jumpUnless(s.inclusive ? "<=" : "<", Int, loop.done);
            code->load(Int, s.counter); // each iteration has its own variable
            code->store(Int, s.slot);
            steps(s.body, lines);
            code->bind(loop.next);
            code->load(Int, s.counter); // stops before counting past the limit (it may be the maximum)
            code->load(Int, limit);
            jumpUnless("!=", Int, loop.done);
            code->load(Int, s.counter);
            code->integer(1);
            code->put(97, -2); // ladd
            code->store(Int, s.counter);
            code->jump(op::go, top, 0);
            code->bind(loop.done);
            loops.pop_back();
            break;
        }
        case Step::Break:
            code->jump(op::go, loops.back()->done, 0);
            break;
        case Step::Continue:
            code->jump(op::go, loops.back()->next, 0);
            break;
        case Step::Return:
            if (!s.value) {
                code->put(op::ret, 0);
                break;
            }
            value(*s.value);
            code->put(op::ireturn + static_cast<unsigned>(Code::kind(s.value->type)),
                      -s.value->type.slots());
        }
    }
    void write(unsigned access, const std::string &name, const std::string &d, int slots,
               const std::function<void()> &body) {
        Code c(pool);
        code = &c;
        body();
        c.put(op::ret, 0); // dropped when the end is not reached
        methods.push_back(c.method(access, name, d, slots));
    }

    // Helpers: what Flywheel's arithmetic and text need beyond one JVM instruction.
    void fail(const std::string &type, const std::string &message) {
        code->create(type);
        code->text(message);
        code->invoke(op::invokespecial, type, "<init>", "(Ljava/lang/String;)V");
        code->put(op::athrow, -1);
    }
    void helper(const std::string &name) {
        constexpr unsigned hidden = 0x100a; // private static synthetic
        if (name == "$int") // a double truncated to an int; out of range (or NaN) is an error
            write(hidden, name, "(D)J", 2, [&] {
                Code::Label bad;
                for (bool low : {true, false}) {
                    code->load(Double, 0);
                    code->real(low ? -9223372036854775808.0 : 9223372036854775808.0);
                    jumpUnless(low ? ">=" : "<", Double, bad);
                }
                code->load(Double, 0);
                code->put(op::d2l, 0);
                code->put(op::lreturn, -2);
                code->bind(bad);
                fail("java/lang/ArithmeticException", "floating to integer cast out of range");
            });
        else if (name == "$rem") // the smallest int % -1 is an error, as for //
            write(hidden, name, "(JJ)J", 4, [&] {
                for (bool check : {true, false}) {
                    code->load(Int, 0);
                    code->load(Int, 2);
                    if (check) {
                        code->staticCall(math, "divideExact", "(JJ)J");
                        code->put(op::pop2, -2);
                    } else
                        code->put(op::lrem, -2);
                }
                code->put(op::lreturn, -2);
            });
        else if (name == "$pow") // by squaring; every product is checked
            write(hidden, name, "(JJ)J", 6, [&] {
                Code::Label top, bad, even, more;
                code->load(Int, 2);
                code->integer(0);
                jumpUnless(">=", Int, bad);
                code->integer(1);
                code->store(Int, 4);
                code->bind(top);
                code->load(Int, 2);
                code->integer(1);
                code->put(op::land, -2);
                code->integer(0);
                jumpUnless("!=", Int, even);
                code->load(Int, 4);
                code->load(Int, 0);
                code->staticCall(math, "multiplyExact", "(JJ)J");
                code->store(Int, 4);
                code->bind(even);
                code->load(Int, 2);
                code->put(op::iconst_1, 1);
                code->put(op::lshr, -1);
                code->store(Int, 2);
                code->load(Int, 2);
                code->integer(0);
                jumpUnless("==", Int, more);
                code->load(Int, 4);
                code->put(op::lreturn, -2);
                code->bind(more);
                code->load(Int, 0);
                code->load(Int, 0);
                code->staticCall(math, "multiplyExact", "(JJ)J");
                code->store(Int, 0);
                code->jump(op::go, top, 0);
                code->bind(bad);
                fail("java/lang/IllegalArgumentException",
                     "an integer power needs an exponent of 0 or more; write double(2) ** -1");
            });
        else if (name == "$real") // a double as text like C's %.15g, as the native runtime does
            write(hidden, name, "(D)Ljava/lang/String;", 4, [&] {
                const std::string decimal = "java/math/BigDecimal";
                const Type number{Type::Object, decimal};
                Code::Label notNan, finite, notZero, scientific, positive, two;
                auto give = [&] { code->put(op::areturn, -1); };
                code->load(Double, 0);
                code->staticCall("java/lang/Double", "isNaN", "(D)Z");
                code->jump(op::ifeq, notNan, -1);
                code->text("nan");
                give();
                code->bind(notNan);
                code->load(Double, 0);
                code->staticCall("java/lang/Double", "isInfinite", "(D)Z");
                code->jump(op::ifeq, finite, -1);
                Code::Label negative;
                code->load(Double, 0);
                code->real(0);
                jumpUnless(">", Double, negative);
                code->text("inf");
                give();
                code->bind(negative);
                code->text("-inf");
                give();
                code->bind(finite);
                code->load(Double, 0);
                code->real(0);
                jumpUnless("==", Double, notZero);
                Code::Label plainZero;
                code->real(1);
                code->load(Double, 0);
                code->put(op::ddiv, -2);
                code->real(0);
                jumpUnless("<", Double, plainZero);
                code->text("-0");
                give();
                code->bind(plainZero);
                code->text("0");
                give();
                code->bind(notZero);
                // 2: the value rounded to 15 significant digits; 3: its decimal exponent
                code->create(decimal);
                code->load(Double, 0);
                code->invoke(op::invokespecial, decimal, "<init>", "(D)V");
                code->create("java/math/MathContext");
                code->small(15);
                code->field(op::getstatic, "java/math/RoundingMode", "HALF_EVEN",
                            {Type::Object, "java/math/RoundingMode"});
                code->invoke(op::invokespecial, "java/math/MathContext", "<init>",
                             "(ILjava/math/RoundingMode;)V");
                code->virtualCall(decimal, "round", "(Ljava/math/MathContext;)Ljava/math/BigDecimal;");
                code->virtualCall(decimal, "stripTrailingZeros", "()Ljava/math/BigDecimal;");
                code->store(number, 2);
                code->load(number, 2);
                code->virtualCall(decimal, "precision", "()I");
                code->load(number, 2);
                code->virtualCall(decimal, "scale", "()I");
                code->put(100, -1); // isub
                code->put(op::iconst_1, 1);
                code->put(100, -1);
                code->store(Bool, 3); // an int slot
                code->load(Bool, 3);
                code->small(-4);
                code->jump(op::if_icmplt, scientific, -2);
                code->load(Bool, 3);
                code->small(15);
                code->jump(162, scientific, -2); // if_icmpge
                code->load(number, 2);
                code->virtualCall(decimal, "toPlainString", "()Ljava/lang/String;");
                give();
                code->bind(scientific);
                code->create(builder);
                code->invoke(op::invokespecial, builder, "<init>", "()V");
                code->load(number, 2);
                code->load(Bool, 3);
                code->virtualCall(decimal, "movePointLeft", "(I)Ljava/math/BigDecimal;");
                code->virtualCall(decimal, "toPlainString", "()Ljava/lang/String;");
                append(String);
                code->load(Bool, 3);
                Code::Label minus, signDone;
                code->jump(op::iflt, minus, -1);
                code->text("e+");
                code->jump(op::go, signDone, 0);
                code->bind(minus);
                code->text("e-");
                code->bind(signDone);
                append(String);
                code->load(Bool, 3);
                code->staticCall(math, "abs", "(I)I");
                code->small(10);
                code->jump(162, two, -2);
                code->text("0");
                append(String);
                code->bind(two);
                code->load(Bool, 3);
                code->staticCall(math, "abs", "(I)I");
                code->virtualCall(builder, "append", "(I)Ljava/lang/StringBuilder;");
                code->virtualCall(builder, "toString", "()Ljava/lang/String;");
                give();
            });
    }

  public:
    Emitter(Typer &typed, const std::string &self, const std::string &id)
        : typed(typed), self(self), id(id) {}
    std::string run(const std::string &entry) {
        const Type log{Type::Object, logger};
        write(1, "<init>", "()V", 1, [&] {
            code->local(op::aload, 0, 1);
            code->invoke(op::invokespecial, "java/lang/Object", "<init>", "()V");
        });
        write(8, "<clinit>", "()V", 0, [&] {
            code->text(id);
            code->staticCall("org/slf4j/LoggerFactory", "getLogger",
                             "(Ljava/lang/String;)Lorg/slf4j/Logger;");
            code->field(op::putstatic, self, "$log", log);
        });
        write(1, "onInitialize", "()V", typed.main.slots, [&] { steps(typed.main.body, true); });
        for (auto &[name, m] : typed.methods)
            write(9, m.name, descriptor(m), m.slots,
                  [&] { steps(m.body, m.source->loc.file == entry); });
        for (auto &name : std::set<std::string>(helpers))
            helper(name);
        Bytes fields;
        auto field = [&](const std::string &name, const Type &t) {
            fields.u2(0x1008); // static synthetic
            fields.u2(pool.utf8(name));
            fields.u2(pool.utf8(t.descriptor()));
            fields.u2(0);
        };
        field("$log", log);
        for (auto &[name, g] : typed.globals)
            field(name, g.type);
        Bytes tail;
        tail.u2(0x31); // public final super
        tail.u2(pool.type(self));
        tail.u2(pool.type("java/lang/Object"));
        tail.u2(1);
        tail.u2(pool.type("net/fabricmc/api/ModInitializer"));
        tail.u2(static_cast<unsigned>(typed.globals.size() + 1));
        tail.data += fields.data;
        tail.u2(static_cast<unsigned>(methods.size()));
        for (auto &m : methods)
            tail.data += m;
        tail.u2(1);
        tail.u2(pool.utf8("SourceFile"));
        tail.u4(2);
        tail.u2(pool.utf8(fs::path(entry).filename().string()));
        Bytes out;
        out.u4(0xcafebabe);
        out.u2(0);
        // Version 50 (Java 6) is the last one the JVM verifies without StackMapTable frames, by
        // inferring types as older JVMs did. TODO: write frames (see Code::method) and raise
        // this; versions 52 and later also allow static methods of interfaces and lambdas.
        out.u2(50);
        out.u2(pool.count);
        return out.data + pool.bytes.data + tail.data;
    }
};

// The jar ----------------------------------------------------------------------------------------
uint32_t crc32(const std::string &data) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            t[i] = i;
            for (int k = 0; k < 8; ++k)
                t[i] = t[i] & 1 ? 0xedb88320u ^ (t[i] >> 1) : t[i] >> 1;
        }
        return t;
    }();
    uint32_t c = ~0u;
    for (unsigned char b : data)
        c = table[(c ^ b) & 0xff] ^ (c >> 8);
    return ~c;
}
// A zip of stored (uncompressed) entries with a fixed date, so equal programs give equal jars.
std::string zip(const std::vector<std::pair<std::string, std::string>> &files) {
    std::string out, directory;
    auto little = [](std::string &s, uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i)
            s += static_cast<char>(v >> (8 * i));
    };
    for (auto &[name, data] : files) {
        std::string common;
        little(common, 20, 2);            // version needed
        little(common, 0x800, 2);         // UTF-8 names
        little(common, 0, 2);             // stored
        little(common, 0x00210000, 4);    // 1980-01-01 00:00
        little(common, crc32(data), 4);
        little(common, static_cast<uint32_t>(data.size()), 4);
        little(common, static_cast<uint32_t>(data.size()), 4);
        little(common, static_cast<uint32_t>(name.size()), 2);
        little(common, 0, 2); // extra field
        directory += "PK\x01\x02";
        little(directory, 20, 2);
        directory += common;
        little(directory, 0, 2); // comment
        little(directory, 0, 2); // disk
        little(directory, 0, 2); // internal attributes
        little(directory, 0, 4); // external attributes
        little(directory, static_cast<uint32_t>(out.size()), 4);
        directory += name;
        out += "PK\x03\x04" + common + name + data;
    }
    auto start = static_cast<uint32_t>(out.size());
    out += directory + "PK\x05\x06";
    little(out, 0, 4);
    little(out, static_cast<uint32_t>(files.size()), 2);
    little(out, static_cast<uint32_t>(files.size()), 2);
    little(out, static_cast<uint32_t>(directory.size()), 4);
    little(out, start, 4);
    little(out, 0, 2);
    return out;
}
std::string json(const std::string &s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\')
            out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) {
            static const char *hex = "0123456789abcdef";
            out += std::string("\\u00") + hex[(c >> 4) & 15] + hex[c & 15];
        } else
            out += c;
    }
    return out + "\"";
}

// jar.cw beside the source file: entries of its "Jar" section, in the Cogwheel format (headings
// are sections, `> key = value` lines are entries, the rest is text).
struct Config {
    std::string id, name, version = "0.1.0", description, className, classpath;
};
Config readConfig(const std::string &filename) {
    Config c;
    auto source = fs::absolute(filename);
    for (char ch : source.stem().string())
        c.id += std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'
                    ? static_cast<char>(std::tolower(static_cast<unsigned char>(ch)))
                    : '-';
    auto path = source.parent_path() / "jar.cw";
    Location loc{1, 1, path.string()};
    auto idLoc = fs::exists(path) ? loc : Location{1, 1, source.string()};
    std::ifstream in(path, std::ios::binary);
    std::string line, fence;
    bool inside = false;
    const std::map<std::string, std::string *> keys = {
        {"id", &c.id},           {"name", &c.name},       {"version", &c.version},
        {"description", &c.description}, {"class", &c.className}, {"classpath", &c.classpath}};
    for (int number = 1; std::getline(in, line); ++number) {
        auto text = trim(line);
        if (line.find_first_not_of(' ') > 3 && line.find_first_not_of(' ') != std::string::npos)
            continue;
        if (text.rfind("```", 0) == 0 || text.rfind("~~~", 0) == 0) {
            auto mark = text.substr(0, 3);
            if (fence.empty())
                fence = mark;
            else if (fence == mark)
                fence.clear();
            continue;
        }
        if (!fence.empty() || text.empty())
            continue;
        if (text[0] == '#') {
            auto level = text.find_first_not_of('#');
            if (level != std::string::npos && level <= 6 && (text[level] == ' ' || text[level] == '\t')) {
                auto title = trim(text.substr(level));
                if (auto end = title.find_last_not_of('#');
                    end != std::string::npos && end + 1 < title.size() && title[end] == ' ')
                    title = trim(title.substr(0, end));
                inside = title == "Jar";
            }
            continue;
        }
        auto equals = text.find('=');
        if (text[0] != '>' || equals == std::string::npos || !inside)
            continue;
        auto key = trim(text.substr(1, equals - 1)), value = trim(text.substr(equals + 1));
        if (key.empty())
            continue;
        if (value.size() > 1 && value.front() == '"' && value.back() == '"') {
            std::string plain;
            for (size_t i = 1; i + 1 < value.size(); ++i) {
                char ch = value[i];
                if (ch == '\\' && i + 2 < value.size()) {
                    ch = value[++i];
                    ch = ch == 'n' ? '\n' : ch == 'r' ? '\r' : ch == 't' ? '\t' : ch;
                }
                plain += ch;
            }
            value = plain;
        }
        loc.line = number;
        auto it = keys.find(key);
        if (it == keys.end())
            throw Error(loc, "unknown jar setting '" + key +
                                 "' (id, name, version, description, class, classpath)");
        *it->second = value;
        if (key == "id")
            idLoc = loc;
    }
    auto valid = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
    };
    if (c.id.size() < 2 || c.id.size() > 64 || c.id[0] < 'a' || c.id[0] > 'z' ||
        !std::all_of(c.id.begin(), c.id.end(), valid))
        throw Error(idLoc, "'" + c.id + "' cannot be a jar id (2 to 64 of a-z, 0-9, - and _, "
                                        "starting with a letter); set `> id` in jar.cw");
    if (c.name.empty())
        c.name = c.id;
    if (c.className.empty()) {
        c.className = c.id + ".Main";
        std::replace(c.className.begin(), c.className.end(), '-', '_');
    }
    if (c.className.find_first_of(";[/<> ") != std::string::npos || c.className.front() == '.' ||
        c.className.back() == '.' || c.className.find("..") != std::string::npos)
        throw Error(loc, "'" + c.className + "' is not a Java class name");
    // The class path is written with commas, relative to jar.cw.
    std::istringstream parts(c.classpath);
    c.classpath.clear();
#ifdef _WIN32
    const char separator = ';';
#else
    const char separator = ':';
#endif
    for (std::string part; std::getline(parts, part, ',');) {
        part = trim(part);
        if (part.empty())
            continue;
        auto full = (path.parent_path() / part).lexically_normal();
        if (!fs::exists(full))
            throw Error(loc, "classpath entry " + full.string() + " does not exist");
        c.classpath += (c.classpath.empty() ? "" : std::string(1, separator)) + full.string();
    }
    return c;
}
} // namespace

void compileJar(Program &program, const std::string &filename, const std::string &output,
                bool checkOnly) {
    auto config = readConfig(filename);
    auto entry = fs::weakly_canonical(fs::absolute(filename)).string();
    JavaClasses java(program.javaClasses, config.classpath);
    Typer typed(program, java);
    typed.run(entry);
    if (checkOnly)
        return;
    auto self = slashes(config.className);
    auto bytes = Emitter(typed, self, config.id).run(entry);
    std::string info = "{\n  \"schemaVersion\": 1,\n  \"id\": " + json(config.id) +
                       ",\n  \"version\": " + json(config.version) +
                       ",\n  \"name\": " + json(config.name);
    if (!config.description.empty())
        info += ",\n  \"description\": " + json(config.description);
    info += ",\n  \"environment\": \"*\",\n  \"entrypoints\": { \"main\": [" +
            json(config.className) +
            "] },\n  \"depends\": { \"fabricloader\": \"*\", \"java\": \">=21\" }\n}\n";
    auto data = zip({{"META-INF/MANIFEST.MF", "Manifest-Version: 1.0\r\nCreated-By: Flywheel\r\n\r\n"},
                     {"fabric.mod.json", info},
                     {self + ".class", bytes}});
    auto target = fs::absolute(output.empty() ? fs::path(filename).stem().string() + ".jar" : output);
    if (target.has_parent_path())
        fs::create_directories(target.parent_path());
    std::ofstream out(target, std::ios::binary);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    if (!out)
        throw std::runtime_error("cannot write " + target.string());
}
} // namespace fw
