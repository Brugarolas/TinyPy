#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "tinypy/common/vector.h"
#include "tinypy/compiler/arena_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t JitValueId;
typedef uint32_t JitInstId;
typedef uint32_t JitBlockId;
typedef uint32_t JitStateId;
typedef uint32_t JitLoopId;

#define JIT_INVALID_VALUE UINT32_MAX

/*
 * imm.u32 markers the frontends and the optimizer leave on integer
 * instructions for the backend. INT_WRAPS: an ADD/SUB that may wrap (no
 * overflow exit). INT_NONNEG: a DIV/MOD whose dividend is known to be >= 0
 * (jit_opt_integer_ranges), so the floor corrections are not needed.
 * ITEM_INDEX_NONNEG (an ITEM_ADDR flag bit above the type): the index is >= 0.
 */
#define JIT_IMM_INT_WRAPS UINT32_C(0x57524150)
/* DIV/MOD_I64 imm.u32 bits: facts about the operands (jit_opt_integer_ranges)
 * that spare the backend a check or the floor correction. */
#define JIT_IMM_DIV_LHS_NONNEG 0x1u
#define JIT_IMM_DIV_RHS_POSITIVE 0x2u
#define JIT_IMM_DIV_LHS_NOT_MIN 0x4u
#define JIT_IMM_DIV_RHS_NONZERO 0x8u
#define JIT_IMM_DIV_RHS_NOT_MIN 0x10u
#define JIT_IMM_ITEM_INDEX_NONNEG 0x400000u
/* ITEM_ADDR flag bit: every index it can see was checked on the way into its
 * loop (ITEM_BOUNDS, jit_opt_loop_bounds): no check left, only the address. */
#define JIT_IMM_ITEM_INDEX_PROVEN 0x1000000u
/* ITEM_BOUNDS aux bits beside the added int's sign (1 added, 2 subtracted):
 * the step is 1 (the indexes are first .. first + count - 1: first <= length
 * and count <= length - first) or -1 (first < length and count <= first + 1).
 * An empty range whose first index is out fails either compare, and is
 * looked at then: it passes (no trip indexes anything). */
#define JIT_ITEM_BOUNDS_UP 4u
#define JIT_ITEM_BOUNDS_DOWN 8u
/* The ADD advancing a range loop's current by its step (region_range_body):
 * bounded by the loop's RANGE_BOUND when the optimizer places one. */
#define JIT_IMM_INT_RANGE_STEP UINT32_C(0x52535450)
/* The aux of that ADD once jit_opt_integer_ranges has made it INT_WRAPS (the
 * bound proves it): still a range's advance for the next round's intervals. */
#define JIT_AUX_RANGE_ADVANCE 1u
/* RANGE_LOAD imm (kind JIT_IMM_RANGE_KIND_RANGE, bits 8-15 == 0) bit: when the
 * region was compiled, the live iterator had current >= 0 and step > 0. */
#define JIT_IMM_RANGE_KIND_RANGE 0u
#define JIT_IMM_RANGE_HINT_NONNEG 0x1000000u
#define JIT_RANGE_BOUND_UNPLACED 0xFFu
/* SAFEPOINT immediate: its resume state is the frame as an inner loop's
 * header finds it on the way in that ends here (the edge's last instruction
 * but the jump). A guard hoisted out of that loop onto the edge leaves
 * through it. No code. */
#define JIT_IMM_ENTRY_STATE UINT32_C(0x454E5452)
/* FIELD_STORE immediate: its field plan (low 32 bits), the kind of a number
 * operand (bits 32-39) and its type as LOAD_FIELD names one (bits 48-63), or
 * the COPY bit: the value is copied from a register. */
#define JIT_IMM_FIELD_STORE_COPY (UINT64_C(1) << 40)
/* The slot is known to hold this type already (its shape node says every
 * value stored was of it): only the payload is written. */
#define JIT_IMM_FIELD_STORE_TYPED (UINT64_C(1) << 41)
#define JIT_IMM_FIELD_STORE_TYPE(imm) ((uint32_t)(((imm) >> 48) & 0xFFFFu))
/* LOAD_FIELD immediate: the type of the value it guards and reads (0: the
 * slot's address). */
