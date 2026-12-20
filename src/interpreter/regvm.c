#include "tinypy/compiler/hir_parser.h"
#include "tinypy/compiler/hir_ea.h"
#include "tinypy/compiler/hir_version.h"
#include "tinypy/compiler/hir_class.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/regfusion.h"
#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/memo.h"
#include "tinypy/interpreter/regprofile.h"
#include "tinypy/interpreter/perf.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/regvm_slow.h"

#include "tinypy/common/sstream.h"
#include "tinypy/common/utils.h"
#include "tinypy/interpreter/fastpath.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/objects/namedict.h"
#include "tinypy/objects/object.h"
#include "tinypy/objects/error.h"
#include "tinypy/objects/exception.h"
#include "tinypy/objects/iterator.h"
#include "tinypy/tinypy.h"

#include "tinypy/interpreter/generator.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Line tracing (sys.settrace, the debugger, the line profiler) or an armed
 * watchdog: the interpreter then checks every instruction and stays out of
 * native code.
 */
static TINYPY_INLINE bool reg_slow_checks(const VM* self) {
#if TINYPY_ENABLE_WATCHDOG
    if(self->watchdog_info.max_reset_time > 0) return true;
#endif
    return self->trace_info.func != NULL || tinypy_regvm_opstats;
}

/*
 * TINYPY_REGVM_OPSTATS=1: count every dispatched register instruction (as
 * quickened, superinstructions counted once) and each pair of consecutive
 * dispatches, then report at VM shutdown. Counting runs in the interpreter's
 * slow mode, so it costs nothing when disabled and keeps native code out.
 */
bool tinypy_regvm_opstats = false;
static uint64_t reg_opstats_ops[RBC__COUNT];
static uint64_t* reg_opstats_pairs; /* [prev * RBC__COUNT + op] */
static int reg_opstats_prev = -1;

void RegVM__opstats_init(void) {
    const char* value = getenv("TINYPY_REGVM_OPSTATS");
    tinypy_regvm_opstats = value != NULL && value[0] != '\0' && strcmp(value, "0") != 0;
    if(tinypy_regvm_opstats && reg_opstats_pairs == NULL) {
        reg_opstats_pairs = calloc((size_t)RBC__COUNT * RBC__COUNT, sizeof(uint64_t));
        if(reg_opstats_pairs == NULL) tinypy_regvm_opstats = false;
    }
}

static TINYPY_REGVM_COLD void reg_opstats_count(RegOpcode op) {
    reg_opstats_ops[op]++;
    if(reg_opstats_prev >= 0) reg_opstats_pairs[(size_t)reg_opstats_prev * RBC__COUNT + op]++;
    reg_opstats_prev = (int)op;
}

typedef struct RegOpstatsEntry {
    uint64_t count;
    int index;
} RegOpstatsEntry;

static int reg_opstats_cmp(const void* a, const void* b) {
    uint64_t x = ((const RegOpstatsEntry*)a)->count, y = ((const RegOpstatsEntry*)b)->count;
    return x < y ? 1 : x > y ? -1 : 0;
}

void RegVM__opstats_report(void) {
    if(!tinypy_regvm_opstats) return;
    uint64_t total = 0;
    RegOpstatsEntry ops[RBC__COUNT];
    for(int i = 0; i < RBC__COUNT; i++) {
        total += reg_opstats_ops[i];
        ops[i] = (RegOpstatsEntry){reg_opstats_ops[i], i};
    }
    qsort(ops, RBC__COUNT, sizeof(ops[0]), reg_opstats_cmp);
    fprintf(stderr, "[TinyPy RegVM opstats] dispatched=%llu\n", (unsigned long long)total);
    for(int i = 0; i < RBC__COUNT && i < 30 && ops[i].count; i++) {
        fprintf(stderr, "  %-22s %12llu %6.2f%%\n", RegOpcode__name((RegOpcode)ops[i].index),
                (unsigned long long)ops[i].count, total ? 100.0 * ops[i].count / total : 0.0);
    }
    const int n = RBC__COUNT * RBC__COUNT;
    RegOpstatsEntry top[30];
    int filled = 0;
    for(int i = 0; i < n; i++) {
        uint64_t c = reg_opstats_pairs[i];
        if(c == 0 || (filled == 30 && c <= top[29].count)) continue;
        int j = filled < 30 ? filled++ : 29;
        while(j > 0 && top[j - 1].count < c) {
            top[j] = top[j - 1];
            j--;
        }
        top[j] = (RegOpstatsEntry){c, i};
    }
    fprintf(stderr, "  -- pairs --\n");
    for(int i = 0; i < filled; i++) {
        char pair[64];
        snprintf(pair, sizeof(pair), "%s > %s", RegOpcode__name((RegOpcode)(top[i].index / RBC__COUNT)),
                 RegOpcode__name((RegOpcode)(top[i].index % RBC__COUNT)));
        fprintf(stderr, "  %-40s %12llu %6.2f%%\n", pair, (unsigned long long)top[i].count,
                total ? 100.0 * top[i].count / total : 0.0);
    }
}

static TINYPY_INLINE bool reg_isnum(const py_TValue* v) {
    return v->type == tp_int || v->type == tp_float;
}

static TINYPY_INLINE py_f64 reg_tof64(const py_TValue* v) {
    return v->type == tp_int ? (py_f64)v->_i64 : v->_f64;
}

static TINYPY_INLINE uintptr_t reg_shape_identity(py_Ref value) {
    if(value == NULL || !value->is_ptr || value->_obj == NULL ||
       value->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS)
        return (uintptr_t)0;
    ShapeStorage* storage = ShapeObject__storage(value->_obj);
    return storage == NULL ? (uintptr_t)0 : (uintptr_t)ShapeStorage__shape(storage);
}

static TINYPY_INLINE uintptr_t reg_call_identity(py_Ref callable) {
    if(callable->type == tp_nativefunc) return (uintptr_t)callable->_cfunc;
    if(callable->type == tp_function) return (uintptr_t)callable->_obj;
    return (uintptr_t)(uint16_t)callable->type;
}


static TINYPY_INLINE RegRuntimeSite* reg_runtime_site(RegCode* code, int32_t pc) {
    assert(pc >= 0 && pc < code->runtime_sites.length);
    return c11__at(RegRuntimeSite, &code->runtime_sites, pc);
}

static TINYPY_INLINE void reg_rewrite_opcode(RegCode* code, int32_t pc, RegOpcode op) {
    RegBytecode* word = c11__at(RegBytecode, &code->code, pc);
    *word = (*word & ~UINT32_C(0xFF)) | (uint32_t)op;
}

static TINYPY_INLINE uint32_t reg_pack_types(py_Type lhs, py_Type rhs) {
    return (uint32_t)(uint16_t)lhs | ((uint32_t)(uint16_t)rhs << 16);
}

static bool reg_observe(RegRuntimeSite* site, uint32_t profile) {
    if(site->profile == profile) {
        if(site->streak != UINT8_MAX) site->streak++;
    } else {
        site->profile = profile;
        site->streak = 1;
        site->misses = 0;
    }
    return site->streak >= REG_ADAPTIVE_WARMUP;
}

static RegInlineCache* reg_cache_at(RegCode* code, const RegRuntimeSite* site) {
    if(site->cache_index == REG_IC_NONE || site->cache_index >= (uint32_t)code->inline_caches.length)
        return NULL;
    return c11__at(RegInlineCache, &code->inline_caches, (int)site->cache_index);
}

static RegInlineCache* reg_cache_alloc(RegCode* code,
                                       RegRuntimeSite* site,
                                       RegInlineCacheKind kind) {
    RegInlineCache* cache = reg_cache_at(code, site);
    if(cache == NULL) {
        if(code->inline_caches.length >= (int)UINT16_MAX) return NULL;
        cache = c11_vector__emplace(&code->inline_caches);
        memset(cache, 0, sizeof(*cache));
        site->cache_index = (uint16_t)(code->inline_caches.length - 1);
    } else {
        memset(cache, 0, sizeof(*cache));
    }
    cache->kind = (uint8_t)kind;
    return cache;
}

static void reg_mark_quickened(RegCode* code, int32_t pc, RegOpcode op) {
    RegOpcode old = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
    if(old == op) return;
    reg_rewrite_opcode(code, pc, op);
    code->quickened_count++;
    RegRuntimeSite* site = reg_runtime_site(code, pc);
    site->misses = 0;
}

void RegVM__prepare_jit_caches(RegCode* code) {
    for(int pc = 0; pc < code->code.length; pc++) {
        RegRuntimeSite* site = reg_runtime_site(code, pc);
        if(site->cache_index != REG_IC_NONE) continue;
        RegInlineCacheKind kind;
        switch(RBC_OP(c11__getitem(RegBytecode, &code->code, pc))) {
            case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
            case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
            case RBC_STORE_GLOBAL: kind = REG_IC_KIND_GLOBAL; break;
            case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
                kind = REG_IC_KIND_ATTR; break;
            case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC: kind = REG_IC_KIND_STORE_ATTR; break;
            case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
                kind = REG_IC_KIND_METHOD; break;
            default: continue;
        }
        (void)reg_cache_alloc(code, site, kind);
    }
}

static void reg_dequicken(RegCode* code, int32_t pc, RegOpcode base) {
    RegOpcode old = RBC_OP(c11__getitem(RegBytecode, &code->code, pc));
    if(old != base) {
        reg_rewrite_opcode(code, pc, base);
        if(code->quickened_count) code->quickened_count--;
    }
    RegRuntimeSite* site = reg_runtime_site(code, pc);
    site->streak = 0;
    site->misses = 0;
    site->profile = 0;
}

static bool reg_specialization_miss(RegCode* code, int32_t pc, RegOpcode base) {
    RegRuntimeSite* site = reg_runtime_site(code, pc);
    if(site->misses != UINT8_MAX) site->misses++;
    if(site->misses >= REG_ADAPTIVE_MISS_LIMIT) {
        reg_dequicken(code, pc, base);
        return true;
    }
    return false;
}

static RegOpcode reg_int_specialization(RegOpcode op) {
    switch(op) {
        case RBC_ADD: return RBC_ADD_INT;
        case RBC_SUB: return RBC_SUB_INT;
        case RBC_MUL: return RBC_MUL_INT;
        case RBC_CMP_LT: return RBC_CMP_LT_INT;
        case RBC_CMP_LE: return RBC_CMP_LE_INT;
        case RBC_CMP_EQ: return RBC_CMP_EQ_INT;
        case RBC_CMP_NE: return RBC_CMP_NE_INT;
        case RBC_CMP_GT: return RBC_CMP_GT_INT;
        case RBC_CMP_GE: return RBC_CMP_GE_INT;
        default: return RBC_NOP;
    }
}

static RegOpcode reg_num_specialization(RegOpcode op) {
    switch(op) {
        case RBC_ADD: return RBC_ADD_NUM;
        case RBC_SUB: return RBC_SUB_NUM;
        case RBC_MUL: return RBC_MUL_NUM;
        case RBC_CMP_LT: return RBC_CMP_LT_NUM;
        case RBC_CMP_LE: return RBC_CMP_LE_NUM;
        case RBC_CMP_EQ: return RBC_CMP_EQ_NUM;
        case RBC_CMP_NE: return RBC_CMP_NE_NUM;
        case RBC_CMP_GT: return RBC_CMP_GT_NUM;
        case RBC_CMP_GE: return RBC_CMP_GE_NUM;
        default: return RBC_NOP;
    }
}

static void reg_maybe_quicken_binary(RegCode* code,
                                     int32_t pc,
                                     RegOpcode op,
                                     py_Type lhs_type,
                                     py_Type rhs_type) {
    RegOpcode specialized = RBC_NOP;
    if(lhs_type == tp_int && rhs_type == tp_int) {
        specialized = reg_int_specialization(op);
    } else if((lhs_type == tp_int || lhs_type == tp_float) &&
              (rhs_type == tp_int || rhs_type == tp_float)) {
        specialized = reg_num_specialization(op);
    }
    if(specialized == RBC_NOP) return;

    RegRuntimeSite* site = reg_runtime_site(code, pc);
    if(reg_observe(site, reg_pack_types(lhs_type, rhs_type))) {
        reg_mark_quickened(code, pc, specialized);
    }
}

static RegOpcode reg_specialized_base(RegOpcode op) {
    switch(op) {
        case RBC_ADD_INT:
        case RBC_ADD_NUM: return RBC_ADD;
        case RBC_SUB_INT:
        case RBC_SUB_NUM: return RBC_SUB;
        case RBC_MUL_INT:
        case RBC_MUL_NUM: return RBC_MUL;
        case RBC_CMP_LT_INT:
        case RBC_CMP_LT_NUM: return RBC_CMP_LT;
        case RBC_CMP_LE_INT:
        case RBC_CMP_LE_NUM: return RBC_CMP_LE;
        case RBC_CMP_EQ_INT:
        case RBC_CMP_EQ_NUM: return RBC_CMP_EQ;
        case RBC_CMP_NE_INT:
        case RBC_CMP_NE_NUM: return RBC_CMP_NE;
        case RBC_CMP_GT_INT:
        case RBC_CMP_GT_NUM: return RBC_CMP_GT;
        case RBC_CMP_GE_INT:
        case RBC_CMP_GE_NUM: return RBC_CMP_GE;
        default: return RBC_NOP;
    }
}


static bool reg_is_int_specialization(RegOpcode op) {
    switch(op) {
        case RBC_ADD_INT:
        case RBC_SUB_INT:
        case RBC_MUL_INT:
        case RBC_CMP_LT_INT:
        case RBC_CMP_LE_INT:
        case RBC_CMP_EQ_INT:
        case RBC_CMP_NE_INT:
        case RBC_CMP_GT_INT:
        case RBC_CMP_GE_INT: return true;
        default: return false;
    }
}

static bool reg_is_num_specialization(RegOpcode op) {
    switch(op) {
        case RBC_ADD_NUM:
        case RBC_SUB_NUM:
        case RBC_MUL_NUM:
        case RBC_CMP_LT_NUM:
        case RBC_CMP_LE_NUM:
        case RBC_CMP_EQ_NUM:
        case RBC_CMP_NE_NUM:
        case RBC_CMP_GT_NUM:
        case RBC_CMP_GE_NUM: return true;
        default: return false;
    }
}

static bool reg_compare_i64(RegOpcode op, py_i64 a, py_i64 b) {
    switch(op) {
        case RBC_CMP_LT:
        case RBC_CMP_LT_INT:
        case RBC_CMP_LT_NUM:
        case RBC_CMP_LT_I8: return a < b;
        case RBC_CMP_LE:
        case RBC_CMP_LE_INT:
        case RBC_CMP_LE_NUM:
        case RBC_CMP_LE_I8: return a <= b;
        case RBC_CMP_EQ:
        case RBC_CMP_EQ_INT:
        case RBC_CMP_EQ_NUM:
        case RBC_CMP_EQ_I8: return a == b;
        case RBC_CMP_NE:
        case RBC_CMP_NE_INT:
        case RBC_CMP_NE_NUM:
        case RBC_CMP_NE_I8: return a != b;
        case RBC_CMP_GT:
        case RBC_CMP_GT_INT:
        case RBC_CMP_GT_NUM:
        case RBC_CMP_GT_I8: return a > b;
        case RBC_CMP_GE:
        case RBC_CMP_GE_INT:
        case RBC_CMP_GE_NUM:
        case RBC_CMP_GE_I8: return a >= b;
        default: c11__unreachable();
    }
}

static bool reg_compare_f64(RegOpcode op, py_f64 a, py_f64 b) {
    switch(op) {
        case RBC_CMP_LT:
        case RBC_CMP_LT_INT:
        case RBC_CMP_LT_NUM:
        case RBC_CMP_LT_I8: return a < b;
        case RBC_CMP_LE:
        case RBC_CMP_LE_INT:
        case RBC_CMP_LE_NUM:
        case RBC_CMP_LE_I8: return a <= b;
        case RBC_CMP_EQ:
        case RBC_CMP_EQ_INT:
        case RBC_CMP_EQ_NUM:
        case RBC_CMP_EQ_I8: return a == b;
        case RBC_CMP_NE:
        case RBC_CMP_NE_INT:
        case RBC_CMP_NE_NUM:
        case RBC_CMP_NE_I8: return a != b;
        case RBC_CMP_GT:
        case RBC_CMP_GT_INT:
        case RBC_CMP_GT_NUM:
        case RBC_CMP_GT_I8: return a > b;
        case RBC_CMP_GE:
        case RBC_CMP_GE_INT:
        case RBC_CMP_GE_NUM:
        case RBC_CMP_GE_I8: return a >= b;
        default: c11__unreachable();
    }
}

static RegOpcode reg_compare_code_opcode(uint8_t code) {
    switch(code & REG_CMP_BRANCH_CODE_MASK) {
        case REG_CMP_LT: return RBC_CMP_LT;
        case REG_CMP_LE: return RBC_CMP_LE;
        case REG_CMP_EQ: return RBC_CMP_EQ;
        case REG_CMP_NE: return RBC_CMP_NE;
        case REG_CMP_GT: return RBC_CMP_GT;
        case REG_CMP_GE: return RBC_CMP_GE;
        default: c11__unreachable();
    }
}

static NameDict* reg_namedict(py_Ref value) {
    if(value == NULL || !value->is_ptr || value->_obj == NULL || value->_obj->slots != -1) return NULL;
    return PyObject__dict(value->_obj);
}

static bool reg_global_cache_fill(VM* self,
                                  py_Frame* frame,
                                  py_Name name,
                                  RegInlineCache* cache) {
    if(frame->globals == NULL || frame->globals->type != tp_module) return false;
    NameDict* globals = reg_namedict(frame->globals);
    NameDict* builtins = reg_namedict(self->builtins);
    if(globals == NULL || builtins == NULL) return false;

    memset(cache, 0, sizeof(*cache));
    cache->kind = REG_IC_KIND_GLOBAL;
    cache->guard0 = (uintptr_t)globals;
    cache->version0 = globals->version;

    int index = NameDict__find_index(globals, name);
    if(index >= 0) {
        cache->variant = REG_GLOBAL_CACHE_GLOBAL;
        cache->index0 = (uint32_t)index;
        return true;
    }

    index = NameDict__find_index(builtins, name);
    if(index < 0) return false;
    cache->variant = REG_GLOBAL_CACHE_BUILTIN;
    cache->guard1 = (uintptr_t)builtins;
    cache->version1 = builtins->version;
    cache->index1 = (uint32_t)index;
    return true;
}

/*
 * Builtin container methods that are still their canonical C implementations.
 * Subscripts of exact lists, tuples and dicts then run inline, without the
 * magic-method call. Any write to a type's namespace bumps type_version and
 * forces a recheck, so monkeypatched methods always take the generic path.
 */
enum {
    REG_BUILTIN_LIST_GET = 1u << 0,
    REG_BUILTIN_LIST_SET = 1u << 1,
    REG_BUILTIN_TUPLE_GET = 1u << 2,
    REG_BUILTIN_DICT_GET = 1u << 3,
    REG_BUILTIN_DICT_SET = 1u << 4,
    REG_BUILTIN_DICT_DEL = 1u << 5,
    REG_BUILTIN_DICT_CONTAINS = 1u << 6,
    /* int/float `//` and `%` (direct and reflected) are the native ones. */
    REG_BUILTIN_FLOAT_FLOORDIV = 1u << 7,
    REG_BUILTIN_FLOAT_MOD = 1u << 8,
};

static bool reg_method_is(py_Type type, py_Name name, py_CFunction fn) {
    py_ItemRef method = tinypy_tpfindmagic(tinypy_typeinfo(type), name);
    return method != NULL && method->type == tp_nativefunc && method->_cfunc == fn;
}

static TINYPY_REGVM_COLD uint32_t reg_refresh_builtins(VM* self) {
    uint32_t flags = 0;
    if(reg_method_is(tp_list, __getitem__, tinypy_list__getitem__)) flags |= REG_BUILTIN_LIST_GET;
    if(reg_method_is(tp_list, __setitem__, tinypy_list__setitem__)) flags |= REG_BUILTIN_LIST_SET;
    if(reg_method_is(tp_tuple, __getitem__, tinypy_tuple__getitem__)) flags |= REG_BUILTIN_TUPLE_GET;
    if(reg_method_is(tp_dict, __getitem__, tinypy_dict__getitem__)) flags |= REG_BUILTIN_DICT_GET;
    if(reg_method_is(tp_dict, __setitem__, tinypy_dict__setitem__)) flags |= REG_BUILTIN_DICT_SET;
    if(reg_method_is(tp_dict, __delitem__, tinypy_dict__delitem__)) flags |= REG_BUILTIN_DICT_DEL;
    if(reg_method_is(tp_dict, __contains__, tinypy_dict__contains__)) flags |= REG_BUILTIN_DICT_CONTAINS;
    if(tinypy_number_divmod_native(false)) flags |= REG_BUILTIN_FLOAT_FLOORDIV;
    if(tinypy_number_divmod_native(true)) flags |= REG_BUILTIN_FLOAT_MOD;
    self->reg_builtin_flags = flags;
    self->reg_builtin_version = self->type_version;
    return flags;
}

static TINYPY_INLINE uint32_t reg_builtins(VM* self) {
    return TINYPY_REGVM_LIKELY(self->reg_builtin_version == self->type_version) ? self->reg_builtin_flags
                                                                           : reg_refresh_builtins(self);
}

/*
 * Entry of a versioned range loop's fast copy (hir_version.h). Besides the
 * iterator and the untraced frame, its code relies on exact list and tuple
 * subscripts being the builtin ones (SCCP projects tracked tuples and lists,
 * hir_sccp.inc; hir_ea.c keeps them in registers) and on no Python code
 * running at GC safepoints. Both hold until the next call, which the fast
 * copy's analyses treat as clobbering. The guard reads the precomputed flag:
 * any code added to reg_run's dispatch loop, even a call, shifts it.
 */
void RegVM__refresh_versioned(VM* self, py_Type type_namespace) {
    if(!self->reg_versioned_ready) return;
    if(type_namespace && type_namespace != tp_list && type_namespace != tp_tuple && type_namespace != tp_object) return;
    const bool was = self->reg_versioned;
    self->reg_versioned = reg_method_is(tp_list, __getitem__, tinypy_list__getitem__) &&
                          reg_method_is(tp_list, __setitem__, tinypy_list__setitem__) &&
                          reg_method_is(tp_tuple, __getitem__, tinypy_tuple__getitem__) &&
                          py_isnone(&self->heap.debug_callback);
    /* Running fast copies relied on it: they leave at their next resume guard. */
    if(was && !self->reg_versioned) RegVM__force_all_frames(self);
}

/*
 * A frame's locals are about to be read or written from outside its code
 * (locals(), exec/eval, a debugger or a trace callback), or a global event
 * invalidates the fast copies of versioned loops (tracing, a replaced list or
 * tuple subscript, a GC debug callback). Materialize the bindings its scalar
 * banks keep virtual (hir_ea.c) and mark the frame (X), so that its code
 * continues in the generic copy at the next resume guard.
 */
void RegVM__force_frame(VM* self, py_Frame* frame) {
    (void)self;
    if(frame == NULL || frame->is_locals_special || frame->p0 == NULL || frame->p0->type != tp_function) return;
    Function* fn = py_touserdata(frame->p0);
    if(fn->cfunc != NULL || fn->decl == NULL || &fn->decl->code != frame->co ||
       fn->decl->regcode_state != REGCODE_READY || fn->decl->regcode == NULL) return;
    const RegFrameState* state = fn->decl->regcode->frame_state;
    if(state == NULL) return;
    py_TValue* R = frame->locals;
    py_newbool(&R[state->inspected], true);
    for(unsigned j = 0; j < state->count; ++j) {
        const uint8_t flag = state->banks[j].flag;
        if(!flag || R[flag].type != tp_bool || py_tobool(&R[flag])) continue;
        const unsigned width = state->banks[j].width, bank = state->banks[j].bank;
        py_TValue* slot = &R[state->banks[j].slot];
        const PyHirClass* cls = state->banks[j].cls ? PyHirClass__get(state->banks[j].cls) : NULL;
        const unsigned outer = state->banks[j].outer;
        const uint32_t shape = state->banks[j].shape;
        if(shape && outer) {
            /* Nested tuples: the outer components first, in rooted temporaries
             * (each allocation may move the objects built before it). */
            py_StackRef parts = py_pushtmp();
            for(unsigned i = 1; i < outer; ++i) py_pushtmp();
            for(unsigned i = 0, off = 0; i < outer; ++i) {
                const unsigned w = (shape >> (4u * i)) & 15u;
                if(w) {
                    py_TValue* items = py_newtuple(&parts[i], (int)w);
                    for(unsigned k = 0; k < w; ++k) items[k] = R[bank + off + k];
                } else parts[i] = R[bank + off];
                off += w ? w : 1u;
            }
            if(cls) RegVM__class_build(cls, &parts[2], slot);
            else if(state->banks[j].list) {
                tinypy_list_from_values(slot, parts, (int)outer);
            } else {
                py_TValue* items = py_newtuple(slot, (int)outer);
                for(unsigned i = 0; i < outer; ++i) items[i] = parts[i];
            }
            py_shrink((int)outer);
        } else if(cls) {
            /* As constructed (by a class that may have changed since). */
            RegVM__class_build(cls, &R[bank + 2u], slot);
        } else if(state->banks[j].list) {
            tinypy_list_from_values(slot, &R[bank], (int)width);
        } else {
            py_TValue* items = py_newtuple(slot, (int)width);
            for(unsigned i = 0; i < width; ++i) items[i] = R[bank + i];
        }
        py_newbool(&R[flag], true);
    }
}

