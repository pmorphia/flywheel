#pragma once
#include "flywheel/frontend.hpp"
#include <functional>

namespace fw {
// flywheel --jar: compiles a loaded program to Java bytecode and writes a jar that runs with
// `java -jar` (src/jvm.cpp). An empty `output` is the source file's name with .jar. Settings come
// from jar.cw beside the source file. Throws Error for what only native code can do.
void compileJar(Program &program, const std::string &filename, const Options &base,
                const std::string &output);
// --jar --native: compiles the program to base.object as native code for a library that Java loads,
// and puts the library `link` makes of it in the jar.
void compileNativeJar(Program &program, const std::string &filename, const Options &base,
                      const std::string &output, const std::function<std::string()> &link);
// --check --jar
void checkJar(Program &program, const std::string &filename, const Options &base, bool native);
} // namespace fw
