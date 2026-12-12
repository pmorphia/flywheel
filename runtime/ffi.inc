// The ffi module: loading shared libraries at run time and calling their C functions without
// compiling a shim. Included by runtime.cpp.
//
// A call passes up to 12 arguments of integer class (int, bool, pointer, string) or floating
// class (double, float). Functions are called through a prototype the platform's C calling
// convention reads the same way as the real one:
// - x86-64 System V and AArch64 pass integer and floating arguments in separate register files,
//   each in order, so every call goes through R(int64 x8, double x8) with the integer-class
//   arguments first and the floating ones after (at most 6 and 8 on x86-64, 8 and 8 on AArch64).
// - Windows x64 assigns registers by position (the first four arguments; the rest go on the
//   stack in 8-byte slots), so the call picks one of 16 prototypes for those four positions.
// A float travels as a double whose low 32 bits hold the float's bits; the callee reads those.
#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace {
#if defined(__EMSCRIPTEN__) || UINTPTR_MAX != 0xffffffffffffffffu
uint64_t ffiInvoke(void *, char, const std::string &, const uint64_t *) {
    fail("ffi needs a 64-bit native build (it is not available in --web builds)", "RuntimeError");
    return 0;
}
#elif defined(_WIN32)
template <bool F> using WinArg = std::conditional_t<F, double, int64_t>;
template <typename T> T winValue(uint64_t bits) {
    T v;
    std::memcpy(&v, &bits, sizeof v);
    return v;
}
template <typename R, int M> R winCall(void *f, const uint64_t *s) {
    using A0 = WinArg<(M & 1) != 0>;
    using A1 = WinArg<(M & 2) != 0>;
    using A2 = WinArg<(M & 4) != 0>;
    using A3 = WinArg<(M & 8) != 0>;
    auto fn = reinterpret_cast<R (*)(A0, A1, A2, A3, int64_t, int64_t, int64_t, int64_t, int64_t,
                                     int64_t, int64_t, int64_t)>(f);
    return fn(winValue<A0>(s[0]), winValue<A1>(s[1]), winValue<A2>(s[2]), winValue<A3>(s[3]),
              static_cast<int64_t>(s[4]), static_cast<int64_t>(s[5]), static_cast<int64_t>(s[6]),
              static_cast<int64_t>(s[7]), static_cast<int64_t>(s[8]), static_cast<int64_t>(s[9]),
              static_cast<int64_t>(s[10]), static_cast<int64_t>(s[11]));
}
template <typename R, int... M>
R winDispatch(int mask, void *f, const uint64_t *s, std::integer_sequence<int, M...>) {
    using Fn = R (*)(void *, const uint64_t *);
    static const Fn table[] = {&winCall<R, M>...};
    return table[mask](f, s);
}
uint64_t ffiInvoke(void *f, char result, const std::string &kinds, const uint64_t *slots) {
    uint64_t s[12] = {};
    int mask = 0;
    for (size_t i = 0; i < kinds.size(); ++i) {
        s[i] = slots[i];
        if (i < 4 && (kinds[i] == 'd' || kinds[i] == 'f'))
            mask |= 1 << i;
    }
    auto sequence = std::make_integer_sequence<int, 16>{};
    if (result == 'd' || result == 'f') {
        double v = winDispatch<double>(mask, f, s, sequence);
        uint64_t bits;
        std::memcpy(&bits, &v, 8);
        return bits;
    }
    return static_cast<uint64_t>(winDispatch<int64_t>(mask, f, s, sequence));
}
#else
uint64_t ffiInvoke(void *f, char result, const std::string &kinds, const uint64_t *slots) {
#if defined(__x86_64__)
    constexpr size_t integerRegisters = 6;
#else
    constexpr size_t integerRegisters = 8;
#endif
    int64_t ints[8] = {};
    double floats[8] = {};
    size_t ni = 0, nf = 0;
    for (size_t i = 0; i < kinds.size(); ++i) {
        if (kinds[i] == 'd' || kinds[i] == 'f') {
            if (nf == 8)
                fail("ffi calls take at most 8 floating-point arguments", "ValueError");
            std::memcpy(&floats[nf++], &slots[i], 8);
        } else {
            if (ni == integerRegisters)
                fail("ffi calls take at most " + std::to_string(integerRegisters) +
                         " integer, pointer, or string arguments here",
                     "ValueError");
            ints[ni++] = static_cast<int64_t>(slots[i]);
        }
    }
    if (result == 'd' || result == 'f') {
        auto fn = reinterpret_cast<double (*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                              int64_t, int64_t, double, double, double, double,
                                              double, double, double, double)>(f);
        double v = fn(ints[0], ints[1], ints[2], ints[3], ints[4], ints[5], ints[6], ints[7],
                      floats[0], floats[1], floats[2], floats[3], floats[4], floats[5], floats[6],
                      floats[7]);
        uint64_t bits;
        std::memcpy(&bits, &v, 8);
        return bits;
    }
    auto fn = reinterpret_cast<int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                           int64_t, int64_t, double, double, double, double,
                                           double, double, double, double)>(f);
    return static_cast<uint64_t>(fn(ints[0], ints[1], ints[2], ints[3], ints[4], ints[5], ints[6],
                                    ints[7], floats[0], floats[1], floats[2], floats[3], floats[4],
                                    floats[5], floats[6], floats[7]));
}
#endif
} // namespace