#define JIT_IMM_FIELD_TYPE(imm) ((uint32_t)(((imm) >> 32) & 0xFFFFu))
#define JIT_INVALID_INST UINT32_MAX
#define JIT_INVALID_BLOCK UINT32_MAX
#define JIT_INVALID_STATE UINT32_MAX
#define JIT_INVALID_LOOP UINT32_MAX

typedef enum JitRegionKind {
    JIT_REGION_FUNCTION = 0,
    JIT_REGION_LOOP = 1,
} JitRegionKind;

typedef enum JitType {
    JIT_TYPE_VOID = 0,

    /* Logical TinyPy value. Eliminated or materialized before register allocation. */
    JIT_TYPE_VALUE,

    /* Native scalar representations. */
    JIT_TYPE_I64,
    JIT_TYPE_F64,
    JIT_TYPE_BOOL,

    /* Runtime metadata. */
    JIT_TYPE_PY_TYPE,
    JIT_TYPE_NAME,

    /* Native pointers. */
    JIT_TYPE_PTR,
    JIT_TYPE_OBJECT_PTR,
    JIT_TYPE_VALUE_PTR,
    JIT_TYPE_VM_PTR,
    JIT_TYPE_FRAME_PTR,

    /* Opaque multi-result value produced by mid-level runtime operations. */
    JIT_TYPE_TOKEN,
} JitType;

typedef enum JitKnownType {
    JIT_KNOWN_UNKNOWN = 0,
    JIT_KNOWN_NONE,
    JIT_KNOWN_NIL,
    JIT_KNOWN_ELLIPSIS,
    JIT_KNOWN_BOOL,
    JIT_KNOWN_INT,
    JIT_KNOWN_FLOAT,
    JIT_KNOWN_STR,
    JIT_KNOWN_BYTES,
    JIT_KNOWN_LIST,
    JIT_KNOWN_TUPLE,
    JIT_KNOWN_DICT,
    JIT_KNOWN_SET,
    JIT_KNOWN_FUNCTION,
    JIT_KNOWN_NATIVE_FUNCTION,
    JIT_KNOWN_OBJECT,
    JIT_KNOWN_SLICE,
    JIT_KNOWN_MODULE,
    JIT_KNOWN_TYPE,
    JIT_KNOWN_ITERATOR,
    JIT_KNOWN_STAR_WRAPPER,
} JitKnownType;

typedef struct JitTypeInfo {
    JitType representation;
    JitKnownType known_type;
    bool exact;
    bool nullable;
} JitTypeInfo;

typedef enum JitEffect {
    JIT_EFFECT_NONE = 0,
    JIT_EFFECT_READ_RUNTIME = 1u << 0,
    JIT_EFFECT_WRITE_RUNTIME = 1u << 1,
    JIT_EFFECT_READ_HEAP = 1u << 2,
    JIT_EFFECT_WRITE_HEAP = 1u << 3,
    JIT_EFFECT_ALLOCATE = 1u << 4,
    JIT_EFFECT_CALL = 1u << 5,
    JIT_EFFECT_RAISE = 1u << 6,
    JIT_EFFECT_BARRIER = 1u << 7,
} JitEffect;

