#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "tinypy/interpreter/regprofile.h"
#include "tinypy/interpreter/vm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum RegJitCompileKind {
    REG_JIT_COMPILE_FUNCTION = 0,
    REG_JIT_COMPILE_LOOP,
} RegJitCompileKind;

typedef enum RegJitExitKind {
    REG_JIT_EXIT_RESUME = 0,
    REG_JIT_EXIT_RETURN,
    REG_JIT_EXIT_ERROR,
    REG_JIT_EXIT_YIELD,
} RegJitExitKind;

typedef struct RegJitExit {
    RegJitExitKind kind;
    int32_t resume_pc;
    /*
     * Set by an enter hook that returns false because this entry point will
     * never run native code (e.g. it kept bouncing back without doing work).
     * The bridge then marks it REG_JIT_DISABLED so the interpreter stops trying.
     */
    bool disable;
} RegJitExit;

typedef struct RegJitCompileRequest {
    RegJitCompileKind kind;
    FuncDecl* decl;
    RegCode* code;
    int32_t loop_header_pc;
    int32_t loop_header_source_ip;
    RegProfileView profile;
} RegJitCompileRequest;

typedef bool (*RegJitCompileFn)(VM* vm,
                                const RegJitCompileRequest* request,
                                void* userdata);

typedef bool (*RegJitEnterFunctionFn)(VM* vm,
                                      py_Frame* frame,
                                      RegCode* code,
                                      RegJitExit* exit,
                                      void* userdata);

typedef bool (*RegJitEnterLoopFn)(VM* vm,
                                  py_Frame* frame,
                                  RegCode* code,
                                  int32_t header_pc,
                                  RegJitExit* exit,
                                  void* userdata);

/* The RegCode is about to be destroyed: drop native code installed for it. */
typedef void (*RegJitReleaseFn)(VM* vm, RegCode* code, void* userdata);

/*
 * Something is about to read `frame`'s named locals by name (locals(), or
 * eval/exec using the frame as their namespace). Native code running that
 * frame must store every scalar-replaced object into its registers first.
 */
typedef void (*RegJitForceFn)(VM* vm, py_Frame* frame, void* userdata);

/* True means a guarded, field-only constructor completed into last_retval.
 * False means no effects: use normal __new__/__init__ dispatch. */
typedef bool (*RegJitConstructFn)(VM* vm, py_Type type, int argc, py_Ref argv);

/* -1: declined without effects; 0: raised; 1: returned into last_retval.
 * Arguments/callable may be unrooted C values on entry. */
typedef int (*RegJitCallFn)(VM* vm, py_Ref callable, int argc, py_Ref argv);

/*
 * A call of `code`, a function that has native code and is profiled (again),
 * begins in the interpreter. `other`: its arguments are not of the kind the
 * profile is of (RegCode::jit_profile_fixed). The backend may let the call
 * into the code there is: it sets function_jit_state to REG_JIT_COMPILED,
 * for good (the profile is over) or for this entry, and then back when the
 * entry is made.
 */
typedef void (*RegJitProfiledCallFn)(VM* vm, RegCode* code, bool other, void* userdata);

typedef struct RegJitHooks {
    RegJitCompileFn compile;
    RegJitEnterFunctionFn enter_function;
    RegJitEnterLoopFn enter_loop;
    RegJitReleaseFn release;
    RegJitForceFn force;
    RegJitConstructFn construct;
    RegJitCallFn call;
    RegJitProfiledCallFn profiled_call;
    /* A class has its first instance whose fields moved out of it
     * (ShapeArena::moved, shape.h): code compiled for the class while it had
     * none is to be compiled again. */
    void (*class_moved)(VM* vm, const struct ShapeArena* arena, void* userdata);
} RegJitHooks;

/* Calls of other kinds in a row before a profile begins again with theirs,
 * and how often it may: after that the function is one called with anything,
 * and its profile is of whatever comes, as it always was. */
#define REG_PROFILE_OTHERS 3
#define REG_PROFILE_SWITCHES 2
/* How often a loop of a call that is not profiled asks for code before the
 * call is profiled after all (ten trips between two: a long loop). */
#define REG_PROFILE_ASKS 2

/* The types of a call's arguments: one number, never 0. A list of ints and
 * one of floats are two kinds to the code that steps them (its storage); a
 * tuple, by its first item. */
uint64_t RegJit__args_kind(const py_TValue* args, unsigned argc);

/* Native code left the frame on top, of `code`, and the interpreter is about
 * to run it from there: profiled or not, by what its call brought, as a call
 * that begins in the interpreter is (RegCode::jit_profile_skip). Only while
 * the function is profiled: every call C makes of a function that native
 * code does not run comes through here. */
void RegJit__resumed(VM* vm, RegCode* code);

bool RegJit__construct(VM* vm, py_Type type, int argc, py_Ref argv);
void RegJit__class_moved(VM* vm, const struct ShapeArena* arena);

/* VM owns neither hooks nor userdata. They must outlive their registration. */
void RegJit__set_hooks(VM* vm, const RegJitHooks* hooks, void* userdata);

/*
 * Called before a RegCode is destroyed while it may still have native code.
 * Always clears code->jit_code; tells vm's backend first when one is attached.
 */
void RegJit__release_code(VM* vm, RegCode* code);

/* Frame introspection entry points call this before reading a frame's locals. */
void RegJit__force_frame(VM* vm, py_Frame* frame);

bool RegJit__request_function(VM* vm, FuncDecl* decl, RegCode* code);
/* A call of `code` begins in the interpreter while the function is profiled:
 * counted (RegProfile__function_entry), put down or not by the kind of call
 * it is (RegCode::jit_profile_kind), and the code asked for when the function
 * is hot. */
void RegJit__profiled_entry(VM* vm, FuncDecl* decl, RegCode* code);
bool RegJit__request_loop(VM* vm, FuncDecl* decl, RegCode* code, RegLoopProfile* loop);

/* Returns true only when native code actually ran and filled exit. */
bool RegJit__enter_function(VM* vm,
                            py_Frame* frame,
                            RegCode* code,
                            RegJitExit* exit);
/* Native code of `code` entered at `pc`, any pc it has an entry at (a
 * generator's resumption after YIELD_RESUME): as RegJit__enter_loop. */
bool RegJit__enter_at(VM* vm, py_Frame* frame, RegCode* code, int32_t pc, RegJitExit* exit);
bool RegJit__enter_loop(VM* vm,
                        py_Frame* frame,
                        RegCode* code,
                        int32_t header_pc,
                        RegJitExit* exit);

#ifdef __cplusplus
}  // extern "C"
#endif