extern "C" {
// A library handle for a path or a short name ("m" finds libm.so.6, libm.dylib, or m.dll);
// "" is the program itself (and the C library).
int64_t fw_ffi_open(Object *name) {
    return nativeBoundary([&]() -> int64_t {
        auto &text = requireString(name)->text;
#if defined(__EMSCRIPTEN__)
        fail("ffi is not available in --web builds", "RuntimeError");
#elif defined(_WIN32)
        if (text.empty())
            return reinterpret_cast<int64_t>(GetModuleHandleW(nullptr));
        std::vector<std::string> candidates = {text, text + ".dll", "lib" + text + ".dll"};
        for (auto &c : candidates)
            if (auto h = LoadLibraryW(std::filesystem::u8path(c).wstring().c_str()))
                return reinterpret_cast<int64_t>(h);
        fail("cannot load library '" + text + "' (Windows error " + std::to_string(GetLastError()) + ")",
             "RuntimeError");
#else
        if (text.empty())
            return reinterpret_cast<int64_t>(dlopen(nullptr, RTLD_NOW));
        std::vector<std::string> candidates = {text};
        bool bare = text.find('/') == std::string::npos && text.find(".so") == std::string::npos &&
                    text.find(".dylib") == std::string::npos;
        if (bare) {
#ifdef __APPLE__
            candidates.push_back("lib" + text + ".dylib");
            candidates.push_back(text + ".framework/" + text);
#else
            candidates.push_back("lib" + text + ".so");
            for (int v = 0; v < 10; ++v)
                candidates.push_back("lib" + text + ".so." + std::to_string(v));
#endif
        }
        std::string first;
        for (auto &c : candidates) {
            if (auto h = dlopen(c.c_str(), RTLD_NOW | RTLD_GLOBAL))
                return reinterpret_cast<int64_t>(h);
            if (first.empty())
                if (auto message = dlerror())
                    first = message;
        }
        fail("cannot load library '" + text + "': " + first, "RuntimeError");
#endif
    });
}
// The address of a function or variable in a library from fw_ffi_open.
int64_t fw_ffi_symbol(int64_t library, Object *name) {
    return nativeBoundary([&]() -> int64_t {
        auto &text = requireString(name)->text;
        if (!library)
            fail("ffi.symbol needs a library from ffi.open", "ValueError");
#if defined(__EMSCRIPTEN__)
        void *address = nullptr;
        fail("ffi is not available in --web builds", "RuntimeError");
#elif defined(_WIN32)
        auto address = GetProcAddress(reinterpret_cast<HMODULE>(library), text.c_str());
#else
        auto address = dlsym(reinterpret_cast<void *>(library), text.c_str());
#endif
        if (!address)
            fail("symbol '" + text + "' not found in the library", "RuntimeError");
        return reinterpret_cast<int64_t>(address);
    });
}
void fw_ffi_close(int64_t library) {
    nativeBoundary([&] {
#if defined(_WIN32)
        if (library)
            FreeLibrary(reinterpret_cast<HMODULE>(library));
#elif !defined(__EMSCRIPTEN__)
        if (library)
            dlclose(reinterpret_cast<void *>(library));
#endif
    });
}
// Calls `function` with `count` argument slots. `kinds` has a kind per argument; string slots
// hold Flywheel string objects, which are passed as their bytes (with a terminating NUL).
// Returns the result's bits: an integer, a double's bits, or a string object's address for 's'.
int64_t fw_ffi_call(Frame *frame, int64_t function, int64_t result, Object *kinds,
                    const int64_t *slots, int64_t count) {
    return nativeBoundary([&]() -> int64_t {
        if (!function)
            fail("ffi.call needs a function address from ffi.symbol", "ValueError");
        auto &k = requireString(kinds)->text;
        if (static_cast<int64_t>(k.size()) != count)
            fail("ffi signature has " + std::to_string(k.size()) + " parameters, but " +
                     std::to_string(count) + " arguments were given",
                 "ValueError");
        uint64_t s[12] = {};
        for (int64_t i = 0; i < count && i < 12; ++i) {
            if (k[i] == 's') {
                auto object = reinterpret_cast<Object *>(slots[i]);
                s[i] = object ? reinterpret_cast<uint64_t>(requireString(object)->text.c_str()) : 0;
            } else if (k[i] == 'f') {
                double d;
                std::memcpy(&d, &slots[i], 8);
                float value = static_cast<float>(d);
                uint32_t bits;
                std::memcpy(&bits, &value, 4);
                s[i] = bits;
            } else
                s[i] = static_cast<uint64_t>(slots[i]);
        }
        auto bits = ffiInvoke(reinterpret_cast<void *>(function), static_cast<char>(result), k, s);
        switch (static_cast<char>(result)) {
        case 'w':
            return static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(bits)));
        case 'b':
            return (bits & 0xff) != 0;
        case 'f': {
            float value;
            uint32_t low = static_cast<uint32_t>(bits);
            std::memcpy(&value, &low, 4);
            double d = value;
            int64_t out;
            std::memcpy(&out, &d, 8);
            return out;
        }
        case 's': {
            auto text = reinterpret_cast<const char *>(bits);
            return reinterpret_cast<int64_t>(string(frame, text ? text : ""));
        }
        case 'v':
            return 0;
        default:
            return static_cast<int64_t>(bits);
        }
    });
}
// The NUL-terminated text at a C address ("" for null).
Object *fw_ffi_string(Frame *frame, int64_t address) {
    return nativeBoundary([&] {
        auto text = reinterpret_cast<const char *>(address);
        return string(frame, text ? text : "");
    });
}
}
