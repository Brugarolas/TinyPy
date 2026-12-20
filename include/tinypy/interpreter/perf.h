#pragma once

/*
 * Interpreter-specific compiler hints. PGO remains the primary source of
 * branch/layout information; these attributes only express invariants that are
 * stable across workloads.
 */
#if defined(__GNUC__) || defined(__clang__)
    #define TINYPY_REGVM_HOT __attribute__((hot))
    #define TINYPY_REGVM_COLD __attribute__((cold, noinline))
    #define TINYPY_REGVM_NOINLINE __attribute__((noinline))
    #define TINYPY_REGVM_ALIGN64 __attribute__((aligned(64)))
    #define TINYPY_REGVM_LIKELY(x) __builtin_expect(!!(x), 1)
    #define TINYPY_REGVM_UNLIKELY(x) __builtin_expect(!!(x), 0)
    #if defined(__clang__)
        #define TINYPY_REGVM_ASSUME(x) __builtin_assume(x)
    #else
        #define TINYPY_REGVM_ASSUME(x) do { if(!(x)) __builtin_unreachable(); } while(0)
    #endif
#elif defined(_MSC_VER)
    #define TINYPY_REGVM_HOT
    #define TINYPY_REGVM_COLD __declspec(noinline)
    #define TINYPY_REGVM_NOINLINE __declspec(noinline)
    #define TINYPY_REGVM_ALIGN64
    #define TINYPY_REGVM_LIKELY(x) (!!(x))
    #define TINYPY_REGVM_UNLIKELY(x) (!!(x))
    #define TINYPY_REGVM_ASSUME(x) __assume(x)
#else
    #define TINYPY_REGVM_HOT
    #define TINYPY_REGVM_COLD
    #define TINYPY_REGVM_NOINLINE
    #define TINYPY_REGVM_ALIGN64
    #define TINYPY_REGVM_LIKELY(x) (!!(x))
    #define TINYPY_REGVM_UNLIKELY(x) (!!(x))
    #define TINYPY_REGVM_ASSUME(x) ((void)0)
#endif

/*
 * RegVM dispatch. The instruction handlers are written once
 * (src/interpreter/regvm_handlers.inc) and compiled in one of three ways:
 *
 *  - Tail-call (default on Clang, -DTINYPY_REGVM_DISPATCH_TAILCALL=1): every
 *    handler is a function with the preserve_none calling convention and
 *    REG_DISPATCH_NEXT() is a guaranteed tail call (musttail) into the next
 *    one. The hot state travels in registers, every handler gets its own
 *    register allocation and (with TINYPY_REGVM_TC_DIRECT == 2) the next
 *    handler's address is read straight from a per-instruction table: direct
 *    threading. Measured on Clang 23 / Apple M3 Max, no JIT, release: the
 *    benchmark suite's geometric mean fell to 0.73 of the switch loop.
 *  - Switch (the fallback for GCC and MSVC): one `switch(op)` in reg_run's
 *    loop; REG_DISPATCH_NEXT() is a `break` back to it.
 *  - Threaded (-DTINYPY_REGVM_DISPATCH_THREADED=1, GCC/Clang only): the same
 *    loop, but every handler decodes the next instruction and jumps through a
 *    label table. On Clang/ARM64 it was 0.93 of the switch; on GCC 16 /
 *    x86-64 (Windows) it was 5-19% slower than the switch and much slower
 *    with LTO+PGO: the replicated decode bloats the giant loop function and
 *    defeats profile-driven layout. Re-measure before enabling it elsewhere.
 */
#ifndef TINYPY_REGVM_DISPATCH_THREADED
    #define TINYPY_REGVM_DISPATCH_THREADED 0
#endif
#if TINYPY_REGVM_DISPATCH_THREADED && !(defined(__GNUC__) || defined(__clang__))
    #error "TINYPY_REGVM_DISPATCH_THREADED requires labels-as-values (GCC or Clang)"
#endif
/* Loop modes only: decode A/B/C where handlers read them instead of before every dispatch. */
#ifndef TINYPY_REGVM_LAZY_DECODE
    #define TINYPY_REGVM_LAZY_DECODE 0
#endif
/*
 * Tail-call dispatch needs Clang with both attributes (x86-64 and AArch64).
 * Default on when available and no loop mode was asked for.
 */
#ifndef TINYPY_REGVM_DISPATCH_TAILCALL
    #if defined(__clang__) && !TINYPY_REGVM_DISPATCH_THREADED && defined(__has_attribute)
        #if __has_attribute(musttail) && __has_attribute(preserve_none) &&                            \
            (defined(__aarch64__) || defined(__x86_64__))
            #define TINYPY_REGVM_DISPATCH_TAILCALL 1
        #else
            #define TINYPY_REGVM_DISPATCH_TAILCALL 0
        #endif
    #else
        #define TINYPY_REGVM_DISPATCH_TAILCALL 0
    #endif
#endif
#if TINYPY_REGVM_DISPATCH_TAILCALL
    #if !defined(__clang__)
        #error "TINYPY_REGVM_DISPATCH_TAILCALL requires Clang (musttail + preserve_none)"
    #endif
    #if !__has_attribute(musttail) || !__has_attribute(preserve_none)
        #error "TINYPY_REGVM_DISPATCH_TAILCALL requires the musttail and preserve_none attributes"
    #endif
    /*
     * How a tail-call handler finds the next one: 0 = opcode table reached
     * through the RegExec, 1 = opcode table carried in an argument register,
     * 2 = direct threading (a handler address per instruction, RegCode::handlers,
     * 8 bytes per instruction). Suite geomeans, no JIT: 1 is 0.958 of 0, 2 is
     * 0.947 of 0.
     */
    #ifndef TINYPY_REGVM_TC_DIRECT
        #define TINYPY_REGVM_TC_DIRECT 2
    #endif
    #define TINYPY_REGVM_PRESERVE_NONE __attribute__((preserve_none))
    #define TINYPY_REGVM_MUSTTAIL __attribute__((musttail))
    #undef TINYPY_REGVM_DISPATCH_THREADED
    #define TINYPY_REGVM_DISPATCH_THREADED 0
#endif
#if TINYPY_REGVM_DISPATCH_THREADED && !(defined(__GNUC__) || defined(__clang__))
    #error "TINYPY_REGVM_DISPATCH_THREADED requires labels-as-values (GCC or Clang)"
#endif