void RegVM__force_all_frames(VM* self) {
    for(py_Frame* frame = self->top_frame; frame != NULL; frame = frame->f_back)
        RegVM__force_frame(self, frame);
}

/* Inline `object[key]` for exact builtins; false (no effects) when the generic path is needed. */
static TINYPY_INLINE bool reg_fast_getitem(VM* self, py_Ref object, py_Ref key, py_Ref out) {
    const py_Type type = object->type;
    if(type == tp_list) {
        if(key->type != tp_int || !(reg_builtins(self) & REG_BUILTIN_LIST_GET)) return false;
        List* list = py_touserdata(object);
        py_i64 index = key->_i64;
        if(index < 0) index += list->length;
        if((uint64_t)index >= (uint64_t)list->length) return false; /* IndexError */
        List__load(list, (int)index, out);
        return true;
    }
    if(type == tp_tuple) {
        if(key->type != tp_int || !(reg_builtins(self) & REG_BUILTIN_TUPLE_GET)) return false;
        PyObject* tuple = object->_obj;
        py_i64 index = key->_i64;
        if(index < 0) index += tuple->slots;
        if((uint64_t)index >= (uint64_t)tuple->slots) return false;
        *out = ((py_TValue*)tuple->flex)[index];
        return true;
    }
    if(type == tp_dict) {
        if(!(reg_builtins(self) & REG_BUILTIN_DICT_GET)) return false;
        DictEntry* entry;
        /* A miss keeps __missing__ and KeyError on the generic path. */
        if(!tinypy_dict_lookup_primitive(object, key, &entry) || entry == NULL) return false;
        *out = entry->val;
        return true;
    }
    return false;
}

/*
 * CONTAINS / NOT_CONTAINS: `needle in container`, inline for an exact dict
 * whose __contains__ is still the builtin one and an int or str needle (a
 * lookup that can neither call Python nor raise); anything else, including a
 * probe that meets a user-defined key, takes the generic path.
 */
static TINYPY_REGVM_NOINLINE bool reg_exec_contains(VM* self, py_Ref out, py_Ref container, py_Ref needle,
                                                bool invert) {
    if(container->type == tp_dict && (needle->type == tp_int || needle->type == tp_str) &&
       (reg_builtins(self) & REG_BUILTIN_DICT_CONTAINS)) {
        DictEntry* entry;
        if(tinypy_dict_lookup_primitive(container, needle, &entry)) {
            py_newbool(out, (entry != NULL) != invert);
            return true;
        }
    }
    return RegVM__slow_contains(out, container, needle, invert);
}

/*
 * `//` and `%` with a float operand (int/float mixes included) and a non-zero
 * divisor, using the same fmod-based rounding as float.__floordiv__/__mod__.
 * False (no effects) when the generic path is needed: int/int, zero divisor
 * (ZeroDivisionError) or a patched numeric dunder.
 */
static TINYPY_REGVM_NOINLINE bool reg_float_divmod(VM* self, py_Ref out, py_Ref lhs, py_Ref rhs, bool modulo) {
    if(!reg_isnum(lhs) || !reg_isnum(rhs)) return false;
    if(lhs->type != tp_float && rhs->type != tp_float) return false;
    const py_f64 divisor = reg_tof64(rhs);
    if(divisor == 0.0) return false;
    if(!(reg_builtins(self) & (modulo ? REG_BUILTIN_FLOAT_MOD : REG_BUILTIN_FLOAT_FLOORDIV))) return false;
    double q, r;
    cpy312__float_divmod(reg_tof64(lhs), divisor, &q, &r);
    py_newfloat(out, modulo ? r : q);
    return true;
}

/* STORE_SUBSCR: object[key] = value, inline for exact lists and dicts. */
static TINYPY_INLINE bool reg_exec_store_subscr(VM* self, py_Ref object, py_Ref key, py_Ref value) {
    const py_Type type = object->type;
    if(type == tp_list && key->type == tp_int && (reg_builtins(self) & REG_BUILTIN_LIST_SET)) {
        List* list = py_touserdata(object);
        py_i64 index = key->_i64;
        if(index < 0) index += list->length;
        if((uint64_t)index < (uint64_t)list->length) {
            py_list_setitem(object, (int)index, value);
            return true;
        }
    } else if(type == tp_dict && (reg_builtins(self) & REG_BUILTIN_DICT_SET)) {
        return py_dict_setitem(object, key, value); /* exactly dict.__setitem__ */
    }
    return py_setitem(object, key, value);
}

/* DELETE_SUBSCR: del object[key], inline for exact dicts. */
static TINYPY_INLINE bool reg_exec_delete_subscr(VM* self, py_Ref object, py_Ref key) {
    if(object->type == tp_dict && (reg_builtins(self) & REG_BUILTIN_DICT_DEL)) {
        /* exactly dict.__delitem__ */
        int res = py_dict_delitem(object, key);
        if(res == 1) return true;
        if(res == 0) return KeyError(key);
        return false;
    }
    return py_delitem(object, key);
}

/*
 * The frame's module namespace when it is the one a global cache was filled
 * for and is unchanged since (same version). A module's NameDict lives inline
 * right after its object header, so its address identifies the module without
 * re-validating the object; the guard was taken from a live module namespace.
 */
static TINYPY_INLINE NameDict* reg_cached_globals(const py_Frame* frame, const RegInlineCache* cache) {
    const py_TValue* g = frame->globals;
    if(g->type != tp_module) return NULL;
    NameDict* globals = (NameDict*)g->_obj->flex;
    if((uintptr_t)globals != cache->guard0 || globals->version != cache->version0) return NULL;
    return globals;
}

static TINYPY_INLINE bool reg_global_cache_apply(VM* self,
                                   py_Frame* frame,
                                   py_Name name,
                                   const RegInlineCache* cache,
                                   py_Ref out) {
    if(cache == NULL || cache->kind != REG_IC_KIND_GLOBAL) return false;
    NameDict* globals = reg_cached_globals(frame, cache);
    if(globals == NULL) return false;

    if(cache->variant == REG_GLOBAL_CACHE_GLOBAL) {
        if(cache->index0 >= (uint32_t)globals->capacity) return false;
        NameDict_KV* kv = &globals->items[cache->index0];
        if(kv->key != name) return false;
        *out = kv->value;
        return true;
    }

    if(cache->variant == REG_GLOBAL_CACHE_BUILTIN) {
        NameDict* builtins = reg_namedict(self->builtins);
        if(builtins == NULL || (uintptr_t)builtins != cache->guard1 ||
           builtins->version != cache->version1 || cache->index1 >= (uint32_t)builtins->capacity)
            return false;
        NameDict_KV* kv = &builtins->items[cache->index1];
        if(kv->key != name) return false;
        *out = kv->value;
        return true;
    }

    return false;
}

static bool reg_attr_cache_fill(VM* self,
                                py_Ref object,
                                py_Name name,
                                RegInlineCache* cache) {
    if(object->type == tp_type || object->type == tp_super) return false;
    py_TypeInfo* ti = tinypy_typeinfo(object->type);
    if(ti->getattribute != NULL) return false;

    py_Ref cls_var = tinypy_tpfindname(ti, name);
    uint8_t variant = REG_ATTR_CACHE_NONE;
    ShapeStorage* shaped = NULL;
    int shaped_slot = -1;
    py_TypeInfo* dt = cls_var != NULL ? tinypy_descrtype(cls_var) : NULL;

    /* Data descriptors still win over instance storage. */
    if(cls_var != NULL && cls_var->type == tp_property) {
        variant = REG_ATTR_CACHE_PROPERTY;
    } else if(dt != NULL && dt->descr_get != NULL &&
              (dt->descr_set != NULL || dt->descr_delete != NULL)) {
        variant = REG_ATTR_CACHE_DATA_DESCRIPTOR;
    } else {
        if(object->is_ptr && object->_obj->slots == TINYPY_OBJ_SHAPED_SLOTS) {
            shaped = ShapeObject__storage(object->_obj);
            if(shaped != NULL) shaped_slot = Shape__lookup(ShapeStorage__shape(shaped), name);
            if(shaped_slot >= 0 && !py_isnil(ShapeStorage__slot(shaped, (uint16_t)shaped_slot))) {
                variant = REG_ATTR_CACHE_SHAPE_SLOT;
            }
        }

        if(variant == REG_ATTR_CACHE_NONE && cls_var != NULL) {
            if(dt->descr_get != NULL) {
                variant = REG_ATTR_CACHE_DESCRIPTOR;
            } else {
                switch(cls_var->type) {
                    case tp_function: variant = REG_ATTR_CACHE_FUNCTION; break;
                    case tp_nativefunc: variant = REG_ATTR_CACHE_NATIVE_FUNCTION; break;
                    case tp_staticmethod: variant = REG_ATTR_CACHE_STATICMETHOD; break;
                    case tp_classmethod: variant = REG_ATTR_CACHE_CLASSMETHOD; break;
                    default: variant = REG_ATTR_CACHE_CLASS_VALUE; break;
                }
            }
        } else if(variant == REG_ATTR_CACHE_NONE && object->is_ptr && object->_obj->slots == -1) {
            variant = REG_ATTR_CACHE_INSTANCE_FIRST;
        } else if(variant == REG_ATTR_CACHE_NONE) {
            return false;
        }
    }

    memset(cache, 0, sizeof(*cache));
    cache->kind = REG_IC_KIND_ATTR;
    cache->variant = variant;
    cache->type = object->type;
    cache->version0 = self->type_version;
    cache->slot = cls_var;
    if(variant == REG_ATTR_CACHE_DESCRIPTOR || variant == REG_ATTR_CACHE_DATA_DESCRIPTOR)
        cache->guard1 = (uintptr_t)dt->descr_get;
    if(variant == REG_ATTR_CACHE_SHAPE_SLOT) {
        cache->guard0 = (uintptr_t)ShapeStorage__shape(shaped);
        cache->index0 = (uint32_t)shaped_slot;
    }
    return true;
}

/* 1 = hit, 0 = guarded fallback, -1 = exception. */
static TINYPY_INLINE int reg_attr_cache_apply(VM* self,
                                py_Ref object,
                                py_Name name,
                                const RegInlineCache* cache,
                                py_Ref out) {
    if(cache == NULL || cache->kind != REG_IC_KIND_ATTR || object->type != cache->type ||
       self->type_version != cache->version0)
        return 0;

    /*
     * The fill rejected types with attribute hooks (and type/super receivers);
     * installing a hook bumps type_version, which the guard above checks.
     */
    if(cache->variant == REG_ATTR_CACHE_PROPERTY) {
        py_Ref getter = py_getslot(cache->slot, 0);
        if(!py_call(getter, 1, object)) return -1;
        *out = self->last_retval;
        return 1;
    }
    if(cache->variant == REG_ATTR_CACHE_SHAPE_SLOT) {
        if(!object->is_ptr || object->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS) return 0;
        ShapeStorage* shaped = ShapeObject__storage(object->_obj);
        if(shaped == NULL || (uintptr_t)ShapeStorage__shape(shaped) != cache->guard0) return 0;
        py_Ref value = ShapeStorage__slot(shaped, (uint16_t)cache->index0);
        if(value == NULL || py_isnil(value)) return 0;
        *out = *value;
        return 1;
    }

    if(cache->variant == REG_ATTR_CACHE_DATA_DESCRIPTOR) {
        if(!tinypy_descriptor_get((py_Ref)cache->guard1, cache->slot, object, false, name)) return -1;
        *out = self->last_retval;
        return 1;
    }

    if(object->is_ptr && (object->_obj->slots == -1 || object->_obj->slots == TINYPY_OBJ_SHAPED_SLOTS)) {
        py_Ref value = py_getdict(object, name);
        if(value != NULL) {
            *out = *value;
            return 1;
        }
    }

    switch(cache->variant) {
        case REG_ATTR_CACHE_DESCRIPTOR:
            if(!tinypy_descriptor_get((py_Ref)cache->guard1, cache->slot, object, false, name)) return -1;
            *out = self->last_retval;
            return 1;
        case REG_ATTR_CACHE_FUNCTION:
        case REG_ATTR_CACHE_NATIVE_FUNCTION:
            py_newboundmethod(out, object, cache->slot);
            return 1;
        case REG_ATTR_CACHE_STATICMETHOD:
            *out = *py_getslot(cache->slot, 0);
            return 1;
        case REG_ATTR_CACHE_CLASSMETHOD:
            py_newboundmethod(out, &tinypy_typeinfo(object->type)->self, py_getslot(cache->slot, 0));
            return 1;
        case REG_ATTR_CACHE_CLASS_VALUE:
            *out = *cache->slot;
            return 1;
        case REG_ATTR_CACHE_INSTANCE_FIRST:
        default: return 0;
    }
}

/*
 * STORE_ATTR inline cache over shapes. Filled after a successful generic store
 * from the shape observed before and after it: an unchanged shape is a plain
 * slot store, a one-step child is a transition. Types with setattr hooks or a
 * data descriptor of that name never use the slot/transition variants;
 * general descriptor setters cache their method instead. type_version guards
 * both the receiver's class and the descriptor's class/MRO.
 */
static bool reg_store_attr_cache_fill(VM* self,
                                      py_Ref object,
                                      py_Name name,
                                      Shape* before,
                                      RegInlineCache* cache) {
    if(object->type == tp_type || object->type == tp_super) return false;
    py_TypeInfo* ti = tinypy_typeinfo(object->type);
    if(ti->setattribute != NULL) return false;
    py_Ref cls_var = tinypy_tpfindname(ti, name);
    if(cls_var != NULL && cls_var->type == tp_property) return false;
    if(tinypy_is_data_descriptor(cls_var)) {
        py_Ref setter = tinypy_descrtype(cls_var)->descr_set;
        if(setter == NULL) return false;
        memset(cache, 0, sizeof(*cache));
        cache->kind = REG_IC_KIND_STORE_ATTR;
        cache->variant = REG_STORE_ATTR_CACHE_DESCRIPTOR;
        cache->type = object->type;
        cache->version0 = self->type_version;
        cache->slot = cls_var;
        cache->guard1 = (uintptr_t)setter;
        return true;
    }
    if(before == NULL || !object->is_ptr || object->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS) return false;

    Shape* after = ShapeStorage__shape(ShapeObject__storage(object->_obj));
    uint8_t variant;
    int slot;
    if(after == before) {
        slot = Shape__lookup(before, name);
        variant = REG_STORE_ATTR_CACHE_SLOT;
    } else if(after->parent == before && after->added_name == name) {
        slot = after->added_slot;
        variant = REG_STORE_ATTR_CACHE_TRANSITION;
    } else {
        return false;
    }
    if(slot < 0) return false;

    memset(cache, 0, sizeof(*cache));
    cache->kind = REG_IC_KIND_STORE_ATTR;
    cache->variant = variant;
    cache->type = object->type;
    cache->version0 = self->type_version;
    cache->guard0 = (uintptr_t)before;
    cache->guard1 = (uintptr_t)after;
    cache->index0 = (uint32_t)slot;
    return true;
}

static TINYPY_INLINE bool reg_store_attr_cache_apply(VM* self,
                                       py_Ref object,
                                       py_Ref value,
                                       const RegInlineCache* cache) {
    if(cache == NULL || cache->kind != REG_IC_KIND_STORE_ATTR || object->type != cache->type ||
       self->type_version != cache->version0 || !object->is_ptr ||
       object->_obj->slots != TINYPY_OBJ_SHAPED_SLOTS)
        return false;
    ShapeStorage* storage = ShapeObject__storage(object->_obj);
    if((uintptr_t)storage->shape != cache->guard0) return false;
    if(cache->variant == REG_STORE_ATTR_CACHE_TRANSITION) {
        if(cache->index0 >= storage->capacity) return false; /* growth: generic path */
        storage->shape = (Shape*)cache->guard1;
    } else if(cache->variant != REG_STORE_ATTR_CACHE_SLOT) {
        return false;
    }
    PyObject__write_barrier_value(object->_obj, value);
    storage->values[cache->index0] = *value;
    return true;
}

static bool reg_method_cache_fill(VM* self,
                                  py_Ref object,
                                  py_Name name,
                                  RegInlineCache* cache) {
    /*
     * A class receiver resolves through its own MRO before the metaclass, so
     * the result depends on which class it is: not cacheable by type alone.
     */
    if(name == __new__ || object->type == tp_super || object->type == tp_type) return false;
    py_TypeInfo* ti = tinypy_typeinfo(object->type);
    if(ti->getunboundmethod != NULL) return false;

    py_Ref cls_var = tinypy_tpfindname(ti, name);
    if(cls_var == NULL) {
        /* `module.function(...)`: the value lives in the module namespace. */
        if(object->type != tp_module || !object->is_ptr || object->_obj->slots != -1 ||
           ti->getattribute != NULL)
            return false;
        NameDict* dict = PyObject__dict(object->_obj);
        int index = NameDict__find_index(dict, name);
        if(index < 0) return false;
        memset(cache, 0, sizeof(*cache));
        cache->kind = REG_IC_KIND_METHOD;
        cache->variant = REG_METHOD_CACHE_MODULE_ATTR;
        cache->type = tp_module;
        cache->version0 = self->type_version;
        cache->guard0 = (uintptr_t)dict;
        cache->version1 = dict->version;
        cache->index0 = (uint32_t)index;
        return true;
    }
    /* An instance attribute shadows the method (non-data descriptor). */
    if(object->type != tp_type && object->is_ptr && PyObject__has_namespace(object->_obj) &&
       py_getdict(object, name) != NULL)
        return false;

    uint8_t variant;
    switch(cls_var->type) {
        case tp_function:
        case tp_nativefunc: variant = REG_METHOD_CACHE_BIND_SELF; break;
        case tp_staticmethod: variant = REG_METHOD_CACHE_STATIC; break;
        case tp_classmethod: variant = REG_METHOD_CACHE_CLASS; break;
        default: return false;
    }

    memset(cache, 0, sizeof(*cache));
    cache->kind = REG_IC_KIND_METHOD;
    cache->variant = variant;
    cache->type = object->type;
    cache->version0 = self->type_version;
    cache->slot = cls_var;
    cache->guard0 = reg_shape_identity(object); /* last shape known not to shadow `name` */
    return true;
}

/*
 * True when the instance has no attribute named `name` that would shadow the
 * cached method. Shapes record which names exist, so a shape already verified
 * once (cache->guard0) needs no lookup at all.
 */
static TINYPY_INLINE bool reg_method_not_shadowed(py_Ref object, py_Name name, RegInlineCache* cache) {
    if(!object->is_ptr || object->type == tp_type) return true;
    PyObject* obj = object->_obj;
    if(obj->slots == TINYPY_OBJ_SHAPED_SLOTS) {
        Shape* shape = ShapeStorage__shape(ShapeObject__storage(obj));
        if((uintptr_t)shape == cache->guard0) return true;
        if(Shape__lookup(shape, name) >= 0) return false;
        cache->guard0 = (uintptr_t)shape;
        return true;
    }
    if(obj->slots == TINYPY_OBJ_DICT_SLOTS) return py_getdict(object, name) == NULL;
    return true;
}

static TINYPY_INLINE bool reg_method_cache_apply(VM* self,
                                   py_Ref object,
                                   py_Name name,
                                   RegInlineCache* cache,
                                   py_Ref out_callable,
                                   py_Ref out_self) {
    if(cache == NULL || cache->kind != REG_IC_KIND_METHOD || object->type != cache->type ||
       self->type_version != cache->version0)
        return false;

    /* The fill rejected hooks and super/type receivers; hooks bump type_version. */
    if(cache->variant == REG_METHOD_CACHE_MODULE_ATTR) {
        if(!object->is_ptr || object->_obj->slots != -1) return false;
        NameDict* dict = PyObject__dict(object->_obj);
        if((uintptr_t)dict != cache->guard0 || dict->version != cache->version1 ||
           cache->index0 >= (uint32_t)dict->capacity || dict->items[cache->index0].key != name)
            return false;
        *out_callable = dict->items[cache->index0].value;
        py_newnil(out_self);
        return true;
    }
    if(!reg_method_not_shadowed(object, name, cache)) return false;

    switch(cache->variant) {
        case REG_METHOD_CACHE_BIND_SELF:
            *out_callable = *cache->slot;
            *out_self = *object;
            return true;
        case REG_METHOD_CACHE_STATIC:
            *out_callable = *py_getslot(cache->slot, 0);
            py_newnil(out_self);
            return true;
        case REG_METHOD_CACHE_CLASS:
            *out_callable = *py_getslot(cache->slot, 0);
            *out_self = tinypy_typeinfo(object->type)->self;
            return true;
        default: return false;
    }
}

static bool reg_call_cache_fill(py_Ref callable,
                                uint8_t argc,
                                uint8_t kwargc,
                                RegInlineCache* cache) {
    if(kwargc != 0) return false;
    memset(cache, 0, sizeof(*cache));
    cache->kind = REG_IC_KIND_CALL;
    cache->argc = argc;

    if(callable->type == tp_nativefunc) {
        cache->variant = REG_CALL_CACHE_NATIVE;
        cache->guard0 = (uintptr_t)callable->_cfunc;
        return true;
    }

    if(callable->type == tp_type) {
        /* Instantiation: object.__new__ followed by a simple Python __init__. */
        py_TypeInfo* ti = py_touserdata(callable);
        VM* vm = tinypy_current_vm;
        if(ti->magics_version != vm->type_version) tinypy_tpresolvemagics(ti);
        if(ti->cached_new.type == tp_nativefunc && ti->cached_new._cfunc != tinypy__object_new &&
           py_isnil(&ti->cached_init)) {
            cache->variant = REG_CALL_CACHE_NATIVE_TYPE;
            cache->version0 = vm->type_version;
            cache->guard0 = (uintptr_t)callable->_obj;
            cache->guard1 = (uintptr_t)ti->cached_new._cfunc;
            return true;
        }
        if(!ti->is_python || ti->cached_new.type != tp_nativefunc ||
           ti->cached_new._cfunc != tinypy__object_new || ti->cached_init.type != tp_function)
            return false;
        Function* init = py_touserdata(&ti->cached_init);
        if(init->decl == NULL || init->decl->type != FuncType_SIMPLE || init->cfunc != NULL ||
           init->decl->args.length != (int)argc + 1)
            return false;
        cache->variant = REG_CALL_CACHE_CONSTRUCT;
        cache->type = ti->index;
        cache->version0 = vm->type_version;
        cache->guard0 = (uintptr_t)callable->_obj;
        cache->guard1 = (uintptr_t)init->decl;
        cache->slot = &ti->cached_init;
        return true;
    }

    if(callable->type != tp_function) return false;
    Function* fn = py_touserdata(callable);
    if(fn->decl == NULL || fn->decl->type != FuncType_SIMPLE) return false;
    cache->variant = fn->cfunc ? REG_CALL_CACHE_DECL_CFUNC_SIMPLE : REG_CALL_CACHE_PY_SIMPLE;
    cache->guard0 = (uintptr_t)callable->_obj;
    cache->guard1 = (uintptr_t)fn->decl;
    if(fn->cfunc == NULL && fn->decl->regcode_state == REGCODE_READY &&
       fn->decl->regcode->trivial_return != 0)
        cache->flags |= REG_CALL_FLAG_RETURN;
    return true;
}