typedef enum JitOpcode {
    JIT_OP_NOP = 0,
    JIT_OP_PHI,

    /* Region inputs. */
    JIT_OP_VM,
    JIT_OP_FRAME,
    JIT_OP_LOCAL,
    JIT_OP_STACK_VALUE,

    /* Constants. */
    JIT_OP_CONST_NONE,
    JIT_OP_CONST_NIL,
    JIT_OP_CONST_ELLIPSIS,
    JIT_OP_CONST_BOOL,
    JIT_OP_CONST_I64,
    JIT_OP_CONST_F64,
    JIT_OP_CONST_POOL,

    /* Locals and names. */
    JIT_OP_LOAD_LOCAL,
    JIT_OP_STORE_LOCAL,
    JIT_OP_LOAD_GLOBAL,
    JIT_OP_STORE_GLOBAL,
    JIT_OP_LOAD_NONLOCAL,

    /* Representation operations. */
    JIT_OP_BOX_I64,
    JIT_OP_BOX_F64,
    JIT_OP_BOX_BOOL,
    JIT_OP_UNBOX_I64,
    JIT_OP_UNBOX_F64,
    JIT_OP_UNBOX_BOOL,
    JIT_OP_IS_TYPE,
    JIT_OP_EXTRACT_TOKEN,
    JIT_OP_IS_IDENTICAL,
    JIT_OP_NOT_BOOL,

    /* Generic Python arithmetic. */
    JIT_OP_ADD_VALUE,
    JIT_OP_SUB_VALUE,
    JIT_OP_MUL_VALUE,
    JIT_OP_TRUEDIV_VALUE,
    JIT_OP_FLOORDIV_VALUE,
    JIT_OP_MOD_VALUE,
    JIT_OP_POW_VALUE,

    /* Integer arithmetic. */
    JIT_OP_ADD_I64,
    JIT_OP_SUB_I64,
    JIT_OP_MUL_I64,
    JIT_OP_DIV_I64,
    JIT_OP_MOD_I64,
    JIT_OP_AND_I64,
    JIT_OP_OR_I64,
    JIT_OP_XOR_I64,
    JIT_OP_SHL_I64,
    JIT_OP_SHR_I64,
    JIT_OP_NEG_I64,
    JIT_OP_NOT_I64,

    /* Floating-point arithmetic. */
    JIT_OP_ADD_F64,
    JIT_OP_SUB_F64,
    JIT_OP_MUL_F64,
    JIT_OP_DIV_F64,
    JIT_OP_FLOORDIV_F64,
    JIT_OP_MOD_F64,
    JIT_OP_POW_F64, /* dmath_pow(lhs, rhs): a call, never raises */
    JIT_OP_NEG_F64,
    JIT_OP_I64_TO_F64, /* exact conversion of an int to a float (Python's int + float) */

    /* Generic comparison. */
    JIT_OP_EQ_VALUE,
    JIT_OP_NE_VALUE,
    JIT_OP_LT_VALUE,
    JIT_OP_LE_VALUE,
    JIT_OP_GT_VALUE,
    JIT_OP_GE_VALUE,

    /* Integer comparison. */
    JIT_OP_EQ_I64,
    JIT_OP_NE_I64,
    JIT_OP_LT_I64,
    JIT_OP_LE_I64,
    JIT_OP_GT_I64,
    JIT_OP_GE_I64,

    /* Floating-point comparison. */
    JIT_OP_EQ_F64,
    JIT_OP_NE_F64,
    JIT_OP_LT_F64,
    JIT_OP_LE_F64,
    JIT_OP_GT_F64,
    JIT_OP_GE_F64,

    /* Python truthiness. */
    JIT_OP_TRUTHY,

    /* Object operations. */
    JIT_OP_LOAD_ATTR,
    JIT_OP_STORE_ATTR,
    JIT_OP_LOAD_METHOD,
    JIT_OP_LOAD_SUBSCR,
    JIT_OP_STORE_SUBSCR,

    /* Iteration. */
    JIT_OP_GET_ITER,
    JIT_OP_ITER_NEXT,

    /* Calls. */
    JIT_OP_CALL,
    JIT_OP_CALL_NATIVE,
    JIT_OP_CALL_HELPER,

    /* Construction. */
    JIT_OP_BUILD_TUPLE,
    JIT_OP_BUILD_LIST,
    JIT_OP_BUILD_DICT,
    JIT_OP_BUILD_SET,

    /* Control flow. */
    JIT_OP_JUMP,
    JIT_OP_BRANCH,
    JIT_OP_SWITCH,

    /* VM synchronization. */
    JIT_OP_SYNC_STATE,
    JIT_OP_SAFEPOINT,
    JIT_OP_POLL,

    /* Region exits. */
    JIT_OP_RETURN,
    JIT_OP_YIELD,
    JIT_OP_EXIT_INTERPRETER,
    JIT_OP_ERROR,

    /* Active native regions: a guarded scalar read and a precise TValue write.
     * GUARDED_REG: aux = register, imm.u32 = exact runtime type (may convert int
     * to F64). STORE_REG: aux = register; imm.u32 low byte = int/bool/float/copy
     * (0/1/2/3), remaining bits = copy source. Both are optimization barriers. */
    JIT_OP_GUARDED_REG,
    JIT_OP_STORE_REG,

    /* Module globals of an active native region, through slot pointers that
     * every region entry resolves and checks. GLOBAL_SLOT: aux = slot index,
     * imm = the global's bytecode PC (its name and namespace); exits unless the
     * name still lives in that slot. LOAD_SLOT: aux = slot index, imm.u32 =
     * exact runtime type (int may convert to F64), exits otherwise. STORE_SLOT:
     * aux = slot index, imm.u32 low byte = int/bool/float/copy (0/1/2/3),
     * remaining bits = copy source register. Rebinding an existing name never
     * moves a slot, so the pointers stay valid until the region is left. */
    JIT_OP_GLOBAL_SLOT,
    JIT_OP_LOAD_SLOT,
    JIT_OP_STORE_SLOT,

    /* Calls inlined into an active native region. INLINE_CHECK (on entry):
     * exits unless a call could run without tracing, recursion or stack limits;
     * imm.u32 = registers of the largest inlined callee. CHECK_METHOD: exits
     * unless the method that LOAD_METHOD at PC imm.u32 binds on register aux is
     * still the one inlined (receiver type, type version, instance shape). */
    JIT_OP_INLINE_CHECK,
    JIT_OP_CHECK_METHOD,
    /* Objects in an active native region. LOAD_FIELD: field plan imm.u32 of the
     * object in register aux (shape-checked); a numeric result (type imm >> 32,
     * tp_int or tp_float) guards its type, type 0 gives the slot's address
     * (ITEM_LOAD copies the value from it). With an operand (OBJECT_SLOTS's
     * result) the object is checked already: only the slot is read (aux 0).
     * OBJECT_SLOTS: the slot storage of the instance in register aux (0x100 |
     * k: global slot k), which must be of field plan imm.u32's class with its
     * shape (the plan stands for its shape: the first of the region with it,
     * so every field of an object shares one check); the type_version is
     * checked apart. One per object, however many of its slots are read or
     * written. Its last operand is the shape, a constant kept in a register
     * (none when the object is checked on entry, TINYJIT_FIELD_CHECKED).
     * Before it, the instance's two words (header, payload) when they are in
     * registers and not in memory (aux 0), of a class whose type alone says
     * it is a heap object with shape storage: the header's type and the
     * shape are compared, nothing is read from the frame. CHECK_TYPE: exits
     * unless register aux holds exactly type imm.u32 & 0xFFFF; with a field
     * plan + 1 in imm.u32 >> 16 (a value about to be copied into that slot)
     * it also passes once the slot's shape node knows no type any more
     * (Shape::field_type). CONSTRUCT: a new instance
     * from the region's construction plan imm.u32 (operands: the numeric
     * arguments), stored into its register; exits when the class changed. */
    JIT_OP_LOAD_FIELD,
    JIT_OP_OBJECT_SLOTS,
    JIT_OP_CHECK_TYPE,
    /* CHECK_HEADER: exits unless the value header word (operand 0: the first
     * word of a py_TValue, held in a register) names exactly type imm.u32;
     * yields operand 1 (the payload word, the object pointer) so that repeats
     * over the same words merge. */
    JIT_OP_CHECK_HEADER,
    /* RANGE_MATERIALIZE: register aux (low byte) gets a new list/tuple
     * iterator (kind aux >> 8) over sequence operand 0 at index operand 1. */
    JIT_OP_RANGE_MATERIALIZE,
    /* UNPACK_CHECK: exits unless register aux holds exactly a tuple (imm.u32
     * low 16 bits = tp_tuple) with imm.u32 >> 24 slots, or a list of that
     * length whose storage is the TINYJIT_ITEM_STORAGE flags of imm.u32. Its
     * result is the items pointer: ITEM_LOAD (items, index) reads the fields. */
    JIT_OP_UNPACK_CHECK,
    JIT_OP_CONSTRUCT,
    /* A region's virtual object made real: virtual plan imm.u32 built from the
     * operands (its fields) into register aux, or global slot aux & 0xFF when
     * aux & 0x100. */
    JIT_OP_MATERIALIZE,
    /* An iterator heading an active native region, iterated in registers.
     * RANGE_LOAD: kind (imm.u32 >> 8) & 0xFF and field imm.u32 & 0xFF, in
     * register aux; bits 20-21 carry the guarded compact list storage.
     * Fields 0/2/3: range current/step/count, sequence index/items/length, or
     * dict entry/key-or-value-offset/end. Loads guard the iterator layout and
     * mode; dict field 0 also checks the full Dict backup for mutation.
     * RANGE_STORE: writes only the current/index/entry back (kind in imm.u32). */
    JIT_OP_RANGE_LOAD,
    JIT_OP_RANGE_STORE,
    /* The range loop's values are small (jit_opt_integer_ranges): operands
     * (current, step, count) from RANGE_LOAD; exits unless count < 2^k, |step|
     * and |current| < 2^k and current + count * step is within 2^k too (imm.u32
     * & 0xFF = k; bit 8: current >= 0 and step > 0 instead of the magnitude
     * checks, so every value the loop yields is in [0, 2^k)). Exits resume at
     * the entry like the loads. k == JIT_RANGE_BOUND_UNPLACED marks an entry
     * whose states the region computed instead of loading (a virtual range):
     * the optimizer makes it a bound with the others' k when it places them,
     * and it emits nothing otherwise; bit 8 there is the entry's own hint.
     * One that fails also asks for its code to be compiled again without
     * range bounds (TinyJitCode::small_due): a range may be large, and its
     * loop would be left to the interpreter at every entry. */
    JIT_OP_RANGE_BOUND,
    /* INT_BOUND: operand 0 (an int) itself, once it is known to be small:
     * exits unless it lies in [-2^k, 2^k) (imm.u32 & 0xFF = k; bit 8: in
     * [0, 2^k) instead). jit_opt_integer_ranges puts it right after a read
     * of an int that the arithmetic of a loop uses (a frame register's guard
     * on the way into the loop), when knowing its size removes the overflow
     * checks of that arithmetic: one check per entry, not one per trip. Its
     * resume state is the read's (nothing happened in between). Only on an
     * int the loop keeps within the bound, and only where the bound proves
     * something by itself (ranges_bound_invariants). One that fails also asks
     * for its code to be compiled again without any (TinyJitCode::small_due). */
    JIT_OP_INT_BOUND,
    /* ITEM_BOUNDS: the indexes a range loop will give an item access, checked
     * on an edge into the loop (jit_opt_loop_bounds). Operands: the range's
     * current, step and count on that edge, and the list's length; imm.i64 is
     * the constant the index adds to the loop's variable, and an int the loop
     * does not change, operand 4, is added (aux 1) or subtracted (aux 2) too
     * (c below is the sum). Unless the count is
     * zero, the first index (current + c) and the last (current + (count - 1)
     * * step + c) must lie in [0, length), else it exits (the interpreter
     * takes the loop from its header) and asks for its code to be compiled
     * again without such checks (TinyJitCode::bounds_due). */
    JIT_OP_ITEM_BOUNDS,
    /* The range loop's variable (register aux & 0xFF, named by the MOVE after
     * FOR_RANGE) written back when the loop ends: operands (current, step) as
     * the header holds them; the iterator in register aux >> 8 still holds the
     * current the region entered with, so the variable gets current - step
     * unless the two are equal (no iteration ran here: the frame is right).
     * A third operand is that entry current itself, for a region whose entry
     * may come without an iterator (a range prologue made none). */
    JIT_OP_RANGE_VAR_SYNC,
    /* list/tuple[int] in an active native region. ITEM_ADDR: the address of
     * the item the operand (an index, negative from the end) selects in the
     * container in register aux (0x100 | k: global slot k), which must be
     * exactly of type imm.u32 & 0xFFFF at the compile-time type_version (bits
     * 16/17: the type/the version was checked on entry into the region
     * instead; bit 18: the list is operand 1, its object pointer, from a
     * typed field read); bits 20-21 guard storage 0/TValue, 1/bool, 2/int64,
     * 3/float64 and select its element stride; exits when out of range.
     * ITEM_LOAD: the item at the
     * operand address as imm.u32 (tp_int, tp_bool, or tp_float also taking
     * ints), exiting on other types; imm 0 copies the
     * whole value into register aux instead (no result). With imm bit 16 the
     * operand is a DictEntry* (from DICT_FIND): 0 exits, else its value.
     * Bits 20-21 carry ITEM_ADDR's storage for decoding the payload. */
    JIT_OP_ITEM_ADDR,
    /* The invariant half of ITEM_ADDR, so that loops can hoist it. ITEM_DATA
     * (ITEM_ADDR's imm and aux, operand 0 the object pointer with the POINTER
     * bit, else register aux) runs the container's checks and gives its items
     * pointer (a list's data, a tuple's first item). ITEM_LENGTH (operands:
     * ITEM_DATA's result, for ordering, then the pointer when POINTER) reads
     * the length. ITEM_ADDR with the SPLIT bit takes (index, data, length) and
     * only checks the bounds. */
    JIT_OP_ITEM_DATA,
    JIT_OP_ITEM_LENGTH,
    JIT_OP_ITEM_LOAD,
    /* ITEM_STORE: a value into the list item at operand 0 (ITEM_ADDR's):
     * operand 1, an int / bool / float (imm.u32 kind 0 / 1 / 2), or with imm
     * bit 8 the value in register aux >> 16. A heap reference stored into an
     * old list not yet in the remembered set exits instead (the interpreter
     * stores it with the write barrier). aux & 0xFFFF: the list's register
     * (0x100 | k: global slot k). Bits 20-21 carry ITEM_ADDR's storage;
     * a store changing the element type exits before mutation. */
    JIT_OP_ITEM_STORE,
    /* FIELD_STORE: a value into a slot of the instance whose storage is
     * operand 0 (OBJECT_SLOTS's, after the object's checks: the slot exists
     * and neither a setattr hook nor a data descriptor intercepts the
     * write): operand 1, an int / bool / float (kind (imm.u64 >> 32) & 0xFF =
     * 0 / 1 / 2, its type in imm.u64 >> 48), or with JIT_IMM_FIELD_STORE_COPY
     * the value in register aux >> 16, after the write barrier for the
     * instance in register aux & 0x1FF (0x100 | k: global slot k), or for
     * the instance whose pointer is operand 1 when it is not in memory. Never
     * exits. imm.u64 & 0xFFFFFFFF is the field plan: only a typed LOAD_FIELD
     * of the same plan may read the slot written (an object has one shape,
     * and a plan is one slot of one shape). */
    JIT_OP_FIELD_STORE,
    /* FIELD_EPOCH: the 32-bit counter at address imm.u64 (a class's
     * ShapeArena::field_epoch) must still be aux, as when the region was
     * compiled: no field of the class whose type it relied on has taken a
     * value of another type since. Checked at a region's entries. */
    JIT_OP_FIELD_EPOCH,
    /* SLOT_CONST: None (imm.u32 1) or nil (0) into register aux. */
    JIT_OP_SLOT_CONST,
    /* SPLICE_ENTER: the entry of a callee spliced into its caller's region
     * (native.c, TinyInlineSplice). Register aux & 0xFF holds the function
     * called: it must be the one whose declaration has serial imm.u64, with
     * no closure, of the caller's module, not memoized; the value stack must
     * have room for its frame. A failed check leaves through the resume
     * state: the interpreter makes the call. With aux bit 24 it is the
     * region's entry instead: the value stack must have room for the
     * callee's (aux >> 16) & 0xFF registers from register (aux >> 8) & 0xFF,
     * which are set to nil. */
    JIT_OP_SPLICE_ENTER,
    /* TRUTH: the truth of the value in register aux as a bool, decided
     * without Python code: bool, int, float, None, and a list, tuple, dict
     * or str by its length; imm.u64 holds up to four more types (16 bits
     * each) whose instances are always true (no __bool__ nor __len__ at the
     * compile-time type_version). Exits on any other type. */
    JIT_OP_TRUTH,
    /* operand 1 when operand 0 (a bool) is true, else operand 2 (I64 or F64):
     * the two arms of a branching inlined callee, both computed. */
    JIT_OP_SELECT,
    /* A dict probe in an active native region: the DictEntry* holding the key
     * (the operand: an int; or with imm bit 16, the value in register imm &
     * 0xFFFF) in the exact dict in register aux (0x100 | k: global slot k), or
     * 0 when absent (imm bit 17: exits instead). Exits when the probe needs
     * Python (__eq__ of a user key). A leaf call: it cannot raise or allocate. */
    JIT_OP_DICT_FIND,
    /* The first live DictEntry* from operand 0 (skipping deleted entries, whose
     * key is nil) before operand 1 (the end), or the end. */
    JIT_OP_DICT_NEXT,

    JIT_OP__COUNT,
} JitOpcode;

