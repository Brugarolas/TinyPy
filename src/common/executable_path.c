/*
 * Absolute path of the running executable (for sys.executable). Kept in its
 * own translation unit so <windows.h> does not leak into the interpreter.
 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
    #define _POSIX_C_SOURCE 200809L
#endif

#include "tinypy/common/executable_path.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

bool c11_executable_path(char* buffer, size_t size) {
    wchar_t wide[4096];
    DWORD length = GetModuleFileNameW(NULL, wide, (DWORD)(sizeof(wide) / sizeof(wide[0])));
    if(length == 0 || length >= sizeof(wide) / sizeof(wide[0])) return false;
    int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, (int)length, buffer, (int)size - 1, NULL, NULL);
    if(bytes <= 0) return false;
    buffer[bytes] = '\0';
    return true;
}

#elif defined(__APPLE__)
#include <limits.h>
#include <mach-o/dyld.h>

bool c11_executable_path(char* buffer, size_t size) {
    char raw[4096];
    uint32_t raw_size = sizeof(raw);
    if(_NSGetExecutablePath(raw, &raw_size) != 0) return false;
    char resolved[PATH_MAX]; /* ours: free() may not be the C library's */
    const char* path = realpath(raw, resolved) != NULL ? resolved : raw;
    bool ok = strlen(path) < size;
    if(ok) strcpy(buffer, path);
    return ok;
}

#elif defined(__linux__)
#include <unistd.h>

bool c11_executable_path(char* buffer, size_t size) {
    ssize_t length = readlink("/proc/self/exe", buffer, size - 1);
    if(length <= 0 || (size_t)length >= size - 1) return false;
    buffer[length] = '\0';
    return true;
}

#else

bool c11_executable_path(char* buffer, size_t size) {
    (void)buffer;
    (void)size;
    return false;
}

#endif