void RegVM__jit_cache_call(RegCode* code, int32_t pc, py_Ref callable) {
    const RegBytecode inst = c11__getitem(RegBytecode, &code->code, pc);
    if(RBC_OP(inst) != RBC_CALL || RBC_C(inst) != 0) return;
    RegRuntimeSite* site = reg_runtime_site(code, pc);
    RegInlineCache* cache = reg_cache_alloc(code, site, REG_IC_KIND_CALL);
    if(cache != NULL && reg_call_cache_fill(callable, RBC_B(inst), 0, cache))
        reg_mark_quickened(code, pc, RBC_CALL_IC);
}

static TINYPY_INLINE FrameResult reg_run_callee(VM* self, const FuncDecl* decl);

/* A simple call of a memoized function (interpreter/memo.h), out of line. */
static TINYPY_REGVM_NOINLINE FrameResult reg_call_memoized(VM* self, Function* fn, py_StackRef p0,
                                                       py_StackRef argv, py_TValue* frame_limit) {
    MemoCall call;
    const int probe = Memo__probe(self, fn, argv, &call, &self->last_retval);
    if(probe == MEMO_HIT) {
        self->stack.sp = frame_limit;
        return RES_RETURN;
    }
    py_Frame frame;
    Frame__init_native(&frame, &fn->decl->code, p0, fn->module, &fn->globals, argv);
    VM__push_frame(self, &frame);
    FrameResult res = reg_run_callee(self, fn->decl);
    if(probe == MEMO_MISS && res == RES_RETURN) Memo__store(&call, &self->last_retval);
    return res;
}

static TINYPY_INLINE bool reg_call_simple_prepare(VM* self,
                                    py_TValue* frame_limit,
                                    py_Ref callbase,
                                    uint8_t argc,
                                    Function* fn,
                                    bool lend_window,
                                    FrameResult* result) {
    const CodeObject* co = &fn->decl->code;
    bool self_is_nil = py_isnil(callbase + 1);
    int actual_argc = (int)argc + (self_is_nil ? 0 : 1);
    if(actual_argc != fn->decl->args.length) return false;

    uint16_t window = (uint16_t)(2u + argc);
    if(frame_limit + window > self->stack.end) {
        py_exception(tp_RecursionError, "value stack overflow");
        *result = RES_ERROR;
        return true;
    }

    /* Only the interpreter lends windows: native callers may have additional
     * live spill/escape homes not represented by the lowerer's virtual stack. */
    py_StackRef p0 = lend_window ? callbase : frame_limit;
    if(!lend_window) memcpy(p0, callbase, (size_t)window * sizeof(py_TValue));
    py_StackRef p1 = p0 + window;
    py_StackRef argv = p0 + 1 + (int)self_is_nil;
    self->curr_function = p0;

    int frame_slots = fn->cfunc ? co->nlocals
                      : fn->decl->regcode_state == REGCODE_READY ? fn->decl->regcode->nregs
                                                                 : RegVM__frame_slots(fn->decl);
    if(argv + frame_slots > self->stack.end) {
        py_exception(tp_RecursionError, "value stack overflow");
        self->stack.sp = frame_limit;
        *result = RES_ERROR;
        return true;
    }

    self->stack.sp = argv + frame_slots;
    /* The caller roots its entire window again on return. Clear its dead tail
     * as well, so collecting in a smaller callee cannot leave dangling roots. */
    py_StackRef clear_end = lend_window && frame_limit > self->stack.sp
                               ? frame_limit : self->stack.sp;
    if(p1 < clear_end) memset(p1, 0, (size_t)(clear_end - p1) * sizeof(py_TValue));

    if(fn->cfunc != NULL) {
        bool ok = py_callcfunc(fn->cfunc, co->nlocals, argv);
        self->stack.sp = frame_limit;
        *result = ok ? RES_RETURN : RES_ERROR;
        return true;
    }

    if(TINYPY_REGVM_UNLIKELY(fn->decl->memo_state != MEMO_OFF)) {
        *result = reg_call_memoized(self, fn, p0, argv, frame_limit);
        return true;
    }

    py_Frame frame;
    Frame__init_native(&frame, co, p0, fn->module, &fn->globals, argv);
    VM__push_frame(self, &frame);
    *result = reg_run_callee(self, fn->decl);
    return true;
}

static TINYPY_INLINE FrameResult reg_run_callee(VM* self, const FuncDecl* decl);

/*
 * REG_CALL_CACHE_CONSTRUCT: the same steps as VM__vectorcall() on a type
 * (object.__new__, then __init__), without re-resolving either. The new
 * instance replaces the class in the caller's register, which keeps it rooted
 * while __init__ runs and is where the result belongs anyway.
 */
static TINYPY_REGVM_NOINLINE bool reg_call_construct(VM* self,
                                                 py_TValue* frame_limit,
                                                 py_Ref callbase,
                                                 uint8_t argc,
                                                 const RegInlineCache* cache,
                                                 FrameResult* result) {
    Function* init = py_touserdata(cache->slot);
#if TINYPY_ENABLE_JIT
    if(RegJit__construct(self, cache->type, argc, callbase + 2)) {
        *callbase = self->last_retval;
        *result = RES_RETURN;
        return true;
    }
#endif
    const uint16_t window = (uint16_t)(2u + argc);
    int frame_slots = RegVM__frame_slots(init->decl);
    if(frame_limit + 1 + frame_slots > self->stack.end || frame_limit + window > self->stack.end) {
        py_exception(tp_RecursionError, "value stack overflow");
        *result = RES_ERROR;
        return true;
    }

    py_newobject(callbase, cache->type, TINYPY_OBJ_SHAPED_SLOTS, 0);
    py_StackRef p0 = frame_limit;
    p0[0] = *cache->slot; /* __init__ */
    p0[1] = *callbase;    /* self */
    memcpy(p0 + 2, callbase + 2, (size_t)argc * sizeof(py_TValue));
    py_StackRef argv = p0 + 1;
    py_StackRef p1 = p0 + window;
    self->curr_function = p0;
    self->stack.sp = argv + frame_slots;
    if(p1 < self->stack.sp) memset(p1, 0, (size_t)((char*)self->stack.sp - (char*)p1));

    py_Frame frame;
    Frame__init_native(&frame, &init->decl->code, p0, init->module, &init->globals, argv);
    VM__push_frame(self, &frame);
    FrameResult res = reg_run_callee(self, init->decl);
    self->stack.sp = frame_limit;
    if(res == RES_ERROR) {
        *result = RES_ERROR;
        return true;
    }
    self->last_retval = *callbase; /* the instance, not __init__'s None */
    *result = RES_RETURN;
    return true;
}

static TINYPY_INLINE bool reg_call_cache_apply(VM* self,
                                 py_TValue* frame_limit,
                                 py_Ref callbase,
                                 uint8_t argc,
                                 uint8_t kwargc,
                                 const RegInlineCache* cache,
                                 bool lend_window,
                                 FrameResult* result) {
    if(cache == NULL || cache->kind != REG_IC_KIND_CALL || cache->argc != argc || kwargc != 0)
        return false;

    switch(cache->variant) {
        case REG_CALL_CACHE_NATIVE: {
            if(callbase->type != tp_nativefunc || (uintptr_t)callbase->_cfunc != cache->guard0)
                return false;
            bool self_is_nil = py_isnil(callbase + 1);
            py_Ref argv = callbase + 1 + (int)self_is_nil;
            int effective_argc = (int)argc + (self_is_nil ? 0 : 1);
            self->curr_function = callbase;
            bool ok = py_callcfunc(callbase->_cfunc, effective_argc, argv);
            *result = ok ? RES_RETURN : RES_ERROR;
            return true;
        }
        case REG_CALL_CACHE_PY_SIMPLE:
        case REG_CALL_CACHE_DECL_CFUNC_SIMPLE: {
            if(callbase->type != tp_function || (uintptr_t)callbase->_obj != cache->guard0)
                return false;
            Function* fn = py_touserdata(callbase);
            if((uintptr_t)fn->decl != cache->guard1 || fn->decl->type != FuncType_SIMPLE)
                return false;
            if((cache->variant != REG_CALL_CACHE_DECL_CFUNC_SIMPLE) != (fn->cfunc == NULL)) return false;
            if((cache->flags & REG_CALL_FLAG_RETURN) &&
               fn->decl->regcode_state == REGCODE_READY && fn->decl->regcode->trivial_return != 0 &&
               !reg_slow_checks(self) &&
               self->recursion_depth + 1 < self->max_recursion_depth &&
               frame_limit + 2 + fn->decl->regcode->nregs <= self->stack.end) {
                bool nil_self = py_isnil(callbase + 1);
                if((int)argc + !nil_self != fn->decl->args.length) return false;
                RegBytecode inst = fn->decl->regcode->trivial_return;
                if(RBC_OP(inst) == RBC_RETURN && RBC_A(inst) >= fn->decl->args.length)
                    return false;
                /* CALL's GC safepoint ran before this guard. Nothing in these
                 * bodies can observe a frame; tracing/limits use the normal path. */
                switch(RBC_OP(inst)) {
                    case RBC_RETURN:
                        self->last_retval = callbase[1 + nil_self + RBC_A(inst)];
                        break;
                    case RBC_RETURN_NONE:
                    case RBC_LOAD_NONE: py_newnone(&self->last_retval); break;
                    case RBC_LOAD_CONST:
                        self->last_retval = c11__getitem(py_TValue, &fn->decl->code.consts, RBC_BX(inst));
                        break;
                    case RBC_LOAD_BOOL: py_newbool(&self->last_retval, RBC_B(inst) != 0); break;
                    case RBC_LOAD_I16: py_newint(&self->last_retval, RBC_SBX(inst)); break;
                    case RBC_LOAD_ELLIPSIS: py_newellipsis(&self->last_retval); break;
                    default: c11__unreachable();
                }
                *result = RES_RETURN;
                return true;
            }
            return reg_call_simple_prepare(self, frame_limit, callbase, argc, fn, lend_window, result);
        }
        case REG_CALL_CACHE_CONSTRUCT:
            if(callbase->type != tp_type || (uintptr_t)callbase->_obj != cache->guard0 ||
               self->type_version != cache->version0 || !py_isnil(callbase + 1))
                return false;
            return reg_call_construct(self, frame_limit, callbase, argc, cache, result);
        case REG_CALL_CACHE_NATIVE_TYPE: {
            /* VM__vectorcall() on such a type: __new__(cls, *args) and no __init__. */
            if(callbase->type != tp_type || (uintptr_t)callbase->_obj != cache->guard0 ||
               self->type_version != cache->version0 || !py_isnil(callbase + 1))
                return false;
            callbase[1] = callbase[0];
            self->curr_function = callbase;
            py_CFunction new_fn = (py_CFunction)cache->guard1;
            bool ok = py_callcfunc(new_fn, (int)argc + 1, callbase + 1);
            *result = ok ? RES_RETURN : RES_ERROR;
            return true;
        }
        default: return false;
    }
}

static RegOpcode reg_iterator_specialization(py_Type type) {
    switch(type) {
        case tp_generator: return RBC_FOR_GENERATOR;
        case tp_array2d_like_iterator: return RBC_FOR_ARRAY2D;
        case tp_list_iterator: return RBC_FOR_LIST;
        case tp_tuple_iterator: return RBC_FOR_TUPLE;
        case tp_dict_iterator: return RBC_FOR_DICT;
        case tp_range_iterator: return RBC_FOR_RANGE;
        case tp_str_iterator: return RBC_FOR_STR;
        default: return RBC_NOP;
    }
}

static int reg_specialized_next(RegOpcode op, py_Ref iterator) {
    switch(op) {
        case RBC_FOR_UNPACK:
            return reg_specialized_next(reg_iterator_specialization(iterator->type), iterator);
        case RBC_FOR_GENERATOR:
            if(iterator->type != tp_generator) return -2;
            return generator__iternext(iterator);
        case RBC_FOR_ARRAY2D:
            if(iterator->type != tp_array2d_like_iterator) return -2;
            return array2d_like_iterator__iternext(iterator);
        case RBC_FOR_LIST:
            if(iterator->type != tp_list_iterator) return -2;
            return list_iterator__iternext(iterator);
        case RBC_FOR_TUPLE:
            if(iterator->type != tp_tuple_iterator) return -2;
            return tuple_iterator__iternext(iterator);
        case RBC_FOR_DICT:
        case RBC_FOR_DICT_UNPACK:
            if(iterator->type != tp_dict_iterator) return -2;
            return dict_items__iternext(iterator);
        case RBC_FOR_RANGE:
            if(iterator->type != tp_range_iterator) return -2;
            return range_iterator__iternext(iterator);
        case RBC_FOR_STR:
            if(iterator->type != tp_str_iterator) return -2;
            return str_iterator__iternext(iterator);
        default: return -2;
    }
}

/* TINYPY_REGVM_DUMP=1 prints every function's register bytecode once lowered. */
static TINYPY_REGVM_COLD void reg_dump_code(const FuncDecl* decl, const RegCode* code) {
    static int enabled = -1;
    if(enabled < 0) {
        const char* value = getenv("TINYPY_REGVM_DUMP");
        enabled = value != NULL && value[0] != '\0' && strcmp(value, "0") != 0;
    }
    if(!enabled) return;
    fprintf(stderr, "[TinyPy RegVM] %s: nregs=%d nlocals=%d length=%d\n", decl->code.name->data,
            code->nregs, decl->code.nlocals, code->code.length);
    for(int pc = 0; pc < code->code.length; pc++) {
        const RegBytecode word = c11__getitem(RegBytecode, &code->code, pc);
        fprintf(stderr, "    %4d  %-20s A=%-3u B=%-3u C=%-3u sBx=%d\n", pc,
                RegOpcode__name(RBC_OP(word)), RBC_A(word), RBC_B(word), RBC_C(word),
                RBC_SBX(word));
    }
}

void RegVM__try_parser_code(FuncDecl* decl, const PyHirParser* seed) {
    if(!decl || !seed || decl->regcode_state != REGCODE_UNBUILT ||
       seed->ops.length > TINYPY_HIR_DIRECT_MAX_OPS) return;
    RegCode* code = RegCode__new();
    if(!code) return;
    RegLowerError error;
    if(!RegCode__lower_parser_function(code, decl, seed, &error)) {
        RegCode__delete(code);
        return;
    }
    decl->regcode = code;
    decl->regcode_state = REGCODE_READY;
#if TINYPY_HIR_PARSER_DIAGNOSTICS
    fprintf(stderr, "[TinyPy parser SSA] %s: %d operations, %u registers\n",
            decl->code.name->data, seed->ops.length, (unsigned)code->nregs);
#endif
    reg_dump_code(decl, code);
}

RegCode* RegVM__ensure_code(FuncDecl* decl) {
    if(decl == NULL) return NULL;
    if(decl->regcode_state == REGCODE_READY) return decl->regcode;
    if(decl->regcode_state == REGCODE_UNSUPPORTED) return NULL;

    RegCode* code = RegCode__new();
    if(code == NULL) {
        decl->regcode_state = REGCODE_UNSUPPORTED;
        return NULL;
    }

    RegLowerError error;
    if(!RegCode__lower_function(code, decl, &error)) {
        RegCode__delete(code);
        decl->regcode = NULL;
        decl->regcode_state = REGCODE_UNSUPPORTED;
        return NULL;
    }

    decl->regcode = code;
    decl->regcode_state = REGCODE_READY;
    reg_dump_code(decl, code);
    return code;
}

RegCode* RegVM__ensure_exec_code(CodeObject* co) {
    if(co->exec_regcode != NULL) return co->exec_regcode;
    RegCode* code = RegCode__new();
    if(code == NULL) return NULL;
    RegLowerError error;
    if(!RegCode__lower(code, co, &error)) {
        RegCode__delete(code);
        return NULL;
    }
    co->exec_regcode = code;
    return code;
}

int RegVM__frame_slots(FuncDecl* decl) {
    /* An unlowerable body still gets its locals; running it raises. */
    RegCode* code = RegVM__ensure_code(decl);
    return code ? code->nregs : decl->code.nlocals;
}

bool RegVM__can_run_frame(py_Frame* frame, RegCode** out_code) {
    if(frame == NULL || frame->p0 == NULL) return false;
    RegCode* code;
    if(frame->is_locals_special) {
        /* Module, class-body or exec/eval code: registers start at p0. */
        code = RegVM__ensure_exec_code((CodeObject*)frame->co);
    } else {
        if(frame->p0->type != tp_function) return false;
        Function* fn = py_touserdata(frame->p0);
        if(fn->cfunc != NULL || &fn->decl->code != frame->co) return false;
        code = RegVM__ensure_code(fn->decl);
    }
    if(code == NULL) return false;
    if(out_code) *out_code = code;
    return true;
}

/*
 * The top frame's code cannot be lowered (exhausted register space or invalid
 * bytecode). Lower it again to report why, raise, and unwind the frame.
 */
static TINYPY_REGVM_COLD FrameResult reg_cannot_run(VM* self, py_Frame* frame) {
    RegLowerError error;
    error.message[0] = '\0';
    error.bytecode_ip = -1;
    RegCode* code = RegCode__new();
    if(code != NULL) {
        if(frame->is_locals_special) {
            (void)RegCode__lower(code, frame->co, &error);
        } else if(frame->p0 != NULL && frame->p0->type == tp_function) {
            (void)RegCode__lower_function(code, ((Function*)py_touserdata(frame->p0))->decl, &error);
        }
        RegCode__delete(code);
    }
    py_exception(tp_RuntimeError,
                 "cannot execute '%s': %s",
                 frame->co->name->data,
                 error.message[0] ? error.message : "register lowering failed");
    /* Point the traceback at the offending statement when the lowering knows it. */
    int32_t ip = error.bytecode_ip >= 0 && error.bytecode_ip < PyHirSource__count(frame->co)
                     ? error.bytecode_ip
                     : -1;
    return RegVM__slow_error(self, frame, ip);
}

static bool reg_apply_jit_exit(VM* self,
                               py_Frame* frame,
                               RegCode* code,
                               const RegJitExit* exit,
                               int32_t* pc,
                               FrameResult* result) {
    switch(exit->kind) {
        case REG_JIT_EXIT_RESUME:
            if(exit->resume_pc < 0 || exit->resume_pc >= code->code.length) {
                py_exception(tp_RuntimeError, "JIT returned invalid resume pc");
                *result = RegVM__slow_error(self, frame, frame->ip);
                return true;
            }
            *pc = exit->resume_pc;
            return false;
        case REG_JIT_EXIT_RETURN:
            VM__pop_frame(self);
            *result = RES_RETURN;
            return true;
        case REG_JIT_EXIT_ERROR:
            *result = RegVM__slow_error(self, frame, frame->ip);
            return true;
        case REG_JIT_EXIT_YIELD:
            *result = RES_YIELD;
            return true;
        default: c11__unreachable();
    }
}

static bool reg_handle_backedge(VM* self,
                                py_Frame* frame,
                                FuncDecl* decl,
                                RegCode* code,
                                int32_t from_pc,
                                int32_t target_pc,
                                int32_t* pc,
                                FrameResult* result) {
    if(self->regjit_hooks == NULL || target_pc >= from_pc) return false;

    /* Fast path: a loop whose native entry was disabled costs one load. */
    const RegRuntimeSite* branch = c11__at(RegRuntimeSite, &code->runtime_sites, from_pc);
    if(branch->loop_index != REG_PROFILE_NONE &&
       branch->loop_index < (uint32_t)code->loop_profiles.length &&
       c11__at(RegLoopProfile, &code->loop_profiles, branch->loop_index)->state == REG_JIT_DISABLED)
        return false;

    int32_t source_ip = target_pc < code->source_ip.length
                            ? c11__getitem(int32_t, &code->source_ip, target_pc)
                            : -1;
    RegLoopProfile* loop = RegProfile__loop_backedge(
        code, from_pc, target_pc, source_ip);
    if(loop == NULL) return false;

    if(loop->state == REG_JIT_COLD && loop->hotness >= TINYPY_JIT_LOOP_THRESHOLD) {
        (void)RegJit__request_loop(self, decl, code, loop);
    }

    if(loop->state == REG_JIT_COMPILED) {
        RegJitExit exit;
        frame->ip = source_ip;
        if(RegJit__enter_loop(self, frame, code, target_pc, &exit)) {
            return reg_apply_jit_exit(self, frame, code, &exit, pc, result);
        }
    }
    return false;
}

static bool reg_binary(VM* self,
                       py_Frame* frame,
                       int32_t source_ip,
                       RegOpcode op,
                       py_Ref out,
                       py_Ref lhs,
                       py_Ref rhs) {
    if(TINYPY_CEVAL_LIKELY(lhs->type == tp_int && rhs->type == tp_int)) {
        py_i64 a = lhs->_i64;
        py_i64 b = rhs->_i64;
        switch(op) {
            case RBC_ADD: py_newint(out, a + b); return true;
            case RBC_SUB: py_newint(out, a - b); return true;
            case RBC_MUL: py_newint(out, a * b); return true;
            case RBC_FLOORDIV:
                if(b != 0) {
                    py_newint(out, tinypy_int_floordiv(a, b));
                    return true;
                }
                break;
            case RBC_MOD:
                if(b != 0) {
                    py_newint(out, tinypy_int_mod(a, b));
                    return true;
                }
                break;
            case RBC_LSHIFT: py_newint(out, a << b); return true;
            case RBC_RSHIFT: py_newint(out, a >> b); return true;
            case RBC_BITAND: py_newint(out, a & b); return true;
            case RBC_BITOR: py_newint(out, a | b); return true;
            case RBC_BITXOR: py_newint(out, a ^ b); return true;
            case RBC_CMP_LT: py_newbool(out, a < b); return true;
            case RBC_CMP_LE: py_newbool(out, a <= b); return true;
            case RBC_CMP_EQ: py_newbool(out, a == b); return true;
            case RBC_CMP_NE: py_newbool(out, a != b); return true;
            case RBC_CMP_GT: py_newbool(out, a > b); return true;
            case RBC_CMP_GE: py_newbool(out, a >= b); return true;
            default: break;
        }
    }

    if((op == RBC_ADD || op == RBC_SUB || op == RBC_MUL || op == RBC_TRUEDIV ||
        (op >= RBC_CMP_LT && op <= RBC_CMP_GE)) &&
       reg_isnum(lhs) && reg_isnum(rhs)) {
        py_f64 a = reg_tof64(lhs);
        py_f64 b = reg_tof64(rhs);
        switch(op) {
            case RBC_ADD: py_newfloat(out, a + b); return true;
            case RBC_SUB: py_newfloat(out, a - b); return true;
            case RBC_MUL: py_newfloat(out, a * b); return true;
            case RBC_TRUEDIV:
                if(b == 0.0) break; /* Preserve the ordinary exception and source location. */
                py_newfloat(out, a / b);
                return true;
            case RBC_CMP_LT: py_newbool(out, a < b); return true;
            case RBC_CMP_LE: py_newbool(out, a <= b); return true;
            case RBC_CMP_EQ: py_newbool(out, a == b); return true;
            case RBC_CMP_NE: py_newbool(out, a != b); return true;
            case RBC_CMP_GT: py_newbool(out, a > b); return true;
            case RBC_CMP_GE: py_newbool(out, a >= b); return true;
            default: c11__unreachable();
        }
    }

    (void)self;
    frame->ip = source_ip;
    return RegVM__slow_binary(op, out, lhs, rhs);
}

static FrameResult reg_run(VM* self, RegCode* rc, int32_t start_pc, RegResume* resume);

FrameResult RegVM__resume_frame(VM* self, RegCode* code, int32_t pc) {
    return reg_run(self, code, pc, NULL);
}

FrameResult RegVM__resume_generator(VM* self, RegResume* resume) {
    RegCode* code;
    if(!RegVM__can_run_frame(self->top_frame, &code)) return reg_cannot_run(self, self->top_frame);
    c11__rtassert(resume->pc >= 0 && resume->pc < code->code.length);
    return reg_run(self, code, resume->pc, resume);
}

/*
 * Direct native entry for a freshly pushed frame whose body is JIT-compiled:
 * skips the interpreter's setup entirely when native code runs to completion.
 * Returns false (nothing done) when the interpreter must handle the entry.
 */