typedef struct JitSourceLocation {
    int32_t bytecode_ip;
    int32_t line;
} JitSourceLocation;

typedef struct JitOperandRange {
    uint32_t offset;
    uint32_t count;
} JitOperandRange;

typedef union JitImmediate {
    int64_t i64;
    double f64;
    uint64_t u64;
    uintptr_t ptr;
    uint32_t u32;
    int32_t i32;
} JitImmediate;

typedef struct JitInst {
    JitOpcode op;
    JitValueId result;
    JitTypeInfo type;
    JitOperandRange operands;
    JitImmediate imm;
    uint32_t aux;
    uint32_t effects;
    JitStateId resume_state;
    JitSourceLocation source;
    bool removed;
} JitInst;

typedef struct JitValue {
    JitTypeInfo type;
    JitInstId def;
    uint32_t use_count;
} JitValue;

typedef enum JitBlockFlags {
    JIT_BLOCK_NONE = 0,
    JIT_BLOCK_LOOP_HEADER = 1u << 0,
    JIT_BLOCK_LOOP_LATCH = 1u << 1,
    JIT_BLOCK_COLD = 1u << 2,
    JIT_BLOCK_ENTRY = 1u << 3, /* Includes independently entered side blocks. */
} JitBlockFlags;

typedef struct JitBlock {
    JitBlockId id;
    c11_vector insts;         /* JitInstId */
    c11_vector predecessors;  /* JitBlockId */
    c11_vector successors;    /* JitBlockId */
    uint32_t frequency;
    uint32_t flags;
} JitBlock;

