// flywheel --jar: writes a compiled program as Java bytecode in a .jar.
//
// The program is compiled as usual (src/compiler.cpp), to LLVM IR that keeps no memory of its own:
// values are numbers and references, and everything else is done by runtime functions. This file
// translates that IR, instruction by instruction, to one Java class. The runtime functions it calls
// (fw_*) are the static methods of a second implementation of the runtime, in Java
// (runtime/java/flywheel/runtime), which is embedded in the compiler and copied into every jar.
//
//   RuntimeClasses  the embedded Java runtime: its classes, and the types of its methods
//   ConstantPool    the constants of a class file
//   Body            one method's bytecode: instructions, labels, stack depth, stack map frames
//   Translator      LLVM functions to methods
//   writeJar        the zip around the classes
//
// How IR maps to the JVM: i64, float, and double are themselves; smaller integers are Java ints,
// kept sign-extended; a pointer is an Object. An SSA value lives in a local variable, unless the one
// instruction that uses it can compute it in place. Variables that the runtime would otherwise
// find by address (fw_root, fw_store) are locals too, so fw_store returns the new value instead.
// C strings are constant Java strings with one char per byte; equal ones are the same object, which
// gives class names the identity the program compares. Function pointers are method handles.
#include "flywheel/jvm.hpp"
#include "flywheel/java.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/Compression.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/Scalar/ADCE.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/InstSimplifyPass.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>

// The Java runtime, written by cmake/EmbedJava.cmake: for each class its file name, a NUL, its size
// in 4 bytes, and its bytes. Empty when Flywheel was built without a JDK.
extern const unsigned char fwJavaRuntime[];
extern const size_t fwJavaRuntimeSize;

namespace fw {
namespace {
namespace fs = std::filesystem;
// Where the Java runtime goes in the jar: a package below the program's own, so that several jars
// can be on one class path.
const std::string embeddedPackage = "flywheel/runtime/";
std::string runtimePackage = embeddedPackage;
const std::string objectClass = "java/lang/Object", stringClass = "java/lang/String",
                  handleClass = "java/lang/invoke/MethodHandle";
std::string trim(const std::string &s) {
    auto a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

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
// A byte string as UTF-8 text with one character (U+0000 to U+00FF) per byte.
std::string latin(const std::string &bytes) {
    std::string out;
    for (unsigned char c : bytes)
        if (c < 0x80)
            out += static_cast<char>(c);
        else {
            out += static_cast<char>(0xc0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 63));
        }
    return out;
}
class ConstantPool {
    std::unordered_map<std::string, unsigned> entries; // by encoded entry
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
    unsigned single(unsigned tag, unsigned index) {
        Bytes e;
        e.u1(tag);
        e.u2(index);
        return add(e);
    }

  public:
    Bytes bytes;
    unsigned count = 1;
    unsigned utf8(const std::string &s) {
        auto encoded = modifiedUtf8(s);
        if (encoded.size() > 0xffff)
            throw std::runtime_error("internal error: a Java constant is too long");
        Bytes e;
        e.u1(1);
        e.u2(static_cast<unsigned>(encoded.size()));
        e.data += encoded;
        return add(e);
    }
    unsigned type(const std::string &internal) {
        return single(7, utf8(internal));
    }
    unsigned string(const std::string &s) {
        return single(8, utf8(s));
    }
    unsigned int32(int32_t v) {
        Bytes e;
        e.u1(3);
        e.u4(static_cast<uint32_t>(v));
        return add(e);
    }
    unsigned float32(uint32_t bits) {
        Bytes e;
        e.u1(4);
        e.u4(bits);
        return add(e);
    }
    unsigned int64(int64_t v) {
        Bytes e;
        e.u1(5);
        e.u8(static_cast<uint64_t>(v));
        return add(e, 2);
    }
    unsigned float64(uint64_t bits) {
        Bytes e;
        e.u1(6);
        e.u8(bits);
        return add(e, 2);
    }
    // tag 9: a field, 10: a method, 11: an interface method
    unsigned member(unsigned tag, const std::string &owner, const std::string &name,
                    const std::string &descriptor) {
        auto n = utf8(name), d = utf8(descriptor);
        return pair(tag, type(owner), pair(12, n, d));
    }
    unsigned handle(const std::string &owner, const std::string &name, const std::string &descriptor) {
        Bytes e;
        e.u1(15);
        e.u1(6); // a static method
        e.u2(member(10, owner, name, descriptor));
        return add(e);
    }
};

// The Java runtime -------------------------------------------------------------------------------
struct RuntimeMethod {
    std::string owner, descriptor;
    bool fails = false; // declares `throws Fail`: called through a wrapper that records the error
};
struct RuntimeClasses {
    std::vector<std::pair<std::string, std::string>> files; // name without .class, bytes
    std::map<std::string, RuntimeMethod> methods;           // those named fw_*

    RuntimeClasses() {
        auto data = reinterpret_cast<const char *>(fwJavaRuntime);
        for (size_t at = 0; at < fwJavaRuntimeSize;) {
            std::string name = data + at;
            at += name.size() + 1;
            size_t size = 0;
            for (int i = 0; i < 4; ++i)
                size = size << 8 | static_cast<unsigned char>(data[at + i]);
            at += 4;
            files.emplace_back(name, read(std::string(data + at, size)));
            at += size;
        }
    }

  private:
    // Notes a class's fw_* methods, and returns the class moved to runtimePackage.
    std::string read(const std::string &file) {
        std::string moved = file.substr(0, 10);
        size_t at = 8;
        auto number = [&](int bytes) {
            uint32_t v = 0;
            for (int i = 0; i < bytes; ++i)
                v = v << 8 | static_cast<unsigned char>(file.at(at++));
            return v;
        };
        auto count = number(2);
        std::vector<std::string> text(count);
        std::vector<uint32_t> classes(count);
        for (uint32_t i = 1; i < count; ++i) {
            auto start = at;
            auto tag = number(1);
            if (tag == 1) {
                auto size = number(2);
                auto &s = text[i] = file.substr(at, size);
                at += size;
                for (size_t k = 0; (k = s.find(embeddedPackage, k)) != std::string::npos; k += runtimePackage.size())
                    s.replace(k, embeddedPackage.size(), runtimePackage);
                moved += '\1';
                moved += static_cast<char>(s.size() >> 8);
                moved += static_cast<char>(s.size());
                moved += s;
                start = at;
            } else if (tag == 5 || tag == 6)
                at += 8;
            else if (tag == 7)
                classes[i] = number(2);
            else
                at += tag == 15 ? 3 : tag == 8 || tag == 16 || tag == 19 || tag == 20 ? 2 : 4;
            moved += file.substr(start, at - start);
            if (tag == 5 || tag == 6)
                ++i;
        }
        moved += file.substr(at);
        at += 2;
        auto self = text[classes[number(2)]];
        at += 2;
        auto interfaces = number(2);
        at += 2 * interfaces;
        for (bool isMethod : {false, true})
            for (auto members = number(2); members; --members) {
                auto flags = number(2);
                auto name = text[number(2)], descriptor = text[number(2)];
                bool fails = false;
                for (auto attributes = number(2); attributes; --attributes) {
                    fails = text[number(2)] == "Exceptions" || fails;
                    auto size = number(4);
                    at += size;
                }
                if (isMethod && (flags & 9) == 9 && name.rfind("fw_", 0) == 0)
                    methods[name] = {self, descriptor, fails};
            }
        return moved;
    }
};

// Bytecode ---------------------------------------------------------------------------------------
namespace op {
enum : unsigned {
    aconst_null = 1, iconst_0 = 3, lconst_0 = 9, fconst_0 = 11, dconst_0 = 14, bipush = 16, sipush = 17,
    ldc = 18, ldc_w = 19, ldc2_w = 20, iload = 21, aload = 25, iload_0 = 26, laload = 47, aaload = 50,
    istore = 54, istore_0 = 59, lastore = 80, aastore = 83, pop = 87, pop2 = 88, dup = 89,
    iadd = 96, isub = 100, imul = 104, idiv = 108, irem = 112, fneg = 118, ineg = 116, ishl = 120, ishr = 122,
    iushr = 124, iand = 126, ior = 128, ixor = 130, i2l = 133, i2f = 134, i2d = 135, l2i = 136, l2f = 137,
    l2d = 138, f2i = 139, f2l = 140, f2d = 141, d2i = 142, d2l = 143, d2f = 144, i2b = 145, i2c = 146,
    i2s = 147, lcmp = 148, fcmpl = 149, fcmpg = 150, dcmpl = 151, dcmpg = 152, ifeq = 153, if_icmpeq = 159,
    if_acmpeq = 165, if_acmpne = 166, go = 167, tableswitch = 170, ireturn = 172, areturn = 176, ret = 177,
    getstatic = 178, putstatic = 179, getfield = 180, invokevirtual = 182, invokespecial = 183,
    invokestatic = 184, invokeinterface = 185, newobject = 187, newarray = 188, anewarray = 189, athrow = 191,
    checkcast = 192, instanceof_ = 193, wide = 196, ifnull = 198, ifnonnull = 199
};
}
// A JVM type: I (an int, or anything smaller), J, F, D, or A with a class.
struct Kind {
    char tag = 'I';
    std::string type = {}; // A: the class the verifier knows; "" is Object
    int size() const {
        return tag == 'J' || tag == 'D' ? 2 : 1;
    }
    unsigned index() const { // the order of the xload, xstore, and xreturn instructions
        return tag == 'I' ? 0 : tag == 'J' ? 1 : tag == 'F' ? 2 : tag == 'D' ? 3 : 4;
    }
    bool operator==(const Kind &) const = default;
};
Kind kindOf(const std::string &descriptor) {
    switch (descriptor[0]) {
    case 'J':
    case 'F':
    case 'D':
        return {descriptor[0]};
    case 'L':
        return {'A', descriptor == "Ljava/lang/Object;" ? "" : descriptor.substr(1, descriptor.size() - 2)};
    case '[':
        return {'A', descriptor};
    default:
        return {'I'};
    }
}
int slotsOf(const std::string &descriptor) {
    int n = 0;
    for (auto &p : javaParameters(descriptor))
        n += kindOf(p).size();
    return n;
}
struct Label {
    int at = -1;
    std::vector<int> jumps; // offsets of the instructions that go here
};
class Body {
    ConstantPool &pool;
    struct Frame {
        std::vector<Kind> locals; // by slot; tag 0 is unusable, 'x' the second half of a pair
        std::vector<Kind> stack;
    };
    std::map<int, Frame> frames; // by offset
    int depth = 0, deepest = 0;

    void adjust(int by) {
        depth += by;
        deepest = std::max(deepest, depth);
    }