static TINYPY_REGVM_NOINLINE bool reg_enter_native(VM* self, py_Frame* frame, RegCode* rc,
                                               FrameResult* result) {
    py_TValue* frame_limit = frame->locals + rc->nregs;
    if(self->recursion_depth >= self->max_recursion_depth || frame_limit > self->stack.end)
        return false; /* reg_run() raises the precise error */
    self->stack.sp = frame_limit;
    frame->ip = c11__getitem(int32_t, &rc->source_ip, 0);
    RegJitExit exit;
    if(!RegJit__enter_function(self, frame, rc, &exit)) return false;
    switch(exit.kind) {
        case REG_JIT_EXIT_RETURN:
            VM__pop_frame(self);
            *result = RES_RETURN;
            return true;
        case REG_JIT_EXIT_ERROR:
            *result = RegVM__slow_error(self, frame, frame->ip);
            return true;
        case REG_JIT_EXIT_YIELD:
            *result = RES_YIELD;
            return true;
        case REG_JIT_EXIT_RESUME:
            if(exit.resume_pc < 0 || exit.resume_pc >= rc->code.length) {
                py_exception(tp_RuntimeError, "JIT returned invalid resume pc");
                *result = RegVM__slow_error(self, frame, frame->ip);
                return true;
            }
            *result = reg_run(self, rc, exit.resume_pc, NULL);
            return true;
        default: c11__unreachable();
    }
}

/*
 * A PY_SIMPLE call cache has just pushed a plain function frame, which already
 * satisfies RegVM__can_run_frame() once its body is lowered: skip re-validating,
 * and enter compiled bodies natively without the interpreter's setup.
 */
static TINYPY_INLINE FrameResult reg_run_callee(VM* self, const FuncDecl* decl) {
    py_Frame* frame = self->top_frame;
    if(TINYPY_REGVM_LIKELY(decl->regcode_state == REGCODE_READY)) {
        RegCode* rc = decl->regcode;
        FrameResult result;
        if(rc->function_jit_state == (uint8_t)REG_JIT_COMPILED && !reg_slow_checks(self) &&
           reg_enter_native(self, frame, rc, &result))
            return result;
        return reg_run(self, rc, -1, NULL);
    }
    return VM__run_top_frame(self);
}

/*
 * CALL / CALL_IC A, B (argc), C (kwargc): R[A] = R[A](...). Shared by the
 * interpreter handler (inlined) and native code (reg_jit_call), so both
 * engines run one implementation. The caller has synced frame->ip. Returns
 * false with an exception set.
 */
static TINYPY_INLINE bool reg_exec_call(VM* self, RegCode* rc, py_TValue* R, py_TValue* frame_limit,
                                    int32_t here, RegOpcode op, unsigned A, unsigned B, unsigned C,
                                    bool profile_enabled, bool interpreted) {
    /* Match the legacy CALL safepoint; the register window is rooted. */
    if(TINYPY_REGVM_UNLIKELY(self->heap.gc_enabled &&
                        self->heap.gc_counter >= self->heap.gc_threshold)) {
        ManagedHeap__collect_hint(&self->heap);
    }
    RegRuntimeSite* site = reg_runtime_site(rc, here);
    if(profile_enabled) RegProfile__record_call(rc, here, reg_call_identity(&R[A]));

    if(op == RBC_CALL_IC) {
        FrameResult cached_result;
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(reg_call_cache_apply(self, frame_limit, &R[A], (uint8_t)B, (uint8_t)C, cache,
                                interpreted && rc->inplace_calls != NULL &&
                                    rc->inplace_calls[c11__getitem(int32_t, &rc->source_ip, here)],
                                &cached_result)) {
            if(profile_enabled) RegProfile__record_ic_hit(rc, here);
            self->stack.sp = frame_limit;
            if(cached_result == RES_ERROR) return false;
            c11__rtassert(cached_result == RES_RETURN);
            R[A] = self->last_retval;
            site->misses = 0;
            return true;
        }

        if(profile_enabled) RegProfile__record_ic_miss(rc, here);
        bool dequickened = reg_specialization_miss(rc, here, RBC_CALL);
        if(!dequickened && cache != NULL) {
            (void)reg_call_cache_fill(&R[A], (uint8_t)B, (uint8_t)C, cache);
        }
    } else if(site->misses != UINT8_MAX) {
        /* misses == UINT8_MAX: a fill failed once, the call shape is not cacheable. */
        uintptr_t call_identity = reg_call_identity(&R[A]);
        if(reg_observe(site, (uint32_t)(call_identity ^ (call_identity >> 32)))) {
            RegInlineCache* cache = reg_cache_alloc(rc, site, REG_IC_KIND_CALL);
            if(cache != NULL && reg_call_cache_fill(&R[A], (uint8_t)B, (uint8_t)C, cache)) {
                reg_mark_quickened(rc, here, RBC_CALL_IC);
            } else {
                site->misses = UINT8_MAX;
            }
        }
    }

    uint16_t window = (uint16_t)(2u + B + C * 2u);
    if(frame_limit + window > self->stack.end) {
        py_exception(tp_RecursionError, "value stack overflow");
        return false;
    }
    self->stack.sp = frame_limit;
    memcpy(self->stack.sp, &R[A], (size_t)window * sizeof(py_TValue));
    self->stack.sp += window;

    FrameResult res = VM__vectorcall(self, (uint16_t)B, (uint16_t)C);
    self->stack.sp = frame_limit;
    if(res == RES_ERROR) return false;
    c11__rtassert(res == RES_RETURN);
    R[A] = self->last_retval;
    return true;
}

/* `**kwargs` expansion: one (name, value) pair per string key. */
static bool reg_unpack_kwargs(py_Ref key, py_Ref val, void* ctx) {
    py_TValue** p = ctx;
    if(!py_isstr(key)) return TypeError("keywords must be strings, not '%t'", key->type);
    py_newint(*p, (uintptr_t)py_namev(py_tosv(key)));
    (*p)[1] = *val;
    (*p) += 2;
    return true;
}

/*
 * CALL_VARGS A, B (argc), C (kwargc): like CALL, but positional slots may hold
 * `*x` and keyword values `**x` star wrappers. The expanded call is built
 * directly on the value stack above the frame, so the number of expanded
 * arguments is bounded only by the stack.
 */
static TINYPY_REGVM_NOINLINE bool reg_exec_call_vargs(VM* self, py_TValue* R, py_TValue* frame_limit,
                                                  unsigned A, unsigned B, unsigned C) {
    if(self->heap.gc_enabled && self->heap.gc_counter >= self->heap.gc_threshold)
        ManagedHeap__collect_hint(&self->heap);
    const py_TValue* src = &R[A];
    py_TValue* out = frame_limit;
    py_TValue* const end = self->stack.end;
    int argc = 0, kwargc = 0;
    if(out + 2 > end) goto overflow;
    *out++ = src[0];
    *out++ = src[1];
    /* Nothing below allocates GC objects until the stack pointer covers `out`. */
    for(unsigned i = 0; i < B; i++) {
        const py_TValue* v = &src[2 + i];
        if(v->type != tp_star_wrapper) {
            if(out >= end) goto overflow;
            *out++ = *v;
            argc++;
            continue;
        }
        py_Ref args = py_getslot((py_Ref)v, 0);
        py_TValue* p;
        int length = tinypy_arrayview(args, &p);
        if(length == -1) return TypeError("*args must be a list or tuple, got '%t'", args->type);
        if(out + length > end) goto overflow;
        memcpy(out, p, (size_t)length * sizeof(py_TValue));
        out += length;
        argc += length;
    }
    for(unsigned j = 0; j < C; j++) {
        const py_TValue* kv = &src[2 + B + 2 * j];
        if(kv[1].type != tp_star_wrapper) {
            if(out + 2 > end) goto overflow;
            out[0] = kv[0];
            out[1] = kv[1];
            out += 2;
            kwargc++;
            continue;
        }
        py_Ref kwargs = py_getslot((py_Ref)&kv[1], 0);
        if(kwargs->type != tp_dict)
            return TypeError("**kwargs must be a dict, got '%t'", kwargs->type);
        int length = py_dict_len(kwargs);
        if(out + 2 * length > end) goto overflow;
        if(!py_dict_apply(kwargs, reg_unpack_kwargs, &out)) return false;
        kwargc += length;
    }
    if(argc > UINT16_MAX || kwargc > UINT16_MAX) return TypeError("too many arguments in call");
    self->stack.sp = out;
    FrameResult res = VM__vectorcall(self, (uint16_t)argc, (uint16_t)kwargc);
    self->stack.sp = frame_limit;
    if(res == RES_ERROR) return false;
    R[A] = self->last_retval;
    return true;

overflow:
    py_exception(tp_RecursionError, "value stack overflow");
    return false;
}

/* WITH_ENTER / WITH_EXIT: manager.__enter__() / manager.__exit__(), result in py_retval(). */
static TINYPY_REGVM_NOINLINE bool reg_with_call(VM* self, py_TValue* frame_limit, py_Ref manager,
                                            py_Name name) {
    self->stack.sp = frame_limit;
    py_push(manager);
    if(!py_pushmethod(name)) {
        self->stack.sp = frame_limit;
        return TypeError("'%t' object does not support the context manager protocol",
                         manager->type);
    }
    bool ok = py_vectorcall(0, 0);
    self->stack.sp = frame_limit;
    return ok;
}

/* Record this frame in the in-flight exception's traceback at `source_ip`. */
static TINYPY_REGVM_COLD void reg_push_traceback(VM* self, py_Frame* frame, int32_t source_ip) {
    frame->ip = source_ip;
    assert(!py_isnil(&self->unhandled_exc));
    py_BaseException__stpush(frame,
                             &self->unhandled_exc,
                             frame->co->src,
                             Frame__lineno(frame),
                             !frame->is_locals_special ? frame->co->name->data : NULL);
}

/*
 * Per-instruction work while tracing or under a watchdog: line events and the
 * timeout. Returns false with TimeoutError set.
 */
static TINYPY_REGVM_COLD bool reg_slow_step(VM* self, py_Frame* frame, int32_t source_ip) {
    /* Synthetic, non-throwing HIR scalar moves have no source event. */
    if(source_ip == -1) return true;
    frame->ip = source_ip;
    if(self->trace_info.func) {
        PyHirSourceOp source;
        bool is_virtual = PyHirSource__get(frame->co, source_ip, &source) &&
                          source.opcode == OP_RETURN_VALUE && source.immediate == BC_RETURN_VIRTUAL;
        if(!is_virtual) {
            SourceLocation loc = Frame__source_location(frame);
            SourceLocation prev_loc = self->trace_info.prev_loc;
            if(loc.lineno != prev_loc.lineno || loc.src != prev_loc.src) {
                if(prev_loc.src) TINYPY_DECREF(prev_loc.src);
                TINYPY_INCREF(loc.src);
                self->trace_info.prev_loc = loc;
                self->trace_info.func(frame, TRACE_EVENT_LINE);
            }
        }
    }
#if TINYPY_ENABLE_WATCHDOG
    if(self->watchdog_info.max_reset_time > 0) {
        if(py_debugger_status() == 0 && clock() > self->watchdog_info.max_reset_time) {
            self->watchdog_info.max_reset_time = 0;
            return TimeoutError("watchdog timeout");
        }
    }
#endif
    return true;
}

/* Replay removed scalar assignments only while executing the checked path.
 * Normal dispatch and JIT never consult this table. The verifier guarantees
 * the original literal and destination are still available in the source. */
static TINYPY_REGVM_COLD bool reg_replay_stores(VM* self, py_Frame* frame, const RegCode* rc,
                                           py_TValue* regs, int32_t pc) {
    if(!rc->trace_stores || !self->trace_info.func) return true;
    uint32_t i=RegCode__trace_store_begin(rc,pc);
    for(;i<rc->trace_stores->count && rc->trace_stores->entries[i].pc==pc;++i) {
        int32_t ip=rc->trace_stores->entries[i].literal_ip;
        if(!reg_slow_step(self,frame,ip)) return false;
        PyHirSourceHeader h=PyHirSource__header(frame->co,ip);
        py_TValue* dst=&regs[PyHirSource__header(frame->co,ip+1).immediate];
        switch((Opcode)h.opcode) {
            case OP_LOAD_SMALL_INT: py_newint(dst,(int16_t)h.immediate); break;
            case OP_LOAD_TRUE: py_newbool(dst,true); break;
            case OP_LOAD_FALSE: py_newbool(dst,false); break;
            case OP_LOAD_NONE: py_newnone(dst); break;
            case OP_LOAD_CONST: *dst=c11__getitem(py_TValue,&frame->co->consts,h.immediate); break;
            default: c11__unreachable();
        }
    }
    return true;
}

enum { REG_SLOW_FAIL = 0, REG_SLOW_RUN = 1, REG_SLOW_DONE = 2 };

/* Prelude of one slow-mode (traced/watchdog/opstats) dispatch. Returns
 * REG_SLOW_RUN to execute code[here] normally, REG_SLOW_DONE when the
 * instruction was fully executed here, REG_SLOW_FAIL with an exception set.
 *
 * HIR local truth specialization (LOAD_BOOL with C = local + 1) is valid only
 * while the frame has not been externally edited; a trace callback can even
 * reset the line state and re-enter on the same source line. The fast
 * dispatch treats it as an ordinary constant; slow execution re-evaluates
 * exactly the original NOT against the current local. */
static TINYPY_REGVM_COLD int reg_slow_prelude(VM* self, py_Frame* frame, const RegCode* rc,
                                          py_TValue* regs, int32_t here) {
    const RegBytecode inst = ((const RegBytecode*)rc->code.data)[here];
    const int32_t source = ((const int32_t*)rc->source_ip.data)[here];
    if(tinypy_regvm_opstats) reg_opstats_count(RBC_OP(inst));
    if(!reg_replay_stores(self, frame, rc, regs, here)) return REG_SLOW_FAIL;
    if(!reg_slow_step(self, frame, source)) return REG_SLOW_FAIL;
    if(RBC_OP(inst) != RBC_LOAD_BOOL || RBC_C(inst) == 0) return REG_SLOW_RUN;
    frame->ip = source;
    const int value = tinypy_ceval_bool(&regs[RBC_C(inst) - 1u]);
    if(value < 0) return REG_SLOW_FAIL;
    py_newbool(&regs[RBC_A(inst)], !value);
    return REG_SLOW_DONE;
}

/* LOAD_NAME: dynamic frame locals (dict or another frame's proxy), globals, builtins. */
static TINYPY_REGVM_COLD bool reg_load_name(VM* self, py_Frame* frame, py_Name name, py_Ref out) {
    switch(frame->locals->type) {
        case tp_locals: {
            py_Frame* noproxy = frame->locals->_ptr;
            py_Ref slot = Frame__getlocal_noproxy(noproxy, name);
            if(slot == NULL) break;
            if(py_isnil(slot)) return UnboundLocalError(name);
            *out = *slot;
            return true;
        }
        case tp_dict: {
            int res = py_dict_getitem(frame->locals, py_name2ref(name));
            if(res == 1) {
                *out = self->last_retval;
                return true;
            }
            if(res == -1) return false;
            break;
        }
        case tp_nil: break;
        default: c11__unreachable();
    }
    int res = Frame__getglobal(frame, name);
    if(res == 1) {
        *out = self->last_retval;
        return true;
    }
    if(res == -1) return false;
    py_Ref tmp = py_getdict(self->builtins, name);
    if(tmp != NULL) {
        *out = *tmp;
        return true;
    }
    return NameError(name);
}

static TINYPY_REGVM_COLD bool reg_store_name(py_Frame* frame, py_Name name, py_Ref value) {
    switch(frame->locals->type) {
        case tp_locals: {
            py_Frame* noproxy = frame->locals->_ptr;
            py_Ref slot = Frame__getlocal_noproxy(noproxy, name);
            if(slot == NULL) return UnboundLocalError(name);
            *slot = *value;
            return true;
        }
        case tp_dict: return py_dict_setitem(frame->locals, py_name2ref(name), value);
        case tp_nil: return Frame__setglobal(frame, name, value);
        default: c11__unreachable();
    }
}

static TINYPY_REGVM_COLD bool reg_delete_name(py_Frame* frame, py_Name name) {
    switch(frame->locals->type) {
        case tp_locals: {
            py_Frame* noproxy = frame->locals->_ptr;
            py_Ref slot = Frame__getlocal_noproxy(noproxy, name);
            if(slot == NULL || py_isnil(slot)) return UnboundLocalError(name);
            py_newnil(slot);
            return true;
        }
        case tp_dict: {
            int res = py_dict_delitem(frame->locals, py_name2ref(name));
            if(res == 1) return true;
            if(res == 0) UnboundLocalError(name);
            return false;
        }
        case tp_nil: {
            int res = Frame__delglobal(frame, name);
            if(res == 1) return true;
            if(res == 0) NameError(name);
            return false;
        }
        default: c11__unreachable();
    }
}

/* LOAD_CLASS_GLOBAL: the class being defined, then globals, then builtins. */
static TINYPY_REGVM_COLD bool reg_load_class_global(VM* self, py_Frame* frame, py_Name name,
                                                py_Ref out) {
    if(self->curr_class) {
        py_Ref tmp = py_getdict(self->curr_class, name);
        if(tmp) {
            *out = *tmp;
            return true;
        }
    }
    int res = Frame__getglobal(frame, name);
    if(res == 1) {
        *out = self->last_retval;
        return true;
    }
    if(res == -1) return false;
    py_Ref tmp = py_getdict(self->builtins, name);
    if(tmp) {
        *out = *tmp;
        return true;
    }
    return NameError(name);
}

static TINYPY_REGVM_COLD bool reg_import_path(VM* self, py_Ref path_object, py_Ref out) {
    const char* path = py_tostr(path_object);
    int res = py_import(path);
    if(res == -1) return false;
    if(res == 0) return ImportError("No module named '%s'", path);
    *out = self->last_retval;
    return true;
}

/* from <module> import * */
static TINYPY_REGVM_COLD bool reg_import_star(py_Frame* frame, py_Ref module) {
    NameDict* dict = PyObject__dict(module->_obj);
    py_ItemRef all = NameDict__try_get(dict, __all__);
    if(all) {
        py_TValue* p;
        int length = tinypy_arrayview(all, &p);
        if(length == -1)
            return TypeError("'__all__' must be a list or tuple, got '%t'", all->type);
        for(int i = 0; i < length; i++) {
            py_Name name = py_namev(py_tosv(p + i));
            py_ItemRef value = NameDict__try_get(dict, name);
            if(value == NULL) return ImportError("cannot import name '%n'", name);
            if(!Frame__setglobal(frame, name, value)) return false;
        }
        return true;
    }
    for(int i = 0; i < dict->capacity; i++) {
        NameDict_KV* kv = &dict->items[i];
        if(kv->key == NULL) continue;
        c11_sv name = py_name2sv(kv->key);
        if(name.size == 0 || name.data[0] == '_') continue;
        if(!Frame__setglobal(frame, kv->key, &kv->value)) return false;
    }
    return true;
}

/* BEGIN_CLASS: R[A] holds the base (or None) and becomes the new class. */
static TINYPY_REGVM_COLD bool reg_begin_class(VM* self, py_Frame* frame, py_Name name, py_Ref slot) {
    py_Type base;
    if(py_isnone(slot)) {
        base = tp_object;
    } else {
        if(!py_checktype(slot, tp_type)) return false;
        base = py_totype(slot);
    }
    py_TypeInfo* base_ti = tinypy_typeinfo(base);
    if(base_ti->is_final) return TypeError("type '%t' is not an acceptable base type", base);
    py_Type type = tinypy_newtypewithmode(name,
                                      base,
                                      frame->module,
                                      NULL,
                                      base_ti->is_python,
                                      false,
                                      frame->co->src->mode);
    *slot = *py_tpobject(type);
    self->curr_class = slot;
    return true;
}

/* END_CLASS: bind the (possibly decorated) class and finish it. */
static TINYPY_REGVM_COLD bool reg_end_class(VM* self, py_Frame* frame, py_Name name, py_Ref value) {
    if(!Frame__setglobal(frame, name, value)) return false;
    if(py_istype(value, tp_type)) {
        py_TypeInfo* ti = py_touserdata(value);
        if(ti->base != tp_object) {
            py_TypeInfo* base_ti = ti->base_ti;
            if(base_ti->on_end_subclass) base_ti->on_end_subclass(ti);
        }
        py_TValue* slot_eq = py_getdict(&ti->self, __eq__);
        py_TValue* slot_ne = py_getdict(&ti->self, __ne__);
        if(slot_eq && !slot_ne)
            return TypeError("'%n' implements '__eq__' but not '__ne__'", ti->name);
    }
    self->curr_class = NULL;
    return true;
}

static TINYPY_REGVM_COLD bool reg_add_class_annotation(VM* self, py_Name name, py_Ref hint) {
    c11__rtassert(self->curr_class != NULL);
    py_TypeInfo* ti = py_touserdata(self->curr_class);
    if(py_isnil(&ti->annotations)) py_newdict(&ti->annotations);
    return py_dict_setitem_by_str(&ti->annotations, py_name2str(name), hint);
}

/* BUILD_SET: set() then .add() each item, all on the value stack above the frame. */
static TINYPY_REGVM_COLD bool reg_build_set(VM* self, py_TValue* frame_limit, py_Ref out,
                                        py_Ref begin, int count) {
    self->stack.sp = frame_limit;
    py_Ref set_type = py_getdict(self->builtins, py_name("set"));
    assert(set_type != NULL);
    py_push(set_type);
    py_pushnil();
    if(!py_vectorcall(0, 0)) goto fail;
    py_push(py_retval());  // the set, rooted
    py_Name id_add = py_name("add");
    for(int i = 0; i < count; i++) {
        py_push(py_peek(-1));
        if(!py_pushmethod(id_add)) c11__abort("BUILD_SET: failed to load method 'add'");
        py_push(begin + i);
        if(!py_vectorcall(1, 0)) goto fail;
    }
    *out = *py_peek(-1);
    self->stack.sp = frame_limit;
    return true;
fail:
    self->stack.sp = frame_limit;
    return false;
}

static TINYPY_REGVM_COLD bool reg_set_add(VM* self, py_TValue* frame_limit, py_Ref set, py_Ref value) {
    self->stack.sp = frame_limit;
    py_push(set);
    if(!py_pushmethod(py_name("add"))) c11__abort("SET_ADD: failed to load method 'add'");
    py_push(value);
    bool ok = py_vectorcall(1, 0);
    self->stack.sp = frame_limit;
    return ok;
}

static TINYPY_REGVM_COLD bool reg_print_expr(VM* self, py_Ref value) {
    if(self->callbacks.displayhook) return self->callbacks.displayhook(value);
    if(value->type != tp_NoneType) {
        if(!py_repr(value)) return false;
        self->callbacks.print(py_tostr(&self->last_retval));
        self->callbacks.print("\n");
    }
    return true;
}

/*
 * EXCEPTION_MATCH: does the exception being handled match class(es) `spec`?
 * Returns 1/0, or -1 with an exception set (the handled one is dropped).
 */
static TINYPY_REGVM_COLD int reg_exception_match(py_Frame* frame, py_Ref spec) {
    FrameExcInfo* info = Frame__top_exc_info(frame);
    assert(info != NULL && !py_isnil(&info->exc));
    bool ok = false;
    bool has_invalid = false;
    if(spec->type == tp_type) {
        ok = py_isinstance(&info->exc, py_totype(spec));
    } else if(spec->type == tp_tuple) {
        int len = py_tuple_len(spec);
        py_ObjectRef data = py_tuple_data(spec);
        for(int i = 0; i < len; i++) {
            if(data[i].type != tp_type) {
                has_invalid = true;
                break;
            }
        }
        if(!has_invalid) {
            for(int i = 0; i < len; i++) {
                if(py_isinstance(&info->exc, py_totype(data + i))) {
                    ok = true;
                    break;
                }
            }
        }
    } else {
        has_invalid = true;
    }
    if(has_invalid) {
        // raise first, so `py_raise` can chain `info->exc`, then drop it
        TypeError("catching classes that do not inherit from BaseException is not allowed");
        c11_vector__pop(&frame->exc_stack);
        return -1;
    }
    return ok;
}

/* ASYNC_WITH_ENTER A, B: R[A..A+2] = __aexit__, manager, manager.__aenter__(). */
static TINYPY_REGVM_COLD bool reg_async_with_enter(VM* self, py_Ref out, py_Ref manager) {
    py_Ref enter = py_tpfindmagic(manager->type, __aenter__);
    py_Ref exit = py_tpfindmagic(manager->type, __aexit__);
    if(enter == NULL || exit == NULL) {
        return TypeError("'%t' object does not support the asynchronous context manager protocol",
                         manager->type);
    }
    py_TValue enter_fn = *enter;
    out[1] = *manager;
    out[0] = *exit;
    if(!py_call(&enter_fn, 1, &out[1])) return false;
    out[2] = self->last_retval;
    return true;
}

/*
 * ASYNC_WITH_EXIT A, B: R[A] = R[A](R[A + 1], type, exc, None) with the
 * exception being handled (B = 1) or None. Arguments live on the value stack.
 */