typedef struct JitState {
    int32_t bytecode_ip;
    JitOperandRange locals;
    JitOperandRange stack;
    /* A state made by an optimizer pass from another one (same entries, other
     * values): the builders' per-state side tables are shared with it. */
    JitStateId clone_of;
} JitState;

typedef struct JitLoop {
    JitBlockId header;
    JitBlockId latch;
    c11_vector blocks; /* JitBlockId */
    uint32_t depth;
} JitLoop;

typedef struct JitRegion {
    FrontendArena scratch;
    bool use_scratch;
    JitRegionKind kind;
    const void* code_object;
    int32_t entry_ip;
    int32_t loop_header_ip;
    JitBlockId entry_block;

    c11_vector blocks;       /* JitBlock */
    c11_vector insts;        /* JitInst */
    c11_vector values;       /* JitValue */
    c11_vector operands;     /* JitValueId */
    c11_vector states;       /* JitState */
    c11_vector state_values; /* JitValueId */
    c11_vector loops;        /* JitLoop */

    uint32_t estimated_execution_count;
    bool contains_calls;
    bool contains_allocations;
    bool contains_exception_handlers;
    /* No ITEM_BOUNDS: one of this code's has failed (jit_opt_loop_bounds). */
    bool loop_bounds_off;
    /* No INT_BOUND, no RANGE_BOUND: one of this code's has failed, an int or
     * a range was not as small as the bound took it to be (jit_opt_integer_ranges). */
    bool int_bounds_off;
    bool range_bounds_off;
    /* A bound that took a range's values for none below zero has failed: the
     * range is bounded on both sides, whatever the iterator at hand says. */
    bool range_nonneg_off;
} JitRegion;