  public:
    Bytes code;
    int locals = 0;
    bool oversize = false; // a jump was too far: only the code's size means anything
    explicit Body(ConstantPool &pool) : pool(pool) {}
    size_t size() const {
        return code.data.size();
    }
    void put(unsigned opcode, int by) {
        code.u1(opcode);
        adjust(by);
    }
    void put2(unsigned opcode, unsigned operand, int by) {
        code.u1(opcode);
        code.u2(operand);
        adjust(by);
    }
    void jump(unsigned opcode, Label &to, int by) {
        auto from = static_cast<int>(size());
        put2(opcode, 0, by);
        to.jumps.push_back(from);
        if (to.at >= 0)
            patch(from, to.at);
    }
    void patch(int from, int to) {
        int distance = to - from;
        if (distance > 32767 || distance < -32768) {
            oversize = true;
            return;
        }
        code.data[static_cast<size_t>(from) + 1] = static_cast<char>(distance >> 8);
        code.data[static_cast<size_t>(from) + 2] = static_cast<char>(distance);
    }
    // Places a label where the stack is empty (or holds `stack`) and `known` locals are usable.
    void place(Label &l, std::vector<Kind> known, std::vector<Kind> stack = {}) {
        l.at = static_cast<int>(size());
        for (int from : l.jumps)
            patch(from, l.at);
        depth = 0;
        for (auto &k : stack)
            depth += k.size();
        deepest = std::max(deepest, depth);
        while (!known.empty() && !known.back().tag)
            known.pop_back();
        frames[l.at] = {std::move(known), std::move(stack)};
    }
    void local(unsigned base, const Kind &k, int slot, int by) {
        locals = std::max(locals, slot + k.size());
        bool loads = base == op::iload;
        if (slot < 4)
            put((loads ? op::iload_0 : op::istore_0) + 4 * k.index() + static_cast<unsigned>(slot), by);
        else if (slot < 256) {
            code.u1(base + k.index());
            code.u1(static_cast<unsigned>(slot));
            adjust(by);
        } else {
            code.u1(op::wide);
            put2(base + k.index(), static_cast<unsigned>(slot), by);
        }
    }
    void load(const Kind &k, int slot) {
        local(op::iload, k, slot, k.size());
    }
    void store(const Kind &k, int slot) {
        local(op::istore, k, slot, -k.size());
    }
    void constant(unsigned index, int size) {
        if (size == 2)
            put2(op::ldc2_w, index, 2);
        else if (index < 256) {
            code.u1(op::ldc);
            code.u1(index);
            adjust(1);
        } else
            put2(op::ldc_w, index, 1);
    }
    void int32(int64_t v) {
        if (v >= -1 && v <= 5)
            put(static_cast<unsigned>(op::iconst_0 + v), 1);
        else if (v >= -128 && v < 128) {
            code.u1(op::bipush);
            code.u1(static_cast<unsigned>(v));
            adjust(1);
        } else if (v >= -32768 && v < 32768)
            put2(op::sipush, static_cast<unsigned>(v), 1);
        else
            constant(pool.int32(static_cast<int32_t>(v)), 1);
    }
    void int64(int64_t v) {
        if (v == 0 || v == 1)
            put(static_cast<unsigned>(op::lconst_0 + v), 2);
        else if (v >= -128 && v < 128) {
            int32(v);
            put(op::i2l, 1);
        } else
            constant(pool.int64(v), 2);
    }
    void float32(uint32_t bits) {
        if (bits == 0)
            put(op::fconst_0, 1);
        else
            constant(pool.float32(bits), 1);
    }
    void float64(uint64_t bits) {
        if (bits == 0)
            put(op::dconst_0, 2);
        else
            constant(pool.float64(bits), 2);
    }
    void zero(const Kind &k) {
        if (k.tag == 'A')
            put(op::aconst_null, 1);
        else if (k.tag == 'J')
            int64(0);
        else if (k.tag == 'F')
            float32(0);
        else if (k.tag == 'D')
            float64(0);
        else
            int32(0);
    }
    void text(const std::string &bytes) {
        // A constant holds 65535 bytes of UTF-8, and a byte may take two.
        size_t at = std::min<size_t>(bytes.size(), 32000);
        constant(pool.string(latin(bytes.substr(0, at))), 1);
        for (; at < bytes.size(); at += 32000) {
            constant(pool.string(latin(bytes.substr(at, 32000))), 1);
            put2(op::invokevirtual,
                 pool.member(10, stringClass, "concat", "(Ljava/lang/String;)Ljava/lang/String;"), -1);
        }
    }
    void call(const std::string &owner, const std::string &name, const std::string &descriptor,
              unsigned opcode = op::invokestatic, bool onInterface = false) {
        auto result = javaResult(descriptor);
        int taken = slotsOf(descriptor) + (opcode == op::invokestatic ? 0 : 1);
        put2(opcode, pool.member(onInterface ? 11 : 10, owner, name, descriptor),
             (result == "V" ? 0 : kindOf(result).size()) - taken);
        if (opcode == op::invokeinterface) {
            code.u1(static_cast<unsigned>(taken));
            code.u1(0);
        }
    }
    void runtime(const std::string &cls, const std::string &name, const std::string &descriptor) {
        call(runtimePackage + cls, name, descriptor);
    }
    void cast(const std::string &cls) {
        put2(op::checkcast, pool.type(cls), 0);
    }
    void finish(const Kind *k) { // returns a value, or nothing
        if (k)
            put(op::ireturn + k->index(), -k->size());
        else
            put(op::ret, 0);
    }
    // The Code attribute's contents. `handler` is where a catch of `caught` over [0, end) starts.
    std::string attribute(int handler = -1, int end = 0, const std::string &caught = "") {
        Bytes out;
        out.u2(static_cast<unsigned>(deepest));
        out.u2(static_cast<unsigned>(locals));
        out.u4(static_cast<uint32_t>(code.data.size()));
        out.data += code.data;
        out.u2(handler >= 0);
        if (handler >= 0) {
            out.u2(0);
            out.u2(static_cast<unsigned>(end));
            out.u2(static_cast<unsigned>(handler));
            out.u2(pool.type(caught));
        }
        if (frames.empty()) {
            out.u2(0);
            return out.data;
        }
        Bytes table;
        table.u2(static_cast<unsigned>(frames.size()));
        int last = -1;
        auto types = [&](const std::vector<Kind> &list) {
            Bytes entries;
            unsigned count = 0;
            for (auto &k : list) {
                if (k.tag == 'x')
                    continue;
                ++count;
                switch (k.tag) {
                case 'I':
                    entries.u1(1);
                    break;
                case 'F':
                    entries.u1(2);
                    break;
                case 'D':
                    entries.u1(3);
                    break;
                case 'J':
                    entries.u1(4);
                    break;
                case 'A':
                    entries.u1(7);
                    entries.u2(pool.type(k.type.empty() ? objectClass : k.type));
                    break;
                default:
                    entries.u1(0);
                }
            }
            table.u2(count);
            table.data += entries.data;
        };
        for (auto &[at, f] : frames) {
            table.u1(255);
            table.u2(static_cast<unsigned>(at - last - 1));
            types(f.locals);
            types(f.stack);
            last = at;
        }
        out.u2(1);
        out.u2(pool.utf8("StackMapTable"));
        out.u4(static_cast<uint32_t>(table.data.size()));
        out.data += table.data;
        return out.data;
    }
};
// The class the program becomes.
class ClassFile {
    Bytes members, fields;
    unsigned methodCount = 0, fieldCount = 0;
    std::set<std::string> taken; // name + descriptor

  public:
    ConstantPool pool;
    std::string self;
    explicit ClassFile(std::string name) : self(std::move(name)) {}
    bool has(const std::string &name, const std::string &descriptor) const {
        return taken.count(name + descriptor) > 0;
    }
    void method(unsigned flags, const std::string &name, const std::string &descriptor, const std::string &code) {
        taken.insert(name + descriptor);
        ++methodCount;
        members.u2(flags);
        members.u2(pool.utf8(name));
        members.u2(pool.utf8(descriptor));
        members.u2(1);
        members.u2(pool.utf8("Code"));
        members.u4(static_cast<uint32_t>(code.size()));
        members.data += code;
    }
    void field(const std::string &name, const std::string &descriptor) {
        ++fieldCount;
        fields.u2(0x0a); // private static
        fields.u2(pool.utf8(name));
        fields.u2(pool.utf8(descriptor));
        fields.u2(0);
    }
    std::string finish(const std::string &source) {
        Bytes tail;
        tail.u2(0x31); // public final super
        tail.u2(pool.type(self));
        tail.u2(pool.type(objectClass));
        tail.u2(0);
        tail.u2(fieldCount);
        tail.data += fields.data;
        tail.u2(methodCount);
        tail.data += members.data;
        tail.u2(1);
        tail.u2(pool.utf8("SourceFile"));
        tail.u4(2);
        tail.u2(pool.utf8(source));
        Bytes out;
        out.u4(0xcafebabe);
        out.u2(0);
        out.u2(61); // Java 17
        out.u2(pool.count);
        return out.data + pool.bytes.data + tail.data;
    }
};

// Translation ------------------------------------------------------------------------------------
using llvm::dyn_cast;
using llvm::isa;

[[noreturn]] void internal(const std::string &what) {
    throw std::runtime_error("internal error: " + what + " in a --jar program");
}
// The JVM values an LLVM type becomes: one, or one for each number of a struct.
void leaves(llvm::Type *t, std::vector<Kind> &out) {
    if (auto s = dyn_cast<llvm::StructType>(t)) {
        for (auto e : s->elements())
            leaves(e, out);
        return;
    }
    if (auto a = dyn_cast<llvm::ArrayType>(t)) {
        for (uint64_t i = 0; i < a->getNumElements(); ++i)
            leaves(a->getElementType(), out);
        return;
    }
    if (t->isPointerTy())
        out.push_back({'A'});
    else if (t->isDoubleTy())
        out.push_back({'D'});
    else if (t->isFloatTy())
        out.push_back({'F'});
    else if (t->isIntegerTy(64))
        out.push_back({'J'});
    else if (t->isIntegerTy() && t->getIntegerBitWidth() <= 32)
        out.push_back({'I'});
    else if (!t->isVoidTy())
        internal("an unexpected type");
}
std::vector<Kind> leaves(llvm::Type *t) {
    std::vector<Kind> out;
    leaves(t, out);
    return out;
}
std::string descriptorOf(const Kind &k) {
    return k.tag != 'A' ? std::string(1, k.tag) : "Ljava/lang/Object;";
}
std::string descriptorOf(llvm::Type *t) {
    std::string out;
    if (t->isIntegerTy(1))
        return "Z";
    for (auto &k : leaves(t))
        out += descriptorOf(k);
    return out;
}
// Struct results are returned as their bits in a long[].
bool byArray(llvm::Type *t) {
    return t->isStructTy() || t->isArrayTy();
}
std::string descriptorOf(llvm::FunctionType *f) {
    std::string out = "(";
    for (auto p : f->params())
        out += descriptorOf(p);
    auto r = f->getReturnType();
    return out + ")" + (r->isVoidTy() ? "V" : byArray(r) ? "[J" : descriptorOf(r));
}
unsigned bitsOf(llvm::Type *t) {
    return t->getIntegerBitWidth();
}
// The index of a struct member's first leaf.
size_t leafOffset(llvm::Type *t, llvm::ArrayRef<unsigned> path) {
    size_t at = 0;
    for (auto i : path) {
        for (unsigned k = 0; k < i; ++k)
            at += leaves(t->isStructTy() ? t->getStructElementType(k) : t->getArrayElementType()).size();
        t = t->isStructTy() ? t->getStructElementType(i) : t->getArrayElementType();
    }
    return at;
}

class Translator {
    llvm::Module &module;
    const std::vector<JavaMember> &members;
    ClassFile &out;
    const RuntimeClasses &library;
    std::map<const llvm::Function *, std::string> names;
    std::map<const llvm::GlobalVariable *, std::string> fields;
    std::map<const llvm::GlobalVariable *, int> sites;
    std::set<std::string> wrappers;

  public:
    std::string siteTable; // the resource that Report.java reads
    Translator(llvm::Module &module, const std::vector<JavaMember> &members, ClassFile &out,
               const RuntimeClasses &library)
        : module(module), members(members), out(out), library(library) {}

    std::string nameOf(const llvm::Function *f) {
        auto &name = names[f];
        if (name.empty()) {
            auto text = f->getName().str();
            if (text.rfind("fly.", 0) == 0)
                text = text.substr(4);
            for (auto &c : text)
                if (c == '.' || c == ';' || c == '[' || c == '/' || c == '<' || c == '>')
                    c = '_';
            name = "fly$" + std::to_string(names.size()) + "$" + text;
            if (name.size() > 200)
                name.resize(200);
        }
        return name;
    }
    void run(const std::vector<JarFunction> &exported) {
        for (auto &g : module.globals())
            if (!g.isConstant())
                global(g);
        for (auto &f : module)
            if (!f.isDeclaration())
                function(f);
        entryPoints();
        for (auto &f : exported)
            wrapper(f);
    }

  private:
    // Constants and globals ----------------------------------------------------------------------
    void global(llvm::GlobalVariable &g) {
        if (!g.hasInitializer() || !g.getInitializer()->isNullValue())
            internal("the initialized global " + g.getName().str());
        auto &name = fields[&g];
        name = "g" + std::to_string(fields.size()) + "$" + g.getName().str();
        for (auto &c : name)
            if (c == '.' || c == ';' || c == '[' || c == '/' || c == '<' || c == '>')
                c = '_';
        auto parts = leaves(g.getValueType());
        for (size_t i = 0; i < parts.size(); ++i)
            out.field(name + "$" + std::to_string(i), descriptorOf(parts[i]));
    }
    static std::optional<std::string> cString(const llvm::Value *v) {
        auto g = dyn_cast<llvm::GlobalVariable>(v);
        if (!g || !g->isConstant() || !g->hasInitializer())
            return std::nullopt;
        auto type = dyn_cast<llvm::ArrayType>(g->getValueType());
        if (!type || !type->getElementType()->isIntegerTy(8))
            return std::nullopt;
        if (auto data = dyn_cast<llvm::ConstantDataSequential>(g->getInitializer()))
            return data->getAsString().drop_back().str();
        return std::string(type->getNumElements() - 1, '\0'); // all zeros
    }
    int site(const llvm::Value *v) {
        auto g = llvm::cast<llvm::GlobalVariable>(v);
        auto [it, added] = sites.emplace(g, static_cast<int>(sites.size()));
        if (added) {
            auto s = llvm::cast<llvm::ConstantStruct>(g->getInitializer());
            siteTable += *cString(s->getOperand(0)) + "\t" + *cString(s->getOperand(1));
            for (unsigned i = 2; i < 8; ++i)
                siteTable += "\t" + std::to_string(constantInt(s->getOperand(i)));
            siteTable += "\n";
        }
        return it->second;
    }
    static int64_t constantInt(const llvm::Value *v) {
        auto c = dyn_cast<llvm::ConstantInt>(v);
        return !c ? 0 : c->getType()->isIntegerTy(1) ? c->getZExtValue() : c->getSExtValue();
    }

    // A runtime function that can fail is called through a method of the program that catches
    // the exception, leaves the error pending, and returns zero.
    void failing(const std::string &name, const RuntimeMethod &m) {
        if (!wrappers.insert(name).second)
            return;
        Body b(out.pool);
        std::vector<Kind> known;
        int slot = 0;
        for (auto &p : javaParameters(m.descriptor)) {
            auto k = kindOf(p);
            b.load(k, slot);
            slot += k.size();
            known.push_back(k);
            if (k.size() == 2)
                known.push_back({'x'});
        }
        b.locals = std::max(b.locals, slot);
        b.call(m.owner, name, m.descriptor);
        guarded(b, m.descriptor, known, "java/lang/Exception", runtimePackage + "Core", "caught", name);
    }
    // Ends a wrapper: return the result; on an exception, report it and return zero.
    void guarded(Body &b, const std::string &descriptor, const std::vector<Kind> &known,
                 const std::string &caught, const std::string &owner, const std::string &report,
                 const std::string &name) {
        auto result = javaResult(descriptor);
        auto k = kindOf(result);
        b.finish(result == "V" ? nullptr : &k);
        auto end = static_cast<int>(b.size());
        Label handler;
        b.place(handler, known, {{'A', "java/lang/Throwable"}});
        b.call(owner, report, "(Ljava/lang/Throwable;)V");
        if (result != "V")
            b.zero(k);
        b.finish(result == "V" ? nullptr : &k);
        out.method(0x0a, name, descriptor, b.attribute(handler.at, end, caught));
    }

