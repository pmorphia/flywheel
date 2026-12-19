// Java, from a program in a `flywheel --jar --native` jar: the JVM loads the program as a library
// (fw_java_load), and `import java` classes are used through JNI (fw_java_call). The JNI is declared
// here, so building the runtime needs no JDK; its functions are numbered by its specification.
#ifndef __EMSCRIPTEN__
namespace {
#ifdef _WIN32
#define FW_JNI __stdcall
#else
#define FW_JNI
#endif
using JavaRef = void *; // jobject, jclass, jstring, jthrowable, jarray
union JavaValue {
    uint8_t z;
    int8_t b;
    uint16_t c;
    int16_t s;
    int32_t i;
    int64_t j;
    float f;
    double d;
    JavaRef l;
};
struct JavaMethod { // JNINativeMethod
    const char *name, *descriptor;
    void *function;
};
struct Jni {
    enum Function {
        FindClass = 6, ExceptionOccurred = 15, ExceptionClear = 17, PushLocalFrame = 19, PopLocalFrame = 20,
        NewGlobalRef = 21, DeleteGlobalRef = 22, NewObject = 30, GetObjectClass = 31, IsInstanceOf = 32,
        GetMethodID = 33, Call = 36, GetFieldID = 94, GetField = 95, GetStaticMethodID = 113, CallStatic = 116,
        GetStaticFieldID = 144, GetStaticField = 145, NewString = 163, GetStringLength = 164,
        GetArrayLength = 171, GetObjectArrayElement = 173, GetByteArrayRegion = 200, GetStringRegion = 220,
        RegisterNatives = 215
    };
    void **const *table = nullptr; // JNIEnv *
    template <class R, class... A> R call(int function, A... arguments) const {
        return reinterpret_cast<R(FW_JNI *)(void **const *, A...)>((*table)[function])(table, arguments...);
    }
    explicit operator bool() const {
        return table;
    }
};
void **const *javaMachine = nullptr; // JavaVM *, once loaded
int (*javaProgram)(int, char **) = nullptr;
template <class R, class... A> R machineCall(int function, A... arguments) {
    return reinterpret_cast<R(FW_JNI *)(void **const *, A...)>((*javaMachine)[function])(javaMachine, arguments...);
}
constexpr int32_t jniVersion = 0x00010008;
// The calling thread's JNI. A thread the program started joins the JVM, until it ends.
Jni jni() {
    struct Attached {
        bool here = false;
        ~Attached() {
            if (here)
                machineCall<int32_t>(5);
        }
    };
    thread_local Attached attached;
    Jni out;
    if (!javaMachine)
        return out;
    void *found = nullptr;
    if (machineCall<int32_t>(6, &found, jniVersion) != 0) {
        found = nullptr;
        if (machineCall<int32_t>(7, &found, static_cast<void *>(nullptr)) != 0)
            return out;
        attached.here = true;
    }
    out.table = static_cast<void **const *>(found);
    return out;
}
std::string javaText(const Jni &j, JavaRef text) {
    std::string out;
    if (!text)
        return out;
    auto size = j.call<int32_t>(Jni::GetStringLength, text);
    std::vector<uint16_t> units(static_cast<size_t>(size) + 1);
    j.call<void>(Jni::GetStringRegion, text, int32_t{0}, size, units.data());
    for (int32_t i = 0; i < size; ++i) {
        uint32_t c = units[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < size && units[i + 1] >= 0xdc00 && units[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (units[++i] - 0xdc00);
        else if (c >= 0xd800 && c < 0xe000)
            c = '?';
        if (c < 0x80)
            out += static_cast<char>(c);
        else if (c < 0x800) {
            out += static_cast<char>(0xc0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 63));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xe0 | c >> 12);
            out += static_cast<char>(0x80 | (c >> 6 & 63));
            out += static_cast<char>(0x80 | (c & 63));
        } else {
            out += static_cast<char>(0xf0 | c >> 18);
            out += static_cast<char>(0x80 | (c >> 12 & 63));
            out += static_cast<char>(0x80 | (c >> 6 & 63));
            out += static_cast<char>(0x80 | (c & 63));
        }
    }
    return out;
}
JavaRef javaString(const Jni &j, const std::string &text) {
    std::vector<uint16_t> units;
    for (size_t i = 0; i < text.size();) {
        auto c = static_cast<unsigned char>(text[i]);
        size_t n = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0;
        uint32_t v = n == 1 ? c : c & (0x7f >> n);
        for (size_t k = 1; k < n && n; ++k) {
            if (i + k >= text.size() || (static_cast<unsigned char>(text[i + k]) & 0xc0) != 0x80)
                n = 0;
            else
                v = v << 6 | (static_cast<unsigned char>(text[i + k]) & 63);
        }
        if (!n) {
            v = 0xfffd;
            n = 1;
        }
        i += n;
        if (v >= 0x10000) {
            units.push_back(static_cast<uint16_t>(0xd800 + ((v - 0x10000) >> 10)));
            units.push_back(static_cast<uint16_t>(0xdc00 + ((v - 0x10000) & 0x3ff)));
        } else
            units.push_back(static_cast<uint16_t>(v));
    }
    units.push_back(0);
    return j.call<JavaRef>(Jni::NewString, units.data(), static_cast<int32_t>(units.size() - 1));
}
// Local references are released together when a call into Java is over.
struct JavaScope {
    const Jni &j;
    explicit JavaScope(const Jni &j) : j(j) {
        j.call<int32_t>(Jni::PushLocalFrame, int32_t{32});
    }
    ~JavaScope() {
        j.call<JavaRef>(Jni::PopLocalFrame, static_cast<JavaRef>(nullptr));
    }
};
JavaRef javaInvoke(const Jni &j, JavaRef object, const char *name, const char *descriptor) {
    auto cls = j.call<JavaRef>(Jni::GetObjectClass, object);
    auto method = j.call<void *>(Jni::GetMethodID, cls, name, descriptor);
    JavaValue none{};
    auto result = method ? j.call<JavaRef>(Jni::Call, object, method, &none) : nullptr;
    if (j.call<JavaRef>(Jni::ExceptionOccurred)) {
        j.call<void>(Jni::ExceptionClear);
        return nullptr;
    }
    return result;
}
// A Java exception becomes an error named after its class.
void javaCheck(const Jni &j) {
    auto thrown = j.call<JavaRef>(Jni::ExceptionOccurred);
    if (!thrown)
        return;
    j.call<void>(Jni::ExceptionClear);
    auto type = javaText(j, javaInvoke(j, j.call<JavaRef>(Jni::GetObjectClass, thrown), "getSimpleName", "()Ljava/lang/String;"));
    auto message = javaInvoke(j, thrown, "getMessage", "()Ljava/lang/String;");
    if (!message)
        message = javaInvoke(j, thrown, "toString", "()Ljava/lang/String;");
    fail(javaText(j, message), type.empty() ? "Exception" : type);
}
struct JavaResource : NativeResource {
    JavaRef object = nullptr; // a global reference
    ~JavaResource() override {
        if (auto j = jni())
            j.call<void>(Jni::DeleteGlobalRef, object);
    }
    std::optional<std::string> shown() const override {
        auto j = jni();
        if (!j)
            return std::nullopt;
        JavaScope scope(j);
        return javaText(j, javaInvoke(j, object, "toString", "()Ljava/lang/String;"));
    }
};
// What a Flywheel value is to Java: a string, or the Java object it holds.
JavaRef javaObject(const Jni &j, Object *p) {
    if (!p)
        return nullptr;
    if (p->kind == Object::String)
        return javaString(j, p->text);
    auto resource = p->kind == Object::Resource ? dynamic_cast<JavaResource *>(p->nativeResource()) : nullptr;
    if (!resource)
        fail("this value is not a Java object", "TypeError");
    return resource->object;
}
Object *fromJava(const Jni &j, Frame *frame, JavaRef object, bool text) {
    if (!object)
        return nullptr;
    if (text)
        return string(frame, javaText(j, object));
    auto resource = std::make_unique<JavaResource>();
    resource->object = j.call<JavaRef>(Jni::NewGlobalRef, object);
    return resourceObject(frame, "java", std::move(resource));
}
JavaRef javaClass(const Jni &j, const std::string &name) {
    auto found = j.call<JavaRef>(Jni::FindClass, name.c_str());
    javaCheck(j);
    return found;
}
// Where a type is in the rows of JNI functions that exist once for each type.
int javaRow(char type) {
    auto at = std::string_view("LZBCSIJFDV").find(type == '[' ? 'L' : type);
    return at == std::string_view::npos ? 0 : static_cast<int>(at);
}
template <class T> void javaRange(int64_t n, const char *message) {
    if (n < static_cast<int64_t>(std::numeric_limits<T>::min()) || n > static_cast<int64_t>(std::numeric_limits<T>::max()))
        fail(message, "ArithmeticException");
}
JavaRef javaBox(const Jni &j, const char *type, char letter, JavaValue value) {
    auto cls = javaClass(j, std::string("java/lang/") + type);
    auto descriptor = std::string("(") + letter + ")Ljava/lang/" + type + ";";
    auto method = j.call<void *>(Jni::GetStaticMethodID, cls, "valueOf", descriptor.c_str());
    return j.call<JavaRef>(Jni::CallStatic, cls, method, &value);
}
// The argument with these bits, whose Flywheel type has the letter `kind`, for a parameter.
JavaValue javaArgument(const Jni &j, char kind, int64_t bits, const std::string &to) {
    JavaValue v{};
    if (kind == 'O') {
        v.l = javaObject(j, reinterpret_cast<Object *>(bits));
        return v;
    }
    double real = kind == 'D' || kind == 'F' ? std::bit_cast<double>(bits) : static_cast<double>(bits);
    switch (to[0]) {
    case 'Z':
        v.z = bits != 0;
        break;
    case 'B':
        javaRange<int8_t>(bits, "integer overflow");
        v.b = static_cast<int8_t>(bits);
        break;
    case 'S':
        javaRange<int16_t>(bits, "integer overflow");
        v.s = static_cast<int16_t>(bits);
        break;
    case 'C':
        javaRange<uint16_t>(bits, "the character does not fit a Java char");
        v.c = static_cast<uint16_t>(bits);
        break;
    case 'I':
        javaRange<int32_t>(bits, "integer overflow");
        v.i = static_cast<int32_t>(bits);
        break;
    case 'J':
        v.j = bits;
        break;
    case 'F':
        v.f = kind == 'J' ? static_cast<float>(bits) : static_cast<float>(real);
        break;
    case 'D':
        v.d = real;
        break;
    default: {
        JavaValue plain;
        auto letter = kind;
        auto name = kind == 'J' ? "Long" : kind == 'D' ? "Double" : kind == 'F' ? "Float" : kind == 'Z' ? "Boolean" : "Character";
        if (to == "Ljava/lang/Integer;") {
            letter = 'I';
            name = "Integer";
        }
        plain = javaArgument(j, kind, bits, std::string(1, letter));
        v.l = javaBox(j, name, letter, plain);
    }
    }
    return v;
}
// A method or field, found once: the class is a global reference.
struct JavaMember {
    JavaRef cls = nullptr;
    void *id = nullptr;
    std::vector<std::string> parameters;
};
const JavaMember &javaMember(const Jni &j, const std::string &owner, const char *name, const char *descriptor,
                             bool isStatic, bool isField) {
    static std::mutex mutex;
    static std::map<std::string, JavaMember> known;
    auto key = owner + ' ' + name + ' ' + descriptor;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (auto it = known.find(key); it != known.end())
            return it->second;
    }
    JavaMember m;
    m.cls = j.call<JavaRef>(Jni::NewGlobalRef, javaClass(j, owner));
    if (name[0] != '<' || !std::strcmp(name, "<init>")) {
        m.id = j.call<void *>(isField ? isStatic ? Jni::GetStaticFieldID : Jni::GetFieldID
                              : isStatic ? Jni::GetStaticMethodID
                                         : Jni::GetMethodID,
                              m.cls, name, descriptor);
        javaCheck(j);
        for (auto p = descriptor + 1; !isField && *p != ')';) {
            auto end = p;
            while (*end == '[')
                ++end;
            if (*end == 'L')
                end = std::strchr(end, ';');
            m.parameters.emplace_back(p, ++end);
            p = end;
        }
    }
    std::lock_guard<std::mutex> lock(mutex);
    return known.emplace(key, std::move(m)).first->second;
}
int64_t javaResult(const Jni &j, Frame *frame, int base, char type, bool text, const std::function<void(int, JavaValue &)> &call) {
    JavaValue v{};
    call(base, v);
    javaCheck(j);
    switch (type) {
    case 'Z':
        return v.z;
    case 'B':
        return v.b;
    case 'C':
        return v.c;
    case 'S':
        return v.s;
    case 'I':
        return v.i;
    case 'J':
        return v.j;
    case 'F':
        return std::bit_cast<int64_t>(static_cast<double>(v.f));
    case 'D':
        return std::bit_cast<int64_t>(v.d);
    case 'V':
        return 0;
    default:
        return reinterpret_cast<int64_t>(fromJava(j, frame, v.l, text));
    }
}
// Calls one function of a row, with the result in the member for the type. `step` is how far
// apart the types are: 3 for methods (which come in three forms each), 1 for fields.
template <class... A> void javaRowCall(const Jni &j, int base, int step, char type, JavaValue &v, A... a) {
    int function = base + step * javaRow(type);
    switch (type) {
    case 'Z':
        v.z = j.call<uint8_t>(function, a...);
        break;
    case 'B':
        v.b = j.call<int8_t>(function, a...);
        break;
    case 'C':
        v.c = j.call<uint16_t>(function, a...);
        break;
    case 'S':
        v.s = j.call<int16_t>(function, a...);
        break;
    case 'I':
        v.i = j.call<int32_t>(function, a...);
        break;
    case 'J':
        v.j = j.call<int64_t>(function, a...);
        break;
    case 'F':
        v.f = j.call<float>(function, a...);
        break;
    case 'D':
        v.d = j.call<double>(function, a...);
        break;
    case 'V':
        j.call<void>(function, a...);
        break;
    default:
        v.l = j.call<JavaRef>(function, a...);
    }
}
// Native.run in runtime/java: the program itself.
int32_t FW_JNI javaRun(void **const *environment, JavaRef, JavaRef arguments) {
    Jni j{environment};
    guardStack();
    std::vector<std::string> texts;
    auto count = j.call<int32_t>(Jni::GetArrayLength, arguments);
    for (int32_t i = 0; i < count; ++i) {
        JavaScope scope(j);
        auto bytes = j.call<JavaRef>(Jni::GetObjectArrayElement, arguments, i);
        std::string text(static_cast<size_t>(j.call<int32_t>(Jni::GetArrayLength, bytes)), '\0');
        j.call<void>(Jni::GetByteArrayRegion, bytes, int32_t{0}, static_cast<int32_t>(text.size()), text.data());
        texts.push_back(std::move(text));
    }
    // The first is the jar's path, which stands for the executable.
    if (!texts.empty() && !texts[0].empty())
        jarFile() = std::filesystem::path(std::u8string(texts[0].begin(), texts[0].end()));
    std::vector<char *> values;
    for (auto &t : texts)
        values.push_back(t.data());
    values.push_back(nullptr);
    auto status = javaProgram(count, values.data());
    std::cout.flush();
    std::cerr.flush();
    std::fflush(stdout);
    return status;
}
void javaExit(int status) {
    if (auto j = jni()) {
        auto cls = j.call<JavaRef>(Jni::FindClass, "java/lang/System");
        auto method = j.call<void *>(Jni::GetStaticMethodID, cls, "exit", "(I)V");
        JavaValue v{};
        v.i = status;
        j.call<void>(Jni::CallStatic + 3 * javaRow('V'), cls, method, &v);
    }
}
} // namespace

