// Java classes named by `import java a.b.C`, as the compiler sees them: their public members, read
// from the JDK's javap, and which member a call means.
#pragma once
#include "flywheel/frontend.hpp"
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
class Module;
}
namespace fw {
// The Flywheel type of a Java class is this prefix and the class's name: $java$java.util.List.
inline const std::string javaPrefix = "$java$";

std::string slashes(std::string name); // java.util.List -> java/util/List
std::string dots(std::string name);
// "(JLjava/lang/String;)V" -> J, Ljava/lang/String;
std::vector<std::string> javaParameters(const std::string &descriptor);
std::string javaResult(const std::string &descriptor);
// The Flywheel type of a Java descriptor ("I" -> i64); an array's is
// the prefix and its descriptor, and serves only to pass it on.
std::string javaType(const std::string &descriptor);

struct JavaMember {
    std::string owner;            // internal name: java/util/List
    std::string name, descriptor; // a constructor is named <init>, a checked cast <cast>
    bool isStatic = false, isField = false, onInterface = false;
};
struct JavaClass {
    bool isInterface = false, isAbstract = false;
    std::vector<std::string> supers; // internal names
    std::vector<JavaMember> members;
};
class JavaClasses {
    std::string classpath;
    std::map<std::string, std::optional<JavaClass>> known; // by internal name
    static std::string tool();
    void parse(const std::string &text);
    void load(const std::vector<std::string> &names);
    void collect(const std::string &name, const std::string &member, bool field,
                 std::vector<JavaMember> &out);
    int fit(const std::string &from, const std::string &to);

  public:
    JavaClasses(const std::map<std::string, Location> &imported, const std::string &classpath);
    const JavaClass *find(const std::string &internal);
    bool extends(const std::string &name, const std::string &base); // internal names
    // The method, constructor (<init>), or field meant, with the Flywheel types of its arguments.
    // `object` tells an instance member from a static one. Throws Error at `loc`.
    JavaMember choose(const Location &loc, const std::string &internal, const std::string &name,
                      const std::vector<std::string> &arguments, bool object);
    JavaMember field(const Location &loc, const std::string &internal, const std::string &name,
                     bool object);
};

// A function of the program as Java code calls it, with Flywheel types.
struct JarFunction {
    std::string symbol, name; // in the module; in the class
    std::vector<std::string> parameters;
    std::string result;
};
// What --jar asks of the compiler (Options::jar).
struct JarBuild {
    // Native: the object file goes into the jar and reaches Java through JNI. Otherwise the
    // module uses no memory of its own and calls `portable` runtime functions only, and `emit`
    // turns it into bytecode.
    bool native = false;
    std::string launcher; // native: the Java class that loads the library (internal name)
    std::string classpath;
    std::function<bool(const std::string &)> portable;
    std::function<void(llvm::Module &, const std::vector<JavaMember> &,
                       const std::vector<JarFunction> &)>
        emit;
};
} // namespace fw