    // Functions ----------------------------------------------------------------------------------
    using Value = const llvm::Value *;
    using Block = const llvm::BasicBlock *;
    struct Var {
        Kind kind;
        bool memory = false; // a variable of the program, not an SSA value
        bool across = false; // used in other blocks than the one that computes it
        int slot = -1;
    };
    struct Function {
        const llvm::Function *f = nullptr;
        std::vector<Block> blocks; // in layout order
        std::map<Block, int> number;
        std::vector<Var> vars;
        std::unordered_map<Value, int> first; // a value's first var; its other leaves follow
        std::unordered_map<Value, const llvm::Instruction *> root; // folded: what computes it
        std::vector<Value> roots;             // fw_root
        std::vector<llvm::BitVector> in;      // vars live at a block's start, its phis included
        std::set<Value> dropped;              // instructions that others have taken over
        int parameters = 0;                   // vars of the arguments
    };
    static bool isCall(const llvm::Instruction &i, const char *name) {
        auto c = dyn_cast<llvm::CallInst>(&i);
        auto f = c ? c->getCalledFunction() : nullptr;
        return f && f->getName() == name;
    }
    static const llvm::IntrinsicInst *overflow(Value v) {
        auto i = dyn_cast<llvm::IntrinsicInst>(v);
        return i && isa<llvm::WithOverflowInst>(i) ? i : nullptr;
    }
    // Parts of a struct, and frozen values, are read from where the original is.
    static bool alias(Value v) {
        return isa<llvm::ExtractValueInst, llvm::InsertValueInst, llvm::FreezeInst>(v);
    }
    static bool pure(const llvm::Instruction &i) {
        if (isa<llvm::BinaryOperator, llvm::CmpInst, llvm::CastInst, llvm::SelectInst, llvm::UnaryOperator>(i))
            return !byArray(i.getType());
        auto c = dyn_cast<llvm::IntrinsicInst>(&i);
        return c && !overflow(c) && !c->getType()->isVoidTy();
    }
    static Value variable(Value address) {
        if (isa<llvm::AllocaInst>(address))
            return address;
        auto g = dyn_cast<llvm::GlobalVariable>(address);
        if (g && !g->isConstant())
            return address;
        internal("a computed address");
    }
    // Whether a load may wait until `to` computes its user: nothing before that changes it.
    static bool mayWait(const llvm::LoadInst &load, const llvm::Instruction *to) {
        bool local = isa<llvm::AllocaInst>(load.getPointerOperand());
        int steps = 0;
        for (auto i = load.getNextNode(); i && i != to; i = i->getNextNode()) {
            if (++steps > 40)
                return false;
            if (auto s = dyn_cast<llvm::StoreInst>(i); s && s->getPointerOperand() == load.getPointerOperand())
                return false;
            if (isa<llvm::CallInst>(i) && !isa<llvm::IntrinsicInst>(i) &&
                (!local || (isCall(*i, "fw_store") && i->getOperand(0) == load.getPointerOperand())))
                return false;
        }
        return true;
    }
    static int depthOf(const Function &fn, Value v) {
        auto i = dyn_cast<llvm::Instruction>(v);
        if (!i || !fn.root.count(i))
            return 0;
        int d = 0;
        for (auto &o : i->operands())
            d = std::max(d, depthOf(fn, o));
        return d + 1;
    }
    void plan(Function &fn) {
        auto &f = *fn.f;
        llvm::ReversePostOrderTraversal<const llvm::Function *> order(&f);
        for (auto block : order) {
            fn.number[block] = static_cast<int>(fn.blocks.size());
            fn.blocks.push_back(block);
        }
        auto define = [&](Value v, llvm::Type *t, bool memory) {
            fn.first[v] = static_cast<int>(fn.vars.size());
            for (auto &k : leaves(t))
                fn.vars.push_back({k, memory});
        };
        for (auto &a : f.args())
            define(&a, a.getType(), false);
        fn.parameters = static_cast<int>(fn.vars.size());
        for (auto block : fn.blocks)
            for (auto &i : *block) {
                if (auto a = dyn_cast<llvm::AllocaInst>(&i))
                    define(&i, a->getAllocatedType(), true);
                if (isCall(i, "fw_root")) {
                    fn.roots.push_back(i.getOperand(1));
                    fn.dropped.insert(&i);
                    if (auto s = dyn_cast_or_null<llvm::StoreInst>(i.getPrevNode()))
                        if (s->getPointerOperand() == i.getOperand(1))
                            fn.dropped.insert(s); // variables start as null
                }
            }
        // What one instruction of the same block uses, it computes itself. Users come later, so
        // each block is read backwards.
        for (auto block : fn.blocks)
            for (auto i = block->rbegin(); i != block->rend(); ++i) {
                if (!i->hasOneUse() || fn.dropped.count(&*i))
                    continue;
                auto user = llvm::cast<llvm::Instruction>(*i->user_begin());
                if (alias(user))
                    continue;
                const llvm::Instruction *at = user;
                if (auto phi = dyn_cast<llvm::PHINode>(user)) {
                    if (phi->getIncomingBlock(*i->use_begin()) != block)
                        continue;
                    at = block->getTerminator();
                } else if (user->getParent() != block)
                    continue;
                if (auto found = fn.root.find(at); found != fn.root.end())
                    at = found->second;
                auto load = dyn_cast<llvm::LoadInst>(&*i);
                bool pending = isCall(*i, "fw_error_pending") && isa<llvm::ICmpInst>(user) && i->getNextNode() == user;
                if (load ? !byArray(load->getType()) && mayWait(*load, at)
                         : pending || pure(*i))
                    fn.root[&*i] = at;
            }
        // Very deep expressions would overflow this translator's stack, and hide from the JIT.
        for (auto block : fn.blocks)
            for (auto &i : *block)
                if (fn.root.count(&i) && depthOf(fn, &i) > 24)
                    unfold(fn, i);
        for (auto block : fn.blocks)
            for (auto &i : *block)
                if (!fn.root.count(&i) && !i.getType()->isVoidTy() && !alias(&i) && !fn.first.count(&i)) {
                    define(&i, i.getType(), false);
                    if (i.getType()->isPointerTy())
                        fn.vars.back().kind.type = classOf(&i);
                }
        liveness(fn);
    }
    static void unfold(Function &fn, const llvm::Instruction &i) {
        fn.root.erase(&i);
        for (auto &o : i.operands())
            reroot(fn, o, &i);
    }
    static void reroot(Function &fn, Value v, const llvm::Instruction *to) {
        auto i = dyn_cast<llvm::Instruction>(v);
        if (!i || !fn.root.count(i))
            return;
        fn.root[i] = to;
        for (auto &o : i->operands())
            reroot(fn, o, to);
    }
    // Calls use(var) for each var that computing `v` (one leaf of it, or all) reads.
    template <class F> void reads(const Function &fn, Value v, F &&use) const {
        if (isa<llvm::Constant>(v) || isa<llvm::BasicBlock>(v))
            return;
        if (auto i = dyn_cast<llvm::Instruction>(v); i && (fn.root.count(i) || alias(i))) {
            if (auto load = dyn_cast<llvm::LoadInst>(i))
                v = load->getPointerOperand();
            else {
                for (auto &o : i->operands())
                    reads(fn, o, use);
                return;
            }
        }
        auto it = fn.first.find(v);
        if (it == fn.first.end())
            return;
        auto type = isa<llvm::AllocaInst>(v) ? llvm::cast<llvm::AllocaInst>(v)->getAllocatedType() : v->getType();
        for (size_t k = 0, n = leaves(type).size(); k < n; ++k)
            use(it->second + static_cast<int>(k));
    }
    template <class F> void instructionReads(const Function &fn, const llvm::Instruction &i, F &&use) const {
        if (fn.root.count(&i) || alias(&i) || isa<llvm::PHINode>(i) || fn.dropped.count(&i))
            return;
        for (auto &o : i.operands())
            reads(fn, o, use);
        if (isCall(i, "fw_drop"))
            for (auto r : fn.roots)
                reads(fn, r, use);
    }
    template <class F> void edgeReads(const Function &fn, Block from, Block to, F &&use) const {
        for (auto &phi : to->phis())
            reads(fn, phi.getIncomingValueForBlock(from), use);
    }
    void liveness(Function &fn) {
        auto count = static_cast<unsigned>(fn.vars.size()), blocks = static_cast<unsigned>(fn.blocks.size());
        std::vector<llvm::BitVector> uses(blocks, llvm::BitVector(count)), defines = uses;
        auto mark = [&](int b, int v) {
            if (!defines[b].test(v))
                uses[b].set(v);
        };
        for (unsigned b = 0; b < blocks; ++b) {
            for (auto &i : *fn.blocks[b]) {
                instructionReads(fn, i, [&](int v) { mark(b, v); });
                if (auto it = fn.first.find(&i); it != fn.first.end() && !isa<llvm::AllocaInst>(i) &&
                                                 !isa<llvm::PHINode>(i))
                    for (size_t k = 0, n = leaves(i.getType()).size(); k < n; ++k)
                        defines[b].set(it->second + static_cast<unsigned>(k));
            }
            for (auto next : llvm::successors(fn.blocks[b]))
                edgeReads(fn, fn.blocks[b], next, [&](int v) { mark(b, v); });
        }
        fn.in = uses;
        for (unsigned b = 0; b < blocks; ++b)
            phis(fn, fn.blocks[b], [&](int v) { fn.in[b].set(v); });
        for (bool changed = true; changed;) {
            changed = false;
            for (unsigned b = blocks; b-- > 0;) {
                auto live = liveOut(fn, fn.blocks[b]);
                live.reset(defines[b]);
                live |= fn.in[b];
                if (live != fn.in[b]) {
                    fn.in[b] = live;
                    changed = true;
                }
            }
        }
        for (unsigned v = 0; v < count; ++v)
            fn.vars[v].across = fn.vars[v].memory || static_cast<int>(v) < fn.parameters;
        for (auto &live : fn.in)
            for (auto v : live.set_bits())
                fn.vars[v].across = true;
    }
    template <class F> static void phis(const Function &fn, Block b, F &&use) {
        for (auto &phi : b->phis())
            for (size_t k = 0, n = leaves(phi.getType()).size(); k < n; ++k)
                use(fn.first.at(&phi) + static_cast<int>(k));
    }
    // Live at the end of a block: what its successors need, but for their phis.
    llvm::BitVector liveOut(const Function &fn, Block b) const {
        llvm::BitVector live(static_cast<unsigned>(fn.vars.size()));
        for (auto next : llvm::successors(b)) {
            auto need = fn.in[fn.number.at(next)];
            phis(fn, next, [&](int v) { need.reset(v); });
            live |= need;
        }
        return live;
    }

    // The class the verifier knows a reference by.
    std::string classOf(Value v) const {
        if (cString(v))
            return stringClass;
        if (isa<llvm::Function>(v))
            return handleClass;
        auto c = dyn_cast<llvm::CallInst>(v);
        if (!c || !c->getCalledFunction())
            return "";
        auto name = c->getCalledFunction()->getName().str();
        if (auto it = library.methods.find(name); it != library.methods.end())
            return kindOf(javaResult(it->second.descriptor)).type;
        return "";
    }

    // Emission. Large methods are never compiled by the JIT, and none may be over 64 KiB, so a
    // large function is cut into parts: methods that each run some of its blocks. What lives from
    // one part to another is kept in two arrays, longs[] and objects[]; a part loads what it uses
    // when it starts, stores what it changed when it ends, and returns the block to go to next.
    static constexpr size_t wholeLimit = 7900, partLimit = 6000;
    struct Part {
        int begin = 0, end = 0; // blocks
        std::vector<int> entries; // blocks that other parts go to
        std::set<int> touched, changed; // vars kept in the arrays
        int firstEntry = 0;       // the number of entries[0] among all entries
    };
    Function *fn = nullptr;
    Body *b = nullptr;
    const Part *part = nullptr; // null when the function is one method
    std::vector<int> state;     // by var: its index in longs[] or objects[], or -1
    std::map<int, int> entryNumber;
    std::vector<Label> labels;
    Label leaving;
    std::map<int, std::vector<int>> freeSlots;
    int nextSlot = 0;
    std::vector<int> released; // vars of the block that end with the current instruction