typedef struct JitBuilder {
    JitRegion* region;
    JitBlockId block;
    JitSourceLocation source;
} JitBuilder;

JitTypeInfo jit_type_value(void);
JitTypeInfo jit_type_exact(JitType representation, JitKnownType known_type);
JitTypeInfo jit_type_unknown(JitType representation);
bool jit_type_equal(JitTypeInfo a, JitTypeInfo b);

uint32_t jit_opcode_effects(JitOpcode op);
const char* jit_opcode_name(JitOpcode op);
bool jit_opcode_is_terminator(JitOpcode op);
bool jit_opcode_is_pure(JitOpcode op);

void jit_region_init(JitRegion* region,
                     JitRegionKind kind,
                     const void* code_object,
                     int32_t entry_ip,
                     int32_t loop_header_ip);
void jit_region_destroy(JitRegion* region);
/* Must be called immediately after init; mutate vectors only through MIR APIs. */
void jit_region_enable_scratch(JitRegion* region);

JitBlockId jit_region_add_block(JitRegion* region, uint32_t frequency, uint32_t flags);
JitStateId jit_region_add_state(JitRegion* region,
                                int32_t bytecode_ip,
                                const JitValueId* locals,
                                uint32_t locals_count,
                                const JitValueId* stack,
                                uint32_t stack_count);