static TINYPY_REGVM_COLD bool reg_async_with_exit(VM* self, py_Frame* frame, py_TValue* frame_limit,
                                              py_Ref base, bool with_exception) {
    self->stack.sp = frame_limit;
    py_StackRef args = self->stack.sp;
    py_push(&base[1]);
    if(with_exception) {
        FrameExcInfo* info = Frame__top_exc_info(frame);
        py_push(py_tpobject(info->exc.type));
        py_push(&info->exc);
    } else {
        py_pushnone();
        py_pushnone();
    }
    py_pushnone(); /* TinyPy exceptions do not expose traceback objects. */
    py_TValue exit_fn = base[0];
    bool ok = py_call(&exit_fn, 4, args);
    self->stack.sp = frame_limit;
    if(!ok) return false;
    base[0] = self->last_retval;
    return true;
}

static TINYPY_REGVM_COLD bool reg_get_aiter(VM* self, py_Ref out, py_Ref value) {
    py_Ref method = py_tpfindmagic(value->type, __aiter__);
    if(method == NULL)
        return TypeError("'%t' object does not support asynchronous iteration", value->type);
    py_TValue fn = *method;
    if(!py_call(&fn, 1, value)) return false;
    if(py_tpfindmagic(self->last_retval.type, __anext__) == NULL)
        return TypeError("__aiter__() returned a non-async-iterator");
    *out = self->last_retval;
    return true;
}

static TINYPY_REGVM_COLD bool reg_get_anext(VM* self, py_Ref out, py_Ref iterator) {
    py_Ref method = py_tpfindmagic(iterator->type, __anext__);
    if(method == NULL) return TypeError("async iterator has no __anext__");
    py_TValue fn = *method;
    if(!py_call(&fn, 1, iterator)) return false;
    *out = self->last_retval;
    return true;
}

/*
 * LOAD_METHOD / LOAD_METHOD_IC A, Bx: R[A], R[A + 1] = callable, self (or nil).
 * Shared like reg_exec_call(); the caller has synced frame->ip.
 */
static TINYPY_INLINE bool reg_exec_load_method(VM* self, RegCode* rc, py_TValue* R, int32_t here,
                                           RegOpcode op, unsigned A, unsigned src, py_Name name,
                                           bool profile_enabled) {
    py_TValue object = R[src];
    RegRuntimeSite* site = reg_runtime_site(rc, here);
    bool dequickened = false;
    if(profile_enabled)
        RegProfile__record_shape(rc, here, object.type, reg_shape_identity(&object));

    if(op == RBC_LOAD_METHOD_IC || op == RBC_LOAD_METHOD_CALL_IC) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(reg_method_cache_apply(self, &object, name, cache, &R[A], &R[A + 1])) {
            site->misses = 0;
            if(profile_enabled) RegProfile__record_ic_hit(rc, here);
            return true;
        }
        if(profile_enabled) RegProfile__record_ic_miss(rc, here);
        dequickened = reg_specialization_miss(rc, here, RBC_LOAD_METHOD);
        if(!dequickened && cache != NULL) {
            (void)reg_method_cache_fill(self, &object, name, cache);
        }
    }

    R[A] = object;
    if(!tinypy_loadmethod(&R[A], name)) {
        R[A] = object;
        if(!py_getattr(&R[A], name)) return false;
        R[A] = self->last_retval;
        py_newnil(&R[A + 1]);
    }

    if(op == RBC_LOAD_METHOD) {
        if(reg_observe(site, (uint32_t)(uint16_t)object.type)) {
            RegInlineCache* cache = reg_cache_alloc(rc, site, REG_IC_KIND_METHOD);
            if(cache != NULL && reg_method_cache_fill(self, &object, name, cache)) {
                reg_mark_quickened(rc, here, RBC_LOAD_METHOD_IC);
            }
        }
    } else if(!dequickened) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(cache != NULL) (void)reg_method_cache_fill(self, &object, name, cache);
    }
    return true;
}

/* LOAD_GLOBAL / LOAD_GLOBAL_IC A, Bx. Shared like reg_exec_call(). */
static TINYPY_INLINE bool reg_exec_load_global(VM* self, py_Frame* frame, RegCode* rc, py_TValue* R,
                                           int32_t here, RegOpcode op, unsigned A, py_Name name,
                                           bool profile_enabled) {
    RegRuntimeSite* site = reg_runtime_site(rc, here);
    bool dequickened = false;

    if(op == RBC_LOAD_GLOBAL_IC || op == RBC_LOAD_GLOBAL_CALL_IC) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(reg_global_cache_apply(self, frame, name, cache, &R[A])) {
            site->misses = 0;
            if(profile_enabled) RegProfile__record_ic_hit(rc, here);
            return true;
        }
        if(profile_enabled) RegProfile__record_ic_miss(rc, here);
        dequickened = reg_specialization_miss(rc, here, RBC_LOAD_GLOBAL);
        if(!dequickened && cache != NULL) {
            (void)reg_global_cache_fill(self, frame, name, cache);
        }
    }

    int res = Frame__getglobal(frame, name);
    if(res == 1) {
        R[A] = self->last_retval;
    } else if(res == -1) {
        return false;
    } else {
        py_Ref tmp = py_getdict(self->builtins, name);
        if(tmp == NULL) {
            NameError(name);
            return false;
        }
        R[A] = *tmp;
    }

    if(op == RBC_LOAD_GLOBAL) {
        uintptr_t p = (uintptr_t)frame->globals;
        if(reg_observe(site, (uint32_t)(p ^ (p >> 32)))) {
            RegInlineCache* cache = reg_cache_alloc(rc, site, REG_IC_KIND_GLOBAL);
            if(cache != NULL && reg_global_cache_fill(self, frame, name, cache)) {
                reg_mark_quickened(rc, here, RBC_LOAD_GLOBAL_IC);
            }
        }
    } else if(!dequickened) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(cache != NULL) (void)reg_global_cache_fill(self, frame, name, cache);
    }
    return true;
}

/*
 * STORE_GLOBAL A, Bx: globals[name] = R[A]. Rebinding an existing module global
 * writes the slot recorded in the site's global cache: the slot cannot move
 * while the namespace version is unchanged (only insertions, deletions and
 * rehashes bump it). Anything else takes the generic path and refills the cache.
 */
static TINYPY_INLINE bool reg_exec_store_global(VM* self, py_Frame* frame, RegCode* rc, py_TValue* R,
                                            int32_t here, unsigned A, py_Name name) {
    RegRuntimeSite* site = reg_runtime_site(rc, here);
    RegInlineCache* cache = reg_cache_at(rc, site);
    if(cache != NULL && cache->kind == REG_IC_KIND_GLOBAL &&
       cache->variant == REG_GLOBAL_CACHE_GLOBAL) {
        NameDict* globals = reg_cached_globals(frame, cache);
        if(globals != NULL && cache->index0 < (uint32_t)globals->capacity &&
           globals->items[cache->index0].key == name) {
            globals->items[cache->index0].value = R[A];
            return true;
        }
    }
    if(!Frame__setglobal(frame, name, &R[A])) return false;
    if(frame->globals->type == tp_module) {
        cache = reg_cache_alloc(rc, site, REG_IC_KIND_GLOBAL);
        if(cache != NULL) (void)reg_global_cache_fill(self, frame, name, cache);
    }
    return true;
}

/*
 * LOAD_NONLOCAL / LOAD_NONLOCAL_IC A, Bx. Without a closure, a nonlocal lookup
 * is exactly the global IC's lookup.
 */
static TINYPY_INLINE bool reg_exec_load_nonlocal(VM* self, py_Frame* frame, RegCode* rc, py_TValue* R,
                                             int32_t here, RegOpcode op, unsigned A, py_Name name,
                                             bool no_closure, bool profile_enabled) {
    RegRuntimeSite* site = reg_runtime_site(rc, here);
    if(op == RBC_LOAD_NONLOCAL_IC || op == RBC_LOAD_NONLOCAL_CALL_IC) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(no_closure && reg_global_cache_apply(self, frame, name, cache, &R[A])) {
            site->misses = 0;
            if(profile_enabled) RegProfile__record_ic_hit(rc, here);
            return true;
        }
        if(profile_enabled) RegProfile__record_ic_miss(rc, here);
        if(!reg_specialization_miss(rc, here, RBC_LOAD_NONLOCAL) && cache != NULL && no_closure) {
            (void)reg_global_cache_fill(self, frame, name, cache);
        }
    }
    py_Ref tmp = Frame__getclosure(frame, name);
    if(tmp != NULL) {
        if(py_isnil(tmp)) return py_exception(tp_NameError, "cannot access free variable '%n'", name);
        R[A] = *tmp;
        return true;
    }
    if(op == RBC_LOAD_NONLOCAL && no_closure && reg_observe(site, (uint32_t)(uintptr_t)name)) {
        RegInlineCache* cache = reg_cache_alloc(rc, site, REG_IC_KIND_GLOBAL);
        if(cache != NULL && reg_global_cache_fill(self, frame, name, cache)) {
            reg_mark_quickened(rc, here, RBC_LOAD_NONLOCAL_IC);
        }
    }
    int res = Frame__getglobal(frame, name);
    if(res == 1) {
        R[A] = self->last_retval;
        return true;
    }
    if(res == -1) return false;
    tmp = py_getdict(self->builtins, name);
    if(tmp != NULL) {
        R[A] = *tmp;
        return true;
    }
    NameError(name);
    return false;
}

/* LOAD_ATTR / LOAD_ATTR_IC A, Bx (in place). The caller has synced frame->ip. */
static TINYPY_INLINE bool reg_exec_load_attr(VM* self, RegCode* rc, py_TValue* R, int32_t here,
                                         RegOpcode op, unsigned A, unsigned src, py_Name name,
                                         bool profile_enabled) {
    py_TValue object = R[src];
    RegRuntimeSite* site = reg_runtime_site(rc, here);
    bool dequickened = false;
    if(profile_enabled)
        RegProfile__record_shape(rc, here, object.type, reg_shape_identity(&object));

    if(op == RBC_LOAD_ATTR_IC || op == RBC_LOAD_ATTR_OP_IC || op == RBC_LOAD_ATTR_BRANCH_IC) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        int cached = reg_attr_cache_apply(self, &object, name, cache, &R[A]);
        if(cached > 0) {
            site->misses = 0;
            if(profile_enabled) RegProfile__record_ic_hit(rc, here);
            return true;
        }
        if(cached < 0) return false;
        if(profile_enabled) RegProfile__record_ic_miss(rc, here);
        dequickened = reg_specialization_miss(rc, here, RBC_LOAD_ATTR);
        if(!dequickened && cache != NULL) {
            (void)reg_attr_cache_fill(self, &object, name, cache);
        }
    }

    if(!py_getattr(&object, name)) return false;
    R[A] = self->last_retval;

    if(op == RBC_LOAD_ATTR) {
        if(reg_observe(site, (uint32_t)(uint16_t)object.type)) {
            RegInlineCache* cache = reg_cache_alloc(rc, site, REG_IC_KIND_ATTR);
            if(cache != NULL && reg_attr_cache_fill(self, &object, name, cache)) {
                reg_mark_quickened(rc, here, RBC_LOAD_ATTR_IC);
            }
        }
    } else if(!dequickened) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(cache != NULL) (void)reg_attr_cache_fill(self, &object, name, cache);
    }
    return true;
}

/* STORE_ATTR / STORE_ATTR_IC A, Bx: R[A + 1].name = R[A]. Syncs frame->ip itself. */
static TINYPY_INLINE bool reg_exec_store_attr(VM* self, py_Frame* frame, RegCode* rc, py_TValue* R,
                                          int32_t here, int32_t source_ip, RegOpcode op,
                                          unsigned A, unsigned obj, py_Name name) {
    py_Ref object = &R[obj];
    RegRuntimeSite* site = reg_runtime_site(rc, here);
    if(op == RBC_STORE_ATTR_IC) {
        RegInlineCache* cache = reg_cache_at(rc, site);
        if(reg_store_attr_cache_apply(self, object, &R[A], cache)) {
            site->misses = 0;
            return true;
        }
        if(cache != NULL && cache->variant == REG_STORE_ATTR_CACHE_DESCRIPTOR &&
           cache->kind == REG_IC_KIND_STORE_ATTR && object->type == cache->type &&
           self->type_version == cache->version0) {
            frame->ip = source_ip;
            site->misses = 0;
            return tinypy_call_descriptor((py_Ref)cache->guard1, cache->slot, object, &R[A]);
        }
        (void)reg_specialization_miss(rc, here, RBC_STORE_ATTR);
    }
    frame->ip = source_ip;
    Shape* before = reg_shape_identity(object) != 0
                        ? ShapeStorage__shape(ShapeObject__storage(object->_obj))
                        : NULL;
    if(!py_setattr(object, name, &R[A])) return false;
    if(reg_observe(site, (uint32_t)(uint16_t)object->type)) {
        RegInlineCache* cache = reg_cache_alloc(rc, site, REG_IC_KIND_STORE_ATTR);
        if(cache != NULL && reg_store_attr_cache_fill(self, object, name, before, cache)) {
            reg_mark_quickened(rc, here, RBC_STORE_ATTR_IC);
        }
    }
    return true;
}

/*
 * Native-code helpers: run the instruction at `pc` of `frame` (the top frame,
 * registers in place) exactly as the interpreter would. Native code calls them
 * only after compilation, so per-op profiling is already off. One small helper
 * per opcode family (the opcode itself may flip between its base and _IC form
 * at run time, which the shared handler reads).
 */
#define REG_JIT_HELPER_PROLOGUE()                                                                  \
    const RegBytecode inst = c11__getitem(RegBytecode, &rc->code, pc);                            \
    const RegOpcode op = RBC_OP(inst);                                                             \
    const int32_t ip = c11__getitem(int32_t, &rc->source_ip, pc);                                 \
    py_TValue* R = frame->locals;                                                                  \
    (void)ip

static TINYPY_REGVM_NOINLINE bool reg_jit_call(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_call(self, rc, R, R + rc->nregs, pc, op, RBC_A(inst), RBC_B(inst),
                         RBC_C(inst), false, false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_method(VM* self, py_Frame* frame, RegCode* rc,
                                                  int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_load_method(self, rc, R, pc, op, RBC_A(inst), RBC_A(inst),
                                c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)), false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_global(VM* self, py_Frame* frame, RegCode* rc,
                                                  int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_load_global(self, frame, rc, R, pc, op, RBC_A(inst),
                                c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)), false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_store_global(VM* self, py_Frame* frame, RegCode* rc,
                                                   int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    frame->ip = ip;
    return reg_exec_store_global(self, frame, rc, R, pc, RBC_A(inst),
                                 c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)));
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_nonlocal(VM* self, py_Frame* frame, RegCode* rc,
                                                    int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    const Function* fn = py_touserdata(frame->p0);
    return reg_exec_load_nonlocal(self, frame, rc, R, pc, op, RBC_A(inst),
                                  c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)),
                                  fn->closure == NULL, false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_attr(VM* self, py_Frame* frame, RegCode* rc,
                                                int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_load_attr(self, rc, R, pc, op, RBC_A(inst), RBC_A(inst),
                              c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)), false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_store_attr(VM* self, py_Frame* frame, RegCode* rc,
                                                 int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    return reg_exec_store_attr(self, frame, rc, R, pc, ip, op, RBC_A(inst), RBC_A(inst) + 1u,
                               c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)));
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_subscr(VM* self, py_Frame* frame, RegCode* rc,
                                                  int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    frame->ip = ip;
    if(reg_fast_getitem(self, &R[RBC_B(inst)], &R[RBC_C(inst)], &R[RBC_A(inst)])) return true;
    if(!py_getitem(&R[RBC_B(inst)], &R[RBC_C(inst)])) return false;
    R[RBC_A(inst)] = self->last_retval;
    return true;
}

static TINYPY_REGVM_NOINLINE bool reg_jit_unpack_sequence(VM* self, py_Frame* frame, RegCode* rc,
                                                      int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    (void)self;
    frame->ip = ip;
    return RegVM__slow_unpack_sequence(&R[RBC_B(inst)], &R[RBC_A(inst)], RBC_C(inst));
}

static TINYPY_REGVM_NOINLINE bool reg_jit_store_subscr(VM* self, py_Frame* frame, RegCode* rc,
                                                   int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    frame->ip = ip;
    return reg_exec_store_subscr(self, &R[RBC_B(inst)], &R[RBC_C(inst)], &R[RBC_A(inst)]);
}

/* BUILD_TUPLE / BUILD_LIST A, B, C: the same steps as their interpreter handlers. */
static TINYPY_REGVM_NOINLINE bool reg_jit_build_sequence(VM* self, py_Frame* frame, RegCode* rc,
                                                     int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    (void)self;
    frame->ip = ip;
    const unsigned A = RBC_A(inst), B = RBC_B(inst), count = RBC_C(inst);
    if(op == RBC_BUILD_TUPLE) {
        bool need_track = false;
        py_Ref p = py_newtuple(&R[A], (int)count);
        for(unsigned i = 0; i < count; i++) {
            p[i] = R[B + i];
            if(p[i].is_ptr) need_track = true;
        }
        if(!need_track) R[A]._obj->gc_marked |= TINYPY_GC_UNTRACKED;
        return true;
    }
    tinypy_list_from_values(&R[A], &R[B], (int)count);
    return true;
}

static RegOpcode reg_i8_base(RegOpcode op) {
    switch(op) {
        case RBC_ADD_I8: case RBC_ADD_I8_COMMIT: return RBC_ADD;
        case RBC_SUB_I8: case RBC_SUB_I8_COMMIT: return RBC_SUB;
        case RBC_MUL_I8: case RBC_MUL_I8_COMMIT: return RBC_MUL;
        case RBC_CMP_LT_I8: return RBC_CMP_LT;
        case RBC_CMP_LE_I8: return RBC_CMP_LE;
        case RBC_CMP_EQ_I8: return RBC_CMP_EQ;
        case RBC_CMP_NE_I8: return RBC_CMP_NE;
        case RBC_CMP_GT_I8: return RBC_CMP_GT;
        case RBC_CMP_GE_I8: return RBC_CMP_GE;
        default: return RBC_NOP;
    }
}

/*
 * Arithmetic and comparisons whose operands are not the ints native code
 * specializes for (objects with dunders, strings, floats, ...). Same steps as
 * the interpreter's generic handler, without quickening (the code is compiled).
 */
