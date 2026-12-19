#pragma once
#include "flywheel/frontend.hpp"

namespace fw {
// flywheel --jar: type-checks a loaded program against the subset --jar supports, compiles it to
// one Java class, and writes a jar that Fabric Loader loads (src/jvm.cpp). An empty `output` is
// the source file's name with .jar. With `checkOnly` nothing is written. Throws Error for
// anything outside the subset.
void compileJar(Program &program, const std::string &filename, const std::string &output,
                bool checkOnly);
} // namespace fw
