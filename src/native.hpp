// Shared by the native importers: src/native.cpp (C, C++, Objective-C, Rust, Zig, and the builds)
// and src/native_languages.cpp (Swift, Fortran, Go, and JavaScript).
#pragma once
#include "flywheel/frontend.hpp"
#include <string>
#include <utility>
#include <vector>

namespace fw::native {
std::string readText(const std::string &path);
// Identifiers, numbers, literals (as "" and ''), and punctuation, without comments.
std::vector<std::string> tokenize(const std::string &source, const std::string &language);
std::string join(const std::vector<std::string> &tokens, size_t from, size_t to);
// The parts of tokens [from, to) between top-level commas.
std::vector<std::pair<size_t, size_t>> commaSplit(const std::vector<std::string> &tokens,
                                                  size_t from, size_t to);
// The index of the bracket that closes the one at `open` (tokens.size() if none).
size_t matching(const std::vector<std::string> &tokens, size_t open);
// The Flywheel type of a C scalar in memory ("i32" for int), or "".
std::string scalarType(const std::string &text);
bool isWord(const std::string &token);

int runTool(const std::string &program, const std::vector<std::string> &args, std::string &output);
std::string requireTool(const std::vector<std::string> &names, const std::string &language);
void compileTool(const std::string &program, const std::vector<std::string> &args,
                 const std::string &language, const std::string &source);
// `value` appended unless it is there already.
void addOnce(std::vector<std::string> &list, const std::string &value);

// Each scan fills m.functions; each shim is generated once the functions have their symbols.
void scanSwift(const std::string &source, ForeignModule &m);
std::string swiftShim(const ForeignModule &m);
void scanFortran(const std::string &source, ForeignModule &m);
std::string fortranShim(const ForeignModule &m);
void scanGo(const std::string &source, ForeignModule &m);
void scanJavaScript(const std::string &source, const std::string &path, ForeignModule &m);
// The Emscripten library (m.shim) and the script that loads the module (m.script).
void javaScriptShim(const std::string &path, ForeignModule &m);

// Builds one module in `directory` as `output` (written whole or not at all). A static build adds
// what the program's link needs to `build`.
void buildSwift(const ForeignModule &m, const std::string &directory, const std::string &output,
                bool shared, const std::vector<std::string> &compileFlags,
                const std::vector<std::string> &linkFlags, ForeignBuild &build);
void buildFortran(const ForeignModule &m, const std::string &directory, const std::string &output,
                  bool shared, const std::vector<std::string> &compileFlags,
                  const std::vector<std::string> &linkFlags, ForeignBuild &build);
// All Go modules share one library, and with it one Go runtime.
void buildGo(const std::vector<const ForeignModule *> &modules, bool shared, ForeignBuild &build);
void buildJavaScript(const std::vector<const ForeignModule *> &modules, ForeignBuild &build);
} // namespace fw::native