static TINYPY_REGVM_NOINLINE bool reg_jit_binary(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    const unsigned A = RBC_A(inst), B = RBC_B(inst);
    RegOpcode base = reg_i8_base(op);
    py_TValue imm;
    py_Ref rhs;
    if(base != RBC_NOP) {
        py_newint(&imm, (py_i64)RBC_I8(inst));
        rhs = &imm;
    } else {
        base = (op >= RBC_ADD && op <= RBC_CMP_GE) ? op : reg_specialized_base(op);
        rhs = &R[RBC_C(inst)];
    }
    return reg_binary(self, frame, ip, base, &R[A], &R[B], rhs);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_simple(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    const unsigned A = RBC_A(inst), B = RBC_B(inst), C = RBC_C(inst);
    frame->ip = ip;
    switch(op) {
        case RBC_IS:
        case RBC_IS_NOT: {
            bool value = py_isidentical(&R[B], &R[C]);
            py_newbool(&R[A], op == RBC_IS_NOT ? !value : value);
            return true;
        }
        case RBC_CONTAINS:
        case RBC_NOT_CONTAINS:
            return reg_exec_contains(self, &R[A], &R[B], &R[C], op == RBC_NOT_CONTAINS);
        case RBC_GET_ITER:
            if(!py_iter(&R[B])) return false;
            R[A] = self->last_retval;
            return true;
        case RBC_BUILD_DICT:
            py_newdict(&R[A]);
            tinypy_dict_reserve(&R[A], (int)C);
            for(unsigned i = 0; i < C; i++) {
                if(!py_dict_setitem(&R[A], &R[B + i * 2], &R[B + i * 2 + 1])) return false;
            }
            return true;
        case RBC_DICT_ADD: return py_dict_setitem(&R[A], &R[B], &R[C]);
        case RBC_LIST_APPEND: py_list_append(&R[A], &R[B]); return true;
        case RBC_UNPACK_EX: return RegVM__slow_unpack_ex(&R[A], &R[A], C, B);
        case RBC_MATCH_PATTERN: return RegVM__slow_match_pattern(&R[B], &R[C], &R[A]);
        case RBC_INVERT:
            if(R[B].type == tp_int) { py_newint(&R[A], ~R[B]._i64); return true; }
            if(!tinypy_callmagic(__invert__, 1, &R[B])) return false;
            R[A] = self->last_retval;
            return true;
        case RBC_NEG:
            if(!tinypy_callmagic(__neg__, 1, &R[B])) return false;
            R[A] = self->last_retval;
            return true;
        case RBC_BUILD_STRING: return RegVM__slow_build_string(self, &R[A], &R[B], C);
        case RBC_FORMAT_STRING: {
            py_Ref spec = c11__at(py_TValue, &frame->co->consts, RBC_BX(inst));
            if(!tinypy_format_object(self, &R[A], py_tosv(spec))) return false;
            R[A] = self->last_retval;
            return true;
        }
        case RBC_DELETE_SUBSCR: return reg_exec_delete_subscr(self, &R[A], &R[B]);
        default: c11__unreachable();
    }
}

int RegVM__jit_iter_next(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    const unsigned A = RBC_A(inst);
    frame->ip = ip;
    int res = op == RBC_FOR_ITER ? -2 : reg_specialized_next(op, &R[A]);
    if(res == -2) res = tinypy_ceval_next(&R[A]);
    if(res < 0) return 0;
    if(res == 0) return 2;
    R[A + 1] = self->last_retval;
    return 1;
}

/*
 * Advance and unpack, executing any intervening preparation in order. Only
 * the adjacent dict.items() case can avoid materializing the item tuple.
 */
static void reg_iter_unpack_prep(py_Frame* frame, py_TValue* R, const RegBytecode* code,
                                 int32_t first, int32_t last) {
    for(int32_t pc = first; pc < last; pc++) {
        const RegBytecode word = code[pc];
        switch(RBC_OP(word)) {
            case RBC_NOP: break;
            case RBC_MOVE: R[RBC_A(word)] = R[RBC_B(word)]; break;
            case RBC_LOAD_I16: py_newint(&R[RBC_A(word)], RBC_SBX(word)); break;
            case RBC_LOAD_CONST:
                R[RBC_A(word)] = c11__getitem(py_TValue, &frame->co->consts, RBC_BX(word));
                break;
            default: c11__unreachable();
        }
    }
}

/*
 * The interpreter's FOR_UNPACK / FOR_DICT_UNPACK at `for_pc`, its item in
 * R[A + 1]: run the preparation in between and the unpack (out of reg_run:
 * code inlined there costs every instruction). Returns the unpack's distance from `for_pc`, 0 when no
 * unpack follows (the caller stores the item), minus the distance when the
 * unpack raised.
 */
static TINYPY_REGVM_NOINLINE int reg_for_unpack(VM* self, py_Frame* frame, RegCode* rc, py_TValue* R,
                                            int32_t for_pc, RegOpcode op, unsigned A) {
    (void)self;
    RegBytecode* code = (RegBytecode*)rc->code.data;
    const RegBytecode first = code[for_pc + 1];
    int offset = RBC_OP(first) == RBC_UNPACK_SEQUENCE && RBC_B(first) == A + 1u ? 1 : 0;
    if(!offset && op == RBC_FOR_UNPACK) offset = RegCode__iter_unpack_offset(rc, for_pc);
    if(!offset) return 0;
    const RegBytecode next = code[for_pc + offset];
    const RegOpcode fused =
        R[A].type == tp_dict_iterator && RBC_C(next) == 2 && offset == 1 ? RBC_FOR_DICT_UNPACK : RBC_FOR_UNPACK;
    if(RBC_OP(code[for_pc]) == RBC_FOR_ITER)
        reg_mark_quickened(rc, for_pc, fused);
    else if(RBC_OP(code[for_pc]) != RBC_FOR_UNPACK && RBC_OP(code[for_pc]) != RBC_FOR_DICT_UNPACK)
        reg_rewrite_opcode(rc, for_pc, fused);
    reg_iter_unpack_prep(frame, R, code, for_pc + 1, for_pc + offset);
    frame->ip = c11__getitem(int32_t, &rc->source_ip, for_pc + offset);
    if(!RegVM__slow_unpack_sequence(&R[A + 1], &R[RBC_A(next)], RBC_C(next))) return -offset;
    return offset;
}

int RegVM__jit_iter_next_unpack(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    const unsigned A = RBC_A(inst);
    const int offset = RegCode__iter_unpack_offset(rc, pc);
    c11__rtassert(offset > 0);
    const RegBytecode unpack = c11__getitem(RegBytecode, &rc->code, pc + offset);
    const unsigned dst = RBC_A(unpack);
    frame->ip = ip;
    if(offset == 1 && RBC_C(unpack) == 2 &&
       R[A].type == tp_dict_iterator) {
        int res = dict_items__iternext2(&R[A], &R[dst]);
        if(res != -2) return res < 0 ? 0 : res == 0 ? 2 : 1;
    }
    int res = op == RBC_FOR_ITER ? -2 : reg_specialized_next(op, &R[A]);
    if(res == -2) res = tinypy_ceval_next(&R[A]);
    if(res < 0) return 0;
    if(res == 0) return reg_slow_checks(self) ? 4 : 2;
    R[A + 1] = self->last_retval;
    if(reg_slow_checks(self)) return 3;
    reg_iter_unpack_prep(frame, R, (const RegBytecode*)rc->code.data, pc + 1, pc + offset);
    frame->ip = c11__getitem(int32_t, &rc->source_ip, pc + offset);
    return RegVM__slow_unpack_sequence(&R[A + 1], &R[dst], RBC_C(unpack)) ? 1 : 0;
}

int RegVM__jit_compare_truth(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_PROLOGUE();
    (void)self;
    const RegOpcode cmp = reg_compare_code_opcode(RBC_C(inst));
    py_TValue imm;
    py_Ref lhs = &R[RBC_A(inst)];
    py_Ref rhs;
    if(op == RBC_CMP_I8_BRANCH) {
        py_newint(&imm, (py_i64)(int8_t)RBC_B(inst));
        rhs = &imm;
    } else {
        rhs = &R[RBC_B(inst)];
    }
    if(lhs->type == tp_int && rhs->type == tp_int) return reg_compare_i64(cmp, lhs->_i64, rhs->_i64);
    if(reg_isnum(lhs) && reg_isnum(rhs)) return reg_compare_f64(cmp, reg_tof64(lhs), reg_tof64(rhs));
    frame->ip = ip;
    py_TValue result;
    if(!RegVM__slow_binary(cmp, &result, lhs, rhs)) return -1;
    const int truth = tinypy_ceval_bool(&result);
    return truth < 0 ? -1 : truth != 0;
}

#undef REG_JIT_HELPER_PROLOGUE

RegJitStepFn RegVM__jit_step_fn(RegOpcode op) {
    if((op >= RBC_ADD && op <= RBC_CMP_GE) || (op >= RBC_ADD_INT && op <= RBC_CMP_GE_NUM) ||
       reg_i8_base(op) != RBC_NOP)
        return reg_jit_binary;
    switch(op) {
        case RBC_CALL: case RBC_CALL_IC: return reg_jit_call;
        case RBC_LOAD_METHOD: case RBC_LOAD_METHOD_IC: case RBC_LOAD_METHOD_CALL_IC:
            return reg_jit_load_method;
        case RBC_LOAD_GLOBAL: case RBC_LOAD_GLOBAL_IC: case RBC_LOAD_GLOBAL_CALL_IC:
            return reg_jit_load_global;
        case RBC_STORE_GLOBAL: return reg_jit_store_global;
        case RBC_LOAD_NONLOCAL: case RBC_LOAD_NONLOCAL_IC: case RBC_LOAD_NONLOCAL_CALL_IC:
            return reg_jit_load_nonlocal;
        case RBC_LOAD_ATTR: case RBC_LOAD_ATTR_IC: case RBC_LOAD_ATTR_OP_IC: case RBC_LOAD_ATTR_BRANCH_IC:
            return reg_jit_load_attr;
        case RBC_STORE_ATTR: case RBC_STORE_ATTR_IC: return reg_jit_store_attr;
        case RBC_LOAD_SUBSCR: case RBC_LOAD_SUBSCR_OP: case RBC_LOAD_SUBSCR_BRANCH: return reg_jit_load_subscr;
        case RBC_STORE_SUBSCR: return reg_jit_store_subscr;
        case RBC_UNPACK_SEQUENCE: return reg_jit_unpack_sequence;
        case RBC_BUILD_TUPLE: case RBC_BUILD_LIST: return reg_jit_build_sequence;
        case RBC_IS: case RBC_IS_NOT: case RBC_CONTAINS: case RBC_NOT_CONTAINS:
        case RBC_GET_ITER: case RBC_BUILD_DICT: case RBC_DICT_ADD: case RBC_LIST_APPEND:
        case RBC_NEG: case RBC_INVERT: case RBC_UNPACK_EX:
        case RBC_MATCH_PATTERN:
        case RBC_BUILD_STRING: case RBC_FORMAT_STRING: case RBC_DELETE_SUBSCR:
            return reg_jit_simple;
        default: return NULL;
    }
}

/*
 * The top frame satisfies RegVM__can_run_frame() with body `rc`. A fresh call
 * passes start_pc = -1 (function-entry profiling and JIT entry); start_pc >= 0
 * continues a frame whose native code returned to the interpreter at that pc.
 * `resume` is non-NULL exactly when a suspended generator/coroutine frame is
 * resumed at resume->pc (== start_pc); YIELD and AWAIT report through it.
 *
 * Function frames keep their registers at frame->locals. Module, class-body
 * and exec/eval frames (is_locals_special) hold a namespace in frame->locals,
 * so their registers start at frame->p0.
 */
static TINYPY_REGVM_HOT TINYPY_REGVM_ALIGN64 FrameResult reg_run(VM* self, RegCode* rc, int32_t start_pc,
                                                         RegResume* resume) {
    py_Frame* frame = self->top_frame;
    if(TINYPY_REGVM_UNLIKELY(self->recursion_depth >= self->max_recursion_depth)) {
        py_exception(tp_RecursionError, "maximum recursion depth exceeded");
        return RegVM__slow_error(self, frame, frame->ip);
    }

    const bool special_frame = frame->is_locals_special;
    /* These tables are cold for most small callees. Loading them in their
     * handlers avoids paying (and keeping them live) on every function entry. */
#define REG_CURRENT_FN (special_frame ? NULL : (Function*)py_touserdata(frame->p0))
#define REG_DECL (REG_CURRENT_FN == NULL ? NULL : REG_CURRENT_FN->decl)
#define REG_CONSTS ((const py_TValue*)frame->co->consts.data)
#define REG_NAMES ((const py_Name*)frame->co->names.data)
#define REG_VARNAMES ((const py_Name*)frame->co->varnames.data)
#define REG_FUNC_DECLS ((FuncDecl_*)frame->co->func_decls.data)
    py_TValue* R = special_frame ? frame->p0 : frame->locals;
    py_TValue* frame_limit = R + rc->nregs;
    if(TINYPY_REGVM_UNLIKELY(frame_limit > self->stack.end)) {
        py_exception(tp_RecursionError, "value stack overflow");
        return RegVM__slow_error(self, frame, frame->ip);
    }
    /* A fresh module/exec frame's registers are uninitialized stack memory. */
    if(special_frame && start_pc < 0) memset(R, 0, (size_t)rc->nregs * sizeof(py_TValue));
    self->stack.sp = frame_limit;

    RegBytecode* code = (RegBytecode*)rc->code.data;
    RegRuntimeSite* runtime_sites = (RegRuntimeSite*)rc->runtime_sites.data;
    const int32_t* source_ip = (const int32_t*)rc->source_ip.data;
    /*
     * Tracing or a watchdog makes every instruction take reg_slow_step(). It is
     * re-read after CALL, through which Python code enables it; once on, it
     * stays on for the rest of this activation (reg_slow_step() tolerates it
     * being switched off again). Instead of a per-instruction flag test, slow
     * mode drops pc_limit to 0 so the loop's existing pc bounds check diverts
     * every instruction.
     */
    bool slow_checks = reg_slow_checks(self);
    /*
     * Entries and backedges are routed to the JIT whenever it is attached (and
     * the body may be compiled), but per-op feedback is collected only while
     * this code is still cold: once it has been compiled (or rejected) the
     * profile has served its purpose.
     */
    bool jit_enabled = self->regjit_hooks != NULL && !rc->no_jit && !slow_checks;
    bool profile_enabled = jit_enabled && rc->function_jit_state == (uint8_t)REG_JIT_COLD;
    const int32_t code_length = rc->code.length;
    int32_t pc_limit = slow_checks ? 0 : code_length;
    int32_t pc = start_pc < 0 ? 0 : start_pc;
    int32_t here = pc;
    RegBytecode inst;
    RegOpcode op;
    uint8_t A, B, C;

    if(resume != NULL && resume->throwing && RBC_OP(code[pc]) != RBC_AWAIT) {
        /*
         * An exception thrown into a suspended frame is raised at its
         * suspension point: the YIELD before pc, or the definition line when
         * the frame never started. AWAIT instead forwards it to its iterator.
         */
        resume->throwing = false;
        reg_push_traceback(self, frame, pc > 0 ? source_ip[pc - 1] : -1);
        goto reg_unwind;
    }

    if(jit_enabled && start_pc < 0) {
        if(profile_enabled && RegProfile__function_entry(rc))
            (void)RegJit__request_function(self, REG_DECL, rc);
        if(rc->function_jit_state == (uint8_t)REG_JIT_COMPILED) {
            RegJitExit exit;
            if(source_ip != NULL && rc->source_ip.length > 0) frame->ip = source_ip[0];
            if(RegJit__enter_function(self, frame, rc, &exit)) {
                FrameResult jit_result;
                if(reg_apply_jit_exit(self, frame, rc, &exit, &pc, &jit_result)) return jit_result;
                if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self))) {
                    slow_checks = true; pc_limit = 0; jit_enabled = profile_enabled = false;
                }
            }
        }
        if(jit_enabled) profile_enabled = rc->function_jit_state == (uint8_t)REG_JIT_COLD;
    }

#define REG_SYNC_IP() do { frame->ip = source_ip[here]; } while(0)
/* Attribute operands: three-address forms only exist without the JIT,
 * where these fold to the in-place decoding. */
#define REG_ATTR_OBJECT(inst, in_place) RBC_ATTR_OBJECT(inst, in_place)
#define REG_ATTR_NAME(inst) RBC_ATTR_NAME(inst)
/*
 * Unwind the in-flight exception: to a handler of this frame, else out of it.
 * Without an active try region this is a tail call, keeping the shared
 * unwinding block off the paths of code that never handles exceptions.
 */
#define REG_FAIL()                                                                                 \
    do {                                                                                           \
        if(TINYPY_REGVM_LIKELY(frame->exc_stack.length == 0))                                          \
            return RegVM__slow_error(self, frame, source_ip[here]);                                \
        goto reg_fail;                                                                             \
    } while(0)
#define REG_BRANCH_TO(target_expr)                                                                 \
    do {                                                                                            \
        int32_t _target_pc = (target_expr);                                                         \
        pc = _target_pc;                                                                            \
        if(TINYPY_REGVM_UNLIKELY(_target_pc < here)) {                                                   \
            if(TINYPY_REGVM_UNLIKELY(self->heap.gc_enabled &&                                           \
                                self->heap.gc_counter >= self->heap.gc_threshold)) {               \
                frame->ip = source_ip[here];                                                        \
                ManagedHeap__collect_hint(&self->heap);                                            \
            }                                                                                       \
            if(jit_enabled) {                                                                       \
                FrameResult _jit_result;                                                            \
                if(reg_handle_backedge(self, frame, REG_DECL, rc, here, _target_pc, &pc, &_jit_result))\
                    return _jit_result;                                                             \
                if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self))) {                                    \
                    slow_checks = true; pc_limit = 0; jit_enabled = profile_enabled = false;       \
                } else profile_enabled = rc->function_jit_state == (uint8_t)REG_JIT_COLD;          \
            }                                                                                       \
        }                                                                                           \
    } while(0)
#if TINYPY_REGVM_DISPATCH_THREADED
#define REG_CASE(opcode) case opcode: reg_op_##opcode:
#define REG_DISPATCH_NEXT()                                                                        \
    do {                                                                                           \
        if(TINYPY_REGVM_UNLIKELY(slow_checks)) goto reg_loop;                                          \
        here = pc;                                                                                 \
        inst = code[pc++];                                                                         \
        op = RBC_OP(inst);                                                                         \
        A = RBC_A(inst);                                                                           \
        B = RBC_B(inst);                                                                           \
        C = RBC_C(inst);                                                                           \
        goto* reg_dispatch[op];                                                                    \
    } while(0)
#else
#define REG_CASE(opcode) case opcode:
/* Must stay a bare `break`: it leaves the switch, not a do/while wrapper. */
#define REG_DISPATCH_NEXT() break
#endif
/*
 * `for x in ...`: the item is usually stored into the loop variable by the
 * very next instruction. Run that MOVE here and save its dispatch; it is the
 * same MOVE (native code and branches into it still see it).
 */
#define REG_FOR_STORE_ITEM()                                                                       \
    do {                                                                                           \
        const RegBytecode _next = code[pc];                                                        \
        if(RBC_OP(_next) == RBC_MOVE && RBC_B(_next) == A + 1u) {                                  \
            R[RBC_A(_next)] = R[A + 1];                                                            \
            pc++;                                                                                  \
        }                                                                                          \
    } while(0)
/* FOR_ITER followed by an unpack of its item became FOR_UNPACK at preparation
 * (specialize_static_fusions): any other FOR_* only stores the item. */
#define REG_FOR_UNPACK_ITEM()                                                                      \
    do {                                                                                           \
        if(TINYPY_REGVM_LIKELY(op != RBC_FOR_UNPACK && op != RBC_FOR_DICT_UNPACK)) {                   \
            if(!slow_checks) REG_FOR_STORE_ITEM();                                                 \
            break;                                                                                 \
        }                                                                                          \
        if(TINYPY_REGVM_UNLIKELY(!slow_checks && reg_slow_checks(self))) {                            \
            slow_checks = true; pc_limit = 0; jit_enabled = profile_enabled = false;                \
        }                                                                                          \
        if(slow_checks) break;                                                                     \
        const int _offset = reg_for_unpack(self, frame, rc, R, here, op, A);                       \
        if(_offset == 0) {                                                                         \
            REG_FOR_STORE_ITEM();                                                                  \
            break;                                                                                 \
        }                                                                                          \
        if(_offset < 0) {                                                                          \
            here -= _offset; /* the unpack raised */                                               \
            REG_FAIL();                                                                            \
        }                                                                                          \
        pc = here + _offset + 1;                                                                   \
        if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self))) {                                             \
            slow_checks = true; pc_limit = 0; jit_enabled = profile_enabled = false;               \
        }                                                                                          \
    } while(0)
#define REG_SYNC_IF_DYNAMIC_TRUTH(v)                                                                \
    do {                                                                                            \
        py_Type _t = (v)->type;                                                                     \
        if(_t != tp_bool && _t != tp_int && _t != tp_float && _t != tp_NoneType) REG_SYNC_IP();    \
    } while(0)

#if TINYPY_REGVM_DISPATCH_THREADED
    /*
     * Direct threading: every handler that ends in REG_DISPATCH_NEXT() decodes
     * the next instruction and jumps straight to its handler, giving each one
     * its own indirect branch (better prediction than one shared switch jump).
     * Opcodes without an entry go through the switch, so a missing entry is
     * only slower, never wrong. Generated from the case labels below.
     */
#pragma GCC diagnostic push
#if defined(__clang__)
#pragma clang diagnostic ignored "-Winitializer-overrides"
#else
#pragma GCC diagnostic ignored "-Woverride-init"
#endif
    static const void* const reg_dispatch[RBC__COUNT] = {
        [0 ... RBC__COUNT - 1] = &&reg_dispatch_switch,
        [RBC_NOP] = &&reg_op_RBC_NOP,
        [RBC_MOVE] = &&reg_op_RBC_MOVE,
        [RBC_CHECK_BOUND] = &&reg_op_RBC_CHECK_BOUND,
        [RBC_LOAD_CONST] = &&reg_op_RBC_LOAD_CONST,
        [RBC_LOAD_NONE] = &&reg_op_RBC_LOAD_NONE,
        [RBC_LOAD_NIL] = &&reg_op_RBC_LOAD_NIL,
        [RBC_LOAD_ELLIPSIS] = &&reg_op_RBC_LOAD_ELLIPSIS,
        [RBC_LOAD_BOOL] = &&reg_op_RBC_LOAD_BOOL,
        [RBC_LOAD_I16] = &&reg_op_RBC_LOAD_I16,
        [RBC_LOAD_NAME_INT] = &&reg_op_RBC_LOAD_NAME_INT,
        [RBC_LOAD_GLOBAL] = &&reg_op_RBC_LOAD_GLOBAL,
        [RBC_LOAD_GLOBAL_IC] = &&reg_op_RBC_LOAD_GLOBAL_IC,
        [RBC_LOAD_GLOBAL_CALL_IC] = &&reg_op_RBC_LOAD_GLOBAL_CALL_IC,
        [RBC_LOAD_NONLOCAL] = &&reg_op_RBC_LOAD_NONLOCAL,
        [RBC_LOAD_NONLOCAL_IC] = &&reg_op_RBC_LOAD_NONLOCAL_IC,
        [RBC_LOAD_NONLOCAL_CALL_IC] = &&reg_op_RBC_LOAD_NONLOCAL_CALL_IC,
        [RBC_LOAD_FUNCTION] = &&reg_op_RBC_LOAD_FUNCTION,
        [RBC_LOAD_ATTR] = &&reg_op_RBC_LOAD_ATTR,
        [RBC_LOAD_ATTR_IC] = &&reg_op_RBC_LOAD_ATTR_IC,
        [RBC_LOAD_ATTR_OP_IC] = &&reg_op_RBC_LOAD_ATTR_OP_IC,
        [RBC_LOAD_ATTR_BRANCH_IC] = &&reg_op_RBC_LOAD_ATTR_BRANCH_IC,
        [RBC_LOAD_METHOD] = &&reg_op_RBC_LOAD_METHOD,
        [RBC_LOAD_METHOD_IC] = &&reg_op_RBC_LOAD_METHOD_IC,
        [RBC_LOAD_METHOD_CALL_IC] = &&reg_op_RBC_LOAD_METHOD_CALL_IC,
        [RBC_LOAD_SUBSCR] = &&reg_op_RBC_LOAD_SUBSCR,
        [RBC_LOAD_SUBSCR_OP] = &&reg_op_RBC_LOAD_SUBSCR_OP,
        [RBC_LOAD_SUBSCR_BRANCH] = &&reg_op_RBC_LOAD_SUBSCR_BRANCH,
        [RBC_STORE_GLOBAL] = &&reg_op_RBC_STORE_GLOBAL,
        [RBC_STORE_ATTR] = &&reg_op_RBC_STORE_ATTR,
        [RBC_STORE_ATTR_IC] = &&reg_op_RBC_STORE_ATTR_IC,
        [RBC_STORE_SUBSCR] = &&reg_op_RBC_STORE_SUBSCR,
        [RBC_DELETE_FAST] = &&reg_op_RBC_DELETE_FAST,
        [RBC_MAKE_CELL] = &&reg_op_RBC_MAKE_CELL,
        [RBC_LOAD_DEREF] = &&reg_op_RBC_LOAD_DEREF,
        [RBC_STORE_DEREF] = &&reg_op_RBC_STORE_DEREF,
        [RBC_DELETE_DEREF] = &&reg_op_RBC_DELETE_DEREF,
        [RBC_STORE_CLOSURE] = &&reg_op_RBC_STORE_CLOSURE,
        [RBC_DELETE_GLOBAL] = &&reg_op_RBC_DELETE_GLOBAL,
        [RBC_DELETE_ATTR] = &&reg_op_RBC_DELETE_ATTR,
        [RBC_DELETE_SUBSCR] = &&reg_op_RBC_DELETE_SUBSCR,
        [RBC_BUILD_IMAG] = &&reg_op_RBC_BUILD_IMAG,
        [RBC_BUILD_BYTES] = &&reg_op_RBC_BUILD_BYTES,
        [RBC_BUILD_TUPLE] = &&reg_op_RBC_BUILD_TUPLE,
        [RBC_BUILD_LIST] = &&reg_op_RBC_BUILD_LIST,
        [RBC_BUILD_DICT] = &&reg_op_RBC_BUILD_DICT,
        [RBC_BUILD_SLICE] = &&reg_op_RBC_BUILD_SLICE,
        [RBC_BUILD_STRING] = &&reg_op_RBC_BUILD_STRING,
        [RBC_ADD] = &&reg_op_RBC_ADD,
        [RBC_SUB] = &&reg_op_RBC_SUB,
        [RBC_MUL] = &&reg_op_RBC_MUL,
        [RBC_TRUEDIV] = &&reg_op_RBC_TRUEDIV,
        [RBC_FLOORDIV] = &&reg_op_RBC_FLOORDIV,
        [RBC_MOD] = &&reg_op_RBC_MOD,
        [RBC_POW] = &&reg_op_RBC_POW,
        [RBC_LSHIFT] = &&reg_op_RBC_LSHIFT,
        [RBC_RSHIFT] = &&reg_op_RBC_RSHIFT,
        [RBC_BITAND] = &&reg_op_RBC_BITAND,
        [RBC_BITOR] = &&reg_op_RBC_BITOR,
        [RBC_BITXOR] = &&reg_op_RBC_BITXOR,
        [RBC_MATMUL] = &&reg_op_RBC_MATMUL,
        [RBC_CMP_LT] = &&reg_op_RBC_CMP_LT,
        [RBC_CMP_LE] = &&reg_op_RBC_CMP_LE,
        [RBC_CMP_EQ] = &&reg_op_RBC_CMP_EQ,
        [RBC_CMP_NE] = &&reg_op_RBC_CMP_NE,
        [RBC_CMP_GT] = &&reg_op_RBC_CMP_GT,
        [RBC_CMP_GE] = &&reg_op_RBC_CMP_GE,
        [RBC_ADD_INT] = &&reg_op_RBC_ADD_INT,
        [RBC_SUB_INT] = &&reg_op_RBC_SUB_INT,
        [RBC_MUL_INT] = &&reg_op_RBC_MUL_INT,
        [RBC_ADD_NUM] = &&reg_op_RBC_ADD_NUM,
        [RBC_SUB_NUM] = &&reg_op_RBC_SUB_NUM,
        [RBC_MUL_NUM] = &&reg_op_RBC_MUL_NUM,
        [RBC_CMP_LT_INT] = &&reg_op_RBC_CMP_LT_INT,
        [RBC_CMP_LE_INT] = &&reg_op_RBC_CMP_LE_INT,
        [RBC_CMP_EQ_INT] = &&reg_op_RBC_CMP_EQ_INT,
        [RBC_CMP_NE_INT] = &&reg_op_RBC_CMP_NE_INT,
        [RBC_CMP_GT_INT] = &&reg_op_RBC_CMP_GT_INT,
        [RBC_CMP_GE_INT] = &&reg_op_RBC_CMP_GE_INT,
        [RBC_CMP_LT_NUM] = &&reg_op_RBC_CMP_LT_NUM,
        [RBC_CMP_LE_NUM] = &&reg_op_RBC_CMP_LE_NUM,
        [RBC_CMP_EQ_NUM] = &&reg_op_RBC_CMP_EQ_NUM,
        [RBC_CMP_NE_NUM] = &&reg_op_RBC_CMP_NE_NUM,
        [RBC_CMP_GT_NUM] = &&reg_op_RBC_CMP_GT_NUM,
        [RBC_CMP_GE_NUM] = &&reg_op_RBC_CMP_GE_NUM,
        [RBC_ADD_I8] = &&reg_op_RBC_ADD_I8,
        [RBC_ADD_I8_COMMIT] = &&reg_op_RBC_ADD_I8_COMMIT,
        [RBC_SUB_I8_COMMIT] = &&reg_op_RBC_SUB_I8_COMMIT,
        [RBC_MUL_I8_COMMIT] = &&reg_op_RBC_MUL_I8_COMMIT,
        [RBC_SUB_I8] = &&reg_op_RBC_SUB_I8,
        [RBC_MUL_I8] = &&reg_op_RBC_MUL_I8,
        [RBC_CMP_LT_I8] = &&reg_op_RBC_CMP_LT_I8,
        [RBC_CMP_LE_I8] = &&reg_op_RBC_CMP_LE_I8,
        [RBC_CMP_EQ_I8] = &&reg_op_RBC_CMP_EQ_I8,
        [RBC_CMP_NE_I8] = &&reg_op_RBC_CMP_NE_I8,
        [RBC_CMP_GT_I8] = &&reg_op_RBC_CMP_GT_I8,
        [RBC_CMP_GE_I8] = &&reg_op_RBC_CMP_GE_I8,
        [RBC_CMP_BRANCH] = &&reg_op_RBC_CMP_BRANCH,
        [RBC_CMP_I8_BRANCH] = &&reg_op_RBC_CMP_I8_BRANCH,
        [RBC_SUPER_DATA] = &&reg_op_RBC_SUPER_DATA,
        [RBC_IS] = &&reg_op_RBC_IS,
        [RBC_IS_NOT] = &&reg_op_RBC_IS_NOT,
        [RBC_CONTAINS] = &&reg_op_RBC_CONTAINS,
        [RBC_NOT_CONTAINS] = &&reg_op_RBC_NOT_CONTAINS,
        [RBC_NEG] = &&reg_op_RBC_NEG,
        [RBC_NOT] = &&reg_op_RBC_NOT,
        [RBC_INVERT] = &&reg_op_RBC_INVERT,
        [RBC_GET_ITER] = &&reg_op_RBC_GET_ITER,
        [RBC_FOR_ITER] = &&reg_op_RBC_FOR_ITER,
        [RBC_FOR_GENERATOR] = &&reg_op_RBC_FOR_GENERATOR,
        [RBC_FOR_ARRAY2D] = &&reg_op_RBC_FOR_ARRAY2D,
        [RBC_FOR_LIST] = &&reg_op_RBC_FOR_LIST,
        [RBC_FOR_TUPLE] = &&reg_op_RBC_FOR_TUPLE,
        [RBC_FOR_DICT] = &&reg_op_RBC_FOR_DICT,
        [RBC_FOR_DICT_UNPACK] = &&reg_op_RBC_FOR_DICT_UNPACK,
        [RBC_FOR_UNPACK] = &&reg_op_RBC_FOR_UNPACK,
        [RBC_FOR_RANGE] = &&reg_op_RBC_FOR_RANGE,
        [RBC_FOR_STR] = &&reg_op_RBC_FOR_STR,
        [RBC_JUMP] = &&reg_op_RBC_JUMP,
        [RBC_JUMP_IF_FALSE] = &&reg_op_RBC_JUMP_IF_FALSE,
        [RBC_JUMP_IF_TRUE] = &&reg_op_RBC_JUMP_IF_TRUE,
        [RBC_JUMP_IF_TRUE_OR_POP] = &&reg_op_RBC_JUMP_IF_TRUE_OR_POP,
        [RBC_JUMP_IF_FALSE_OR_POP] = &&reg_op_RBC_JUMP_IF_FALSE_OR_POP,
        [RBC_SHORTCUT_IF_FALSE_OR_POP] = &&reg_op_RBC_SHORTCUT_IF_FALSE_OR_POP,
        [RBC_JUMP_IF_NOT_MATCH] = &&reg_op_RBC_JUMP_IF_NOT_MATCH,
        [RBC_CALL] = &&reg_op_RBC_CALL,
        [RBC_CALL_IC] = &&reg_op_RBC_CALL_IC,
        [RBC_LIST_APPEND] = &&reg_op_RBC_LIST_APPEND,
        [RBC_DICT_ADD] = &&reg_op_RBC_DICT_ADD,
        [RBC_UNPACK_SEQUENCE] = &&reg_op_RBC_UNPACK_SEQUENCE,
        [RBC_UNPACK_EX] = &&reg_op_RBC_UNPACK_EX,
        [RBC_MATCH_PATTERN] = &&reg_op_RBC_MATCH_PATTERN,
        [RBC_FORMAT_STRING] = &&reg_op_RBC_FORMAT_STRING,
        [RBC_RETURN] = &&reg_op_RBC_RETURN,
        [RBC_RETURN_NONE] = &&reg_op_RBC_RETURN_NONE,
    };
