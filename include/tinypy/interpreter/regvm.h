#pragma once

#include <stdbool.h>

#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/interpreter/vm.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    REGCODE_UNBUILT = 0,
    REGCODE_READY = 1,
    REGCODE_UNSUPPORTED = 2,
};

/* Build and cache a register-bytecode body for a function declaration. */
RegCode* RegVM__ensure_code(FuncDecl* decl);
/* Recompute VM::reg_versioned; type_namespace is the type whose namespace
 * changed (0 for any other reason). Cheap unless it is list, tuple or object. */
void RegVM__refresh_versioned(VM* self, py_Type type_namespace);
bool RegVM__class_built(int argc, py_Ref argv);
/* Before anything outside a frame's code reads or writes its locals: the
 * bindings its scalar banks keep virtual become real (hir_opt.h PyHirBanks). */
void RegVM__force_frame(VM* self, py_Frame* frame);
/* type(name, bases, namespace): `bases` is a tuple of types, `namespace_` a dict. */
bool RegVM__make_class(py_Name name, py_Ref bases, py_Ref namespace_, py_OutRef out);
/* A global event invalidated fast copies (tracing, builtins, GC callback). */
void RegVM__force_all_frames(VM* self);
/* Virtual classes (hir_class.h, regclass.c): recheck those `type` is or
 * derives from after its namespace changed; free the registry; build an
 * instance as its __init__ would from its arguments. */
void RegVM__class_changed(VM* self, py_Type type);
void RegVM__classes_destroy(VM* self);
void RegVM__classes_install(void);
struct PyHirClass;
void RegVM__class_build(const struct PyHirClass* c, const py_TValue* args, py_OutRef out);
/* Experimental eager cache for parser-origin SSA. Failure leaves lazy compilation intact. */
void RegVM__try_parser_code(FuncDecl* decl, const struct PyHirParser* seed);

/* The same for code run as a module, class body or exec/eval frame. */
RegCode* RegVM__ensure_exec_code(CodeObject* co);

/* Number of TValue slots required by an interpreted function frame. */
int RegVM__frame_slots(FuncDecl* decl);

/*
 * Where a frame's registers end on the value stack: the stack pointer while
 * the frame runs its own code (what it calls goes above that), and where the
 * stack pointer comes back to when a callee it lent its call window to
 * returns. NULL for a frame whose registers are not on the value stack (a
 * generator's) or whose code is not lowered. Looks up nothing that is not
 * there: the collector asks.
 */
py_TValue* RegVM__frame_limit(const py_Frame* frame);

/*
 * The register body for a frame: a Python function frame, or a module /
 * exec / eval frame (is_locals_special). False if it cannot be lowered.
 */
bool RegVM__can_run_frame(py_Frame* frame, RegCode** out_code);

/* Resume a precise native side exit without repeating function-entry work. */
FrameResult RegVM__resume_frame(VM* self, RegCode* code, int32_t pc);

/* State exchanged with a suspended generator / coroutine / async generator frame. */
typedef struct RegResume {
    py_Ref sent;   /* value for YIELD_RESUME / AWAIT; rooted by the caller, reset to None */
    int32_t pc;    /* in: pc to resume at; out (RES_YIELD): where to resume next time */
    bool throwing; /* in: raise the in-flight exception at the suspension point */
    bool yielded;  /* out (RES_YIELD): suspended by YIELD, not inside AWAIT */
} RegResume;

/*
 * Run the suspended frame already pushed as the top frame (its registers
 * restored at frame->locals). RES_YIELD leaves the frame pushed for the caller
 * to save; RES_RETURN and RES_ERROR pop it.
 */
FrameResult RegVM__resume_generator(VM* self, RegResume* resume);

/*
 * Resume generator `object` (not throwing) from C without the set-up of a
 * run of its own: the frame is entered as an instruction of an interpreted
 * frame would enter it, with this call standing for that instruction. 1: it
 * suspended (a yielded value is in the return slot), 0: it returned, -1: it
 * failed; everything is settled as the generator's own resume leaves it.
 * REG_RESUME_NOT_TAKEN: nothing was done and the caller resumes it the
 * ordinary way (it is running or finished, tracing is on, the native stack
 * is low or unknown, or this build has no tail-call dispatch).
 */
#define REG_RESUME_NOT_TAKEN (-2)
int RegVM__resume_generator_direct(VM* self, PyObject* object, py_Ref sent);

/*
 * Native-code helpers. A helper executes the instruction at `pc` of `frame`
 * (the top frame, registers in place) with the interpreter's own
 * implementation and inline caches. It returns false with an exception set;
 * the caller must then unwind exactly like the interpreter's REG_FAIL
 * (RegVM__slow_error at that pc's source ip).
 *
 * RegVM__jit_step_fn() returns the helper for an opcode family, or NULL:
 * CALL, LOAD_METHOD, LOAD_GLOBAL, LOAD_NONLOCAL, LOAD_ATTR and STORE_ATTR
 * (each helper accepts both the base and the _IC form).
 */
typedef bool (*RegJitStepFn)(VM* self, py_Frame* frame, RegCode* rc, int32_t pc);
RegJitStepFn RegVM__jit_step_fn(RegOpcode op);
extern bool tinypy_jit_helper_stats;
extern uint64_t tinypy_jit_helper_calls[RBC__COUNT];

/*
 * FOR_ITER and its container specializations (not FOR_RANGE, which is native):
 * advance the iterator R[A]. Returns 1 with the item in R[A + 1], 2 when the
 * iterator is exhausted (the caller takes the loop exit) and 0 with an
 * exception set.
 */
int RegVM__jit_iter_next(VM* self, py_Frame* frame, RegCode* rc, int32_t pc);
/* FOR_GENERATOR: the same, a generator resumed directly from here when it
 * can be (RegVM__resume_generator_direct). */
int RegVM__jit_generator_next(VM* self, py_Frame* frame, RegCode* rc, int32_t pc);
/* CMP_BRANCH / CMP_I8_BRANCH at pc on any operand types: 1 = true, 0 = false, -1 = exception. */
int RegVM__jit_compare_truth(VM* self, py_Frame* frame, RegCode* rc, int32_t pc);
/* The same, fused with a following UNPACK_SEQUENCE. */
int RegVM__jit_iter_next_unpack(VM* self, py_Frame* frame, RegCode* rc, int32_t pc);
/* What the FOR_UNPACK profile records of an iterator (regvm.c reg_iter_identity). */
uintptr_t RegVM__iter_identity(py_Ref it);

/*
 * TINYPY_REGVM_OPSTATS=1: dispatched-instruction and pair counts, reported at
 * VM shutdown. Enabling it runs everything interpreted (slow mode).
 */
extern bool tinypy_regvm_opstats;
void RegVM__opstats_init(void);
void RegVM__opstats_report(void);

/* Reserve stable indices so cold attribute/global sites can warm up natively. */
void RegVM__prepare_jit_caches(RegCode* code);
/* A successful native call can warm a site before its interpreter IC did. */
void RegVM__jit_cache_call(RegCode* code, int32_t pc, py_Ref callable);

#ifdef __cplusplus
}  // extern "C"
#endif