/* A copy of `source` with other values (same number of entries, same pc). */
JitStateId jit_region_clone_state(JitRegion* region,
                                  JitStateId source,
                                  const JitValueId* locals,
                                  uint32_t locals_count,
                                  const JitValueId* stack,
                                  uint32_t stack_count);
JitLoopId jit_region_add_loop(JitRegion* region,
                              JitBlockId header,
                              JitBlockId latch,
                              const JitBlockId* blocks,
                              uint32_t block_count,
                              uint32_t depth);

JitBlock* jit_region_block(JitRegion* region, JitBlockId id);
const JitBlock* jit_region_block_const(const JitRegion* region, JitBlockId id);
JitInst* jit_region_inst(JitRegion* region, JitInstId id);
const JitInst* jit_region_inst_const(const JitRegion* region, JitInstId id);
JitValue* jit_region_value(JitRegion* region, JitValueId id);
const JitValue* jit_region_value_const(const JitRegion* region, JitValueId id);
const JitValueId* jit_inst_operands(const JitRegion* region, const JitInst* inst);
const JitValueId* jit_state_locals(const JitRegion* region, const JitState* state);
const JitValueId* jit_state_stack(const JitRegion* region, const JitState* state);

void jit_builder_init(JitBuilder* builder, JitRegion* region, JitBlockId block);
void jit_builder_set_block(JitBuilder* builder, JitBlockId block);
void jit_builder_set_source(JitBuilder* builder, int32_t bytecode_ip, int32_t line);