#pragma GCC diagnostic pop
#endif
reg_loop:
    while(TINYPY_REGVM_LIKELY((uint32_t)pc < (uint32_t)pc_limit)) {
    reg_dispatch_one:
        here = pc;
        inst = code[pc++];
        op = RBC_OP(inst);
        TINYPY_REGVM_ASSUME((unsigned)op < RBC__COUNT);
        A = RBC_A(inst);
        B = RBC_B(inst);
        C = RBC_C(inst);
#if TINYPY_REGVM_DISPATCH_THREADED
    reg_dispatch_switch:
#endif
        switch(op) {
            REG_CASE(RBC_NOP) REG_DISPATCH_NEXT();
            REG_CASE(RBC_MOVE) R[A] = R[B]; REG_DISPATCH_NEXT();
            REG_CASE(RBC_CHECK_BOUND)
                if(TINYPY_CEVAL_UNLIKELY(py_isnil(&R[A]))) {
                    py_Name name = REG_VARNAMES[A];
                    UnboundLocalError(name);
                    REG_FAIL();
                }
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_LOAD_CONST) R[A] = REG_CONSTS[RBC_BX(inst)]; REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_NONE) py_newnone(&R[A]); REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_NIL) py_newnil(&R[A]); REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_ELLIPSIS) py_newellipsis(&R[A]); REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_BOOL)
#if TINYPY_ENABLE_HIR && !TINYPY_ENABLE_WATCHDOG && \
    ((TINYPY_HIR_GLOBAL_EA && TINYPY_HIR_ADVANCED_EA && TINYPY_HIR_LOCAL_EA) || TINYPY_HIR_RANGE_VERSIONING)
                if(TINYPY_REGVM_UNLIKELY(B==RBC_BOOL_VIRTUAL_GUARD)) {
                    /* True while this invocation never ran slow (traced). The
                     * guard does not enter slow mode itself: like a backedge,
                     * it leaves that to the next call, so a guarded region
                     * without calls never sees a trace event (hir_sccp.inc).
                     * C, when set, is a register + 1 that must hold a builtin
                     * range iterator (versioned range loops, hir_version.h;
                     * see RegVM__refresh_versioned). */
                    py_newbool(&R[A], !slow_checks && (!C || (R[C - 1].type == tp_range_iterator &&
                                                             self->reg_versioned)));
                } else if(TINYPY_REGVM_UNLIKELY(B==RBC_BOOL_NUMERIC_GUARD)) {
                    py_newbool(&R[A], R[C - 1].type == tp_int || R[C - 1].type == tp_float);
                } else if(TINYPY_REGVM_UNLIKELY(B>=RBC_BOOL_TUPLE_GUARD)) {
                    py_newbool(&R[A], R[C - 1].type == tp_tuple &&
                                          R[C - 1]._obj->slots == (int)(B - RBC_BOOL_TUPLE_GUARD + 1u));
                } else
