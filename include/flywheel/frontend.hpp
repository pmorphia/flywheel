#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace fw {
struct Location {
    int line = 1, column = 1;
    std::string file;
};
struct Error : std::runtime_error {
    Location loc;
    Error(Location p, const std::string &s) : std::runtime_error(s), loc(p) {}
};
struct Token {
    std::string text, kind;
    Location loc;
    int depth = 0; // open delimiters before the token; newlines inside lambdas use it
    bool spaced = true; // whitespace (or the start of input) precedes the token
    int endLine = 0, endColumn = 0; // just past the token's last byte
};
// The source range of an expression or statement: from sline:scol up to (not including)
// eline:ecol, in bytes from column 1; eline is 0 when unknown. Tracebacks underline it.
struct Span {
    int sline = 0, scol = 0, eline = 0, ecol = 0;
};
// `names` are capitalized spellings of keywords that are names in the source around this text (an
// interpolation's file); see keywordNames.
std::vector<Token> lex(const std::string &source, const std::set<std::string> &names = {});
std::set<std::string> keywordNames(const std::vector<Token> &tokens);
// The lines of a block's body: after `open`, up to `close`, which it includes when the closing word
// is not the first on its line. For the formatter.
struct BodyLines {
    int open = 0, close = 0;
    int depth = 0; // delimiters open inside the body
    bool braces = false, closerFirst = true;
};
struct Function;
struct Expr {
    std::string kind, text;
    bool grouped = false, outer = false;
    // element: written without its closing tag (`<conf key="a">`), closed by an enclosing
    // element's closing tag. Only void tags and components may be; see hoistVoidChildren.
    bool implicitClose = false;
    Location loc;
    Span span;
    std::vector<std::unique_ptr<Expr>> args;
    std::vector<std::string> names;
    std::shared_ptr<Function> lambda;
};
using EP = std::unique_ptr<Expr>;
struct Stmt {
    std::string kind, name, type, op;
    // declare: the negated alias of a bool (`bool enabled/disabled = true` names `disabled`).
    std::string alias;
    Location loc;
    Span span; // the statement's first line (a block's header)
    EP expr, target;
    std::vector<std::unique_ptr<Stmt>> body, other, finalizer;
    std::vector<std::string> catchTypes, catchNames;
    std::vector<Location> catchLocations; // try: where each catch clause starts
    std::vector<std::vector<std::unique_ptr<Stmt>>> catches;
    // match: catches holds case bodies; each case has value patterns, or a type pattern in
    // catchTypes with an optional binding in catchNames, and an optional guard.
    std::vector<std::vector<EP>> patterns;
    std::vector<EP> guards;
};
using SP = std::unique_ptr<Stmt>;
struct Param {
    std::string name, type;
    EP value;
    Location loc;
    bool isPrivate = false, readonly = false; // class fields only
    bool isProtected = false; // class fields only: visible in the class and its subclasses
    // Parameters of natively imported functions: `pointee` is the element type of a C pointer
    // parameter (a Flywheel type, or "void"), so an array of that type can be passed by address;
    // `callback` is the shim function that turns a closure into a C function pointer.
    std::string pointee, callback;
};
// Function and Class declare noexcept moves because MSVC's std::map move constructor is not
// noexcept. Without these, std::vector<Function> would copy on reallocation, and copying fails
// on the unique_ptrs inside (error "'std::construct_at': no matching overloaded function").
struct Function {
    Function() = default;
    Function(Function &&) noexcept = default;
    Function &operator=(Function &&) noexcept = default;
    std::string name, result, owner;
    Location loc;
    std::vector<Param> params;
    std::vector<SP> body;
    bool abstract = false; // interface method signature without a body
    bool isPrivate = false; // methods only
    bool isProtected = false; // methods only: visible in the class and its subclasses
    // A static method (`static function make()`) is a top-level function with no receiver;
    // staticOf names its class, whose private and protected members it may use.
    std::string staticOf;
    std::vector<std::string> typeParams;
    // Constraints on type parameters (`T implements Comparable`), by parameter name.
    std::map<std::string, std::string> typeBounds;
    // Functions of a natively imported module (C, C++, Rust, Go, ...): the C symbol of the generated
    // shim that the compiler calls instead of emitting a body (see src/native.cpp).
    std::string foreign;
};
struct Class {
    Class() = default;
    Class(Class &&) noexcept = default;
    Class &operator=(Class &&) noexcept = default;
    std::string name;
    // Base classes in declaration order (`class C extends A, B`). Fields are inherited in this
    // order, each shared ancestor once; methods resolve along the linearization (see mro).
    std::vector<std::string> bases;
    Location loc;
    std::vector<Param> fields;
    std::vector<Function> methods;
    std::vector<std::string> interfaces, typeParams;
    std::map<std::string, std::string> typeBounds;
    bool isInterface = false;
    // `struct Name`: a value type. Its fields are numbers, bools, chars, enums, and other
    // structs; values are copied on assignment and live in registers and stack slots.
    bool isStruct = false;
    // Enums with data become a base class whose subclasses are the variants: `variants` on the
    // base lists them, and each variant class names its enum in `variantOf`.
    std::vector<std::string> variants;
    std::string variantOf;
};
struct Enum {
    std::string name;
    Location loc;
    std::vector<std::string> members;
};
// A markup element family (`elements name ... end`): tag names with their allowed attributes.
struct FamilyTag {
    std::set<std::string> attributes;
    bool anyAttribute = false, isVoid = false;
};
struct ElementFamily {
    std::string name;
    Location loc;
    std::map<std::string, FamilyTag> tags;
};
// A source in another language, imported with `import c name` and the like (isForeignLanguage): the
// functions found in it and the generated shim that exposes them to Flywheel through C symbols.
struct ForeignFunction {
    std::string name, result;                // Flywheel types: int, double, bool, string, void,
                                             // "struct:Name", or function<...> for callbacks
    std::vector<std::string> params;         // Flywheel parameter types
    std::vector<std::string> nativeParams;   // the source's own parameter types
    std::vector<std::string> pointees;       // element types of pointer parameters ("" if none)
    std::vector<std::string> callbacks;      // bind functions of callback parameters ("" if none)
    std::string nativeResult, symbol;
};
// A C struct whose fields are numbers, bools, pointers, fixed arrays of those, and other such
// structs: it becomes a Flywheel struct with the same layout. Field types are Flywheel types,
// or "struct:Name" for a nested struct of the same source.
struct ForeignStruct {
    std::string name;
    std::vector<std::pair<std::string, std::string>> fields;
};
// A C function pointer type a foreign function takes: closures passed for it go through one of
// a fixed set of trampolines in the shim.
struct ForeignCallback {
    std::string result, cResult;               // Flywheel and C result types
    std::vector<std::string> params, cParams;  // Flywheel and C parameter types
    std::string cType;                         // the C function pointer type, for casts
    std::string symbol;                        // the bind function: closure -> function pointer
};
struct ForeignModule {
    std::string language, source, shim, key; // key: hash identifying the source and shim
    std::string script; // JavaScript: the code that loads the module before main() starts
    Location loc;       // the import
    std::vector<ForeignFunction> functions;
    std::vector<ForeignStruct> structs;
    std::vector<ForeignCallback> callbacks;
    // From `// flywheel: link|pkg|cflags|ldflags ...` comments in the source: extra
    // compiler flags, linker flags, and pkg-config packages (resolved when the module is built).
    std::vector<std::string> compileFlags, linkFlags, packages;
    // The same for --web builds: directives with no platform or `flywheel(web):`.
    std::vector<std::string> webCompileFlags, webLinkFlags, webPackages;
};
// The words after `import` that name a language (c, cxx, objc, rust, zig, swift, fortran, go, js,
// java), its name for messages, and the extensions of its source files in search order.
bool isForeignLanguage(const std::string &word);
std::string languageName(const std::string &language);
std::vector<std::string> foreignExtensions(const std::string &language);
// Reads the functions of a foreign source file and generates its shim.
ForeignModule scanForeign(const std::string &language, const std::string &path);
// Compiles foreign modules into link inputs. `shared` builds shared libraries for the in-process
// JIT; otherwise objects or static libraries for linking. Results are cached by content.
struct ForeignBuild {
    std::vector<std::string> inputs, flags;
};
ForeignBuild buildForeign(const std::vector<ForeignModule> &modules, bool shared, bool web = false);
// An Emscripten tool (emcc, em++) for --web: next to the emcc Flywheel was built with, on PATH, or
// in the usual install locations. Throws when Emscripten is not installed.
std::string emscriptenTool(const std::string &name);
// Sources named by URL (https://, http://, ftp://, ftps://, sftp://, scp://, ssh://, file://).
bool isUrl(const std::string &text);
// Downloads a URL's contents (file:// reads the local file); throws std::runtime_error.
std::string fetchUrl(const std::string &url);
// Like fetchUrl, but returns false instead of throwing when the resource does not exist.
bool tryFetchUrl(const std::string &url, std::string &contents);
// A directory under Flywheel's cache (XDG_CACHE_HOME, ~/.cache, or %LOCALAPPDATA%), created.
std::string cacheDirectory(const std::string &kind);
// A short stable hash (hex) of text, for cache keys and generated symbol names.
std::string contentHash(const std::string &text);
// The local path of a file:// URL, or "" for other text.
std::string fileUrlPath(const std::string &url);
// Stores `contents` in the download cache under the URL's file name and returns the local path.
std::string cacheDownload(const std::string &url, const std::string &contents);
// A unit namespace (`unitns time`) and its units (`unit time.s = 1`). Units apply to every
// numeric type: quantity values such as `15s` are instances of two hidden classes, one for
// integer amounts and one for floating-point amounts (src/units.cpp).
struct UnitNamespace {
    std::string name;
    Location loc;
    std::vector<std::string> units, factors; // in declaration order; factors as written
    std::vector<Location> unitLocations;
    std::string intClass, realClass; // hidden class names
    // Set by the module loader: a unique identifier for the namespace (its qualified hidden
    // class), and for an imported one how the importing module spells its hidden names
    // ("" or "metric.").
    std::string key, ref, module;
};
// The identifier that names namespace `ns` in equivalence methods (__fwu_as__<key>).
std::string unitKey(const UnitNamespace &ns);
// `unitconv 1metric_length.m / 1time.s = 1metric_speed.mps`: relates three namespaces.
struct UnitConversion {
    Location loc;
    // "*" or "/"; "=" for `unitconv 1length.ft = 0.3048metric.length.m`, two namespaces that
    // measure the same thing (only [0] and [1] are used; a namespace may be module-qualified).
    std::string op;
    std::string amounts[3], namespaces[3], units[3];
};
// `extend module.Class` at the top of a file: the parser imports the module as `alias` and declares
// `object`, an instance of the class, whose public members the loader makes names of the file.
struct Extension {
    std::string alias, object, className;
    Location loc;
};
struct Program {
    std::vector<Extension> extensions;
    std::vector<Function> functions;
    std::vector<Class> classes;
    std::vector<Enum> enums;
    std::vector<ElementFamily> families;
    bool svg = false;
    std::vector<SP> body;
    std::map<std::string, EP> components;
    // Components declared `void component`: used like void elements, with no children.
    std::set<std::string> voidComponents;
    std::map<std::string, std::string> imports;
    // Native imports by alias: a language word (isForeignLanguage; absent for Flywheel modules).
    std::map<std::string, std::string> importKinds;
    std::vector<ForeignModule> foreign; // merged program: every natively imported module
    // Merged program: Java classes named by `import java a.b.C`, and where the first import is.
    // Expressions and types spell them $java$a.b.C. Only --jar compiles them (src/jvm.cpp).
    std::map<std::string, Location> javaClasses;
    std::vector<std::string> importOrder;
    std::map<std::string, Location> importLocations;
    bool html = false;
    std::set<std::string> wildcards, privateNames;
    std::set<std::string> reexports; // aliases of `public import name.*`
    std::vector<UnitNamespace> unitNamespaces;
    std::vector<UnitConversion> unitConversions; // consumed by lowerUnits
    // Static members (`static int count`, `static function make()`) become a module global or
    // top-level function with a hidden name, Class$member; `Class.member` resolves to it. Maps
    // the hidden name to its class and access ("", "private", or "protected").
    std::map<std::string, std::pair<std::string, std::string>> statics;
    // Set by the parser when the source uses the built-in vector2/3/4 or slice types (or `a:b`):
    // the module loader then makes the prelude's names (stdlib/fw/_prelude.fw) visible in it.
    bool usesPrelude = false;
    // Merged program: the hidden prefix of the prelude's names ("$m3$"), empty when not loaded.
    std::string prelude;
    // Calls written without parentheses (`print 1, 2`): sline:scol is just past the callee and
    // eline:ecol just past the last argument. Editors show them as `print(1, 2)`.
    std::vector<Span> bareCalls;
};
class Parser {
    std::vector<Token> tokens;
    // Every name written after `function`, `class` or `struct` in the tokens: such a name followed
    // by a sign or a spaced bracket starts an outer call (see outer). Collected once, up front.
    std::unordered_set<std::string> declaredCallables;
    size_t pos = 0;
    std::vector<int> bodyDepths;
    std::vector<Span> bareCalls;
    size_t index(size_t n);
    Token &peek(size_t n = 0);
    Token take();
    bool accept(const std::string &s);
    Token expect(const std::string &s);
    Token identifier();
    void newlines();
    void finish();
    bool typedDeclaration();
    bool aliasDeclaration(); // `bool name/negated = ...`
    std::string type();
    std::vector<std::string> typeParameters(std::map<std::string, std::string> *bounds = nullptr);
    std::string typeArguments(bool allowSpace = false);
    std::string markupName(); // a tag or attribute name such as my-card or stroke-width
    EP expression(int precedence = 0);
    EP operators(EP e, int precedence);
    EP which(EP sequence);
    int whichDepth = 0; // inside a `which` condition, `.name` and a leading comparison use the item
    EP prefix();
    EP prefixInner();
    SP statementInner();
    EP outer();
    EP markup();
    EP stringExpr(const Token &t);
    SP statement();
    // `takesElse`, `takesCatch`: the statement the block is in, not ended by `}`, can still take an
    // `else` or a `catch`.
    std::vector<SP> block(bool takesElse = false, bool takesCatch = false);
    int elseOpen = 0, catchOpen = 0;
    // A body in braces, or on the lines up to `end`.
    struct Body {
        bool braces = false;
        int line = 0, depth = 0;
        std::pair<int, int> key;
    };
    Body openBody();
    void recordBody(const Body &body);
    void closeBody(const Body &body);
    bool bodyEnds();
    bool toBody();
    bool doBody(std::vector<SP> &out, bool takesElse = false);
    std::vector<SP> loopBody();
    void ifBodies(Stmt &s, bool chain);
    bool elseFollows(bool chain);
    void elseBody(std::vector<SP> &out, bool chain);
    bool ends(size_t n = 0);        // at the end of a statement
    bool opensBraces(size_t n = 0); // at `{`
    bool soft(const std::string &word, size_t n = 0); // at a soft keyword, in any case
    std::set<std::string> names; // capitalized spellings of keywords that are names here
    bool runs();               // `run` (a soft keyword) introduces a one-call body
    std::vector<SP> runBody(); // the call after `run`, with no `end`
    std::vector<SP> pending; // extra statements produced by the last statement (destructuring)
    bool noTernary = false;  // case patterns: `if` starts the guard, not `x if c else y`
    // Map literal keys and the parts of a subscript slice end at ':' instead of reading `a:b`;
    // brackets inside them start a fresh context.
    int colonStop = 0;
    bool usesPrelude = false; // names vector2/3/4 or slice, or writes a slice (see Program)
    EP subscript();          // the index of `x[...]`: an expression, or a slice `a:b:c` with parts left out
    EP callArgument();       // an argument in parentheses: an expression or `name=value`
    static std::string literalType(const Expr &value);
    bool extendAhead();
    void extension(Program &p);
    bool modifierAhead();    // public/private/protected/static (soft keywords) start a declaration
    std::vector<EP> decorators(); // `memoize function f` / `register class C`: the decorators
    EP spawn();              // `spawn call`: the call on a new thread (a thread.task)
    EP matchExpression();    // `match x` / `case p => value` / `else => value` / `end`
    // The cases of a match; `arrows` parses `=> value` bodies (a match expression).
    void matchCases(Stmt &s, bool arrows);
    int temporaries = 0;
    // `function name(...)`; in a class also `constructor(...)` and `destructor`, which `keyword`
    // names when the caller has seen it.
    Function function(const std::string &owner = "", bool signatureOnly = false,
                      const std::string &keyword = "");
    EP lambda();