JitInstId jit_builder_emit(JitBuilder* builder,
                           JitOpcode op,
                           JitTypeInfo result_type,
                           const JitValueId* operands,
                           uint32_t operand_count,
                           JitImmediate imm,
                           uint32_t aux);

JitValueId jit_builder_emit_value(JitBuilder* builder,
                                  JitOpcode op,
                                  JitTypeInfo result_type,
                                  const JitValueId* operands,
                                  uint32_t operand_count,
                                  JitImmediate imm,
                                  uint32_t aux);

JitValueId jit_builder_const_i64(JitBuilder* builder, int64_t value);
JitValueId jit_builder_const_f64(JitBuilder* builder, double value);
JitValueId jit_builder_const_bool(JitBuilder* builder, bool value);
JitValueId jit_builder_const_none(JitBuilder* builder);
JitValueId jit_builder_const_nil(JitBuilder* builder);
JitValueId jit_builder_const_ellipsis(JitBuilder* builder);

JitInstId jit_builder_jump(JitBuilder* builder, JitBlockId target);
JitInstId jit_builder_branch(JitBuilder* builder,
                             JitValueId condition,
                             JitBlockId if_true,
                             JitBlockId if_false);
JitInstId jit_builder_return(JitBuilder* builder, JitValueId value);
JitInstId jit_builder_exit_interpreter(JitBuilder* builder, JitStateId state);

void jit_region_rebuild_cfg(JitRegion* region);
void jit_region_recompute_uses(JitRegion* region);
bool jit_region_replace_all_uses(JitRegion* region, JitValueId from, JitValueId to);

bool jit_region_verify(const JitRegion* region, char* error, uint32_t error_size);
/* The same, `phase` (the pass that ran last) named when the deep checks fail:
 * dominance from every entry, phi operands, resume states, phi types (debug
 * builds by default, TINYPY_JIT_VERIFY=1 in any build, =0 off). A failure of
 * any check aborts when they are on. */
bool jit_region_verify_after(const JitRegion* region, const char* phase, char* error, uint32_t error_size);
bool jit_region_verify_deep_enabled(void);
void jit_region_dump(const JitRegion* region, void (*write)(const char* text, void* ctx), void* ctx);

#ifdef __cplusplus
}
#endif