#endif
                py_newbool(&R[A], B != 0);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_I16) py_newint(&R[A], RBC_SBX(inst)); REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_NAME_INT) {
                py_Name name = REG_NAMES[RBC_BX(inst)];
                py_newint(&R[A], (uintptr_t)name);
                REG_DISPATCH_NEXT();
            }

            /*
             * The superinstruction forms (_CALL_IC, _OP_IC, _BRANCH_IC, _OP,
             * _BRANCH) run as their base instruction here: executing the fused
             * part in reg_run made every instruction of the interpreter 10-15%
             * slower (its machine code doubled) and the fused pairs themselves
             * slower than two dispatches. RegCode::fusion still tells the JIT
             * which instructions it may group (native.c).
             */
            REG_CASE(RBC_LOAD_GLOBAL)
            REG_CASE(RBC_LOAD_GLOBAL_IC)
            REG_CASE(RBC_LOAD_GLOBAL_CALL_IC)
                if(!reg_exec_load_global(self, frame, rc, R, here, op, A, REG_NAMES[RBC_BX(inst)],
                                         profile_enabled))
                    REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_LOAD_NONLOCAL)
            REG_CASE(RBC_LOAD_NONLOCAL_IC)
            REG_CASE(RBC_LOAD_NONLOCAL_CALL_IC)
                if(!reg_exec_load_nonlocal(self, frame, rc, R, here, op, A, REG_NAMES[RBC_BX(inst)],
                                           REG_CURRENT_FN == NULL || REG_CURRENT_FN->closure == NULL,
                                           profile_enabled))
                    REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_MAKE_CELL)
                REG_SYNC_IP();
                py_newobject(py_retval(), tp_cell, 1, 0);
                py_setslot(py_retval(), 0, &R[A]);
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_DEREF) {
                py_Ref value = py_getslot(&R[RBC_BX(inst)], 0);
                if(py_isnil(value)) {
                    REG_SYNC_IP();
                    py_exception(tp_UnboundLocalError, "local variable '%n' referenced before assignment",
                                 REG_VARNAMES[RBC_BX(inst)]);
                    REG_FAIL();
                }
                R[A] = *value;
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_STORE_DEREF)
                py_setslot(&R[RBC_BX(inst)], 0, &R[A]);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_STORE_CLOSURE) {
                py_Ref target = Frame__getclosure(frame, REG_NAMES[RBC_BX(inst)]);
                assert(target != NULL);
                *target = R[A];
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_DELETE_DEREF) {
                py_Ref value = py_getslot(&R[A], 0);
                if(py_isnil(value)) {
                    REG_SYNC_IP();
                    py_exception(tp_UnboundLocalError, "local variable '%n' referenced before assignment", REG_VARNAMES[A]);
                    REG_FAIL();
                }
                py_newnil(value);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_LOAD_FUNCTION) {
                REG_SYNC_IP();
                FuncDecl_ decl = REG_FUNC_DECLS[RBC_BX(inst)];
                bool selective = decl->code.source_words.length > 0 &&
                    PyHirSource__header(&decl->code, decl->code.source_words.length - 1).opcode == OP_CAPTURE_SCOPE;
                if(TINYPY_REGVM_UNLIKELY(decl->nested && frame->is_locals_special)) {
                    RuntimeError("cannot create closure from special locals");
                    REG_FAIL();
                }
                Function* fn = py_newobject(&R[A], tp_function, 0, sizeof(Function));
                Function__ctor(fn, decl, frame->module, frame->globals);
                if(decl->nested) {
                    Function* parent = py_touserdata(frame->p0);
                    if(!selective) fn->closure = FastLocals__to_namedict(frame->locals, frame->co);
                    for(int i = decl->code.source_words.length - 1; i >= 0; i--) {
                        PyHirSourceHeader h = PyHirSource__header(&decl->code, i);
                        if(h.opcode == OP_NO_OP || h.opcode == OP_CAPTURE_SCOPE) continue;
                        if(h.opcode != OP_CAPTURE_NAME) break;
                        py_Name name = c11__getitem(py_Name, &decl->code.names, h.immediate);
                        if(fn->closure && NameDict__contains(fn->closure, name)) continue;
                        int index = c11_smallmap_n2d__get(&frame->co->varnames_inv, name, -1);
                        py_Ref value = index >= 0 ? &frame->locals[index] :
                            parent->closure ? NameDict__try_get(parent->closure, name) : NULL;
                        if(value && !py_isnil(value)) {
                            if(!fn->closure) fn->closure = NameDict__new(TINYPY_INST_ATTR_LOAD_FACTOR);
                            NameDict__set(fn->closure, name, value);
                        }
                    }
                    if(!selective) {
                        py_Name name = py_name(decl->code.name->data);
                        py_Ref recursive = NameDict__try_get(fn->closure, name);
                        if(!recursive || recursive->type != tp_cell) NameDict__set(fn->closure, name, &R[A]);
                    }
                } else if(self->curr_class && !selective) {
                    fn->clazz = self->curr_class->_obj;
                }
                REG_DISPATCH_NEXT();
            }

            REG_CASE(RBC_LOAD_ATTR)
            REG_CASE(RBC_LOAD_ATTR_IC)
            REG_CASE(RBC_LOAD_ATTR_OP_IC)
            REG_CASE(RBC_LOAD_ATTR_BRANCH_IC)
                REG_SYNC_IP();
                if(!reg_exec_load_attr(self, rc, R, here, op, A, REG_ATTR_OBJECT(inst, A),
                                       REG_NAMES[REG_ATTR_NAME(inst)], profile_enabled))
                    REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_LOAD_METHOD)
            REG_CASE(RBC_LOAD_METHOD_IC)
            REG_CASE(RBC_LOAD_METHOD_CALL_IC)
                REG_SYNC_IP();
                if(!reg_exec_load_method(self, rc, R, here, op, A, REG_ATTR_OBJECT(inst, A),
                                         REG_NAMES[REG_ATTR_NAME(inst)], profile_enabled))
                    REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_LOAD_SUBSCR)
            REG_CASE(RBC_LOAD_SUBSCR_OP)
            REG_CASE(RBC_LOAD_SUBSCR_BRANCH)
                /* Container and key types: native regions index lists and tuples inline. */
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);
                if(reg_fast_getitem(self, &R[B], &R[C], &R[A])) REG_DISPATCH_NEXT();
                REG_SYNC_IP();
                if(!py_getitem(&R[B], &R[C])) REG_FAIL();
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_STORE_GLOBAL)
                if(!reg_exec_store_global(self, frame, rc, R, here, A, REG_NAMES[RBC_BX(inst)]))
                    REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_STORE_ATTR)
            REG_CASE(RBC_STORE_ATTR_IC)
                if(!reg_exec_store_attr(self, frame, rc, R, here, source_ip[here], op, A,
                                        REG_ATTR_OBJECT(inst, A + 1u), REG_NAMES[REG_ATTR_NAME(inst)]))
                    REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_STORE_SUBSCR)
                REG_SYNC_IP();
                if(!reg_exec_store_subscr(self, &R[B], &R[C], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_DELETE_FAST)
                if(py_isnil(&R[A])) {
                    py_Name name = REG_VARNAMES[A];
                    UnboundLocalError(name);
                    REG_FAIL();
                }
                py_newnil(&R[A]);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_DELETE_GLOBAL) {
                py_Name name = REG_NAMES[RBC_BX(inst)];
                int res = Frame__delglobal(frame, name);
                if(res == 1) break;
                if(res == -1) REG_FAIL();
                NameError(name);
                REG_FAIL();
            }
            REG_CASE(RBC_DELETE_ATTR) {
                REG_SYNC_IP();
                py_Name name = REG_NAMES[RBC_BX(inst)];
                if(!py_delattr(&R[A], name)) REG_FAIL();
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_DELETE_SUBSCR)
                REG_SYNC_IP();
                if(!reg_exec_delete_subscr(self, &R[A], &R[B])) REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_BUILD_IMAG)
                REG_SYNC_IP();
                if(!RegVM__slow_build_imag(self, &R[A], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_BUILD_BYTES) {
                REG_SYNC_IP();
                py_Ref string = (py_Ref)&REG_CONSTS[RBC_BX(inst)];
                int size;
                const char* data = py_tostrn(string, &size);
                unsigned char* p = py_newbytes(&R[A], size);
                memcpy(p, data, (size_t)size);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_BUILD_TUPLE) {
                REG_SYNC_IP();
                uint8_t count = C;
                bool need_track = false;
                py_Ref p = py_newtuple(&R[A], count);
                for(uint8_t i = 0; i < count; i++) {
                    p[i] = R[B + i];
                    if(p[i].is_ptr) need_track = true;
                }
                if(!need_track) R[A]._obj->gc_marked |= TINYPY_GC_UNTRACKED;
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_BUILD_LIST)
                REG_SYNC_IP();
                tinypy_list_from_values(&R[A], &R[B], C);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_BUILD_DICT)
                REG_SYNC_IP();
                py_newdict(&R[A]);
                tinypy_dict_reserve(&R[A], C);
                for(uint8_t i = 0; i < C; i++) {
                    if(!py_dict_setitem(&R[A], &R[B + i * 2], &R[B + i * 2 + 1]))
                        REG_FAIL();
                }
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_BUILD_SLICE) {
                REG_SYNC_IP();
                py_Ref slots = py_newslice(py_retval());
                slots[0] = R[A];
                slots[1] = R[A + 1];
                slots[2] = R[A + 2];
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_BUILD_STRING)
                REG_SYNC_IP();
                if(!RegVM__slow_build_string(self, &R[A], &R[B], C)) REG_FAIL();
                REG_DISPATCH_NEXT();

            /* Integer % and // are frequent in loops: skip the generic binary path. */
            REG_CASE(RBC_FLOORDIV)
            REG_CASE(RBC_MOD)
                if(R[B].type == tp_int && R[C].type == tp_int && R[C]._i64 != 0) {
                    if(profile_enabled) RegProfile__record_type_pair(rc, here, tp_int, tp_int);
                    const py_i64 lhs = R[B]._i64, rhs = R[C]._i64;
                    py_newint(&R[A], op == RBC_MOD ? tinypy_int_mod(lhs, rhs) : tinypy_int_floordiv(lhs, rhs));
                    REG_DISPATCH_NEXT();
                }
                {
                    /* Read the types first: A may alias B or C. */
                    const py_Type lhs_type = R[B].type, rhs_type = R[C].type;
                    if(reg_float_divmod(self, &R[A], &R[B], &R[C], op == RBC_MOD)) {
                        if(profile_enabled) RegProfile__record_type_pair(rc, here, lhs_type, rhs_type);
                        REG_DISPATCH_NEXT();
                    }
                }
                goto reg_generic_binary;
            /* Numeric true division (int/float mixes) by a non-zero divisor. */
            REG_CASE(RBC_TRUEDIV)
                if(reg_isnum(&R[B]) && reg_isnum(&R[C])) {
                    const py_f64 divisor = reg_tof64(&R[C]);
                    if(divisor != 0.0) { /* zero keeps the ordinary ZeroDivisionError */
                        if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);
                        py_newfloat(&R[A], reg_tof64(&R[B]) / divisor);
                        REG_DISPATCH_NEXT();
                    }
                }
                goto reg_generic_binary;
            REG_CASE(RBC_ADD)
            REG_CASE(RBC_SUB)
            REG_CASE(RBC_MUL)
            REG_CASE(RBC_POW)
            REG_CASE(RBC_LSHIFT)
            REG_CASE(RBC_RSHIFT)
            REG_CASE(RBC_BITAND)
            REG_CASE(RBC_BITOR)
            REG_CASE(RBC_BITXOR)
            REG_CASE(RBC_MATMUL)
            REG_CASE(RBC_CMP_LT)
            REG_CASE(RBC_CMP_LE)
            REG_CASE(RBC_CMP_EQ)
            REG_CASE(RBC_CMP_NE)
            REG_CASE(RBC_CMP_GT)
            REG_CASE(RBC_CMP_GE)
            reg_generic_binary: {
                py_Type lhs_type = R[B].type;
                py_Type rhs_type = R[C].type;
                if(profile_enabled) RegProfile__record_type_pair(rc, here, lhs_type, rhs_type);
                if(!reg_binary(self, frame, source_ip[here], op, &R[A], &R[B], &R[C])) REG_FAIL();
                reg_maybe_quicken_binary(rc, here, op, lhs_type, rhs_type);
                REG_DISPATCH_NEXT();
            }

            REG_CASE(RBC_ADD_INT)
            REG_CASE(RBC_SUB_INT)
            REG_CASE(RBC_MUL_INT)
            REG_CASE(RBC_ADD_NUM)
            REG_CASE(RBC_SUB_NUM)
            REG_CASE(RBC_MUL_NUM)
            REG_CASE(RBC_CMP_LT_INT)
            REG_CASE(RBC_CMP_LE_INT)
            REG_CASE(RBC_CMP_EQ_INT)
            REG_CASE(RBC_CMP_NE_INT)
            REG_CASE(RBC_CMP_GT_INT)
            REG_CASE(RBC_CMP_GE_INT)
            REG_CASE(RBC_CMP_LT_NUM)
            REG_CASE(RBC_CMP_LE_NUM)
            REG_CASE(RBC_CMP_EQ_NUM)
            REG_CASE(RBC_CMP_NE_NUM)
            REG_CASE(RBC_CMP_GT_NUM)
            REG_CASE(RBC_CMP_GE_NUM) {
                RegOpcode base = reg_specialized_base(op);
                bool handled = false;
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);

                if(reg_is_int_specialization(op) && R[B].type == tp_int && R[C].type == tp_int) {
                    py_i64 lhs = R[B]._i64;
                    py_i64 rhs = R[C]._i64;
                    switch(base) {
                        case RBC_ADD: py_newint(&R[A], lhs + rhs); break;
                        case RBC_SUB: py_newint(&R[A], lhs - rhs); break;
                        case RBC_MUL: py_newint(&R[A], lhs * rhs); break;
                        default: py_newbool(&R[A], reg_compare_i64(base, lhs, rhs)); break;
                    }
                    handled = true;
                } else if(reg_is_num_specialization(op) && reg_isnum(&R[B]) && reg_isnum(&R[C]) &&
                          (R[B].type == tp_float || R[C].type == tp_float)) {
                    py_f64 lhs = reg_tof64(&R[B]);
                    py_f64 rhs = reg_tof64(&R[C]);
                    switch(base) {
                        case RBC_ADD: py_newfloat(&R[A], lhs + rhs); break;
                        case RBC_SUB: py_newfloat(&R[A], lhs - rhs); break;
                        case RBC_MUL: py_newfloat(&R[A], lhs * rhs); break;
                        default: py_newbool(&R[A], reg_compare_f64(base, lhs, rhs)); break;
                    }
                    handled = true;
                }

                if(handled) {
                    runtime_sites[here].misses = 0;
                    break;
                }

                (void)reg_specialization_miss(rc, here, base);
                if(!reg_binary(self, frame, source_ip[here], base, &R[A], &R[B], &R[C])) REG_FAIL();
                REG_DISPATCH_NEXT();
            }

            REG_CASE(RBC_ADD_I8)
            REG_CASE(RBC_SUB_I8)
            REG_CASE(RBC_MUL_I8)
            REG_CASE(RBC_CMP_LT_I8)
            REG_CASE(RBC_CMP_LE_I8)
            REG_CASE(RBC_CMP_EQ_I8)
            REG_CASE(RBC_CMP_NE_I8)
            REG_CASE(RBC_CMP_GT_I8)
            REG_CASE(RBC_CMP_GE_I8) {
            reg_i8: ;
                py_i64 imm = (py_i64)RBC_I8(inst);
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, tp_int);
                if(R[B].type == tp_int) {
                    py_i64 lhs = R[B]._i64;
                    switch(op) {
                        case RBC_ADD_I8: py_newint(&R[A], lhs + imm); break;
                        case RBC_SUB_I8: py_newint(&R[A], lhs - imm); break;
                        case RBC_MUL_I8: py_newint(&R[A], lhs * imm); break;
                        default: py_newbool(&R[A], reg_compare_i64(op, lhs, imm)); break;
                    }
                    break;
                }
                if(R[B].type == tp_float) {
                    py_f64 lhs = R[B]._f64;
                    py_f64 rhs = (py_f64)imm;
                    switch(op) {
                        case RBC_ADD_I8: py_newfloat(&R[A], lhs + rhs); break;
                        case RBC_SUB_I8: py_newfloat(&R[A], lhs - rhs); break;
                        case RBC_MUL_I8: py_newfloat(&R[A], lhs * rhs); break;
                        default: py_newbool(&R[A], reg_compare_f64(op, lhs, rhs)); break;
                    }
                    break;
                }

                py_TValue rhs;
                py_newint(&rhs, imm);
                RegOpcode base;
                switch(op) {
                    case RBC_ADD_I8: base = RBC_ADD; break;
                    case RBC_SUB_I8: base = RBC_SUB; break;
                    case RBC_MUL_I8: base = RBC_MUL; break;
                    case RBC_CMP_LT_I8: base = RBC_CMP_LT; break;
                    case RBC_CMP_LE_I8: base = RBC_CMP_LE; break;
                    case RBC_CMP_EQ_I8: base = RBC_CMP_EQ; break;
                    case RBC_CMP_NE_I8: base = RBC_CMP_NE; break;
                    case RBC_CMP_GT_I8: base = RBC_CMP_GT; break;
                    case RBC_CMP_GE_I8: base = RBC_CMP_GE; break;
                    default: c11__unreachable();
                }
                if(!reg_binary(self, frame, source_ip[here], base, &R[A], &R[B], &rhs)) REG_FAIL();
                REG_DISPATCH_NEXT();
            }

            /* The _COMMIT forms run as their base instruction (see LOAD_GLOBAL). */
            REG_CASE(RBC_ADD_I8_COMMIT)
            REG_CASE(RBC_SUB_I8_COMMIT)
            REG_CASE(RBC_MUL_I8_COMMIT)
                op = op == RBC_ADD_I8_COMMIT ? RBC_ADD_I8 : op == RBC_SUB_I8_COMMIT ? RBC_SUB_I8 : RBC_MUL_I8;
                goto reg_i8;

            REG_CASE(RBC_CMP_BRANCH) {
                RegBytecode ext = code[pc++];
                c11__rtassert(RBC_OP(ext) == RBC_SUPER_DATA);
                RegOpcode cmp = reg_compare_code_opcode(C);
                int truth;
                /* Operand types let the JIT keep compare-branches inside numeric regions. */
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[A].type, R[B].type);
                if(R[A].type == tp_int && R[B].type == tp_int) {
                    truth = reg_compare_i64(cmp, R[A]._i64, R[B]._i64);
                } else if(reg_isnum(&R[A]) && reg_isnum(&R[B])) {
                    truth = reg_compare_f64(cmp, reg_tof64(&R[A]), reg_tof64(&R[B]));
                } else {
                    py_TValue result;
                    REG_SYNC_IP();
                    if(!RegVM__slow_binary(cmp, &result, &R[A], &R[B])) REG_FAIL();
                    truth = tinypy_ceval_bool(&result);
                    if(truth < 0) REG_FAIL();
                }
                bool branch_on_true = (C & REG_CMP_BRANCH_TRUE) != 0;
                bool take = (truth != 0) == branch_on_true;
                if(profile_enabled) RegProfile__record_branch(rc, here, take);
                if(take) {
                    REG_BRANCH_TO((here + 1) + RBC_SBX(ext));
                } else {
                    pc += RBC_A(ext);
                }
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_CMP_I8_BRANCH) {
                RegBytecode ext = code[pc++];
                c11__rtassert(RBC_OP(ext) == RBC_SUPER_DATA);
                RegOpcode cmp = reg_compare_code_opcode(C);
                py_i64 imm = (py_i64)(int8_t)B;
                int truth;
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[A].type, tp_int);
                if(R[A].type == tp_int) {
                    truth = reg_compare_i64(cmp, R[A]._i64, imm);
                } else if(R[A].type == tp_float) {
                    truth = reg_compare_f64(cmp, R[A]._f64, (py_f64)imm);
                } else {
                    py_TValue rhs;
                    py_newint(&rhs, imm);
                    py_TValue result;
                    REG_SYNC_IP();
                    if(!RegVM__slow_binary(cmp, &result, &R[A], &rhs)) REG_FAIL();
                    truth = tinypy_ceval_bool(&result);
                    if(truth < 0) REG_FAIL();
                }
                bool branch_on_true = (C & REG_CMP_BRANCH_TRUE) != 0;
                bool take = (truth != 0) == branch_on_true;
                if(profile_enabled) RegProfile__record_branch(rc, here, take);
                if(take) {
                    REG_BRANCH_TO((here + 1) + RBC_SBX(ext));
                } else {
                    pc += RBC_A(ext);
                }
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_SUPER_DATA) c11__abort("entered register superinstruction payload");

            REG_CASE(RBC_IS)
            REG_CASE(RBC_IS_NOT) {
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);
                bool value = py_isidentical(&R[B], &R[C]);
                if(op == RBC_IS_NOT) value = !value;
                py_newbool(&R[A], value);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_CONTAINS)
            REG_CASE(RBC_NOT_CONTAINS)
                REG_SYNC_IP();
                /* Container and needle types: native regions probe dicts inline. */
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);
                if(!reg_exec_contains(self, &R[A], &R[B], &R[C], op == RBC_NOT_CONTAINS))
                    REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_NEG)
                /* The operand type lets the JIT keep negations inside numeric regions. */
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[B].type);
                REG_SYNC_IP();
                if(!tinypy_callmagic(__neg__, 1, &R[B])) REG_FAIL();
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_NOT) {
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[B].type);
                REG_SYNC_IF_DYNAMIC_TRUTH(&R[B]);
                int value = tinypy_ceval_bool(&R[B]);
                if(value < 0) REG_FAIL();
                py_newbool(&R[A], !value);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_INVERT)
                if(profile_enabled) RegProfile__record_type_pair(rc, here, R[B].type, R[B].type);
                if(R[B].type == tp_int) {
                    py_newint(&R[A], ~R[B]._i64);
                } else {
                    REG_SYNC_IP();
                    if(!tinypy_callmagic(__invert__, 1, &R[B])) REG_FAIL();
                    R[A] = self->last_retval;
                }
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_GET_ITER)
                REG_SYNC_IP();
                if(!py_iter(&R[B])) REG_FAIL();
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_FOR_ITER) {
                py_Type iterator_type = R[A].type;
                if(iterator_type == tp_generator ||
                   (iterator_type != tp_array2d_like_iterator && iterator_type != tp_list_iterator &&
                    iterator_type != tp_tuple_iterator && iterator_type != tp_dict_iterator &&
                    iterator_type != tp_range_iterator && iterator_type != tp_str_iterator)) {
                    REG_SYNC_IP();
                }
                int res = tinypy_ceval_next(&R[A]);
                if(res < 0) REG_FAIL();
                if(profile_enabled) RegProfile__record_branch(rc, here, res == 0);
                if(res) {
                    R[A + 1] = self->last_retval;
                    REG_FOR_STORE_ITEM();
                } else {
                    REG_BRANCH_TO(here + RBC_SBX(inst));
                }

                RegOpcode specialized = reg_iterator_specialization(iterator_type);
                if(specialized != RBC_NOP && RBC_OP(code[here]) == RBC_FOR_ITER) {
                    RegRuntimeSite* site = &runtime_sites[here];
                    if(reg_observe(site, (uint32_t)(uint16_t)iterator_type)) {
                        reg_mark_quickened(rc, here, specialized);
                    }
                }
                REG_DISPATCH_NEXT();
            }

            /*
             * The common iterators step in place: the item goes straight into
             * R[A + 1], with no call and no round trip through py_retval().
             * Any other iterator type takes the shared path below, which also
             * counts the specialization miss.
             */
            REG_CASE(RBC_FOR_RANGE)
                if(TINYPY_REGVM_LIKELY(R[A].type == tp_range_iterator)) {
                    RangeIterator* it = py_touserdata(&R[A]);
                    const py_i64 current = it->current;
                    const bool more = it->range.step > 0 ? current < it->range.stop
                                                         : current > it->range.stop;
                    if(TINYPY_REGVM_UNLIKELY(runtime_sites[here].misses)) runtime_sites[here].misses = 0;
                    if(profile_enabled) RegProfile__record_branch(rc, here, !more);
                    if(more) {
                        it->current = RangeIterator__advance(it, current);
                        py_newint(&R[A + 1], current);
                        REG_FOR_STORE_ITEM();
                    } else {
                        REG_BRANCH_TO(here + RBC_SBX(inst));
                    }
                    REG_DISPATCH_NEXT();
                }
                goto reg_for_specialized;
            REG_CASE(RBC_FOR_LIST)
                if(TINYPY_REGVM_LIKELY(R[A].type == tp_list_iterator)) {
                    list_iterator* it = py_touserdata(&R[A]);
                    const bool more = it->index < it->vec->length;
                    if(TINYPY_REGVM_UNLIKELY(runtime_sites[here].misses)) runtime_sites[here].misses = 0;
                    if(profile_enabled) RegProfile__record_branch(rc, here, !more);
                    if(more) {
                        List__load((List*)it->vec, it->index++, &R[A + 1]);
                        REG_FOR_STORE_ITEM();
                    } else {
                        REG_BRANCH_TO(here + RBC_SBX(inst));
                    }
                    REG_DISPATCH_NEXT();
                }
                goto reg_for_specialized;
            REG_CASE(RBC_FOR_TUPLE)
                if(TINYPY_REGVM_LIKELY(R[A].type == tp_tuple_iterator)) {
                    tuple_iterator* it = py_touserdata(&R[A]);
                    const bool more = it->index < it->length;
                    if(TINYPY_REGVM_UNLIKELY(runtime_sites[here].misses)) runtime_sites[here].misses = 0;
                    if(profile_enabled) RegProfile__record_branch(rc, here, !more);
                    if(more) {
                        R[A + 1] = it->p[it->index++];
                        REG_FOR_STORE_ITEM();
                    } else {
                        REG_BRANCH_TO(here + RBC_SBX(inst));
                    }
                    REG_DISPATCH_NEXT();
                }
                goto reg_for_specialized;
            REG_CASE(RBC_FOR_GENERATOR)
            REG_CASE(RBC_FOR_ARRAY2D)
            REG_CASE(RBC_FOR_DICT)
            REG_CASE(RBC_FOR_DICT_UNPACK)
            REG_CASE(RBC_FOR_UNPACK)
            REG_CASE(RBC_FOR_STR)
            reg_for_specialized: {
                /* FOR_UNPACK steps any iterator here (reg_specialized_next), then
                 * unpacks out of line: the in-place handlers above stay small. */
                if(op == RBC_FOR_GENERATOR || op == RBC_FOR_UNPACK) REG_SYNC_IP();
                if((op == RBC_FOR_DICT || op == RBC_FOR_DICT_UNPACK || op == RBC_FOR_UNPACK) &&
                   R[A].type == tp_dict_iterator && !slow_checks && !reg_slow_checks(self)) {
                    /* `for k, v in d.items()`: the unpack that consumes the item
                     * temporary receives key and value directly, no pair tuple. */
                    const RegBytecode next = code[pc];
                    if(RBC_OP(next) == RBC_UNPACK_SEQUENCE && RBC_B(next) == A + 1u && RBC_C(next) == 2) {
                        const int res = dict_items__iternext2(&R[A], &R[RBC_A(next)]);
                        if(res != -2) {
                            if(res < 0) REG_FAIL();
                            if(op == RBC_FOR_DICT || op == RBC_FOR_UNPACK)
                                reg_rewrite_opcode(rc, here, RBC_FOR_DICT_UNPACK);
                            runtime_sites[here].misses = 0;
                            if(profile_enabled) RegProfile__record_branch(rc, here, res == 0);
                            if(res) pc++; /* the unpack is done */
                            else REG_BRANCH_TO(here + RBC_SBX(inst));
                            REG_DISPATCH_NEXT();
                        }
                    }
                }
                int res = reg_specialized_next(op, &R[A]);
                if(res == -2) {
                    if(op != RBC_FOR_UNPACK) (void)reg_specialization_miss(rc, here, RBC_FOR_ITER);
                    REG_SYNC_IP();
                    res = tinypy_ceval_next(&R[A]);
                } else {
                    runtime_sites[here].misses = 0;
                }
                if(res < 0) REG_FAIL();
                if(profile_enabled) RegProfile__record_branch(rc, here, res == 0);
                if(res) {
                    R[A + 1] = self->last_retval;
                    REG_FOR_UNPACK_ITEM();
                } else {
                    REG_BRANCH_TO(here + RBC_SBX(inst));
                }
                REG_DISPATCH_NEXT();
            }

            REG_CASE(RBC_JUMP) REG_BRANCH_TO(here + RBC_SBX(inst)); REG_DISPATCH_NEXT();
            REG_CASE(RBC_JUMP_IF_FALSE)
            REG_CASE(RBC_JUMP_IF_TRUE)
            REG_CASE(RBC_JUMP_IF_TRUE_OR_POP)
            REG_CASE(RBC_JUMP_IF_FALSE_OR_POP) {
                REG_SYNC_IF_DYNAMIC_TRUTH(&R[A]);
                int value = tinypy_ceval_bool(&R[A]);
                if(value < 0) REG_FAIL();
                bool take = op == RBC_JUMP_IF_FALSE || op == RBC_JUMP_IF_FALSE_OR_POP ? !value : value;
                if(profile_enabled) RegProfile__record_branch(rc, here, take);
                if(take) REG_BRANCH_TO(here + RBC_SBX(inst));
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_SHORTCUT_IF_FALSE_OR_POP) {
                REG_SYNC_IF_DYNAMIC_TRUTH(&R[A + 1]);
                int value = tinypy_ceval_bool(&R[A + 1]);
                if(value < 0) REG_FAIL();
                bool take = !value;
                if(profile_enabled) RegProfile__record_branch(rc, here, take);
                if(take) {
                    py_newbool(&R[A], false);
                    REG_BRANCH_TO(here + RBC_SBX(inst));
                }
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_JUMP_IF_NOT_MATCH) {
                REG_SYNC_IP();
                /* A case is a value comparison, like `if subject == candidate`.
                 * py_equal's identity shortcut is for container membership;
                 * here even identical objects must get to run __eq__. */
                if(!py_eq(&R[A], &R[A + 1])) REG_FAIL();
                int equal = py_bool(py_retval());
                if(equal < 0) REG_FAIL();
                bool take = !equal;
                if(profile_enabled) RegProfile__record_branch(rc, here, take);
                if(take) REG_BRANCH_TO(here + RBC_SBX(inst));
                REG_DISPATCH_NEXT();
            }

            REG_CASE(RBC_CALL)
            REG_CASE(RBC_CALL_IC)
                REG_SYNC_IP();
                if(!reg_exec_call(self, rc, R, frame_limit, here, op, A, B, C, profile_enabled, true))
                    REG_FAIL();
                /* The callee may have started tracing or armed a watchdog. */
                if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self) && !slow_checks)) {
                    slow_checks = true;
                    pc_limit = 0;
                    jit_enabled = profile_enabled = false;
                }
                /* `x = f(...)`: the MOVE that stores the result usually comes
                 * next. Run it here and save its dispatch, like the FOR_*
                 * item stores (traced execution still steps it). */
                if(TINYPY_REGVM_LIKELY(!slow_checks)) {
                    const RegBytecode _next = code[pc];
                    if(RBC_OP(_next) == RBC_MOVE && RBC_B(_next) == A) {
                        R[RBC_A(_next)] = R[A];
                        pc++;
                    }
                }
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_LIST_APPEND)
                py_list_append(&R[A], &R[B]);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_DICT_ADD)
                REG_SYNC_IP();
                if(!py_dict_setitem(&R[A], &R[B], &R[C])) REG_FAIL();
                REG_DISPATCH_NEXT();

            REG_CASE(RBC_UNPACK_SEQUENCE)
                REG_SYNC_IP();
                if(!RegVM__slow_unpack_sequence(&R[B], &R[A], C)) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_MATCH_PATTERN)
                REG_SYNC_IP();
                if(!RegVM__slow_match_pattern(&R[B], &R[C], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_UNPACK_EX)
                REG_SYNC_IP();
                if(!RegVM__slow_unpack_ex(&R[A], &R[A], C, B)) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_FORMAT_STRING) {
                REG_SYNC_IP();
                py_Ref spec = (py_Ref)&REG_CONSTS[RBC_BX(inst)];
                if(!tinypy_format_object(self, &R[A], py_tosv(spec))) REG_FAIL();
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();
            }

            REG_CASE(RBC_RETURN)
                self->last_retval = R[A];
                VM__pop_frame(self);
                return RES_RETURN;
            REG_CASE(RBC_RETURN_NONE)
                py_newnone(&self->last_retval);
                VM__pop_frame(self);
                return RES_RETURN;
            REG_CASE(RBC_RAISE)
                REG_SYNC_IP();
                if(B == 3) {
                    py_Ref handled = Frame__handled_exception(frame);
                    if(!handled) {
                        RuntimeError("No active exception to reraise");
                        REG_FAIL();
                    }
                    self->unhandled_exc = *handled;
                    goto reg_unwind;
                } else if(B == 0) {
                    /* raise X: instantiate a class, then require a BaseException. */
                    if(py_istype(&R[A], tp_type)) {
                        if(!py_tpcall(py_totype(&R[A]), 0, NULL)) REG_FAIL();
                        R[A] = self->last_retval;
                    }
                    if(!py_isinstance(&R[A], tp_BaseException)) {
                        TypeError("exceptions must derive from BaseException");
                        REG_FAIL();
                    }
                    py_raise(&R[A]);
                } else if(B == 1) {
                    if(!py_str(&R[A])) REG_FAIL();
                    py_exception(tp_AssertionError, "%s", py_tostr(py_retval()));
                } else {
                    py_exception(tp_AssertionError, "");
                }
                REG_FAIL();

            /*************** exception handling ***************/
            REG_CASE(RBC_BEGIN_TRY)
                Frame__begin_try(frame, here + RBC_SBX(inst));
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_END_TRY)
                c11_vector__pop(&frame->exc_stack);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_HANDLE_EXCEPTION) {
                FrameExcInfo* info = Frame__top_exc_info(frame);
                assert(info != NULL && py_isnil(&info->exc));
                info->exc = self->unhandled_exc;
                py_newnil(&self->unhandled_exc);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_EXCEPTION_MATCH) {
                REG_SYNC_IP();
                int matched = reg_exception_match(frame, &R[B]);
                if(matched < 0) REG_FAIL();
                py_newbool(&R[A], matched);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_PUSH_EXCEPTION) {
                FrameExcInfo* info = Frame__top_exc_info(frame);
                assert(info != NULL && !py_isnil(&info->exc));
                R[A] = info->exc;
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_RE_RAISE) {
                /* HANDLE_EXCEPTION took the exception out of flight; put it back. */
                assert(py_isnil(&self->unhandled_exc));
                FrameExcInfo* info = Frame__top_exc_info(frame);
                assert(info != NULL && !py_isnil(&info->exc));
                self->unhandled_exc = info->exc;
                c11_vector__pop(&frame->exc_stack);
                goto reg_unwind;
            }

            /*************** suspension ***************/
            REG_CASE(RBC_YIELD)
                if(B) {
                    py_newnone(&self->last_retval);
                } else {
                    self->last_retval = R[A];
                }
                REG_SYNC_IP();
                resume->pc = pc;
                resume->yielded = true;
                return RES_YIELD;
            REG_CASE(RBC_YIELD_RESUME)
                R[A] = *resume->sent;
                py_newnone(resume->sent);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_GET_AWAITABLE)
                REG_SYNC_IP();
                if(!tinypy_getawaitable(&R[B])) REG_FAIL();
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_AWAIT) {
                REG_SYNC_IP();
                bool throwing = resume->throwing;
                resume->throwing = false;
                int result = tinypy_resume_iterator(&R[A], resume->sent, throwing);
                py_newnone(resume->sent);
                if(result < 0) REG_FAIL();
                if(result) {
                    /* The delegate suspended: resume by re-entering this AWAIT. */
                    resume->pc = here;
                    resume->yielded = false;
                    return RES_YIELD;
                }
                R[A] = self->last_retval;
                if(py_isnil(&R[A])) py_newnone(&R[A]);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_GET_AITER)
                REG_SYNC_IP();
                if(!reg_get_aiter(self, &R[A], &R[B])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_GET_ANEXT)
                REG_SYNC_IP();
                if(!reg_get_anext(self, &R[A], &R[B])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_END_ASYNC_FOR) {
                FrameExcInfo* info = Frame__top_exc_info(frame);
                assert(info != NULL && !py_isnil(&info->exc));
                if(!py_isinstance(&info->exc, tp_StopAsyncIteration)) {
                    self->unhandled_exc = info->exc;
                    c11_vector__pop(&frame->exc_stack);
                    goto reg_unwind;
                }
                c11_vector__pop(&frame->exc_stack);
                pc = here + RBC_SBX(inst);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_ASYNC_WITH_ENTER)
                REG_SYNC_IP();
                if(!reg_async_with_enter(self, &R[A], &R[B])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_ASYNC_WITH_EXIT)
                REG_SYNC_IP();
                if(!reg_async_with_exit(self, frame, frame_limit, &R[A], B != 0)) REG_FAIL();
                REG_DISPATCH_NEXT();

            /*************** module, class body and exec/eval code ***************/
            REG_CASE(RBC_PRINT_EXPR)
                REG_SYNC_IP();
                if(!reg_print_expr(self, &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_NAME)
                REG_SYNC_IP();
                if(!reg_load_name(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_STORE_NAME)
                REG_SYNC_IP();
                if(!reg_store_name(frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_DELETE_NAME)
                REG_SYNC_IP();
                if(!reg_delete_name(frame, REG_NAMES[RBC_BX(inst)])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_LOAD_CLASS_GLOBAL)
                REG_SYNC_IP();
                if(!reg_load_class_global(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_IMPORT_PATH)
                REG_SYNC_IP();
                if(!reg_import_path(self, (py_Ref)&REG_CONSTS[RBC_BX(inst)], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_IMPORT_STAR)
                REG_SYNC_IP();
                if(!reg_import_star(frame, &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_BEGIN_CLASS)
                REG_SYNC_IP();
                if(!reg_begin_class(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_END_CLASS)
                REG_SYNC_IP();
                if(!reg_end_class(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_STORE_CLASS_ATTR)
                c11__rtassert(self->curr_class != NULL);
                /* R[A] can be a function, classmethod or custom decorator. */
                py_setdict(self->curr_class, REG_NAMES[RBC_BX(inst)], &R[A]);
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_ADD_CLASS_ANNOTATION)
                REG_SYNC_IP();
                if(!reg_add_class_annotation(self, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
                REG_DISPATCH_NEXT();

            /*************** sets, star arguments, with ***************/
            REG_CASE(RBC_BUILD_SET)
                REG_SYNC_IP();
                if(!reg_build_set(self, frame_limit, &R[A], &R[B], C)) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_SET_ADD)
                REG_SYNC_IP();
                if(!reg_set_add(self, frame_limit, &R[A], &R[B])) REG_FAIL();
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_UNARY_STAR) {
                py_TValue value = R[B];
                int* level = py_newobject(&R[A], tp_star_wrapper, 1, sizeof(int));
                *level = C;
                py_setslot(&R[A], 0, &value);
                REG_DISPATCH_NEXT();
            }
            REG_CASE(RBC_CALL_VARGS)
                REG_SYNC_IP();
                if(!reg_exec_call_vargs(self, R, frame_limit, A, B, C)) REG_FAIL();
                if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self) && !slow_checks)) {
                    slow_checks = true;
                    pc_limit = 0;
                    jit_enabled = profile_enabled = false;
                }
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_WITH_ENTER)
                REG_SYNC_IP();
                if(!reg_with_call(self, frame_limit, &R[B], __enter__)) REG_FAIL();
                R[A] = self->last_retval;
                REG_DISPATCH_NEXT();
            REG_CASE(RBC_WITH_EXIT)
                REG_SYNC_IP();
                if(!reg_with_call(self, frame_limit, &R[A], __exit__)) REG_FAIL();
                REG_DISPATCH_NEXT();

            default: c11__unreachable();
        }
    }
    if((uint32_t)pc < (uint32_t)code_length) {
        /* Slow mode (pc_limit == 0): trace/watchdog step, then run the instruction.
         * All of it lives in one cold helper; any extra state or control edge
         * here perturbs the register allocation of the whole dispatch loop. */
        here = pc;
        switch(reg_slow_prelude(self, frame, rc, R, here)) {
            case REG_SLOW_FAIL: REG_FAIL();
            case REG_SLOW_DONE: ++pc; goto reg_loop;
            default: break;
        }
        goto reg_dispatch_one;
    }
    c11__abort("register bytecode fell off the end without RETURN");

reg_fail:
    reg_push_traceback(self, frame, source_ip[here]);
reg_unwind:
    /* Already recorded in the traceback (or re-raised): find a handler. */
    self->curr_function = NULL;
    if(frame->exc_stack.length > 0) {
        int32_t handler = Frame__find_handler(frame, &self->unhandled_exc);
        if(handler >= 0) {
            self->stack.sp = frame_limit;
            pc = handler;
            goto reg_loop;
        }
    }
    return RegVM__unwind_frame(self, frame);

#undef REG_CURRENT_FN
#undef REG_DECL
#undef REG_CONSTS
#undef REG_NAMES
#undef REG_VARNAMES
#undef REG_FUNC_DECLS
#undef REG_CASE
#undef REG_DISPATCH_NEXT
#undef REG_SYNC_IF_DYNAMIC_TRUTH
#undef REG_FOR_STORE_ITEM
#undef REG_FOR_UNPACK_ITEM
#undef REG_BRANCH_TO
#undef REG_FAIL
#undef REG_SYNC_IP
}

FrameResult VM__run_top_frame(VM* self) {
    RegCode* code;
    if(TINYPY_REGVM_UNLIKELY(!RegVM__can_run_frame(self->top_frame, &code)))
        return reg_cannot_run(self, self->top_frame);
    return reg_run(self, code, -1, NULL);
}