  public:
    explicit Parser(std::vector<Token> t);
    void spanFrom(Expr &e, int line, int column); // e covers line:column to the last token taken
    // Names declared `void component` in this source (and in the source an embedded
    // expression's parser belongs to): `<Name>` needs no closing tag.
    std::set<std::string> voidComponents;
    Program parse();
    std::map<std::pair<int, int>, BodyLines> bodies; // by where each opens
    bool complete = false; // the whole source was parsed (an error came later, from lowering)
    // The module loader lowers units itself, once the imported modules' namespaces are known.
    bool deferUnits = false;
};
Program loadProgram(const std::string &filename);
// Lowers reactive variables (`reactive`, `computed`, `when`) and negated bool aliases into
// ordinary declarations, closures, and watcher lists (src/lower.cpp). Parser::parse runs it.
void lowerReactive(Program &program);
// Unit namespaces (`unitns`, `unit`, `unitconv`) become hidden quantity classes (src/units.cpp).
// `imported` are the namespaces of imported modules, which `unitconv` may relate; their hidden
// names are the unqualified ones, which the importing module resolves. When `strict` is false
// (parsing a file on its own), relations naming namespaces it does not know are skipped.
void lowerUnits(Program &program, const std::vector<UnitNamespace> &imported = {},
                bool strict = false);