    void function(llvm::Function &f) {
        Function planned;
        planned.f = &f;
        fn = &planned;
        plan(planned);
        auto descriptor = descriptorOf(f.getFunctionType());
        auto parameters = slotsOf(descriptor);
        if (parameters > 255)
            throw std::runtime_error("a function has more parameters than the JVM allows (255)");
        std::vector<size_t> sizes;
        Body whole(out.pool);
        b = &whole;
        part = nullptr;
        int blocks = static_cast<int>(planned.blocks.size());
        int slot = 0;
        for (int v = 0; v < planned.parameters; ++v) {
            planned.vars[v].slot = slot;
            slot += planned.vars[v].kind.size();
        }
        whole.locals = slot;
        for (size_t v = planned.parameters; v < planned.vars.size(); ++v)
            planned.vars[v].slot = -1;
        for (auto &var : planned.vars)
            if (var.memory) {
                var.slot = slot;
                slot += var.kind.size();
                whole.zero(var.kind);
                whole.store(var.kind, var.slot);
            }
        nextSlot = slot;
        emit(0, blocks, sizes);
        if (!whole.oversize && (whole.size() <= wholeLimit || blocks == 1)) {
            if (whole.size() > 65000)
                throw std::runtime_error("a function is too large for a Java method");
            out.method(0x0a, nameOf(&f), descriptor, whole.attribute());
            return;
        }
        split(f, descriptor, sizes);
    }
    void split(llvm::Function &f, const std::string &descriptor, const std::vector<size_t> &sizes) {
        auto &fn = *this->fn;
        std::vector<Part> parts;
        size_t size = partLimit;
        std::vector<int> partOf;
        for (int i = 0; i < static_cast<int>(sizes.size()); ++i) {
            if (size + sizes[i] > partLimit) {
                parts.emplace_back();
                parts.back().begin = i;
                size = 0;
            }
            size += sizes[i];
            parts.back().end = i + 1;
            partOf.push_back(static_cast<int>(parts.size()) - 1);
        }
        std::vector<std::set<int>> entries(parts.size());
        entries[0].insert(0);
        for (int i = 0; i < static_cast<int>(sizes.size()); ++i)
            for (auto next : llvm::successors(fn.blocks[i]))
                if (int n = fn.number.at(next); partOf[n] != partOf[i])
                    entries[partOf[n]].insert(n);
        entryNumber.clear();
        state.assign(fn.vars.size(), -1);
        int longs = 1, objects = 1; // longs[0] and objects[0] hold the result
        auto keep = [&](int v) {
            if (state[v] < 0)
                state[v] = fn.vars[v].kind.tag == 'A' ? objects++ : longs++;
        };
        for (int v = 0; v < static_cast<int>(fn.vars.size()); ++v)
            if (v < fn.parameters || fn.vars[v].memory)
                keep(v);
        for (size_t p = 0; p < parts.size(); ++p)
            for (int e : entries[p]) {
                parts[p].entries.push_back(e);
                int number = static_cast<int>(entryNumber.size());
                entryNumber[e] = number;
                for (auto v : fn.in[e].set_bits())
                    keep(static_cast<int>(v));
            }
        for (auto &p : parts) {
            p.firstEntry = entryNumber.at(p.entries[0]);
            auto touch = [&](int v) {
                if (state[v] >= 0)
                    p.touched.insert(v);
            };
            auto change = [&](int v) {
                if (state[v] >= 0)
                    p.touched.insert(v), p.changed.insert(v);
            };
            for (int i = p.begin; i < p.end; ++i) {
                for (auto &inst : *fn.blocks[i]) {
                    instructionReads(fn, inst, touch);
                    if (auto it = fn.first.find(&inst); it != fn.first.end() && !isa<llvm::AllocaInst>(inst))
                        for (size_t k = 0, n = leaves(inst.getType()).size(); k < n; ++k)
                            change(it->second + static_cast<int>(k));
                    if (isa<llvm::StoreInst>(inst) || isCall(inst, "fw_store"))
                        if (auto it = fn.first.find(inst.getOperand(isa<llvm::StoreInst>(inst) ? 1 : 0)); it != fn.first.end())
                            for (size_t k = 0, n = leaves(llvm::cast<llvm::AllocaInst>(it->first)->getAllocatedType()).size(); k < n; ++k)
                                change(it->second + static_cast<int>(k));
                }
                for (auto next : llvm::successors(fn.blocks[i])) {
                    edgeReads(fn, fn.blocks[i], next, touch);
                    phis(fn, next, change);
                }
            }
        }
        const std::string partDescriptor = "(I[J[Ljava/lang/Object;)I";
        const Kind longArray{'A', "[J"}, objectArray{'A', "[Ljava/lang/Object;"}, integer{'I'};
        for (size_t p = 0; p < parts.size(); ++p) {
            Body body(out.pool);
            b = &body;
            part = &parts[p];
            for (auto &var : fn.vars)
                var.slot = -1;
            nextSlot = 3;
            for (int v : part->touched) {
                auto &var = fn.vars[v];
                var.slot = nextSlot;
                nextSlot += var.kind.size();
                body.load(var.kind.tag == 'A' ? objectArray : longArray, var.kind.tag == 'A' ? 2 : 1);
                body.int32(state[v]);
                if (var.kind.tag == 'A') {
                    body.put(op::aaload, -1);
                    if (!var.kind.type.empty())
                        body.cast(var.kind.type);
                } else {
                    body.put(op::laload, 0);
                    fromLong(var.kind);
                }
                body.store(var.kind, var.slot);
            }
            labels.assign(fn.blocks.size(), {});
            leaving = {};
            if (part->entries.size() > 1) {
                body.load(integer, 0);
                toEntry();
            } else if (part->entries[0] != part->begin)
                body.jump(op::go, labels[part->entries[0]], 0);
            std::vector<size_t> ignored;
            emit(part->begin, part->end, ignored);
            if (!leaving.jumps.empty()) {
                body.place(leaving, frame(llvm::BitVector(static_cast<unsigned>(fn.vars.size()))));
                for (int v : part->changed) {
                    auto &var = fn.vars[v];
                    body.load(var.kind.tag == 'A' ? objectArray : longArray, var.kind.tag == 'A' ? 2 : 1);
                    body.int32(state[v]);
                    body.load(var.kind, var.slot);
                    if (var.kind.tag == 'A')
                        body.put(op::aastore, -3);
                    else {
                        toLong(var.kind);
                        body.put(op::lastore, -4);
                    }
                }
                body.load(integer, 0);
                body.finish(&integer);
            }
            if (body.oversize || body.size() > 65000)
                throw std::runtime_error("a function is too large for a Java method");
            out.method(0x0a, nameOf(&f) + "$" + std::to_string(p), partDescriptor, body.attribute());
        }
        // The function itself: it runs part after part.
        Body body(out.pool);
        b = &body;
        int at = slotsOf(descriptor), n = at + 2;
        std::vector<Kind> known;
        auto know = [&](const Kind &k) {
            known.push_back(k);
            if (k.size() == 2)
                known.push_back({'x'});
        };
        body.int32(longs);
        body.code.u1(op::newarray);
        body.code.u1(11); // long
        body.store(longArray, at);
        body.int32(objects);
        body.put2(op::anewarray, out.pool.type(objectClass), 0);
        body.store(objectArray, at + 1);
        for (int v = 0, slot = 0; v < fn.parameters; ++v) {
            auto &k = fn.vars[v].kind;
            know(k);
            body.load(k.tag == 'A' ? objectArray : longArray, k.tag == 'A' ? at + 1 : at);
            body.int32(state[v]);
            body.load(k, slot);
            slot += k.size();
            if (k.tag == 'A')
                body.put(op::aastore, -3);
            else {
                toLong(k);
                body.put(op::lastore, -4);
            }
        }
        know(longArray);
        know(objectArray);
        know(integer);
        body.int32(0);
        body.store(integer, n);
        Label top, done;
        std::vector<Label> calls(parts.size());
        body.place(top, known);
        body.load(integer, n);
        auto start = body.size();
        body.put(op::tableswitch, -1);
        while (body.size() % 4)
            body.code.u1(0);
        struct Patch {
            size_t where;
            size_t part;
        };
        std::vector<Patch> patches = {{body.size(), parts.size()}};
        body.code.u4(0);
        body.code.u4(0);
        body.code.u4(static_cast<uint32_t>(entryNumber.size() - 1));
        for (size_t p = 0; p < parts.size(); ++p)
            for (size_t e = 0; e < parts[p].entries.size(); ++e) {
                patches.push_back({body.size(), p});
                body.code.u4(0);
            }
        for (size_t p = 0; p < parts.size(); ++p) {
            body.place(calls[p], known);
            body.load(integer, n);
            body.load(longArray, at);
            body.load(objectArray, at + 1);
            body.call(out.self, nameOf(&f) + "$" + std::to_string(p), partDescriptor);
            body.store(integer, n);
            body.jump(op::go, top, 0);
        }
        body.place(done, known);
        for (auto &p : patches) {
            auto to = static_cast<uint32_t>((p.part < parts.size() ? calls[p.part].at : done.at) - static_cast<int>(start));
            for (int k = 0; k < 4; ++k)
                body.code.data[p.where + k] = static_cast<char>(to >> (24 - 8 * k));
        }
        auto type = f.getReturnType();
        if (type->isVoidTy())
            body.finish(nullptr);
        else {
            auto k = byArray(type) ? longArray : leaves(type)[0];
            body.load(k.tag == 'A' ? objectArray : longArray, k.tag == 'A' ? at + 1 : at);
            body.int32(0);
            if (k.tag == 'A') {
                body.put(op::aaload, -1);
                if (!k.type.empty())
                    body.cast(k.type);
            } else {
                body.put(op::laload, 0);
                fromLong(k);
            }
            body.finish(&k);
        }
        out.method(0x0a, nameOf(&f), descriptor, body.attribute());
    }
    // A tableswitch from the entry number on the stack to this part's entry blocks.
    void toEntry() {
        for (size_t e = 1; e < part->entries.size(); ++e) {
            // (an if chain: parts have few entries, and each is tested once per run of the part)
            b->int32(part->firstEntry + static_cast<int>(e));
            b->jump(op::if_icmpeq, labels[part->entries[e]], -2);
            if (e + 1 < part->entries.size())
                b->load({'I'}, 0);
        }
        b->jump(op::go, labels[part->entries[0]], 0);
    }
    void toLong(const Kind &k) {
        if (k.tag == 'I')
            b->put(op::i2l, 1);
        else if (k.tag == 'D')
            b->call("java/lang/Double", "doubleToRawLongBits", "(D)J");
        else if (k.tag == 'F') {
            b->call("java/lang/Float", "floatToRawIntBits", "(F)I");
            b->put(op::i2l, 1);
        }
    }
    void fromLong(const Kind &k) {
        if (k.tag == 'I' || k.tag == 'F')
            b->put(op::l2i, -1);
        if (k.tag == 'F')
            b->call("java/lang/Float", "intBitsToFloat", "(I)F");
        if (k.tag == 'D')
            b->call("java/lang/Double", "longBitsToDouble", "(J)D");
    }
    // The locals a stack map frame may rely on.
    std::vector<Kind> frame(const llvm::BitVector &live) const {
        std::vector<Kind> known;
        auto set = [&](int slot, const Kind &k) {
            if (static_cast<int>(known.size()) < slot + k.size())
                known.resize(static_cast<size_t>(slot + k.size()), Kind{0});
            known[static_cast<size_t>(slot)] = k;
            if (k.size() == 2)
                known[static_cast<size_t>(slot) + 1] = {'x'};
        };
        if (part) {
            set(0, {'I'});
            set(1, {'A', "[J"});
            set(2, {'A', "[Ljava/lang/Object;"});
        }
        for (int v = 0; v < static_cast<int>(fn->vars.size()); ++v) {
            auto &var = fn->vars[v];
            bool always = part ? part->touched.count(v) > 0 : var.memory || v < fn->parameters;
            if (var.slot >= 0 && (always || (var.across && live.test(static_cast<unsigned>(v)))))
                set(var.slot, var.kind);
        }
        return known;
    }
    void emit(int begin, int end, std::vector<size_t> &sizes) {
        if (!part)
            labels.assign(fn->blocks.size(), {});
        for (int v = 0; v < static_cast<int>(fn->vars.size()); ++v) {
            auto &var = fn->vars[v];
            if (var.across && var.slot < 0) {
                bool here = !part;
                if (part && state[v] < 0) // a value that stays within this part
                    for (int i = begin; i < end && !here; ++i)
                        here = fn->in[i].test(static_cast<unsigned>(v));
                if (here) {
                    var.slot = nextSlot;
                    nextSlot += var.kind.size();
                }
            }
        }
        int base = nextSlot;
        for (int i = begin; i < end; ++i) {
            auto start = b->size();
            nextSlot = base;
            freeSlots.clear();
            if (i > 0 || part)
                b->place(labels[i], frame(fn->in[i]));
            block(fn->blocks[i], i + 1 < end ? fn->blocks[i + 1] : nullptr);
            sizes.push_back(b->size() - start);
        }
    }
    void block(Block block, Block next) {
        // Where each value of this block alone is used last.
        std::unordered_map<int, const llvm::Instruction *> last;
        for (auto &i : *block)
            instructionReads(*fn, i, [&](int v) { last[v] = &i; });
        for (auto to : llvm::successors(block))
            edgeReads(*fn, block, to, [&](int v) { last[v] = block->getTerminator(); });
        std::unordered_map<const llvm::Instruction *, std::vector<int>> ends;
        for (auto &[v, i] : last)
            if (!fn->vars[v].across)
                ends[i].push_back(v);
        const llvm::Instruction *skip = nullptr;
        for (auto &i : *block) {
            if (&i == skip || fn->root.count(&i) || alias(&i) || isa<llvm::PHINode, llvm::AllocaInst>(i) ||
                fn->dropped.count(&i))
                continue;
            if (i.isTerminator()) {
                terminator(i, block, next);
                return;
            }
            if (isCall(i, "fw_trace")) {
                // "note the place, then release the statement's values" is one call
                auto after = i.getNextNode();
                if (after && isCall(*after, "fw_sweep")) {
                    push(after->getOperand(0), 0, runtimePackage + "Frame");
                    b->int32(site(i.getOperand(0)));
                    b->runtime("Core", "unwind", "(L" + runtimePackage + "Frame;I)V");
                    skip = after;
                } else {
                    b->int32(site(i.getOperand(0)));
                    b->runtime("Core", "trace", "(I)V");
                }
            } else
                instruction(i);
            if (auto it = ends.find(&i); it != ends.end())
                for (int v : it->second)
                    release(v);
            if (auto it = fn->first.find(&i); it != fn->first.end())
                for (size_t k = 0, n = leaves(i.getType()).size(); k < n; ++k)
                    if (int v = it->second + static_cast<int>(k); !fn->vars[v].across && !last.count(v))
                        release(v); // never used
        }
    }
    void release(int v) {
        auto &var = fn->vars[v];
        if (var.slot >= 0)
            freeSlots[var.kind.size()].push_back(var.slot);
    }
    void store(int v) {
        auto &var = fn->vars[v];
        if (!var.across || var.slot < 0) {
            auto &free = freeSlots[var.kind.size()];
            if (!free.empty()) {
                var.slot = free.back();
                free.pop_back();
            } else {
                var.slot = nextSlot;
                nextSlot += var.kind.size();
            }
        }
        b->store(var.kind, var.slot);
    }
    void load(int v) {
        b->load(fn->vars[v].kind, fn->vars[v].slot);
    }