extern "C" {
// The library's JNI_OnLoad: `launcher` is the class with the native method run.
int32_t fw_java_load(void *machine, const char *launcher, int (*program)(int, char **)) {
    javaMachine = static_cast<void **const *>(machine);
    javaProgram = program;
    javaExitHook = javaExit;
    auto j = jni();
    auto cls = j ? j.call<JavaRef>(Jni::FindClass, launcher) : nullptr;
    JavaMethod run{"run", "([[B)I", reinterpret_cast<void *>(javaRun)};
    if (!cls || j.call<int32_t>(Jni::RegisterNatives, cls, &run, int32_t{1}) != 0)
        return -1;
    return jniVersion;
}
// Uses a Java member. `kinds` has a letter for each argument: J an int, F and D real numbers (as a
// double), Z a bool, C a char, and O a string, a Java object, or null. The object of an instance
// member comes first. Flags: 1 static, 2 a field. The result is the value's bits.
int64_t fw_java_call(Frame *frame, const char *owner, const char *name, const char *descriptor, int64_t flags,
                     const char *kinds, const int64_t *arguments) {
    return nativeBoundary([&]() -> int64_t {
        auto j = jni();
        if (!j)
            fail("this program does not run in a JVM");
        JavaScope scope(j);
        bool isStatic = flags & 1, isField = flags & 2;
        if (!std::strcmp(name, "<is>") || !std::strcmp(name, "<cast>") || !std::strcmp(name, "<try>")) {
            std::string cls(descriptor + 1, std::strlen(descriptor) - 2);
            auto object = javaObject(j, reinterpret_cast<Object *>(arguments[0]));
            auto &m = javaMember(j, cls, name, descriptor, false, false);
            bool is = object && j.call<uint8_t>(Jni::IsInstanceOf, object, m.cls);
            if (name[1] == 'i')
                return is;
            if (!object || (!is && name[1] == 't'))
                return 0;
            if (!is)
                fail("cannot cast " + javaText(j, javaInvoke(j, j.call<JavaRef>(Jni::GetObjectClass, object), "getName", "()Ljava/lang/String;")) +
                         " to " + javaText(j, javaInvoke(j, m.cls, "getName", "()Ljava/lang/String;")),
                     "ClassCastException");
            return reinterpret_cast<int64_t>(fromJava(j, frame, object, cls == "java/lang/String"));
        }
        auto &m = javaMember(j, owner, name, descriptor, isStatic, isField);
        bool constructs = name[0] == '<';
        size_t next = 0;
        JavaRef object = nullptr;
        if (!isStatic && !constructs) {
            object = javaObject(j, reinterpret_cast<Object *>(arguments[next++]));
            if (!object)
                fail(std::string("cannot use ") + name + " of null", "NullPointerException");
        }
        std::vector<JavaValue> values(m.parameters.size() + 1);
        for (size_t i = 0; i < m.parameters.size(); ++i, ++next)
            values[i] = javaArgument(j, kinds[next], arguments[next], m.parameters[i]);
        javaCheck(j);
        auto result = isField ? descriptor : std::strchr(descriptor, ')') + 1;
        char type = constructs ? 'L' : result[0];
        return javaResult(j, frame, 0, type, !constructs && !std::strcmp(result, "Ljava/lang/String;"), [&](int, JavaValue &v) {
            if (constructs)
                v.l = j.call<JavaRef>(Jni::NewObject, m.cls, m.id, values.data());
            else if (isField)
                isStatic ? javaRowCall(j, Jni::GetStaticField, 1, type, v, m.cls, m.id)
                         : javaRowCall(j, Jni::GetField, 1, type, v, object, m.id);
            else
                isStatic ? javaRowCall(j, Jni::CallStatic, 3, type, v, m.cls, m.id, static_cast<const JavaValue *>(values.data()))
                         : javaRowCall(j, Jni::Call, 3, type, v, object, m.id, static_cast<const JavaValue *>(values.data()));
        });
    });
}
// Object.equals, for Java objects and strings.
int64_t fw_java_equal(Object *a, Object *b) {
    return nativeBoundary([&]() -> int64_t {
        if (!a || !b)
            return a == b;
        auto j = jni();
        if (!j)
            return 0;
        JavaScope scope(j);
        auto &m = javaMember(j, "java/lang/Object", "equals", "(Ljava/lang/Object;)Z", false, false);
        JavaValue other{};
        auto object = javaObject(j, a);
        other.l = javaObject(j, b);
        auto equal = j.call<uint8_t>(Jni::Call + 3 * javaRow('Z'), object, m.id, &other);
        javaCheck(j);
        return equal;
    });
}
}
#endif