EP clone(const Expr &e);
SP clone(const Stmt &s);
Function clone(const Function &f);
Class clone(const Class &c);
// Hot reload (flywheel -r --hot): the first compile of a program records what is running, and
// each reload compile checks the new code against it and links only the changed modules'
// functions (see Compiler::hotTransform in src/compiler.cpp and HotSession in src/main.cpp).
struct HotReload {
    std::map<std::string, std::string> files;      // module prefix ($m1$) -> source file
    std::set<std::string> prefixes;                // the modules whose functions reload
    std::set<std::string> symbols;                 // functions and globals the program defines
    std::map<std::string, std::string> signatures; // reloadable function -> its LLVM type
    std::string layout;                            // classes, fields, enums, and module order
    int generation = 0;                            // 0: the first compile; n: the nth reload
    std::vector<std::string> reloaded;             // out: the functions a reload replaces
};
struct JarBuild; // flywheel/java.hpp
struct Options {
    int optimization = 0;
    bool debug = false; // emit DWARF line tables
    bool coverage = false; // count executions of each source line (flywheel --test --coverage)
    bool race = false;     // detect data races at run time (--race)
    std::string ir, object, desktopBackend;
    // What a top-level `return` of an element or fragment does: "desktop" shows it in a window,
    // "serve" serves it over HTTP at serveHost:servePort, "check" only type-checks it. Empty
    // (run and build) rejects markup; a top-level `return` of an int exits with that status.
    // "value" (export, debug, flywheel.run) accepts a return of any value and exits with 0.
    std::string entry, serveHost = "127.0.0.1";
    int64_t servePort = 8000;
    std::string *objectData = nullptr; // receives the object file in memory when set
    // The compiler executable, which the `flywheel` module runs (flywheel.run and friends).
    std::string compilerPath;
    // Set for --build: __file__ and __dir__ are found at run time from the executable's location
    // instead of naming the source tree it was built from.
    bool relocatable = false;
    // --web: compile for wasm32 (Emscripten) instead of the host.
    bool web = false;
    // Receives warnings (such as a `catch "Name"` that nothing throws) when set; otherwise
    // they are printed to stderr as file:line:column: warning: message.
    std::vector<Error> *warnings = nullptr;
    JarBuild *jar = nullptr;  // set for --jar
    HotReload *hot = nullptr; // set for hot reload: the first compile, then each reload
};
void compile(Program &program, const std::string &filename, const Options &options);
// Re-indents source by block structure (4 spaces), keeping multi-line tokens unchanged.
std::string format(const std::string &source);
// Language server over stdio (JSON-RPC): diagnostics and document formatting.
int languageServer();
// Loads a program, preferring in-memory `overlay` text for paths it contains.
Program loadProgram(const std::string &filename,
                    const std::map<std::string, std::string> &overlay);
// Library modules written in Flywheel and embedded in the compiler, by module name.
const std::map<std::string, std::string> &libraryModules();
// Installed packages (see src/package.cpp; Pulley installs them). Flywheel only resolves them.
// The executable's path locates the installation-wide modules directory.
void setExecutablePath(const std::string &path);
std::string globalModulesDirectory();
// Directories searched for packages: every .flywheel-modules at or above the file, nearest
// first, then the global one.
std::vector<std::string> moduleDirectories(const std::string &sourceFile);
// Packages visible to a source file: import name -> package directory.
std::map<std::string, std::string> packageRoots(const std::string &sourceFile);
// The main module file of a package: `main` in its pulley.toml, else <name>.fw, main.fw, lib.fw.
std::string packageMain(const std::string &directory, const std::string &name);
// `flywheel --doc`: renders documentation comments of a module (and its imports) to HTML.
int docCommand(const std::vector<std::string> &args);
} // namespace fw