    // Values -------------------------------------------------------------------------------------
    // Pushes one leaf of a value; a reference as the class `want`.
    void push(Value v, size_t leaf = 0, const std::string &want = "") {
        auto known = pushed(v, leaf);
        if (!want.empty() && want != objectClass && known != want && known != "null" &&
            !(want == runtimePackage + "Obj" && known == runtimePackage + "Node"))
            b->cast(want);
    }
    // Returns the class of a pushed reference, as the verifier knows it.
    std::string pushed(Value v, size_t leaf) {
        if (auto c = dyn_cast<llvm::Constant>(v))
            return constant(c, leaf);
        if (auto it = fn->first.find(v); it != fn->first.end()) {
            load(it->second + static_cast<int>(leaf));
            return fn->vars[it->second + static_cast<int>(leaf)].kind.type;
        }
        auto &i = *llvm::cast<llvm::Instruction>(v);
        if (auto x = dyn_cast<llvm::ExtractValueInst>(&i))
            return pushed(x->getAggregateOperand(), leafOffset(x->getAggregateOperand()->getType(), x->getIndices()) + leaf);
        if (auto x = dyn_cast<llvm::InsertValueInst>(&i)) {
            auto at = leafOffset(x->getType(), x->getIndices()),
                 n = leaves(x->getInsertedValueOperand()->getType()).size();
            return leaf >= at && leaf < at + n ? pushed(x->getInsertedValueOperand(), leaf - at)
                                               : pushed(x->getAggregateOperand(), leaf);
        }
        if (isa<llvm::FreezeInst>(i))
            return pushed(i.getOperand(0), leaf);
        if (auto x = dyn_cast<llvm::LoadInst>(&i)) {
            read(x->getPointerOperand(), leaf);
            return "";
        }
        expression(i);
        return "";
    }
    std::string constant(const llvm::Constant *c, size_t leaf) {
        if (auto s = cString(c)) {
            b->text(*s);
            return stringClass;
        }
        if (auto f = dyn_cast<llvm::Function>(c)) {
            if (f->isDeclaration())
                internal("the address of " + f->getName().str());
            b->constant(out.pool.handle(out.self, nameOf(f), descriptorOf(f->getFunctionType())), 1);
            return handleClass;
        }
        auto kinds = leaves(c->getType());
        if (byArray(c->getType())) {
            if (!isa<llvm::ConstantAggregateZero, llvm::UndefValue>(c))
                for (unsigned i = 0;; ++i) {
                    auto part = c->getAggregateElement(i);
                    auto n = leaves(part->getType()).size();
                    if (leaf < n)
                        return constant(part, leaf);
                    leaf -= n;
                }
        } else if (auto n = dyn_cast<llvm::ConstantInt>(c)) {
            if (n->getType()->isIntegerTy(64))
                b->int64(n->getSExtValue());
            else
                b->int32(constantInt(n));
            return "";
        } else if (auto d = dyn_cast<llvm::ConstantFP>(c)) {
            auto bits = d->getValueAPF().bitcastToAPInt().getZExtValue();
            if (d->getType()->isFloatTy())
                b->float32(static_cast<uint32_t>(bits));
            else
                b->float64(bits);
            return "";
        } else if (!isa<llvm::ConstantPointerNull, llvm::UndefValue>(c))
            internal("an unexpected constant");
        b->zero(kinds.at(leaf));
        return "null";
    }
    void read(Value address, size_t leaf) {
        variable(address);
        if (auto g = dyn_cast<llvm::GlobalVariable>(address)) {
            auto k = leaves(g->getValueType()).at(leaf);
            b->put2(op::getstatic, out.pool.member(9, out.self, fields.at(g) + "$" + std::to_string(leaf), descriptorOf(k)),
                    k.size());
        } else
            load(fn->first.at(address) + static_cast<int>(leaf));
    }
    void write(Value address, size_t leaf) {
        variable(address);
        if (auto g = dyn_cast<llvm::GlobalVariable>(address)) {
            auto k = leaves(g->getValueType()).at(leaf);
            b->put2(op::putstatic, out.pool.member(9, out.self, fields.at(g) + "$" + std::to_string(leaf), descriptorOf(k)),
                    -k.size());
        } else {
            auto &var = fn->vars[fn->first.at(address) + static_cast<int>(leaf)];
            b->store(var.kind, var.slot);
        }
    }
    void num(const std::string &name, const std::string &descriptor) {
        b->runtime("Num", name, descriptor);
    }
    // Keeps a narrow integer sign-extended in its int.
    void normalize(unsigned bits) {
        if (bits == 8)
            b->put(op::i2b, 0);
        else if (bits == 16)
            b->put(op::i2s, 0);
        else if (bits == 1) {
            b->int32(1);
            b->put(op::iand, -1);
        } else if (bits != 32 && bits != 64) {
            b->int32(32 - static_cast<int>(bits));
            b->put(op::ishl, -1);
            b->int32(32 - static_cast<int>(bits));
            b->put(op::ishr, -1);
        }
    }
    void zeroExtend(unsigned bits) { // an int on the stack
        if (bits == 16)
            b->put(op::i2c, 0);
        else if (bits < 32 && bits != 1) {
            b->int32((1 << bits) - 1);
            b->put(op::iand, -1);
        }
    }
    void widen(Value v, bool isSigned) { // an integer of any size, as a long
        auto bits = bitsOf(v->getType());
        push(v);
        if (bits == 64)
            return;
        if (isSigned) {
            if (bits == 1)
                b->put(op::ineg, 0);
            b->put(op::i2l, 1);
            return;
        }
        zeroExtend(bits);
        b->put(op::i2l, 1);
        if (bits == 32) {
            b->int64(0xffffffffLL);
            b->put(op::iand + 1, -2);
        }
    }
    void narrow(unsigned bits) { // a long, to an integer
        if (bits == 64)
            return;
        b->put(op::l2i, -1);
        normalize(bits);
    }
    // Pushes the two sides of a comparison. The result says how to finish: a jump opcode (its
    // ifeq, or if_icmpeq, or if_acmpeq form) and which of eq ne lt ge gt le it tests, or -1 when a
    // bool is on the stack already.
    struct Test {
        unsigned base = 0;
        int relation = -1;
    };
    static int relation(llvm::CmpInst::Predicate p) {
        using C = llvm::CmpInst;
        switch (p) {
        case C::ICMP_EQ:
        case C::FCMP_OEQ:
            return 0;
        case C::ICMP_NE:
        case C::FCMP_UNE:
            return 1;
        case C::ICMP_SLT:
        case C::ICMP_ULT:
        case C::FCMP_OLT:
        case C::FCMP_ULT:
            return 2;
        case C::ICMP_SGE:
        case C::ICMP_UGE:
        case C::FCMP_OGE:
        case C::FCMP_UGE:
            return 3;
        case C::ICMP_SGT:
        case C::ICMP_UGT:
        case C::FCMP_OGT:
        case C::FCMP_UGT:
            return 4;
        case C::ICMP_SLE:
        case C::ICMP_ULE:
        case C::FCMP_OLE:
        case C::FCMP_ULE:
            return 5;
        default:
            return -1;
        }
    }
    Test compare(const llvm::CmpInst &c) {
        auto x = c.getOperand(0), y = c.getOperand(1);
        auto p = c.getPredicate();
        int r = relation(p);
        auto type = x->getType();
        if (type->isPointerTy()) {
            if (isa<llvm::ConstantPointerNull>(x))
                std::swap(x, y);
            push(x);
            if (isa<llvm::ConstantPointerNull>(y))
                return {op::ifnull, r};
            push(y);
            return {op::if_acmpeq, r};
        }
        if (type->isFloatingPointTy()) {
            bool wide = type->isDoubleTy();
            using C = llvm::CmpInst;
            if (p == C::FCMP_FALSE || p == C::FCMP_TRUE) {
                b->int32(p == C::FCMP_TRUE);
                return {};
            }
            push(x);
            if (p == C::FCMP_UNO || p == C::FCMP_ORD || p == C::FCMP_ONE || p == C::FCMP_UEQ) {
                if (!wide)
                    b->put(op::f2d, 1);
                push(y);
                if (!wide)
                    b->put(op::f2d, 1);
                if (p == C::FCMP_ONE || p == C::FCMP_UEQ) {
                    // not used by the compiler; LLVM makes them only by inverting the others
                    internal("an unexpected comparison");
                }
                num("unordered", "(DD)Z");
                return {op::ifeq, p == C::FCMP_UNO ? 1 : 0};
            }
            push(y);
            // NaN compares as below with cmpl, above with cmpg: whichever makes the test come out
            // right.
            bool unordered = C::isUnordered(p);
            bool less = r == 2 || r == 5, above = less != unordered;
            b->put((wide ? op::dcmpl : op::fcmpl) + (r > 1 && above), wide ? -3 : -1);
            return {op::ifeq, r};
        }
        // `c != 0` of a bool is the bool
        if (type->isIntegerTy(64)) {
            auto pending = dyn_cast<llvm::Instruction>(x);
            if (pending && fn->root.count(pending) && isCall(*pending, "fw_error_pending")) {
                b->runtime("Core", "failed", "()Z");
                return {op::ifeq, r};
            }
            push(x);
            push(y);
            if (c.isUnsigned())
                b->call("java/lang/Long", "compareUnsigned", "(JJ)I");
            else
                b->put(op::lcmp, -3);
            return {op::ifeq, r};
        }
        push(x);
        if (auto n = dyn_cast<llvm::ConstantInt>(y); n && n->isZero() && !c.isUnsigned())
            return {op::ifeq, r};
        push(y);
        if (c.isUnsigned() && !type->isIntegerTy(1)) {
            b->call("java/lang/Integer", "compareUnsigned", "(II)I");
            return {op::ifeq, r};
        }
        return {op::if_icmpeq, r};
    }
    void truth(const Test &t) { // a comparison's result, as an int on the stack
        static const char *names[] = {"eq", "ne", "lt", "ge", "gt", "le"};
        if (t.relation < 0)
            return;
        if (t.base == op::ifnull || t.base == op::if_acmpeq) {
            if (t.base == op::ifnull)
                b->put(op::aconst_null, 1);
            num("same", "(Ljava/lang/Object;Ljava/lang/Object;)Z");
            if (t.relation == 1)
                invert();
            return;
        }
        if (t.base == op::if_icmpeq)
            b->call("java/lang/Integer", "compare", "(II)I");
        num(names[t.relation], "(I)Z");
    }
    void invert() {
        b->int32(1);
        b->put(op::ixor, -1);
    }
    // Goes to `to` when `condition` is `sense`.
    void branch(Value condition, bool sense, Label &to) {
        auto i = dyn_cast<llvm::Instruction>(condition);
        if (i && alias(i) && isa<llvm::FreezeInst>(i)) {
            branch(i->getOperand(0), sense, to);
            return;
        }
        if (i && fn->root.count(i)) {
            if (auto x = dyn_cast<llvm::BinaryOperator>(i); x && x->getOpcode() == llvm::Instruction::Xor)
                if (auto one = dyn_cast<llvm::ConstantInt>(x->getOperand(1)); one && one->isOne()) {
                    branch(x->getOperand(0), !sense, to);
                    return;
                }
            if (auto c = dyn_cast<llvm::CmpInst>(i)) {
                auto t = compare(*c);
                if (t.relation >= 0) {
                    int r = sense ? t.relation : t.relation ^ 1;
                    int taken = t.base == op::if_icmpeq || t.base == op::if_acmpeq ? -2 : -1;
                    b->jump(t.base + static_cast<unsigned>(r), to, taken);
                    return;
                }
                b->jump(op::ifeq + sense, to, -1);
                return;
            }
        }
        push(condition);
        b->jump(op::ifeq + sense, to, -1);
    }
    // Computes a folded (or any other single-valued) instruction onto the stack.
    void expression(const llvm::Instruction &i) {
        if (auto c = dyn_cast<llvm::CmpInst>(&i)) {
            truth(compare(*c));
            return;
        }
        if (auto s = dyn_cast<llvm::SelectInst>(&i)) {
            push(s->getCondition());
            push(s->getTrueValue());
            push(s->getFalseValue());
            auto d = descriptorOf(leaves(s->getType())[0]);
            num("select", "(Z" + d + d + ")" + d);
            return;
        }
        if (auto x = dyn_cast<llvm::BinaryOperator>(&i)) {
            binary(*x);
            return;
        }
        if (auto x = dyn_cast<llvm::CastInst>(&i)) {
            cast(*x);
            return;
        }
        if (isa<llvm::UnaryOperator>(i)) { // fneg
            push(i.getOperand(0));
            b->put(op::fneg + (i.getType()->isDoubleTy()), 0);
            return;
        }
        if (auto x = dyn_cast<llvm::IntrinsicInst>(&i)) {
            intrinsic(*x);
            return;
        }
        internal(std::string("the instruction ") + i.getOpcodeName());
    }
    void binary(const llvm::BinaryOperator &i) {
        using I = llvm::Instruction;
        auto x = i.getOperand(0), y = i.getOperand(1);
        auto type = i.getType();
        auto code = i.getOpcode();
        if (type->isFloatingPointTy()) {
            push(x);
            push(y);
            unsigned base = code == I::FAdd   ? op::iadd
                            : code == I::FSub ? op::isub
                            : code == I::FMul ? op::imul
                            : code == I::FDiv ? op::idiv
                                              : op::irem;
            b->put(base + (type->isDoubleTy() ? 3 : 2), type->isDoubleTy() ? -2 : -1);
            return;
        }
        auto bits = bitsOf(type);
        bool wide = bits == 64;
        if (code == I::UDiv || code == I::URem || code == I::LShr) {
            if (code == I::LShr && (wide || bits == 32)) {
                push(x);
                push(y);
                if (wide)
                    b->put(op::l2i, -1);
                b->put(op::iushr + wide, -1);
                return;
            }
            widen(x, false);
            widen(y, false);
            if (code == I::LShr) {
                b->put(op::l2i, -1);
                b->put(op::iushr + 1, -1);
            } else if (wide)
                b->call("java/lang/Long", code == I::UDiv ? "divideUnsigned" : "remainderUnsigned", "(JJ)J");
            else
                b->put((code == I::UDiv ? op::idiv : op::irem) + 1, -2);
            narrow(bits);
            return;
        }
        push(x);
        push(y);
        unsigned base = 0;
        bool shift = false;
        switch (code) {
        case I::Add:
            base = op::iadd;
            break;
        case I::Sub:
            base = op::isub;
            break;
        case I::Mul:
            base = op::imul;
            break;
        case I::SDiv:
            base = op::idiv;
            break;
        case I::SRem:
            base = op::irem;
            break;
        case I::And:
            base = op::iand;
            break;
        case I::Or:
            base = op::ior;
            break;
        case I::Xor:
            base = op::ixor;
            break;
        case I::Shl:
            base = op::ishl;
            shift = true;
            break;
        case I::AShr:
            base = op::ishr;
            shift = true;
            break;
        default:
            internal(std::string("the operator ") + i.getOpcodeName());
        }
        if (shift && wide)
            b->put(op::l2i, -1);
        b->put(base + wide, shift || !wide ? -1 : -2);
        if (!wide && base != op::iand && base != op::ior && base != op::ixor && base != op::ishr)
            normalize(bits);
    }
    void cast(const llvm::CastInst &i) {
        using I = llvm::Instruction;
        auto x = i.getOperand(0);
        auto from = x->getType(), to = i.getType();
        bool wide = to->isDoubleTy();
        switch (i.getOpcode()) {
        case I::Trunc:
            push(x);
            if (bitsOf(from) == 64)
                narrow(bitsOf(to));
            else
                normalize(bitsOf(to));
            return;
        case I::SExt:
            push(x);
            if (bitsOf(from) == 1)
                b->put(op::ineg, 0);
            if (bitsOf(to) == 64)
                b->put(op::i2l, 1);
            return;
        case I::ZExt:
            if (bitsOf(to) == 64)
                widen(x, false);
            else {
                push(x);
                zeroExtend(bitsOf(from));
            }
            return;
        case I::FPTrunc:
            push(x);
            b->put(op::d2f, -1);
            return;
        case I::FPExt:
            push(x);
            b->put(op::f2d, 1);
            return;
        case I::SIToFP:
            if (bitsOf(from) == 64) {
                push(x);
                b->put(wide ? op::l2d : op::l2f, wide ? 0 : -1);
            } else {
                push(x);
                if (bitsOf(from) == 1)
                    b->put(op::ineg, 0);
                b->put(wide ? op::i2d : op::i2f, wide ? 1 : 0);
            }
            return;
        case I::UIToFP:
            widen(x, false);
            if (bitsOf(from) == 64)
                b->runtime("Strings", wide ? "uitofp" : "uitofpf", wide ? "(J)D" : "(J)F");
            else
                b->put(wide ? op::l2d : op::l2f, wide ? 0 : -1);
            return;
        case I::FPToSI:
            push(x);
            if (bitsOf(to) == 64)
                b->put(from->isDoubleTy() ? op::d2l : op::f2l, from->isDoubleTy() ? 0 : 1);
            else {
                b->put(from->isDoubleTy() ? op::d2i : op::f2i, from->isDoubleTy() ? -1 : 0);
                normalize(bitsOf(to));
            }
            return;
        case I::FPToUI:
            push(x);
            if (!from->isDoubleTy())
                b->put(op::f2d, 1);
            b->runtime("Strings", "fptoui", "(D)J");
            narrow(bitsOf(to));
            return;
        case I::BitCast:
            push(x);
            if (from->isDoubleTy() && to->isIntegerTy(64))
                b->call("java/lang/Double", "doubleToRawLongBits", "(D)J");
            else if (from->isIntegerTy(64) && wide)
                b->call("java/lang/Double", "longBitsToDouble", "(J)D");
            else if (from->isFloatTy() && to->isIntegerTy(32))
                b->call("java/lang/Float", "floatToRawIntBits", "(F)I");
            else if (from->isIntegerTy(32) && to->isFloatTy())
                b->call("java/lang/Float", "intBitsToFloat", "(I)F");
            return;
        default:
            internal(std::string("the conversion ") + i.getOpcodeName());
        }
    }
    void intrinsic(const llvm::IntrinsicInst &i) {
        namespace N = llvm::Intrinsic;
        auto type = i.getType();
        const std::string math = "java/lang/Math", strings = runtimePackage + "Strings";
        if (type->isFloatingPointTy()) {
            static const std::map<N::ID, std::pair<std::string, int>> functions = {
                {N::sqrt, {"sqrt", 1}},     {N::sin, {"sin", 1}},         {N::cos, {"cos", 1}},
                {N::tan, {"tan", 1}},       {N::exp, {"exp", 1}},         {N::log, {"log", 1}},
                {N::log10, {"log10", 1}},   {N::log2, {"$log2", 1}},      {N::fabs, {"abs", 1}},
                {N::floor, {"floor", 1}},   {N::ceil, {"ceil", 1}},       {N::round, {"$fround", 1}},
                {N::trunc, {"$ftrunc", 1}}, {N::rint, {"rint", 1}},       {N::nearbyint, {"rint", 1}},
                {N::roundeven, {"rint", 1}}, {N::pow, {"pow", 2}},        {N::copysign, {"copySign", 2}}};
            auto it = functions.find(i.getIntrinsicID());
            if (it == functions.end())
                internal("the function " + i.getCalledFunction()->getName().str());
            auto &[name, count] = it->second;
            for (int a = 0; a < count; ++a) {
                push(i.getArgOperand(static_cast<unsigned>(a)));
                if (type->isFloatTy())
                    b->put(op::f2d, 1);
            }
            b->call(name[0] == '$' ? strings : math, name[0] == '$' ? name.substr(1) : name, count == 1 ? "(D)D" : "(DD)D");
            if (type->isFloatTy())
                b->put(op::d2f, -1);
            return;
        }
        auto bits = bitsOf(type);
        auto id = i.getIntrinsicID();
        bool isSigned = id == N::smax || id == N::smin || id == N::abs;
        widen(i.getArgOperand(0), isSigned);
        if (id == N::abs)
            b->call(math, "abs", "(J)J");
        else if (id == N::ctpop || id == N::ctlz || id == N::cttz) {
            if (id == N::cttz && bits < 64) {
                b->int64(int64_t{1} << bits);
                b->put(op::ior + 1, -2);
            }
            b->call("java/lang/Long", id == N::ctpop ? "bitCount" : id == N::ctlz ? "numberOfLeadingZeros" : "numberOfTrailingZeros",
                    "(J)I");
            if (id == N::ctlz && bits < 64) {
                b->int32(64 - static_cast<int>(bits));
                b->put(op::isub, -1);
            }
            b->put(op::i2l, 1);
        } else {
            if (id != N::smax && id != N::smin && id != N::umax && id != N::umin)
                internal("the function " + i.getCalledFunction()->getName().str());
            widen(i.getArgOperand(1), isSigned);
            if (isSigned)
                b->call(math, id == N::smax ? "max" : "min", "(JJ)J");
            else
                num(id == N::umax ? "maxu" : "minu", "(JJ)J");
        }
        narrow(bits);
    }

