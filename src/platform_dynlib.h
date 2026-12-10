#pragma once

#include <initializer_list>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace player {

#ifdef _WIN32
using DynLibHandle = HMODULE;
#else
using DynLibHandle = void*;
#endif

inline DynLibHandle dynlibOpen(std::initializer_list<const char*> candidates) {
    for (const char* name : candidates) {
        if (!name || name[0] == '\0') continue;
#ifdef _WIN32
        if (HMODULE h = ::LoadLibraryA(name)) return h;
#else
        if (void* h = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL)) return h;
#endif
    }
    return nullptr;
}

template <typename Fn>
inline void dynlibSym(DynLibHandle handle, const char* symbol, Fn& outFn) {
    if (!handle || !symbol) {
        outFn = nullptr;
        return;
    }
#ifdef _WIN32
    outFn = reinterpret_cast<Fn>(::GetProcAddress(handle, symbol));
#else
    outFn = reinterpret_cast<Fn>(::dlsym(handle, symbol));
#endif
}

inline void dynlibClose(DynLibHandle handle) {
    if (!handle) return;
#ifdef _WIN32
    ::FreeLibrary(handle);
#else
    ::dlclose(handle);
#endif
}

} // namespace player
