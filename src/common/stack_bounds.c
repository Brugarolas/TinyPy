/*
 * The highest address of the current thread's stack (stacks grow down), for
 * the GC's conservative scan of native frames. Kept in its own translation
 * unit so platform headers do not leak into the interpreter.
 */
#include "tinypy/common/stack_bounds.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

size_t c11_process_commit_bytes(void) {
    PROCESS_MEMORY_COUNTERS pmc;
    pmc.cb = sizeof(pmc);
    if(!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return 0;
    return pmc.PagefileUsage;
}

int c11_cpu_count(void) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return (int)info.dwNumberOfProcessors;
}

bool c11_thread_stack_top(void** top) {
    NT_TIB* tib = (NT_TIB*)NtCurrentTeb();
    if(tib == NULL || tib->StackBase == NULL) return false;
    *top = tib->StackBase;
    return true;
}

bool c11_thread_stack_range(void** low, void** top) {
    /* The reservation the stack lives in starts at its lowest address. */
    MEMORY_BASIC_INFORMATION info;
    if(!c11_thread_stack_top(top) || VirtualQuery(&info, &info, sizeof(info)) == 0 || info.AllocationBase == NULL)
        return false;
    *low = info.AllocationBase;
    return true;
}

#elif defined(__APPLE__)
#include <pthread.h>
#include <unistd.h>

size_t c11_process_commit_bytes(void) { return 0; }

int c11_cpu_count(void) {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

bool c11_thread_stack_top(void** top) {
    *top = pthread_get_stackaddr_np(pthread_self());
    return *top != NULL;
}

bool c11_thread_stack_range(void** low, void** top) {
    const size_t size = pthread_get_stacksize_np(pthread_self());
    if(!c11_thread_stack_top(top) || size == 0) return false;
    *low = (char*)*top - size;
    return true;
}

#elif defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <unistd.h>

size_t c11_process_commit_bytes(void) { return 0; }

int c11_cpu_count(void) {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

bool c11_thread_stack_top(void** top) {
    pthread_attr_t attr;
    if(pthread_getattr_np(pthread_self(), &attr) != 0) return false;
    void* addr = NULL;
    size_t size = 0;
    const int ok = pthread_attr_getstack(&attr, &addr, &size);
    pthread_attr_destroy(&attr);
    if(ok != 0 || addr == NULL) return false;
    *top = (char*)addr + size;
    return true;
}

bool c11_thread_stack_range(void** low, void** top) {
    pthread_attr_t attr;
    if(pthread_getattr_np(pthread_self(), &attr) != 0) return false;
    void* addr = NULL;
    size_t size = 0;
    const int ok = pthread_attr_getstack(&attr, &addr, &size);
    pthread_attr_destroy(&attr);
    if(ok != 0 || addr == NULL || size == 0) return false;
    *low = addr;
    *top = (char*)addr + size;
    return true;
}

#else

size_t c11_process_commit_bytes(void) { return 0; }

int c11_cpu_count(void) { return 1; }

bool c11_thread_stack_top(void** top) {
    (void)top;
    return false;
}

bool c11_thread_stack_range(void** low, void** top) {
    (void)low;
    (void)top;
    return false;
}

#endif