    // Instructions -------------------------------------------------------------------------------
    void instruction(const llvm::Instruction &i) {
        if (auto s = dyn_cast<llvm::StoreInst>(&i)) {
            auto v = s->getValueOperand();
            auto n = leaves(v->getType()).size();
            for (size_t k = 0; k < n; ++k)
                push(v, k);
            for (size_t k = n; k-- > 0;)
                write(s->getPointerOperand(), k);
            return;
        }
        if (auto l = dyn_cast<llvm::LoadInst>(&i)) {
            for (size_t k = 0, n = leaves(l->getType()).size(); k < n; ++k) {
                read(l->getPointerOperand(), k);
                store(fn->first.at(l) + static_cast<int>(k));
            }
            return;
        }
        if (auto x = overflow(&i)) {
            checked(*llvm::cast<llvm::WithOverflowInst>(x));
            return;
        }
        if (auto x = dyn_cast<llvm::IntrinsicInst>(&i); x && x->getType()->isVoidTy())
            return; // lifetime markers, assumptions, debug information
        if (isa<llvm::CallInst>(i) && !isa<llvm::IntrinsicInst>(i)) {
            call(llvm::cast<llvm::CallInst>(i));
            return;
        }
        if (byArray(i.getType())) { // a select between structs
            auto s = dyn_cast<llvm::SelectInst>(&i);
            if (!s)
                internal(std::string("the instruction ") + i.getOpcodeName());
            auto kinds = leaves(i.getType());
            for (size_t k = 0; k < kinds.size(); ++k) {
                push(s->getCondition());
                push(s->getTrueValue(), k);
                push(s->getFalseValue(), k);
                auto d = descriptorOf(kinds[k]);
                num("select", "(Z" + d + d + ")" + d);
                store(fn->first.at(&i) + static_cast<int>(k));
            }
            return;
        }
        expression(i);
        store(fn->first.at(&i));
    }
    void checked(const llvm::WithOverflowInst &i) {
        auto x = i.getLHS(), y = i.getRHS();
        auto bits = bitsOf(x->getType());
        int result = fn->first.at(&i);
        auto op = i.getBinaryOp();
        unsigned code = op == llvm::Instruction::Add ? op::iadd : op == llvm::Instruction::Sub ? op::isub : op::imul;
        std::string name = op == llvm::Instruction::Add ? "add" : op == llvm::Instruction::Sub ? "sub" : "mul";
        widen(x, i.isSigned());
        widen(y, i.isSigned());
        b->put(code + 1, -2);
        if (bits == 64) {
            store(result);
            push(x);
            push(y);
            load(result);
            num(name + (i.isSigned() ? "s" : "u"), "(JJJ)Z");
        } else {
            int temporary = nextSlot;
            nextSlot += 2;
            b->store({'J'}, temporary);
            b->load({'J'}, temporary);
            narrow(bits);
            store(result);
            b->load({'J'}, temporary);
            b->int32(static_cast<int>(bits));
            num(i.isSigned() ? "over" : "overu", "(JI)Z");
            freeSlots[2].push_back(temporary);
        }
        store(result + 1);
    }
    void arguments(const llvm::CallInst &c, size_t from = 0) {
        for (size_t a = from; a < c.arg_size(); ++a)
            for (size_t k = 0, n = leaves(c.getArgOperand(static_cast<unsigned>(a))->getType()).size(); k < n; ++k)
                push(c.getArgOperand(static_cast<unsigned>(a)), k);
    }
    // Stores a call's result, whose JVM type is `descriptor`.
    void result(const llvm::CallInst &c, const std::string &descriptor) {
        if (descriptor == "V")
            return;
        auto k = kindOf(descriptor);
        auto type = c.getType();
        if (type->isVoidTy() || c.use_empty()) {
            b->put(k.size() == 2 ? op::pop2 : op::pop, -k.size());
            return;
        }
        int first = fn->first.at(&c);
        if (byArray(type)) {
            int temporary = nextSlot++;
            b->store(k, temporary);
            auto kinds = leaves(type);
            for (size_t i = 0; i < kinds.size(); ++i) {
                b->load(k, temporary);
                b->int32(static_cast<int64_t>(i));
                b->put(op::laload, 0);
                fromLong(kinds[i]);
                store(first + static_cast<int>(i));
            }
            freeSlots[1].push_back(temporary);
            return;
        }
        auto want = leaves(type)[0];
        if (k.tag == 'I' && want.tag == 'J')
            b->put(op::i2l, 1);
        else if (k.tag != want.tag)
            internal("the result of " + (c.getCalledFunction() ? c.getCalledFunction()->getName().str() : "a call"));
        store(first);
    }
    void call(const llvm::CallInst &c) {
        auto f = c.getCalledFunction();
        if (!f) {
            push(c.getCalledOperand(), 0, handleClass);
            arguments(c);
            auto d = descriptorOf(c.getFunctionType());
            b->call(handleClass, "invokeExact", d, op::invokevirtual);
            result(c, javaResult(d));
            return;
        }
        auto name = f->getName().str();
        if (!f->isDeclaration()) {
            arguments(c);
            auto d = descriptorOf(f->getFunctionType());
            b->call(out.self, nameOf(f), d);
            result(c, javaResult(d));
            return;
        }
        if (name == "fw_store") {
            auto address = c.getArgOperand(0);
            read(address, 0);
            push(c.getArgOperand(1));
            b->runtime("Core", "store", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
            write(address, 0);
            return;
        }
        if (name == "fw_drop") {
            push(c.getArgOperand(0), 0, runtimePackage + "Frame");
            b->runtime("Core", "fw_drop", "(L" + runtimePackage + "Frame;)V");
            std::string d = "(";
            for (size_t r = 0; r < fn->roots.size(); ++r) {
                bool isGlobal = isa<llvm::GlobalVariable>(fn->roots[r]);
                read(fn->roots[r], 0);
                d += "Ljava/lang/Object;";
                bool last = r + 1 == fn->roots.size() || isa<llvm::GlobalVariable>(fn->roots[r + 1]) != isGlobal;
                if (last || d.size() > 4 * 18) {
                    b->runtime("Core", isGlobal ? "let_go_global" : "let_go", d + ")V");
                    d = "(";
                }
            }
            return;
        }
        if (name.rfind("java$", 0) == 0) {
            auto index = std::stoul(name.substr(5));
            auto d = descriptorOf(f->getFunctionType());
            javaCall(name, members.at(index), d);
            arguments(c);
            b->call(out.self, name, d);
            result(c, javaResult(d));
            return;
        }
        auto it = library.methods.find(name);
        if (it == library.methods.end())
            internal("the runtime function " + name);
        auto &m = it->second;
        auto parameters = javaParameters(m.descriptor);
        if (parameters.size() != c.arg_size())
            internal("the arguments of " + name);
        for (unsigned a = 0; a < c.arg_size(); ++a) {
            auto v = c.getArgOperand(a);
            auto want = kindOf(parameters[a]);
            if (leaves(v->getType()).at(0).tag != want.tag)
                internal("the arguments of " + name);
            push(v, 0, want.type);
        }
        if (m.fails)
            failing(name, m);
        b->call(m.fails ? out.self : m.owner, name, m.descriptor);
        result(c, javaResult(m.descriptor));
    }

    // Control flow -------------------------------------------------------------------------------
    bool inside(Block to) const {
        int n = fn->number.at(to);
        return !part || (n >= part->begin && n < part->end);
    }
    bool hasCopies(Block from, Block to) const {
        for (auto &phi : to->phis())
            if (phi.getIncomingValueForBlock(from) != &phi)
                return true;
        return false;
    }
    // Gives a block's phis their values, all at once, and goes there.
    void follow(Block from, Block to, Block next) {
        std::vector<int> targets;
        for (auto &phi : to->phis()) {
            auto v = phi.getIncomingValueForBlock(from);
            if (v == &phi || isa<llvm::UndefValue>(v)) {
                if (v == &phi)
                    continue;
            }
            for (size_t k = 0, n = leaves(phi.getType()).size(); k < n; ++k) {
                int var = fn->first.at(&phi) + static_cast<int>(k);
                push(v, k, fn->vars[var].kind.type);
                targets.push_back(var);
            }
        }
        for (size_t k = targets.size(); k-- > 0;)
            b->store(fn->vars[targets[k]].kind, fn->vars[targets[k]].slot);
        if (!inside(to)) {
            b->int32(entryNumber.at(fn->number.at(to)));
            b->store({'I'}, 0);
            b->jump(op::go, leaving, 0);
        } else if (to != next)
            b->jump(op::go, labels[fn->number.at(to)], 0);
    }
    // What is live on the way from one block to another, before the phis are set.
    llvm::BitVector liveOn(Block from, Block to) const {
        auto live = fn->in[fn->number.at(to)];
        phis(*fn, to, [&](int v) { live.reset(v); });
        edgeReads(*fn, from, to, [&](int v) { live.set(v); });
        return live;
    }
    void terminator(const llvm::Instruction &i, Block block, Block next) {
        if (isa<llvm::ReturnInst>(i)) {
            returns(i);
            return;
        }
        if (isa<llvm::UnreachableInst>(i)) {
            b->put(op::aconst_null, 1);
            b->put(op::athrow, -1);
            return;
        }
        auto simple = [&](Block to) { return inside(to) && !hasCopies(block, to); };
        auto label = [&](Block to) -> Label & { return labels[fn->number.at(to)]; };
        if (auto s = dyn_cast<llvm::SwitchInst>(&i)) {
            std::vector<std::pair<Block, Label>> edges;
            for (auto &c : s->cases())
                edges.emplace_back(c.getCaseSuccessor(), Label{});
            size_t at = 0;
            for (auto &c : s->cases()) {
                auto &edge = edges[at++];
                auto &to = simple(edge.first) ? label(edge.first) : edge.second;
                push(s->getCondition());
                if (c.getCaseValue()->getType()->isIntegerTy(64)) {
                    b->int64(c.getCaseValue()->getSExtValue());
                    b->put(op::lcmp, -3);
                    b->jump(op::ifeq, to, -1);
                } else {
                    b->int32(constantInt(c.getCaseValue()));
                    b->jump(op::if_icmpeq, to, -2);
                }
            }
            bool any = std::any_of(edges.begin(), edges.end(), [](auto &e) { return !e.second.jumps.empty(); });
            follow(block, s->getDefaultDest(), any ? nullptr : next);
            for (size_t e = 0; e < edges.size(); ++e)
                if (!edges[e].second.jumps.empty()) {
                    b->place(edges[e].second, frame(liveOn(block, edges[e].first)));
                    follow(block, edges[e].first, nullptr);
                }
            return;
        }
        llvm::SmallVector<const llvm::BasicBlock *, 2> to(llvm::successors(block));
        if (to.size() == 1) {
            follow(block, to[0], next);
            return;
        }
        auto condition = branchCondition(i);
        auto yes = to[0], no = to[1];
        if (yes == no) {
            follow(block, yes, next);
            return;
        }
        if (simple(yes) && (yes != next || !simple(no))) {
            branch(condition, true, label(yes));
            follow(block, no, next);
        } else if (simple(no)) {
            branch(condition, false, label(no));
            follow(block, yes, next);
        } else {
            Label edge;
            branch(condition, true, edge);
            follow(block, no, nullptr);
            b->place(edge, frame(liveOn(block, yes)));
            follow(block, yes, next);
        }
    }
    static Value branchCondition(const llvm::Instruction &i) {
        return i.getOperand(0); // in every LLVM version the condition comes first
    }
    void returns(const llvm::Instruction &i) {
        auto v = i.getNumOperands() ? i.getOperand(0) : nullptr;
        if (part && v) {
            auto kinds = leaves(v->getType());
            bool object = byArray(v->getType()) || kinds[0].tag == 'A';
            b->load({'A', object ? "[Ljava/lang/Object;" : "[J"}, object ? 2 : 1);
            b->int32(0);
        }
        if (v && byArray(v->getType())) {
            auto kinds = leaves(v->getType());
            b->int32(static_cast<int64_t>(kinds.size()));
            b->code.u1(op::newarray);
            b->code.u1(11); // long
            for (size_t k = 0; k < kinds.size(); ++k) {
                b->put(op::dup, 1);
                b->int32(static_cast<int64_t>(k));
                push(v, k);
                toLong(kinds[k]);
                b->put(op::lastore, -4);
            }
            if (!part) {
                Kind array{'A'};
                b->finish(&array);
                return;
            }
            b->put(op::aastore, -3);
        } else if (v) {
            push(v);
            auto k = leaves(v->getType())[0];
            if (!part) {
                b->finish(&k);
                return;
            }
            if (k.tag == 'A')
                b->put(op::aastore, -3);
            else {
                toLong(k);
                b->put(op::lastore, -4);
            }
        } else if (!part) {
            b->finish(nullptr);
            return;
        }
        Kind integer{'I'};
        b->int32(-1);
        b->finish(&integer);
    }

    // Java and the program -----------------------------------------------------------------------
    // Pushes a Flywheel value from a local as a Java parameter.
    void toJava(Body &to, const std::string &have, const std::string &want, int slot) {
        auto k = kindOf(have);
        to.load(k, slot);
        auto box = [&](const std::string &cls, const std::string &from) {
            to.call("java/lang/" + cls, "valueOf", "(" + from + ")Ljava/lang/" + cls + ";");
        };
        if (have == "J") {
            if (want == "I" || want == "Ljava/lang/Integer;") {
                to.runtime("Num", "toInt", "(J)I");
                if (want != "I")
                    box("Integer", "I");
            } else if (want == "S" || want == "B")
                to.runtime("Num", want == "S" ? "toShort" : "toByte", "(J)I");
            else if (want == "D")
                to.put(op::l2d, 0);
            else if (want == "F")
                to.put(op::l2f, -1);
            else if (want != "J")
                box("Long", "J");
        } else if (have == "F") {
            if (want == "D")
                to.put(op::f2d, 1);
            else if (want != "F")
                box("Float", "F");
        } else if (have == "D") {
            if (want == "F")
                to.put(op::d2f, -1);
            else if (want != "D")
                box("Double", "D");
        } else if (have == "Z") {
            if (want != "Z")
                box("Boolean", "Z");
        } else if (have == "I") { // a char
            if (want == "C" || want[0] == 'L') {
                to.put(op::i2l, 1);
                to.runtime("Num", "toChar", "(J)I");
                if (want != "C")
                    box("Character", "C");
            }
        } else if (want == "Ljava/lang/String;" || want == "Ljava/lang/CharSequence;")
            to.runtime("Launch", "string", "(Ljava/lang/Object;)Ljava/lang/String;");
        else {
            to.runtime("Launch", "object", "(Ljava/lang/Object;)Ljava/lang/Object;");
            if (want != "Ljava/lang/Object;")
                to.cast(want[0] == 'L' ? want.substr(1, want.size() - 2) : want);
        }
    }
    // Turns a Java result on the stack into the Flywheel value of descriptor `want`. A string is
    // made in the caller's frame, which is in local 0.
    void fromJava(Body &to, const std::string &have, const std::string &want) {
        if (want == "V") {
            if (have != "V")
                to.put(kindOf(have).size() == 2 ? op::pop2 : op::pop, -kindOf(have).size());
        } else if (want == "J" && have != "J")
            to.put(op::i2l, 1);
        else if (have == "Ljava/lang/String;") {
            to.load({'A'}, 0);
            to.cast(runtimePackage + "Frame");
            to.runtime("Launch", "string",
                       "(Ljava/lang/String;L" + runtimePackage + "Frame;)Ljava/lang/Object;");
        }
    }
    void javaCall(const std::string &name, const JavaMember &m, const std::string &descriptor) {
        if (!wrappers.insert(name).second)
            return;
        Body to(out.pool);
        std::vector<Kind> known;
        std::vector<std::pair<std::string, int>> given; // descriptor, local
        int slot = 0;
        for (auto &p : javaParameters(descriptor)) {
            given.emplace_back(p, slot);
            auto k = kindOf(p);
            known.push_back(k);
            if (k.size() == 2)
                known.push_back({'x'});
            slot += k.size();
        }
        to.locals = slot;
        auto have = m.isField ? m.descriptor : javaResult(m.descriptor);
        size_t next = 1; // after the frame
        bool constructs = m.name == "<init>";
        if (constructs) {
            to.put2(op::newobject, out.pool.type(m.owner), 1);
            to.put(op::dup, 1);
        } else if (!m.isStatic)
            toJava(to, given.at(next++).first, "L" + m.owner + ";", given.at(1).second);
        if (m.name == "<is>") {
            to.put2(op::instanceof_, out.pool.type(m.descriptor.substr(1, m.descriptor.size() - 2)), 0);
            have = "Z";
        } else if (m.name == "<try>") { // the object, or null when it is not of the class
            auto cls = m.descriptor.substr(1, m.descriptor.size() - 2);
            to.put(op::dup, 1);
            to.put2(op::instanceof_, out.pool.type(cls), 0);
            Label is;
            to.jump(op::ifeq + 1, is, -1);
            to.put(op::pop, -1);
            to.put(op::aconst_null, 1);
            to.place(is, known, {{'A'}});
            to.cast(cls);
        } else if (m.name == "<cast>")
            to.cast(m.descriptor.substr(1, m.descriptor.size() - 2));
        else if (m.isField) {
            auto size = kindOf(m.descriptor).size();
            to.put2(m.isStatic ? op::getstatic : op::getfield, out.pool.member(9, m.owner, m.name, m.descriptor),
                    m.isStatic ? size : size - 1);
        } else {
            for (auto &p : javaParameters(m.descriptor)) {
                toJava(to, given.at(next).first, p, given.at(next).second);
                ++next;
            }
            to.call(m.owner, m.name, m.descriptor,
                    constructs      ? op::invokespecial
                    : m.isStatic    ? op::invokestatic
                    : m.onInterface ? op::invokeinterface
                                    : op::invokevirtual,
                    m.onInterface);
            if (constructs)
                have = "L" + m.owner + ";";
        }
        fromJava(to, have, javaResult(descriptor));
        guarded(to, descriptor, known, "java/lang/Throwable", runtimePackage + "Launch", "thrown", name);
    }
    // main(String...) for `java -jar`, and start(String...) for Java programs that embed this one.
    void entryPoints() {
        auto f = module.getFunction("main");
        for (bool embedded : {false, true}) {
            Body to(out.pool);
            to.constant(out.pool.handle(out.self, nameOf(f), descriptorOf(f->getFunctionType())), 1);
            to.load({'A'}, 0);
            to.runtime("Launch", embedded ? "start" : "main", "(Ljava/lang/invoke/MethodHandle;[Ljava/lang/String;)V");
            to.finish(nullptr);
            out.method(embedded ? 0x89 : 0x09, embedded ? "start" : "main", "([Ljava/lang/String;)V", to.attribute());
        }
    }
    static std::string javaDescriptor(const std::string &type) {
        static const std::map<std::string, std::string> simple = {
            {"void", "V"}, {"i64", "J"}, {"float", "F"}, {"double", "D"}, {"bool", "Z"},
            {"string", "Ljava/lang/String;"}, {"string?", "Ljava/lang/String;"}};
        if (auto it = simple.find(type); it != simple.end())
            return it->second;
        if (type.rfind(javaPrefix, 0) == 0) {
            auto name = slashes(type.substr(javaPrefix.size()));
            return "L" + (name.back() == '?' ? name.substr(0, name.size() - 1) : name) + ";";
        }
        return "";
    }
    // A public static method with ordinary Java types for a function of the program.
    void wrapper(const JarFunction &f) {
        std::string descriptor = "(";
        for (auto &p : f.parameters) {
            auto d = javaDescriptor(p);
            if (d.empty())
                return;
            descriptor += d;
        }
        auto result = javaDescriptor(f.result);
        auto target = module.getFunction(f.symbol);
        if (result.empty() || !target || target->isDeclaration())
            return;
        descriptor += ")" + result;
        if (out.has(f.name, descriptor) || slotsOf(descriptor) > 255)
            return;
        Body to(out.pool);
        auto parameters = javaParameters(descriptor);
        to.runtime("Launch", "enter", "()V");
        int slot = 0;
        std::vector<int> strings;
        for (auto &p : parameters) {
            auto k = kindOf(p);
            if (p == "Ljava/lang/String;") {
                to.load(k, slot);
                to.runtime("Launch", "in", "(Ljava/lang/String;)Ljava/lang/Object;");
                to.store({'A'}, slot);
                strings.push_back(slot);
            }
            slot += k.size();
        }
        to.locals = std::max(to.locals, slot);
        slot = 0;
        for (auto &p : parameters) {
            auto k = kindOf(p);
            to.load(k.tag == 'A' ? Kind{'A'} : k, slot);
            slot += k.size();
        }
        to.call(out.self, nameOf(target), descriptorOf(target->getFunctionType()));
        auto k = kindOf(result);
        if (result != "V")
            to.store(k, slot);
        for (int s : strings) {
            to.load({'A'}, s);
            to.runtime("Core", "let_go", "(Ljava/lang/Object;)V");
        }
        to.runtime("Launch", "leave", "()V");
        if (result != "V")
            to.load(k, slot);
        if (result == "Ljava/lang/String;")
            to.runtime("Launch", "out", "(Ljava/lang/Object;)Ljava/lang/String;");
        else if (k.tag == 'A' && !k.type.empty())
            to.cast(k.type);
        to.finish(result == "V" ? nullptr : &k);
        out.method(0x09, f.name, descriptor, to.attribute());
    }
};

// Calls of runtime functions that cannot fail need no check after them.
void simplify(llvm::Module &module) {
    static const std::set<std::string> safe = {
        "fw_literal", "fw_instance", "fw_instance_leaf", "fw_closure_new", "fw_weak_new", "fw_map_new", "fw_keep",
        "fw_int_string", "fw_real_string", "fw_bool_string", "fw_class_id"};
    for (auto &f : module)
        for (auto &block : f)
            for (auto i = block.begin(); i != block.end();) {
                auto c = dyn_cast<llvm::CallInst>(&*i++);
                auto before = c ? dyn_cast_or_null<llvm::CallInst>(c->getPrevNode()) : nullptr;
                if (before && c->getCalledFunction() && c->getCalledFunction()->getName() == "fw_error_pending" &&
                    before->getCalledFunction() && safe.count(before->getCalledFunction()->getName().str())) {
                    c->replaceAllUsesWith(llvm::ConstantInt::get(c->getType(), 0));
                    c->eraseFromParent();
                }
            }
    llvm::PassBuilder pb;
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);
    llvm::FunctionPassManager each;
    each.addPass(llvm::SROAPass(llvm::SROAOptions::PreserveCFG));
    each.addPass(llvm::EarlyCSEPass());
    each.addPass(llvm::InstSimplifyPass());
    each.addPass(llvm::SimplifyCFGPass());
    each.addPass(llvm::ADCEPass());
    llvm::ModulePassManager all;
    all.addPass(llvm::GlobalDCEPass());
    all.addPass(llvm::createModuleToFunctionPassAdaptor(std::move(each)));
    all.addPass(llvm::GlobalDCEPass());
    all.run(module, mam);
}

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
// A zip with a fixed date, so equal programs give equal jars.
std::string zip(const std::vector<std::pair<std::string, std::string>> &files) {
    std::string out, directory;
    auto little = [](std::string &s, uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i)
            s += static_cast<char>(v >> (8 * i));
    };
    for (auto &[name, data] : files) {
        std::string packed;
        bool deflated = false;
        if (llvm::compression::zlib::isAvailable() && data.size() > 64) {
            llvm::SmallVector<uint8_t, 0> z;
            llvm::compression::zlib::compress(
                llvm::ArrayRef(reinterpret_cast<const uint8_t *>(data.data()), data.size()), z);
            // zlib's 2-byte header and 4-byte checksum are not part of a zip entry
            if (z.size() > 6 && z.size() - 6 < data.size()) {
                packed.assign(reinterpret_cast<const char *>(z.data()) + 2, z.size() - 6);
                deflated = true;
            }
        }
        auto &body = deflated ? packed : data;
        std::string common;
        little(common, 20, 2);               // version needed
        little(common, 0x800, 2);            // UTF-8 names
        little(common, deflated ? 8 : 0, 2); // method
        little(common, 0x00210000, 4);       // 1980-01-01 00:00
        little(common, crc32(data), 4);
        little(common, static_cast<uint32_t>(body.size()), 4);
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
        out += "PK\x03\x04" + common + name + body;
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
    // any file name gives a usable id
    if (c.id.empty() || c.id[0] < 'a' || c.id[0] > 'z')
        c.id = "app" + c.id;
    c.id = c.id.substr(0, 64);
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
    if (c.id.empty() || c.id.size() > 64 || c.id[0] < 'a' || c.id[0] > 'z' ||
        !std::all_of(c.id.begin(), c.id.end(), valid))
        throw Error(idLoc, "'" + c.id + "' cannot be a jar id (1 to 64 of a-z, 0-9, - and _, "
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
// The main class's package decides where the runtime goes.
void placeRuntime(const std::string &self) {
    auto slash = self.rfind('/');
    runtimePackage = (slash == std::string::npos ? "" : self.substr(0, slash + 1)) + embeddedPackage;
}
std::string manifestText(std::string s) {
    for (auto &c : s)
        if (c == '\r' || c == '\n')
            c = ' ';
    return s;
}
void writeJar(const Config &config, const fs::path &target,
              std::vector<std::pair<std::string, std::string>> files, bool native = false) {
    std::string manifest = "Manifest-Version: 1.0\r\n";
    auto entry = [&](const std::string &key, const std::string &value) {
        auto line = key + ": " + manifestText(value);
        for (size_t room = 70; line.size() > room; room = 69) { // lines end at 72 bytes
            manifest += line.substr(0, room) + "\r\n ";
            line = line.substr(room);
        }
        manifest += line + "\r\n";
    };
    entry("Created-By", "Flywheel");
    entry("Main-Class", config.className);
    entry("Implementation-Title", config.name);
    entry("Implementation-Version", config.version);
    if (!config.description.empty())
        entry("Implementation-Description", config.description);
    // `java -jar` looks for the class path's jars where the manifest says: relative to this one.
    std::string path;
#ifdef _WIN32
    const char separator = ';';
#else
    const char separator = ':';
#endif
    std::istringstream parts(config.classpath);
    for (std::string part; std::getline(parts, part, separator);) {
        auto relative = fs::path(part).lexically_relative(target.parent_path());
        auto text = relative.empty() ? "file:///" + fs::path(part).generic_string() : relative.generic_string();
        if (fs::is_directory(part) && text.back() != '/')
            text += '/';
        path += path.empty() ? "" : " ";
        for (unsigned char c : text)
            if (std::isalnum(c) || std::strchr("/.-_~:+@,()!$&'=", c))
                path += static_cast<char>(c);
            else {
                const char *digits = "0123456789ABCDEF";
                path += {'%', digits[c >> 4], digits[c & 15]};
            }
    }
    if (!path.empty())
        entry("Class-Path", path);
    if (native)
        entry("Enable-Native-Access", "ALL-UNNAMED"); // Java warns about native code otherwise
    files.insert(files.begin(), {"META-INF/MANIFEST.MF", manifest + "\r\n"});
    auto data = zip(files);
    if (target.has_parent_path())
        fs::create_directories(target.parent_path());
    std::ofstream out(target, std::ios::binary);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    if (!out)
        throw std::runtime_error("cannot write " + target.string());
}
fs::path jarPath(const std::string &filename, const std::string &output) {
    return fs::absolute(output.empty() ? fs::path(filename).stem().string() + ".jar" : output);
}
void needRuntime() {
    if (!fwJavaRuntimeSize)
        throw std::runtime_error("this Flywheel was built without a JDK, which --jar needs (build it again "
                                 "with a JDK 17 or newer in JAVA_HOME or on PATH)");
}
std::string sourceName(const std::string &filename) {
    return fs::path(filename).filename().string();
}
} // namespace

void compileJar(Program &program, const std::string &filename, const Options &base, const std::string &output) {
    needRuntime();
    auto config = readConfig(filename);
    auto self = slashes(config.className);
    placeRuntime(self);
    RuntimeClasses library;
    auto options = base;
    JarBuild jar;
    jar.classpath = config.classpath;
    jar.portable = [&](const std::string &name) {
        return library.methods.count(name) || name == "fw_root" || name == "fw_store" || name == "fw_trace";
    };
    jar.emit = [&](llvm::Module &module, const std::vector<JavaMember> &members,
                   const std::vector<JarFunction> &functions) {
        simplify(module);
        ClassFile out(self);
        Translator translator(module, members, out, library);
        translator.run(functions);
        std::vector<std::pair<std::string, std::string>> files = {{self + ".class", out.finish(sourceName(filename))}};
        for (auto &[name, data] : library.files)
            files.emplace_back(runtimePackage + name + ".class", data);
        files.emplace_back(runtimePackage + "sites", translator.siteTable);
        writeJar(config, jarPath(filename, output), std::move(files));
    };
    options.jar = &jar;
    options.relocatable = true;
    compile(program, filename, options);
}
void compileNativeJar(Program &program, const std::string &filename, const Options &base,
                      const std::string &output, const std::function<std::string()> &link) {
    needRuntime();
    auto config = readConfig(filename);
    auto self = slashes(config.className);
    placeRuntime(self);
    RuntimeClasses library;
    auto options = base;
    JarBuild jar;
    jar.native = true;
    jar.classpath = config.classpath;
    jar.launcher = runtimePackage + "Native";
    options.jar = &jar;
    options.relocatable = true;
    compile(program, filename, options);
    std::ifstream in(link(), std::ios::binary);
    std::string code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    ClassFile out(self);
    Body to(out.pool);
    to.constant(out.pool.type(self), 1);
    to.load({'A'}, 0);
    to.call(jar.launcher, "main", "(Ljava/lang/Class;[Ljava/lang/String;)V");
    to.finish(nullptr);
    out.method(0x89, "main", "([Ljava/lang/String;)V", to.attribute());
    std::vector<std::pair<std::string, std::string>> files = {{self + ".class", out.finish(sourceName(filename))}};
    for (auto &[name, data] : library.files)
        if (name == "Native" || name.rfind("Native$", 0) == 0)
            files.emplace_back(runtimePackage + name + ".class", data);
    files.emplace_back(runtimePackage + "program", code);
    writeJar(config, jarPath(filename, output), std::move(files), true);
}
void checkJar(Program &program, const std::string &filename, const Options &base, bool native) {
    needRuntime();
    auto config = readConfig(filename);
    RuntimeClasses library;
    auto options = base;
    JarBuild jar;
    jar.native = native;
    jar.classpath = config.classpath;
    jar.portable = [&](const std::string &name) {
        return library.methods.count(name) || name == "fw_root" || name == "fw_store" || name == "fw_trace";
    };
    options.jar = &jar;
    options.entry = "check";
    compile(program, filename, options);
}
} // namespace fw
