#include "tinypy/compiler/hir_parser.h"
#include "tinypy/compiler/hir_ea.h"
#include "tinypy/compiler/hir_version.h"
#include "tinypy/compiler/hir_class.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/regfusion.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/memo.h"
#include "tinypy/interpreter/regprofile.h"
#include "tinypy/interpreter/perf.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/regvm_slow.h"

#if TINYPY_REGVM_DISPATCH_TAILCALL
/*
 * Tail-call dispatch (perf.h): every instruction handler is a preserve_none
 * function taking the activation's hot state as arguments and the rest
 * through a RegExec (regvm_handlers.inc; the dispatch region below).
 *
 * The code is threaded: RegCode::handlers holds one RegEntry per instruction
 * (the handler, a copy of the instruction word and its source ip), `ip`
 * points at the entry being executed and `base` at the array it lives in
 * (the slow-mode array once tracing started). Going to the next instruction
 * is `ip + 1`: no index scaling, no opcode extraction, no table lookup.
 */
typedef struct RegExec RegExec;
typedef struct RegEntry RegEntry;
#define REG_HANDLER_PARAMS                                                                         \
    RegExec *ex, VM *self, py_Frame *frame, py_TValue *R, const RegEntry *ip, RegBytecode inst,    \
        const RegEntry *ipbase
#define REG_HANDLER_ARGS ex, self, frame, R, ip, inst, ipbase
typedef FrameResult (TINYPY_REGVM_PRESERVE_NONE* RegHandler)(REG_HANDLER_PARAMS);
struct RegEntry {
    RegHandler fn;
    RegBytecode inst; /* == code[pc]; reg_rewrite_opcode() keeps it in step */
    int32_t source;   /* source_ip[pc], or -1 */
};
static const RegHandler reg_tc_table[RBC__COUNT];
#if TINYPY_REGVM_REPLICAS >= 2
/* Replica k (1-based) of each replicated handler, NULL where there is none. */
static const RegHandler reg_tc_replica[TINYPY_REGVM_REPLICAS - 1][RBC__COUNT];
#endif
#if TINYPY_REGVM_PROFILED_SET
/* The same two tables for the profiling handler set (reg_hp_*). */
static const RegHandler reg_tcp_table[RBC__COUNT];
#if TINYPY_REGVM_REPLICAS >= 2
static const RegHandler reg_tcp_replica[TINYPY_REGVM_REPLICAS - 1][RBC__COUNT];
#endif
#endif
/* The handler for `op` at instruction `pc`: the primary one or one of its replicas. */
static TINYPY_INLINE RegHandler reg_tc_copy(RegOpcode op, int32_t pc, bool profiled) {
#if TINYPY_REGVM_PROFILED_SET
    const RegHandler* table = profiled ? reg_tcp_table : reg_tc_table;
#else
    const RegHandler* table = reg_tc_table;
    (void)profiled;
#endif
#if TINYPY_REGVM_REPLICAS >= 2
    const unsigned k = (unsigned)pc % (unsigned)TINYPY_REGVM_REPLICAS;
    if(k != 0) {
#if TINYPY_REGVM_PROFILED_SET
        RegHandler fn = profiled ? reg_tcp_replica[k - 1][op] : reg_tc_replica[k - 1][op];
#else
        RegHandler fn = reg_tc_replica[k - 1][op];
#endif
        if(fn != NULL) return fn;
    }
#else
    (void)pc;
#endif
    return table[op];
}
#endif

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

/*
 * Userdata of a builtin object whose slot count is fixed by its type (list and
 * range iterator: 0, list/tuple iterators: 1): a constant offset instead of
 * py_touserdata()'s slot-count arithmetic, in the hottest handlers.
 */
static TINYPY_INLINE void* reg_fixed_userdata(const py_TValue* v, int slots) {
    assert(v->is_ptr && v->_obj->slots == slots);
    return v->_obj->flex + sizeof(py_TValue) * (size_t)slots;
}

static TINYPY_INLINE bool reg_isnum(const py_TValue* v) {
    return v->type == tp_int || v->type == tp_float;
}

static TINYPY_INLINE py_f64 reg_tof64(const py_TValue* v) {
    return v->type == tp_int ? (py_f64)v->_i64 : v->_f64;
}

static TINYPY_INLINE uintptr_t reg_shape_identity(py_Ref value) {
    if(value == NULL || !value->is_ptr || value->_obj == NULL) return (uintptr_t)0;
    ShapeStorage* storage = ShapeObject__storage(value->_obj);
    return storage == NULL ? (uintptr_t)0 : (uintptr_t)storage->shape;
}

static TINYPY_INLINE uintptr_t reg_call_identity(py_Ref callable) {
    if(callable->type == tp_nativefunc) return (uintptr_t)callable->_cfunc;
    if(callable->type == tp_function) return (uintptr_t)callable->_obj;
    return (uintptr_t)(uint16_t)callable->type;
}

/* UNPACK_SEQUENCE profile (a shape observation): the sequence's length in the
 * low 16 bits and, for a list, its compact item type above. Native regions
 * unpack a tuple or list the interpreter always saw with the unpacked count
 * in place (native.c profile_unpack_imm). */
static TINYPY_INLINE uintptr_t reg_unpack_identity(py_Ref value) {
    if(value->type == tp_tuple) {
        const int n = py_tuple_len(value);
        return (uintptr_t)(n > 0xFFFF ? 0xFFFF : n);
    }
    if(value->type == tp_list) {
        const List* list = py_touserdata(value);
        const int n = list->length;
        return (uintptr_t)(n > 0xFFFF ? 0xFFFF : n) | ((uintptr_t)(uint16_t)list->item_type << 16);
    }
    return (uintptr_t)0xFFFFFFFFu;
}

/* FOR_UNPACK profile (a shape observation): the iterator type and, for a list
 * iterator, its list's compact item type (bit 16 set). Native regions iterate
 * a list the interpreter always saw in registers (native.c profile_list_iterator). */
/* A list iterator over an exact list: its list's storage as 0 (values), 1
 * (bools), 2 (ints), 3 (floats); -1: anything else. */
static TINYPY_INLINE int reg_list_iter_storage(py_Ref it) {
    if(it->type != tp_list_iterator || !it->is_ptr || it->_obj->slots != 1) return -1;
    py_TValue* list = PyObject__slots(it->_obj);
    if(list->type != tp_list) return -1;
    const py_Type item = ((const List*)py_touserdata(list))->item_type;
    return item == tp_bool ? 1 : item == tp_int ? 2 : item == tp_float ? 3 : 0;
}

/* A list as the profile knows it: its storage (the items' type when it is
 * compact), bit 16 set. */
static TINYPY_INLINE uintptr_t reg_list_identity(py_Ref list) {
    return (uintptr_t)(uint16_t)((const List*)py_touserdata(list))->item_type | 0x10000u;
}

static TINYPY_INLINE uintptr_t reg_iter_identity(py_Ref it) {
    if(it->type == tp_list_iterator && it->is_ptr && it->_obj->slots == 1) {
        py_TValue* list = PyObject__slots(it->_obj);
        if(list->type == tp_list)
            return (uintptr_t)(uint16_t)((const List*)py_touserdata(list))->item_type | 0x10000u;
    }
    /* enumerate over a list iterator, zip of two (not strict): bit 16 and the
     * storages (two bits each). Native regions step these in registers too
     * (native.c region_pair_iterator). */
    uintptr_t counted = 0;
    if(it->type == tp_enumerate && it->is_ptr && it->_obj->slots == 2) {
        py_TValue* slots = PyObject__slots(it->_obj);
        if(slots[1].type != tp_int) return (uintptr_t)0xFFFFFFFFu;
        const int storage = reg_list_iter_storage(&slots[0]);
        if(storage >= 0) return 0x10000u | (uintptr_t)storage;
        /* enumerate(zip(list, list)): bit 17 as well. */
        counted = 0x20000u;
        it = &slots[0];
    }
    if(it->type == tp_zip && it->is_ptr && it->_obj->slots == 2) {
        py_TValue* slots = PyObject__slots(it->_obj);
        if(slots[0].type == tp_tuple && py_tuple_len(&slots[0]) == 2 && slots[1].type == tp_bool && !slots[1]._bool) {
            py_TValue* first = py_tuple_getitem(&slots[0], 0);
            py_TValue* second = py_tuple_getitem(&slots[0], 1);
            const int a = reg_list_iter_storage(first), b = reg_list_iter_storage(second);
            if(a >= 0 && b >= 0 && first->_obj != second->_obj)
                return 0x10000u | counted | (uintptr_t)a | ((uintptr_t)b << 2);
        }
    }
    return (uintptr_t)0xFFFFFFFFu;
}

uintptr_t RegVM__iter_identity(py_Ref it) { return reg_iter_identity(it); }


static TINYPY_INLINE RegRuntimeSite* reg_runtime_site(RegCode* code, int32_t pc) {
    assert(pc >= 0 && pc < code->runtime_sites.length);
    return c11__at(RegRuntimeSite, &code->runtime_sites, pc);
}

static TINYPY_INLINE void reg_rewrite_opcode(RegCode* code, int32_t pc, RegOpcode op) {
    RegBytecode* word = c11__at(RegBytecode, &code->code, pc);
    *word = (*word & ~UINT32_C(0xFF)) | (uint32_t)op;
#if TINYPY_REGVM_DISPATCH_TAILCALL
    if(code->handlers) {
        RegEntry* entry = (RegEntry*)code->handlers + pc;
        entry->fn = reg_tc_copy(op, pc, false);
        entry->inst = *word;
    }
    if(code->prof_handlers) {
        RegEntry* entry = (RegEntry*)code->prof_handlers + pc;
        entry->fn = reg_tc_copy(op, pc, true);
        entry->inst = *word;
    }
    if(code->slow_handlers) ((RegEntry*)code->slow_handlers)[pc].inst = *word;
#endif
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

static TINYPY_INLINE RegOpcode reg_specialized_base(RegOpcode op) {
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


static TINYPY_INLINE bool reg_is_int_specialization(RegOpcode op) {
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

static TINYPY_INLINE bool reg_is_num_specialization(RegOpcode op) {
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

static TINYPY_INLINE bool reg_compare_i64(RegOpcode op, py_i64 a, py_i64 b) {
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

static TINYPY_INLINE bool reg_compare_f64(RegOpcode op, py_f64 a, py_f64 b) {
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

static TINYPY_INLINE RegOpcode reg_compare_code_opcode(uint8_t code) {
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
    if(!type_namespace || type_namespace == tp_int || type_namespace == tp_float)
        self->reg_numeric_unary = reg_method_is(tp_int, __neg__, tinypy_int__neg__) &&
                                  reg_method_is(tp_float, __neg__, tinypy_float__neg__) &&
                                  reg_method_is(tp_int, __pos__, tinypy_int__pos__) &&
                                  reg_method_is(tp_float, __pos__, tinypy_float__pos__);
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
        if(object->is_ptr) {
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
        if(!object->is_ptr || !PyObject__is_shaped(object->_obj)) return 0;
        /* The object itself, or the block its fields moved to (shape.h). The
         * slot is one of the shape's: the fill looked it up there. */
        ShapeStorage* shaped = ShapeObject__fields(object->_obj);
        if((uintptr_t)shaped->shape != cache->guard0) return 0;
        py_Ref value = &shaped->values[cache->index0];
        if(py_isnil(value)) return 0;
        *out = *value;
        return 1;
    }

    if(cache->variant == REG_ATTR_CACHE_DATA_DESCRIPTOR) {
        if(!tinypy_descriptor_get((py_Ref)cache->guard1, cache->slot, object, false, name)) return -1;
        *out = self->last_retval;
        return 1;
    }

    if(object->is_ptr && PyObject__has_namespace(object->_obj)) {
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
    if(before == NULL || !object->is_ptr || !PyObject__is_shaped(object->_obj)) return false;

    Shape* after = ShapeObject__fields(object->_obj)->shape;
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
    /* A transition writes a slot the storage may not have room for: what its
     * size byte must be at least (ShapeStorage__has_room). */
    if(variant == REG_STORE_ATTR_CACHE_TRANSITION) cache->index1 = TINYPY_SHAPE_ROOM(slot);
    /* The node whose type every store into the slot keeps (Shape::field_type). */
    Shape* node = Shape__slot_node(after, (unsigned)slot);
    if(node == NULL) return false;
    cache->version1 = (uint64_t)(uintptr_t)node;
    return true;
}

static TINYPY_INLINE bool reg_store_attr_cache_apply(VM* self,
                                       py_Ref object,
                                       py_Ref value,
                                       const RegInlineCache* cache) {
    if(cache == NULL || cache->kind != REG_IC_KIND_STORE_ATTR || object->type != cache->type ||
       self->type_version != cache->version0 || !object->is_ptr || !PyObject__is_shaped(object->_obj))
        return false;
    ShapeStorage* storage = ShapeObject__fields(object->_obj);
    if((uintptr_t)storage->shape != cache->guard0) return false;
    if(cache->variant == REG_STORE_ATTR_CACHE_TRANSITION) {
        /* No room: the generic path grows the storage (or moves the fields out). */
        if((uint32_t)((const PyObject*)storage)->size_8b < cache->index1) return false;
        storage->shape = (Shape*)cache->guard1;
    } else if(cache->variant != REG_STORE_ATTR_CACHE_SLOT) {
        return false;
    }
    PyObject__write_barrier_value(object->_obj, value);
    Shape* node = (Shape*)(uintptr_t)cache->version1;
    if(node->field_type != value->type) Shape__retype(tinypy_type_shape_arena(object->type), node, value->type);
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
    if(ti->getunboundmethod != NULL || ti->getattribute != NULL) return false;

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
    if(PyObject__is_shaped(obj)) {
        Shape* shape = ShapeObject__fields(obj)->shape;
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
    /* A callee with fewer registers than the caller has above its window (a
     * lent one) runs with the stack pointer below the caller's limit, to
     * which the return brings it back. What lies between is the collector's
     * to clear when it runs (VM__clear_dead_stack): clearing it here was not
     * enough, since whatever the callee calls writes there again. */
    if(p1 < self->stack.sp) memset(p1, 0, (size_t)(self->stack.sp - p1) * sizeof(py_TValue));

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

static TINYPY_INLINE RegOpcode reg_iterator_specialization(py_Type type) {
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

/* A generator's registers are not on the value stack, so a callee cannot be
 * laid over the end of its window: suspendable code lends no call window. */
static void reg_code_detachable(RegCode* code) {
    if(code->suspendable && code->inplace_calls != NULL) {
        py_free(code->inplace_calls);
        code->inplace_calls = NULL;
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
    reg_code_detachable(code);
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

    reg_code_detachable(code);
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

py_TValue* RegVM__frame_limit(const py_Frame* frame) {
    if(frame->p0 == NULL || frame->storage_kind == (uint8_t)FRAME_STORAGE_DETACHED) return NULL;
    if(frame->is_locals_special) {
        const RegCode* code = frame->co->exec_regcode;
        return code != NULL ? frame->p0 + code->nregs : NULL;
    }
    if(frame->p0->type != tp_function || frame->locals == NULL) return NULL;
    const Function* fn = (const Function*)PyObject__userdata(frame->p0->_obj);
    if(fn->cfunc != NULL || fn->decl == NULL || &fn->decl->code != frame->co ||
       fn->decl->regcode_state != REGCODE_READY)
        return NULL;
    return frame->locals + fn->decl->regcode->nregs;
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
        case REG_JIT_EXIT_ERROR: {
            /* A handler of this frame takes it: the interpreter goes on there. */
            const int32_t handler = RegVM__jit_error(self, frame, code);
            if(handler >= 0) {
                *pc = handler;
                return false;
            }
            *result = RES_ERROR;
            return true;
        }
        case REG_JIT_EXIT_YIELD:
            *result = RES_YIELD;
            return true;
        default: c11__unreachable();
    }
}

/* A compiled generator resumed after its yield: native code goes on from
 * `entry_pc` when it has an entry there (its region's side entry). */
static TINYPY_REGVM_NOINLINE bool reg_jit_resume(VM* self, py_Frame* frame, RegCode* code, int32_t entry_pc,
                                                 int32_t* pc, FrameResult* result) {
    if(entry_pc >= code->code.length) return false;
    RegJitExit exit;
    frame->ip = c11__getitem(int32_t, &code->source_ip, entry_pc);
    if(!RegJit__enter_at(self, frame, code, entry_pc, &exit)) return false;
    return reg_apply_jit_exit(self, frame, code, &exit, pc, result);
}

/* Every loop of `code` has lost its native entry (REG_JIT_DISABLED). */
static TINYPY_REGVM_NOINLINE bool reg_loops_disabled(const RegCode* code) {
    c11__foreach(RegLoopProfile, &code->loop_profiles, loop) {
        if(loop->state != REG_JIT_DISABLED) return false;
    }
    return true;
}

/*
 * *exhausted: the back edge's loop has lost its native entry, and so has
 * every other loop of the code: nothing is left for this activation to enter
 * (a loop that raises on every trip, under a try), and its back edges may stop
 * asking (they cost a call each).
 */
static bool reg_handle_backedge(VM* self,
                                py_Frame* frame,
                                FuncDecl* decl,
                                RegCode* code,
                                int32_t from_pc,
                                int32_t target_pc,
                                int32_t* pc,
                                FrameResult* result,
                                bool* exhausted) {
    if(self->regjit_hooks == NULL || target_pc >= from_pc) return false;

    /* Fast path: a loop whose native entry was disabled costs one load. */
    const RegRuntimeSite* branch = c11__at(RegRuntimeSite, &code->runtime_sites, from_pc);
    if(branch->loop_index != REG_PROFILE_NONE &&
       branch->loop_index < (uint32_t)code->loop_profiles.length &&
       c11__at(RegLoopProfile, &code->loop_profiles, branch->loop_index)->state == REG_JIT_DISABLED) {
        *exhausted = reg_loops_disabled(code);
        return false;
    }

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
        py_i64 r;
        /* int64 results inline; an overflow (or a shift the int64 path does
         * not define) is computed exactly as a bigint, in C, without any
         * Python-visible dispatch. A zero divisor keeps the generic path's
         * exception and location. */
        switch(op) {
            case RBC_ADD:
                if(tinypy_i64_add(a, b, &r)) break;
                return tinypy_int_binary(TINYPY_IOP_ADD, out, lhs, rhs);
            case RBC_SUB:
                if(tinypy_i64_sub(a, b, &r)) break;
                return tinypy_int_binary(TINYPY_IOP_SUB, out, lhs, rhs);
            case RBC_MUL:
                if(tinypy_i64_mul(a, b, &r)) break;
                return tinypy_int_binary(TINYPY_IOP_MUL, out, lhs, rhs);
            case RBC_FLOORDIV:
                if(b == 0) goto generic;
                if(tinypy_i64_floordiv(a, b, &r)) break;
                return tinypy_int_binary(TINYPY_IOP_FLOORDIV, out, lhs, rhs);
            case RBC_MOD:
                if(b == 0) goto generic;
                if(tinypy_i64_mod(a, b, &r)) break;
                return tinypy_int_binary(TINYPY_IOP_MOD, out, lhs, rhs);
            case RBC_LSHIFT:
                if(tinypy_i64_shl(a, b, &r)) break;
                return tinypy_int_binary(TINYPY_IOP_LSHIFT, out, lhs, rhs);
            case RBC_RSHIFT:
                if(tinypy_i64_shr(a, b, &r)) break;
                return tinypy_int_binary(TINYPY_IOP_RSHIFT, out, lhs, rhs);
            case RBC_BITAND: py_newint(out, a & b); return true;
            case RBC_BITOR: py_newint(out, a | b); return true;
            case RBC_BITXOR: py_newint(out, a ^ b); return true;
            case RBC_CMP_LT: py_newbool(out, a < b); return true;
            case RBC_CMP_LE: py_newbool(out, a <= b); return true;
            case RBC_CMP_EQ: py_newbool(out, a == b); return true;
            case RBC_CMP_NE: py_newbool(out, a != b); return true;
            case RBC_CMP_GT: py_newbool(out, a > b); return true;
            case RBC_CMP_GE: py_newbool(out, a >= b); return true;
            default: goto generic;
        }
        py_newint(out, r);
        return true;
    }
generic:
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
    PyHirSourceHeader source = PyHirSource__header(frame->co, source_ip);
    if(source.opcode >= OP_BINARY_ADD && source.opcode <= OP_BINARY_MATMUL && source.immediate == BC_INPLACE)
        return RegVM__slow_inplace(op, out, lhs, rhs);
    return RegVM__slow_binary(op, out, lhs, rhs);
}

static FrameResult reg_run(VM* self, RegCode* rc, int32_t start_pc, RegResume* resume);

FrameResult RegVM__resume_frame(VM* self, RegCode* code, int32_t pc) {
    return reg_run(self, code, pc, NULL);
}

#if !TINYPY_REGVM_DISPATCH_TAILCALL
int RegVM__resume_generator_direct(VM* self, PyObject* object, py_Ref sent) {
    (void)self; (void)object; (void)sent;
    return REG_RESUME_NOT_TAKEN;
}
#endif

FrameResult RegVM__resume_generator(VM* self, RegResume* resume) {
    RegCode* code;
    py_Frame* const frame = self->top_frame;
    /* A function's frame whose code is ready, as a suspended one is: what
     * RegVM__can_run_frame() would find, without the calls. */
    const Function* fn = !frame->is_locals_special && frame->p0->type == tp_function
                             ? (const Function*)PyObject__userdata(frame->p0->_obj) : NULL;
    if(fn != NULL && fn->cfunc == NULL && fn->decl->regcode_state == REGCODE_READY && &fn->decl->code == frame->co)
        code = fn->decl->regcode;
    else if(!RegVM__can_run_frame(frame, &code)) return reg_cannot_run(self, frame);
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
    if(self->recursion_depth >= self->max_recursion_depth || frame_limit > self->stack.end || VM__c_stack_low(self))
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
        case REG_JIT_EXIT_ERROR: {
            const int32_t handler = RegVM__jit_error(self, frame, rc);
            *result = handler >= 0 ? reg_run(self, rc, handler, NULL) : RES_ERROR;
            return true;
        }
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

/*
 * UNARY_STAR of a call argument that is not a list or tuple: `*x` takes any
 * iterable. It is expanded here, where the argument is evaluated (so before
 * the arguments after it), into the list its wrapper holds; CALL_VARGS then
 * only meets lists and tuples. The list is left in last_retval.
 */
static TINYPY_REGVM_COLD bool reg_star_iterable(VM* self, py_TValue* frame_limit, py_Ref value) {
    self->stack.sp = frame_limit;
    bool ok = py_tpcall(tp_list, 1, value);
    self->stack.sp = frame_limit;
    return ok;
}

/* UNARY_STAR of `**x` where x is not a plain dict: any mapping (an object with
 * keys(), a dict subclass) is copied into the dict CALL_VARGS expects. */
static TINYPY_REGVM_COLD bool reg_star_mapping(VM* self, py_TValue* frame_limit, py_Ref value) {
    self->stack.sp = frame_limit;
    py_StackRef dict = py_pushtmp();
    py_newdict(dict);
    bool ok = tinypy_dict_merge(dict, value, true);
    if(ok) self->last_retval = *dict;
    self->stack.sp = frame_limit;
    return ok;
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
            /* What the code itself has bound comes first, then the function's locals. */
            py_Ref written = frame->locals->extra == TINYPY_LOCALS_OVERFLOW ? frame->locals - 2 : NULL;
            if(written != NULL && !py_isnil(written)) {
                int res = py_dict_getitem(written, py_name2ref(name));
                if(res == -1) return false;
                if(res == 1) {
                    *out = self->last_retval;
                    return true;
                }
            }
            py_Frame* noproxy = frame->locals->_ptr;
            py_Ref slot = Frame__getlocal_noproxy(noproxy, name);
            if(slot == NULL || py_isnil(slot)) break;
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
            /* exec'd code reads the function's locals but never rebinds them:
             * what it binds lives in a dict of this exec call. */
            if(frame->locals->extra != TINYPY_LOCALS_OVERFLOW) return UnboundLocalError(name);
            py_Ref written = frame->locals - 2;
            if(py_isnil(written)) py_newdict(written);
            return py_dict_setitem(written, py_name2ref(name), value);
        }
        case tp_dict: return py_dict_setitem(frame->locals, py_name2ref(name), value);
        case tp_nil: return Frame__setglobal(frame, name, value);
        default: c11__unreachable();
    }
}

static TINYPY_REGVM_COLD bool reg_delete_name(py_Frame* frame, py_Name name) {
    switch(frame->locals->type) {
        case tp_locals: {
            if(frame->locals->extra == TINYPY_LOCALS_OVERFLOW && !py_isnil(frame->locals - 2)) {
                int res = py_dict_delitem(frame->locals - 2, py_name2ref(name));
                if(res == 1) return true;
                if(res == -1) return false;
            }
            /* A local of the function stays bound there (the code cannot unbind it). */
            py_Frame* noproxy = frame->locals->_ptr;
            py_Ref slot = Frame__getlocal_noproxy(noproxy, name);
            if(slot == NULL || py_isnil(slot)) return UnboundLocalError(name);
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
    if(res == 0) return py_exception(py_totype(py_getbuiltin(py_name("ModuleNotFoundError"))),
                                       "No module named '%s'", path);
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
#define REG_MAX_BASES 16

/*
 * BEGIN_CLASS: R[A] is None, a type, or a tuple of types (several bases). The
 * instance layout and destructor come from the one native base, wherever it
 * stands in the list (`class E(Mixin, ValueError)`), or from the first base
 * when all are Python classes; native payloads cannot be combined, except
 * those of exceptions, which are all BaseException's. The MRO is the C3
 * linearization of the bases as written (tinypy_type_set_bases).
 */
/* The class `name` whose bases are in `slot` (None, a type, or a tuple of
 * types), left in `slot`. */
static TINYPY_REGVM_COLD bool reg_create_class(VM* self, py_GlobalRef module, enum py_CompileMode mode,
                                           py_Name name, py_Ref slot) {
    py_Type bases[REG_MAX_BASES];
    int count = 0;
    int layout = -1; /* the base that gives the instance layout */
    if(py_isnone(slot)) {
        bases[count++] = tp_object;
    } else if(slot->type == tp_tuple) {
        const int n = py_tuple_len(slot);
        if(n == 0) {
            bases[count++] = tp_object;
        } else if(n > REG_MAX_BASES) {
            return TypeError("too many base classes (at most %d)", REG_MAX_BASES);
        }
        for(int i = 0; i < n; i++) {
            py_Ref item = py_tuple_getitem(slot, i);
            if(!py_checktype(item, tp_type)) return false;
            bases[count++] = py_totype(item);
        }
    } else {
        if(!py_checktype(slot, tp_type)) return false;
        bases[count++] = py_totype(slot);
    }
    for(int i = 0; i < count; i++) {
        const py_TypeInfo* ti = tinypy_typeinfo(bases[i]);
        if(ti->is_final) return TypeError("type '%t' is not an acceptable base type", bases[i]);
        for(int j = 0; j < i; j++) {
            if(bases[j] == bases[i]) return TypeError("duplicate base class %n", ti->name);
        }
        if(ti->is_python || bases[i] == tp_object) continue;
        if(layout < 0) {
            layout = i;
        } else if(!(py_issubclass(bases[i], tp_BaseException) &&
                    py_issubclass(bases[layout], tp_BaseException))) {
            return TypeError("multiple bases have instance lay-out conflict");
        }
    }
    if(layout < 0) layout = 0;
    if(!tinypy_mro_check(bases, count))
        return TypeError("Cannot create a consistent method resolution order (MRO) for bases");
    /* Types are numbered with 16 bits and never freed: a class statement that
     * runs without end (in a function, in a loop) must stop here. */
    if(self->types.length >= INT16_MAX - 1) return RuntimeError("too many classes created");
    const int types_before = self->types.length;
    py_Type type = tinypy_newtypewithmode(name,
                                      bases[layout],
                                      module,
                                      NULL,
                                      tinypy_typeinfo(bases[layout])->is_python,
                                      false,
                                      mode);
    if(count > 1) {
        if(!tinypy_type_set_bases(tinypy_typeinfo(type), bases, count)) return MemoryError("class bases");
        /* __getattribute__, __setattr__, __del__... may come from any base. */
        tinypy_type_update_hooks(type);
    }
    tinypy_typeinfo(type)->class_statement = true;
    /* A new type (a reload redefines one that programs already hold). */
    tinypy_typeinfo(type)->building = (int)type >= types_before;
    *slot = *py_tpobject(type);
    return true;
}

static TINYPY_REGVM_COLD bool reg_begin_class(VM* self, py_Frame* frame, py_Name name, py_Ref slot) {
    if(self->curr_class != NULL && self->outer_class_count == 15)
        return RuntimeError("class definitions nested too deeply");
    if(!reg_create_class(self, frame->module, frame->co->src->mode, name, slot)) return false;
    if(self->curr_class != NULL) self->outer_classes[self->outer_class_count++] = self->curr_class;
    self->curr_class = slot;
    return true;
}

/* END_CLASS: bind the (possibly decorated) class and finish it. */
/* The body of a class is over: the last thing its namespace gets before any
 * program can hold the class (a decorator, a base's hook, the binding). */
static void reg_seal_class(py_Ref value) {
    py_TypeInfo* ti = py_touserdata(value);
    if(!ti->building) return;
    tinypy_type_built(ti);
}

/* `@built`(cls) -> cls: what the compiler calls before a class's decorators. */
bool RegVM__class_built(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(py_istype(argv, tp_type)) reg_seal_class(argv);
    py_assign(py_retval(), argv);
    return true;
}

/* What ends the making of a class, whatever a decorator returned for it. */
static bool reg_finish_class(py_Ref value) {
    if(!py_istype(value, tp_type)) return true;
    py_TypeInfo* ti = py_touserdata(value);
    reg_seal_class(value);
    if(ti->base != tp_object) {
        py_TypeInfo* base_ti = ti->base_ti;
        if(base_ti->on_end_subclass) base_ti->on_end_subclass(ti);
    }
    /* `__init_subclass__(cls)` of the nearest base that defines one. */
    static py_Name init_subclass;
    if(init_subclass == 0) init_subclass = py_name("__init_subclass__");
    py_Ref hook = ti->mro_count > 1 ? tinypy_tpfindname_from(ti, 1, init_subclass) : NULL;
    if(hook != NULL) {
        py_StackRef callable = py_pushtmp();
        *callable = hook->type == tp_classmethod ? *py_getslot(hook, 0) : *hook;
        py_StackRef cls = py_pushtmp();
        *cls = *value;
        bool ok = py_call(callable, 1, cls);
        py_shrink(2);
        return ok;
    }
    return true;
}

static TINYPY_REGVM_COLD bool reg_end_class(VM* self, py_Frame* frame, py_Name name, py_Ref value) {
    /* The name `@`: a class inside a function or a class, bound by the code that follows. */
    if(py_name2str(name)[0] != '@' && !Frame__setglobal(frame, name, value)) return false;
    /* The body is over, whatever the decorators made of the class. */
    self->curr_class = self->outer_class_count ? self->outer_classes[--self->outer_class_count] : NULL;
    return reg_finish_class(value);
}

static bool reg_class_attribute(py_Ref key, py_Ref value, void* ctx) {
    if(!py_checkstr(key)) return false;
    py_setdict(ctx, py_namev(py_tosv(key)), value);
    return true;
}

/* type(name, bases, namespace): a class made without a class statement. */
bool RegVM__make_class(py_Name name, py_Ref bases, py_Ref namespace_, py_OutRef out) {
    VM* self = tinypy_current_vm;
    py_StackRef slot = py_pushtmp();
    *slot = *bases;
    py_GlobalRef module = self->top_frame != NULL ? self->top_frame->module : self->main;
    bool ok = reg_create_class(self, module, EXEC_MODE, name, slot) &&
              py_dict_apply(namespace_, reg_class_attribute, slot);
    ok = ok && reg_finish_class(slot);
    if(ok) *out = *slot;
    py_pop();
    return ok;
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
    py_StackRef set = py_pushtmp();  // rooted
    tinypy_set_new(set);
    for(int i = 0; i < count; i++) {
        if(!tinypy_set_add(set, begin + i)) goto fail;
    }
    *out = *set;
    self->stack.sp = frame_limit;
    return true;
fail:
    self->stack.sp = frame_limit;
    return false;
}

static TINYPY_REGVM_COLD bool reg_set_add(VM* self, py_TValue* frame_limit, py_Ref set, py_Ref value) {
    self->stack.sp = frame_limit;
    if(set->type == tp_set) return tinypy_set_add(set, value);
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
        VM__pop_exc_info(tinypy_current_vm, frame);
        return -1;
    }
    return ok;
}

/* ASYNC_WITH_ENTER A, B, C: R[A..A+2] = __aexit__, manager, manager.__aenter__();
 * with C = 1 (a plain `with`) the methods are __exit__ and __enter__. */
static TINYPY_REGVM_NOINLINE bool reg_async_with_enter(VM* self, py_Ref out, py_Ref manager, bool sync) {
    py_Ref enter = py_tpfindmagic(manager->type, sync ? __enter__ : __aenter__);
    py_Ref exit = py_tpfindmagic(manager->type, sync ? __exit__ : __aexit__);
    if(enter == NULL || exit == NULL) {
        return TypeError(sync ? "'%t' object does not support the context manager protocol"
                              : "'%t' object does not support the asynchronous context manager protocol",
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
 * ASYNC_WITH_EXIT A, B: R[A] = R[A](R[A + 1], type, exc, traceback) with the
 * exception being handled (B = 1) or three None. Arguments live on the value
 * stack. `with` and `async with` both leave through here.
 */
static TINYPY_REGVM_NOINLINE bool reg_async_with_exit(VM* self, py_Frame* frame, py_TValue* frame_limit,
                                                  py_Ref base, bool with_exception) {
    self->stack.sp = frame_limit;
    py_StackRef args = self->stack.sp;
    py_push(&base[1]);
    if(with_exception) {
        FrameExcInfo* info = Frame__top_exc_info(frame);
        py_push(py_tpobject(info->exc.type));
        py_push(&info->exc);
        py_pushnone();
        if(tinypy_exception_traceback(1, py_peek(-2))) *py_peek(-1) = self->last_retval;
    } else {
        py_pushnone();
        py_pushnone();
        py_pushnone();
    }
    py_TValue exit_fn = base[0];
    /* A __exit__ whose body only returns a constant or an argument
     * (RegCode::trivial_return; most return None or False) runs no frame, as
     * a call's cache takes it: nothing in it can observe one. */
    if(exit_fn.type == tp_function) {
        const Function* fn = py_touserdata(&exit_fn);
        const FuncDecl* decl = fn->decl;
        if(fn->cfunc == NULL && decl != NULL && decl->type == FuncType_SIMPLE && decl->args.length == 4 &&
           decl->regcode_state == REGCODE_READY && decl->regcode->trivial_return != 0 && !reg_slow_checks(self) &&
           self->recursion_depth + 1 < self->max_recursion_depth &&
           (RBC_OP(decl->regcode->trivial_return) != RBC_RETURN || RBC_A(decl->regcode->trivial_return) < 4u)) {
            const RegBytecode inst = decl->regcode->trivial_return;
            py_TValue value;
            switch(RBC_OP(inst)) {
                case RBC_RETURN: value = args[RBC_A(inst)]; break;
                case RBC_RETURN_NONE:
                case RBC_LOAD_NONE: py_newnone(&value); break;
                case RBC_LOAD_CONST: value = c11__getitem(py_TValue, &decl->code.consts, RBC_BX(inst)); break;
                case RBC_LOAD_BOOL: py_newbool(&value, RBC_B(inst) != 0); break;
                case RBC_LOAD_I16: py_newint(&value, RBC_SBX(inst)); break;
                case RBC_LOAD_ELLIPSIS: py_newellipsis(&value); break;
                default: c11__unreachable();
            }
            self->stack.sp = frame_limit;
            base[0] = value;
            return true;
        }
    }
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
 * The closure of the nested function `out`, just created in `frame`: one
 * binding per free name (FuncCapture). A slot of the frame gives its value,
 * or the cell it holds; an unbound one never gets a value later (the compiler
 * would have made it a cell), so an empty cell stands for it and reading the
 * name raises. A local the optimizer still keeps out of its slot is stored
 * back first.
 */
static void reg_capture(VM* self, py_Frame* frame, py_TValue* out, const FuncDecl* decl) {
    const Function* parent = py_touserdata(frame->p0);
    if(parent->decl != NULL && &parent->decl->code == frame->co && parent->decl->regcode != NULL &&
       parent->decl->regcode_state == REGCODE_READY) {
        const RegFrameState* state = parent->decl->regcode->frame_state;
        bool virtual_binding = false;
        for(unsigned j = 0; state != NULL && !virtual_binding && j < state->count; ++j) {
            const uint8_t flag = state->banks[j].flag;
            if(!flag || frame->locals[flag].type != tp_bool || py_tobool(&frame->locals[flag])) continue;
            c11__foreach(FuncCapture, &decl->captures, capture)
                if(capture->slot == (int32_t)state->banks[j].slot) virtual_binding = true;
        }
        if(virtual_binding) RegVM__force_frame(self, frame);
    }
    /* Both tables are malloc'd: they stay put while a cell is allocated below. */
    NameDict* outer = parent->closure;
    NameDict* closure = NameDict__new(TINYPY_INST_ATTR_LOAD_FACTOR);
    ((Function*)py_touserdata(out))->closure = closure;
    c11__foreach(FuncCapture, &decl->captures, capture) {
        py_Ref value = capture->slot >= 0 ? &frame->locals[capture->slot] :
                       capture->slot == FUNC_CAPTURE_SELF ? out :
                       outer != NULL ? NameDict__try_get(outer, capture->name) : NULL;
        if(value != NULL && !py_isnil(value)) {
            NameDict__set(closure, capture->name, value);
            continue;
        }
        py_TValue* cell = py_pushtmp();
        py_newobject(cell, tp_cell, 1, 0);
        NameDict__set(closure, capture->name, cell);
        py_pop();
    }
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
        if(py_isnil(tmp))
            return py_exception(tp_NameError,
                                "cannot access free variable '%n' where it is not associated with a value in enclosing scope",
                                name);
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
    Shape* before = (Shape*)reg_shape_identity(object);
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

extern bool tinypy_jit_helper_stats;
extern uint64_t tinypy_jit_helper_calls[RBC__COUNT];
#define REG_JIT_HELPER_COUNT(rc, pc)                                                                \
    do {                                                                                            \
        if(TINYPY_REGVM_UNLIKELY(tinypy_jit_helper_stats))                                          \
            tinypy_jit_helper_calls[RBC_OP(c11__getitem(RegBytecode, &(rc)->code, (pc)))]++;        \
    } while(0)
static TINYPY_REGVM_NOINLINE bool reg_jit_call(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_call(self, rc, R, R + rc->nregs, pc, op, RBC_A(inst), RBC_B(inst),
                         RBC_C(inst), false, false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_method(VM* self, py_Frame* frame, RegCode* rc,
                                                  int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_load_method(self, rc, R, pc, op, RBC_A(inst), RBC_A(inst),
                                c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)), false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_global(VM* self, py_Frame* frame, RegCode* rc,
                                                  int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_load_global(self, frame, rc, R, pc, op, RBC_A(inst),
                                c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)), false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_store_global(VM* self, py_Frame* frame, RegCode* rc,
                                                   int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    frame->ip = ip;
    return reg_exec_store_global(self, frame, rc, R, pc, RBC_A(inst),
                                 c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)));
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_nonlocal(VM* self, py_Frame* frame, RegCode* rc,
                                                    int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    const Function* fn = py_touserdata(frame->p0);
    return reg_exec_load_nonlocal(self, frame, rc, R, pc, op, RBC_A(inst),
                                  c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)),
                                  fn->closure == NULL, false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_attr(VM* self, py_Frame* frame, RegCode* rc,
                                                int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    frame->ip = ip;
    return reg_exec_load_attr(self, rc, R, pc, op, RBC_A(inst), RBC_A(inst),
                              c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)), false);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_store_attr(VM* self, py_Frame* frame, RegCode* rc,
                                                 int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    return reg_exec_store_attr(self, frame, rc, R, pc, ip, op, RBC_A(inst), RBC_A(inst) + 1u,
                               c11__getitem(py_Name, &frame->co->names, RBC_BX(inst)));
}

static TINYPY_REGVM_NOINLINE bool reg_jit_load_subscr(VM* self, py_Frame* frame, RegCode* rc,
                                                  int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    frame->ip = ip;
    RegProfile__record_type_pair(rc, pc, R[RBC_B(inst)].type, R[RBC_C(inst)].type);
    if(reg_fast_getitem(self, &R[RBC_B(inst)], &R[RBC_C(inst)], &R[RBC_A(inst)])) return true;
    if(!py_getitem(&R[RBC_B(inst)], &R[RBC_C(inst)])) return false;
    R[RBC_A(inst)] = self->last_retval;
    return true;
}

static TINYPY_REGVM_NOINLINE bool reg_jit_unpack_sequence(VM* self, py_Frame* frame, RegCode* rc,
                                                      int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    (void)self;
    frame->ip = ip;
    RegProfile__record_shape(rc, pc, R[RBC_B(inst)].type, reg_unpack_identity(&R[RBC_B(inst)]));
    return RegVM__slow_unpack_sequence(&R[RBC_B(inst)], &R[RBC_A(inst)], RBC_C(inst));
}

static TINYPY_REGVM_NOINLINE bool reg_jit_store_subscr(VM* self, py_Frame* frame, RegCode* rc,
                                                   int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    (void)op;
    frame->ip = ip;
    RegProfile__record_type_pair(rc, pc, R[RBC_B(inst)].type, R[RBC_C(inst)].type);
    return reg_exec_store_subscr(self, &R[RBC_B(inst)], &R[RBC_C(inst)], &R[RBC_A(inst)]);
}

/* BUILD_TUPLE / BUILD_LIST A, B, C: the same steps as their interpreter handlers. */
static TINYPY_REGVM_NOINLINE bool reg_jit_build_sequence(VM* self, py_Frame* frame, RegCode* rc,
                                                     int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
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

static TINYPY_INLINE RegOpcode reg_i8_base(RegOpcode op) {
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
    REG_JIT_HELPER_COUNT(rc, pc);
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
    /* Native code does not profile: feed the site so a loop compiled after
     * this one ran as helper steps gets its numeric islands. */
    RegProfile__record_type_pair(rc, pc, R[B].type, rhs->type);
    return reg_binary(self, frame, ip, base, &R[A], &R[B], rhs);
}

static TINYPY_REGVM_NOINLINE bool reg_jit_simple(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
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
            if(!tinypy_unary_op(__invert__, &R[B])) return false;
            R[A] = self->last_retval;
            return true;
        case RBC_NEG:
            if(!tinypy_unary_op(__neg__, &R[B])) return false;
            R[A] = self->last_retval;
            return true;
        case RBC_POS:
            if(!tinypy_unary_op(__pos__, &R[B])) return false;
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
        /* A `with` entered and left normally (native code never runs the
         * exceptional exit: it is a handler's). */
        case RBC_ASYNC_WITH_ENTER: return reg_async_with_enter(self, &R[A], &R[B], C != 0);
        case RBC_ASYNC_WITH_EXIT: return reg_async_with_exit(self, frame, frame->locals + rc->nregs, &R[A], B != 0);
        default: c11__unreachable();
    }
}

int RegVM__jit_iter_next(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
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

#if TINYPY_ENABLE_JIT
int RegVM__jit_generator_next(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    const RegBytecode inst = c11__getitem(RegBytecode, &rc->code, pc);
    py_TValue* const it = &frame->locals[RBC_A(inst)];
    if(it->type != tp_generator) return RegVM__jit_iter_next(self, frame, rc, pc);
    frame->ip = c11__getitem(int32_t, &rc->source_ip, pc);
    int res = RegVM__resume_generator_direct(self, it->_obj, NULL);
    if(res == REG_RESUME_NOT_TAKEN) res = generator__iternext(it);
    if(res < 0) return 0;
    if(res == 0) return 2;
    it[1] = self->last_retval;
    return 1;
}
#endif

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
    /* The fused unpack's own profile (its handler never runs): native regions
     * unpack the item in place when every item had the same shape. */
#if TINYPY_ENABLE_JIT
    if(rc->function_jit_state == (uint8_t)REG_JIT_COLD) {
        RegProfile__record_shape(rc, for_pc, R[A].type, reg_iter_identity(&R[A]));
        RegProfile__record_shape(rc, for_pc + offset, R[A + 1].type, reg_unpack_identity(&R[A + 1]));
    }
#endif
    if(!RegVM__slow_unpack_sequence(&R[A + 1], &R[RBC_A(next)], RBC_C(next))) return -offset;
    return offset;
}

int RegVM__jit_iter_next_unpack(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
    REG_JIT_HELPER_PROLOGUE();
    const unsigned A = RBC_A(inst);
    const int offset = RegCode__iter_unpack_offset(rc, pc);
    c11__rtassert(offset > 0);
    const RegBytecode unpack = c11__getitem(RegBytecode, &rc->code, pc + offset);
    const unsigned dst = RBC_A(unpack);
    frame->ip = ip;
    RegProfile__record_shape(rc, pc, R[A].type, reg_iter_identity(&R[A]));
    if(offset == 1 && RBC_C(unpack) == 2 &&
       R[A].type == tp_dict_iterator) {
        int res = dict_items__iternext2(&R[A], &R[dst]);
        if(res != -2) return res < 0 ? 0 : res == 0 ? 2 : 1;
    }
    if(offset == 1 && RBC_C(unpack) == 2 && (R[A].type == tp_enumerate || R[A].type == tp_zip) &&
       !reg_slow_checks(self)) {
        int res = tinypy_pair_iternext2(&R[A], &R[dst]);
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
    RegProfile__record_shape(rc, pc + offset, R[A + 1].type, reg_unpack_identity(&R[A + 1]));
    return RegVM__slow_unpack_sequence(&R[A + 1], &R[dst], RBC_C(unpack)) ? 1 : 0;
}

int RegVM__jit_compare_truth(VM* self, py_Frame* frame, RegCode* rc, int32_t pc) {
    REG_JIT_HELPER_COUNT(rc, pc);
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

/* TINYPY_JIT_STATS: how often native code called a helper, by opcode.
 * (Initialized: a tentative definition is a common symbol for some
 * compilers, and a unit that includes this file while linking the library,
 * tests_c/adaptive_smoke.c, then got the library's regvm.o loaded on top of
 * itself: 24 duplicate symbols.) */
bool tinypy_jit_helper_stats = false;
uint64_t tinypy_jit_helper_calls[RBC__COUNT] = {0};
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
        case RBC_NEG: case RBC_INVERT: case RBC_POS: case RBC_UNPACK_EX:
        case RBC_MATCH_PATTERN:
        case RBC_BUILD_STRING: case RBC_FORMAT_STRING: case RBC_DELETE_SUBSCR:
        case RBC_ASYNC_WITH_ENTER: case RBC_ASYNC_WITH_EXIT:
            return reg_jit_simple;
        default: return NULL;
    }
}

/*
 * ===================== register VM dispatch =====================
 *
 * The instruction handlers live in regvm_handlers.inc and are written once
 * for the three dispatch modes selected in perf.h:
 *
 *  - switch:    one `switch(op)` inside reg_run's loop; REG_DISPATCH_NEXT() is
 *               a `break` back to it.
 *  - threaded:  the same loop, but every handler decodes the next instruction
 *               and jumps through a label table (computed goto).
 *  - tail-call: every handler is its own function with the preserve_none
 *               calling convention; REG_DISPATCH_NEXT() is a guaranteed tail
 *               call through a table of handlers. The hot state (R, code, pc,
 *               the instruction word, self, frame) travels in registers from
 *               handler to handler; the rest sits in a RegExec on reg_run's
 *               stack frame, which stays alive for the whole activation
 *               because reg_run calls the first handler normally.
 *
 * Handlers refer to the activation state by the same names in every mode:
 * `rc`, `frame_limit`, `source_ip`, `runtime_sites`, `resume`,
 * `slow_checks`, `jit_enabled`, `profile_enabled` and `code_length` are
 * locals of reg_run in the loop modes and RegExec fields (through macros) in
 * tail-call mode; `op`, `A`, `B`, `C` are decoded from `inst`.
 */
#include "regvm_handlers_table.inc"

/* Field accessors used where the activation-state macros below are in effect. */
static TINYPY_INLINE const int32_t* reg_code_ips(const RegCode* body) {
    return (const int32_t*)body->source_ip.data;
}
static TINYPY_INLINE bool reg_code_has_ips(const RegCode* body) { return body->source_ip.length > 0; }
#if TINYPY_REGVM_DISPATCH_TAILCALL
static TINYPY_INLINE int32_t reg_code_nips(const RegCode* body) { return body->source_ip.length; }
#endif
static TINYPY_INLINE RegRuntimeSite* reg_code_sites(RegCode* body) {
    return (RegRuntimeSite*)body->runtime_sites.data;
}

/*
 * A generator, coroutine or async generator resumed by an instruction of an
 * interpreted frame runs inside that frame's activation (RegGenExec for
 * tail-call dispatch, RegGenLoop for the loop modes). What the instruction is
 * entered again with, once the frame it entered has left:
 */
enum { REG_GEN_SUSPENDED = 1, REG_GEN_RETURNED = 2, REG_GEN_FAILED = 3 };
/* Which instruction entered it (the loop modes; tail-call dispatch keeps the handler). */
enum { REG_GEN_KIND_FOR, REG_GEN_KIND_AWAIT, REG_GEN_KIND_DELEGATE };

/* The code of a generator's frame, when that is a frame the interpreter runs
 * and the object holds its whole register window; NULL otherwise. */
static RegCode* reg_gen_runnable(const Generator* gen, const PyObject* obj) {
    const py_Frame* gframe = gen->frame;
    const py_TValue* const saved = (const py_TValue*)obj->flex + TINYPY_GENERATOR_SAVED;
    if(gframe == NULL || saved[0].type != tp_function) return NULL;
    const Function* fn = PyObject__userdata((PyObject*)saved[0]._obj);
    FuncDecl* decl = fn->decl;
    if(fn->cfunc != NULL || decl->regcode_state != REGCODE_READY || &decl->code != gframe->co) return NULL;
    /* The code lives as long as its declaration, which the function in the
     * frame's first slot holds; a READY one is never replaced. */
    RegCode* code = decl->regcode;
    if((gframe->locals - saved) + code->nregs != gen->count) return NULL;
    return code;
}

#if TINYPY_REGVM_DISPATCH_TAILCALL
/* State a handler reads rarely; the hot values are arguments. */
struct RegExec {
    RegCode* regcode;
    py_TValue* limit;
    const int32_t* ips;
    RegRuntimeSite* sites;
    RegResume* resume_state;
    const py_TValue* consts; /* frame->co->consts.data */
    const py_Name* names;    /* frame->co->names.data */
    int32_t length;
    const RegEntry* next_ip; /* target of the backedge being taken (reg_h_backedge) */
    int32_t branch_here;     /* the instruction that took it */
    bool slow;
    bool jit;
    bool profile;
    /* Generator frames run inside this activation (RegGenExec below). */
    int8_t gen_back;           /* what the frame this instruction entered left with: REG_GEN_* */
    struct RegGenExec* gen;    /* this state is such a frame's (NULL: the activation's own) */
    struct RegExec* root;      /* the activation's own state */
    struct RegGenExec* inner;  /* there: the innermost of those frames */
};

/*
 * A generator, coroutine or async generator resumed by the instruction of a
 * frame that is itself interpreted (FOR_GENERATOR, the step of an `async
 * for`, an AWAIT of the direct form or of a generator) runs inside that
 * frame's activation: the handler makes the generator's frame the current
 * one (its registers are the generator object's slots, nothing is copied)
 * and tail-calls its next instruction, with the state the generator object
 * holds (Generator::run). Nothing is pushed on the native stack, so a chain
 * of generators each waiting for the next is as deep as
 * TINYPY_MAX_GENERATOR_DEPTH allows, and resuming is a frame switch, not a
 * call of reg_run().
 *
 * No handler knows: YIELD, RETURN and an exception that leaves the frame
 * return a FrameResult as they always do. It reaches reg_run(), which sees
 * that the activation has an inner frame (RegExec::inner), settles that frame
 * as generator_resume() would (reg_gen_leave) and calls the resumer's
 * instruction again with the outcome in RegExec::gen_back.
 */
typedef struct RegGenExec {
    RegExec ex;
    RegExec* parent_ex;
    py_Frame* parent_frame;
    py_TValue* parent_R;
    const RegEntry* parent_ip;
    const RegEntry* parent_ipbase;
    RegHandler back;         /* the resumer's handler for the outcome */
    RegHandler value;        /* its handler for a plain YIELD, when it has one */
    RegBytecode parent_inst;
    PyObject* object;        /* the generator */
    Generator* generator;
    py_TValue* R;            /* its registers */
    RegResume rs;            /* its RegExec::resume_state */
} RegGenExec;
_Static_assert(sizeof(RegGenExec) <= sizeof(((Generator*)0)->run), "Generator::run holds a RegGenExec");
typedef struct RegGenSwitch {
    RegExec* ex;
    py_Frame* frame;
    py_TValue* R;
    const RegEntry* ip;
    const RegEntry* ipbase;
} RegGenSwitch;
#define REG_TC_FUNC(name) static TINYPY_REGVM_PRESERVE_NONE FrameResult name(REG_HANDLER_PARAMS)
#define rc (ex->regcode)
#define frame_limit (ex->limit)
#define source_ip (ex->ips)
#define runtime_sites (ex->sites)
#define resume (ex->resume_state)
#define slow_checks (ex->slow)
#define jit_enabled (ex->jit)
#define profile_enabled (ex->profile)
#define code_length (ex->length)
#define op RBC_OP(inst)
#define A RBC_A(inst)
#define B RBC_B(inst)
#define C RBC_C(inst)
#define REG_CURRENT_FN (frame->is_locals_special ? NULL : (Function*)py_touserdata(frame->p0))
#define REG_CONSTS (ex->consts)
#define REG_NAMES (ex->names)
#define REG_SET_BRANCH_HERE() (ex->branch_here = here, ex->next_ip = nip)
#define REG_LOAD_BRANCH_HERE() (here = ex->branch_here, nip = ex->next_ip)
/* Instruction stream access: `ip` is the current entry, `nip` the next one to run. */
#define REG_PEEK_WORD() (nip->inst)
#define REG_FETCH_WORD() ((nip++)->inst)
#define REG_SKIP(n) (nip += (n))
#define REG_SET_NEXT_FROM_HERE(n) (nip = ip + (n))
#define REG_WORD_HERE() (ip->inst)
#define REG_NEXT_INDEX() ((int32_t)(nip - ipbase))
#define REG_JUMP_ABS(index) (nip = ipbase + (index))
#define REG_SOURCE_IP() (ip->source)
#define REG_SYNC_IP() (frame->ip = ip->source)
#else
#define REG_CURRENT_FN (special_frame ? NULL : (Function*)py_touserdata(frame->p0))
#define REG_CONSTS ((const py_TValue*)frame->co->consts.data)
#define REG_NAMES ((const py_Name*)frame->co->names.data)
#define REG_SET_BRANCH_HERE() ((void)0)
#define REG_LOAD_BRANCH_HERE() ((void)0)
#define REG_PEEK_WORD() (code[pc])
#define REG_FETCH_WORD() (code[pc++])
#define REG_SKIP(n) (pc += (n))
#define REG_SET_NEXT_FROM_HERE(n) (pc = here + (n))
#define REG_WORD_HERE() (code[here])
#define REG_NEXT_INDEX() (pc)
#define REG_JUMP_ABS(index) (pc = (index))
#define REG_SOURCE_IP() (source_ip[here])
#define REG_SYNC_IP() (frame->ip = source_ip[here])
#endif
#define REG_DECL (REG_CURRENT_FN == NULL ? NULL : REG_CURRENT_FN->decl)
#define REG_VARNAMES ((const py_Name*)frame->co->varnames.data)
#define REG_FUNC_DECLS ((FuncDecl_*)frame->co->func_decls.data)
/*
 * Without the JIT compiled in nothing ever installs regjit_hooks, so the
 * JIT/profiling flags are compile-time false: the handlers drop every
 * profiling call and backedge hook.
 */
#if TINYPY_ENABLE_JIT
#define REG_JIT_ACTIVE jit_enabled
#define REG_JIT_OFF() (jit_enabled = profile_enabled = false)
#define REG_PROFILING_RUNTIME profile_enabled
#define REG_REFRESH_PROFILE_PROLOGUE() (profile_enabled = rc->function_jit_state == (uint8_t)REG_JIT_COLD)
#if !TINYPY_REGVM_DISPATCH_TAILCALL
/* Loop modes test the flag; tail-call mode compiles two handler sets instead. */
#define REG_PROFILING profile_enabled
#define REG_REFRESH_PROFILE() REG_REFRESH_PROFILE_PROLOGUE()
#endif
#else
#define REG_JIT_ACTIVE false
#define REG_JIT_OFF() ((void)0)
#define REG_PROFILING_RUNTIME false
#define REG_REFRESH_PROFILE_PROLOGUE() ((void)0)
#if !TINYPY_REGVM_DISPATCH_TAILCALL
#define REG_PROFILING false
#define REG_REFRESH_PROFILE() ((void)0)
#endif
#endif

/* Attribute operands: three-address forms only exist without the JIT,
 * where these fold to the in-place decoding. */
#define REG_ATTR_OBJECT(inst, in_place) RBC_ATTR_OBJECT(inst, in_place)
#define REG_ATTR_NAME(inst) RBC_ATTR_NAME(inst)
#define REG_GC_DUE() (self->heap.gc_enabled && self->heap.gc_counter >= self->heap.gc_threshold)
/*
 * Backedges may collect garbage and, with the JIT, enter native code: that
 * work lives in the `backedge` handler (regvm_handlers.inc), reached by a
 * dispatch so the branching handlers stay call-free.
 */
#define REG_BRANCH_REL(offset_expr)                                                                \
    do {                                                                                           \
        const int32_t _offset = (offset_expr);                                                     \
        REG_SET_NEXT_FROM_HERE(_offset);                                                           \
        if(TINYPY_REGVM_UNLIKELY(_offset < 0) && (REG_JIT_ACTIVE || REG_GC_DUE())) {                  \
            REG_SET_BRANCH_HERE();                                                                 \
            REG_GOTO(backedge);                                                                    \
        }                                                                                          \
    } while(0)
/*
 * `for x in ...`: the item is usually stored into the loop variable by the
 * very next instruction. Run that MOVE here and save its dispatch; it is the
 * same MOVE (native code and branches into it still see it).
 */
#define REG_FOR_STORE_ITEM()                                                                       \
    do {                                                                                           \
        const RegBytecode _next = REG_PEEK_WORD();                                                 \
        if(RBC_OP(_next) == RBC_MOVE && RBC_B(_next) == A + 1u) {                                  \
            R[RBC_A(_next)] = R[A + 1];                                                            \
            REG_SKIP(1);                                                                           \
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
        if(TINYPY_REGVM_UNLIKELY(!slow_checks && reg_slow_checks(self))) REG_ENTER_SLOW_MODE();        \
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
        REG_SET_NEXT_FROM_HERE(_offset + 1);                                                       \
        if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self))) REG_ENTER_SLOW_MODE();                        \
    } while(0)
/*
 * Truth of bool/int/float/None inline; anything else goes to the named slow
 * handler. A bool (the result of a comparison) is by far the most common
 * operand of a conditional jump: one test, then the others.
 */
#define REG_FAST_TRUTH(out, v, slow_handler)                                                       \
    do {                                                                                           \
        const py_TValue* _v = (v);                                                                 \
        if(TINYPY_REGVM_LIKELY(_v->type == tp_bool)) {                                                \
            (out) = _v->_bool;                                                                     \
        } else {                                                                                   \
            switch(_v->type) {                                                                     \
                case tp_int: (out) = _v->_i64 != 0; break;                                         \
                case tp_float: (out) = _v->_f64 != 0.0; break;                                     \
                case tp_NoneType: (out) = 0; break;                                                \
                default: REG_GOTO(slow_handler);                                                   \
            }                                                                                      \
        }                                                                                          \
    } while(0)
/*
 * CMP_BRANCH / CMP_I8_BRANCH: branch on `truth` with the payload word `ext`.
 * A plain block, not do/while: in switch mode REG_DISPATCH_NEXT() is the
 * `break` that leaves the switch.
 */
#define REG_CMP_BRANCH_TAKE(truth, ext)                                                            \
    {                                                                                              \
        const bool _branch_on_true = (C & REG_CMP_BRANCH_TRUE) != 0;                               \
        const bool _take = ((truth) != 0) == _branch_on_true;                                      \
        if(REG_PROFILING) RegProfile__record_branch(rc, here, _take);                              \
        if(_take) {                                                                                \
            REG_BRANCH_REL(1 + RBC_SBX(ext));                                                      \
        } else {                                                                                   \
            REG_SKIP(RBC_A(ext));                                                                  \
        }                                                                                          \
        REG_DISPATCH_NEXT();                                                                       \
    }

#if TINYPY_REGVM_DISPATCH_TAILCALL
/*
 * Unwind the in-flight exception: to a handler of this frame, else out of it.
 * Without an active try region this is a plain return (the common case: the
 * exception leaves the frame), otherwise a tail call into the shared unwinder.
 */
#define REG_FAIL()                                                                                 \
    do {                                                                                           \
        if(TINYPY_REGVM_LIKELY(frame->exc_stack.length == 0))                                          \
            return RegVM__slow_error(self, frame, source_ip[here]);                                \
        ip = ipbase + here; /* `here` may have been moved (REG_FOR_UNPACK_ITEM) */                 \
        TINYPY_REGVM_MUSTTAIL return reg_tc_fail(REG_HANDLER_ARGS);                                 \
    } while(0)
#define REG_UNWIND() TINYPY_REGVM_MUSTTAIL return reg_tc_unwind(REG_HANDLER_ARGS)
#define REG_DISPATCH_NEXT()                                                                        \
    do {                                                                                           \
        ip = nip;                                                                                  \
        inst = ip->inst;                                                                           \
        TINYPY_REGVM_MUSTTAIL return ip->fn(REG_HANDLER_ARGS);                                     \
    } while(0)
/*
 * Slow mode (tracing, watchdog) moves the activation into the body's slow
 * entry array, whose every handler is reg_tc_slow: the fast path tests no flag.
 */
#define REG_ENTER_SLOW_MODE()                                                                      \
    do {                                                                                           \
        slow_checks = true; REG_JIT_OFF();                                                         \
        REG_MOVE_TO_ENTRIES(reg_tc_slow_entries_for(rc));                                          \
    } while(0)
/* reg_run's prologue: no instruction pointer yet, the arrays are chosen after it. */
#define REG_ENTER_SLOW_MODE_PROLOGUE() do { slow_checks = true; REG_JIT_OFF(); } while(0)
#define REG_TC_PROLOGUE()                                                                          \
    int32_t here = (int32_t)(ip - ipbase);                                                         \
    const RegEntry* nip = ip + 1;                                                                  \
    (void)here; (void)nip; (void)ex; (void)self; (void)frame; (void)R; (void)inst
/* Handler names carry the set tag: reg_h_<name> (plain) or reg_hp_<name> (profiling). */
#define REG_HNAME(name) REG_HNAME_(REG_SET_TAG, name)
#define REG_HNAME_(tag, name) REG_HNAME__(tag, name)
#define REG_HNAME__(tag, name) reg_h##tag##_##name
#define REG_HANDLER_BEGIN(name)                                                                    \
    static TINYPY_REGVM_PRESERVE_NONE TINYPY_REGVM_HANDLER_ALIGNED FrameResult REG_HNAME(name)(       \
        REG_HANDLER_PARAMS) {                                                                      \
        REG_TC_PROLOGUE();
#define REG_HANDLES(opcode)
#define REG_HANDLER_BODY
#define REG_LABEL(label)
#define REG_HANDLER_END }
#define REG_GOTO(label) TINYPY_REGVM_MUSTTAIL return REG_HNAME(label)(REG_HANDLER_ARGS)
/* The frame leaves the handler chain with a FrameResult. */
#define REG_LEAVE(res) return (res)
/* Entering a generator from the instruction being run (reg_gen_enter) and
 * what it left with when the instruction is run again. Control only comes
 * back from REG_GEN_ENTER() when the generator cannot run here. */
#define REG_GEN_BACK (ex->gen_back)
#define REG_GEN_OUTCOME() reg_gen_outcome(ex)
#define REG_GEN_ENTER(OBJECT, SENT, NAME, KIND, ON_ENTERED)                                        \
    do {                                                                                           \
        RegGenSwitch _to;                                                                          \
        if(reg_gen_enter(ex, self, frame, R, ip, inst, ipbase, (OBJECT), (SENT), REG_HNAME(NAME), NULL, &_to)) { \
            ON_ENTERED;                                                                            \
            TINYPY_REGVM_MUSTTAIL return _to.ip->fn(_to.ex, self, _to.frame, _to.R, _to.ip, _to.ip->inst,       \
                                                    _to.ipbase);                                   \
        }                                                                                          \
    } while(0)
/* Shared entry points (REG_LABEL) are the handlers that contain them. */
#define reg_h_generic_binary reg_h_ADD
#define reg_h_for_specialized reg_h_FOR_GENERATOR
#define reg_hp_generic_binary reg_hp_ADD
#define reg_hp_for_specialized reg_hp_FOR_GENERATOR
/* A handler without opcodes, reached only through REG_GOTO(): the slow part of a hot one. */
#if TINYPY_REGVM_COLD_HANDLERS
#define REG_COLD_ATTR TINYPY_REGVM_COLD
#else
#define REG_COLD_ATTR TINYPY_REGVM_NOINLINE
#endif
#define REG_COLD_BEGIN(name)                                                                       \
    static TINYPY_REGVM_PRESERVE_NONE REG_COLD_ATTR FrameResult REG_HNAME(name)(REG_HANDLER_PARAMS) { \
        REG_TC_PROLOGUE();
#define REG_SET_OP(newop) (inst = (inst & ~UINT32_C(0xFF)) | (uint32_t)(newop))
/* Run the current instruction as `newop` (a constant): its handler, directly. */
#define REG_REDISPATCH_AS(newop)                                                                   \
    do {                                                                                           \
        REG_SET_OP(newop);                                                                         \
        TINYPY_REGVM_MUSTTAIL return REG_SET_TABLE[(newop)](REG_HANDLER_ARGS);                     \
    } while(0)
#define REG_DECLARE_ONE(name) REG_TC_FUNC(REG_HNAME(name));
/*
 * Move the activation into another entry array of the same body (slow mode,
 * or the plain/profiling set): the current and next instruction keep their
 * positions.
 */
#define REG_MOVE_TO_ENTRIES(entries_expr)                                                          \
    do {                                                                                           \
        const RegEntry* _e = (entries_expr);                                                       \
        nip = _e + (nip - ipbase);                                                                 \
        ip = _e + (ip - ipbase);                                                                   \
        ipbase = _e;                                                                               \
    } while(0)
#if TINYPY_REGVM_REPLICAS >= 2
#define REG_DECLARE_R1() REG_REPLICA_NAMES(REG_DECLARE_ONE, 1)
#else
#define REG_DECLARE_R1()
#endif
#if TINYPY_REGVM_REPLICAS >= 3
#define REG_DECLARE_R2() REG_REPLICA_NAMES(REG_DECLARE_ONE, 2)
#else
#define REG_DECLARE_R2()
#endif
#if TINYPY_REGVM_REPLICAS >= 4
#define REG_DECLARE_R3() REG_REPLICA_NAMES(REG_DECLARE_ONE, 3)
#else
#define REG_DECLARE_R3()
#endif
#if TINYPY_REGVM_REPLICAS > 4
#error "TINYPY_REGVM_REPLICAS supports at most 4 copies"
#endif
#define REG_HANDLERS_DECLARE()                                                                     \
    REG_HANDLER_NAMES(REG_DECLARE_ONE) REG_COLD_NAMES(REG_DECLARE_ONE)                             \
    REG_DECLARE_R1() REG_DECLARE_R2() REG_DECLARE_R3()
REG_TC_FUNC(reg_tc_slow);
REG_TC_FUNC(reg_tc_fail);
REG_TC_FUNC(reg_tc_unwind);
REG_TC_FUNC(reg_tc_unreachable);
/*
 * The threaded code of a body: built on its first execution and kept in step
 * by reg_rewrite_opcode(); the slow-mode array (every handler reg_tc_slow) is
 * built when tracing first starts in it. RegCode__reset_runtime() drops both.
 */
enum { REG_ENTRIES_PLAIN, REG_ENTRIES_PROFILED, REG_ENTRIES_SLOW };
/*
 * What the compiler emits for one step of `async for x in it`:
 *     pc    BEGIN_TRY        -> h
 *     pc+1  GET_ANEXT        a <- it
 *     pc+2  GET_AWAITABLE    w <- a
 *     pc+3  AWAIT            w
 *     pc+4  END_TRY
 *     pc+5  MOVE             x <- w
 *     pc+6  JUMP             -> the body
 *     h     HANDLE_EXCEPTION
 *     h+1   END_ASYNC_FOR    -> after the loop
 */
static bool reg_async_for_step(const RegBytecode* words, int32_t n, int32_t pc) {
    if(pc + 6 >= n || RBC_OP(words[pc]) != RBC_BEGIN_TRY || RBC_OP(words[pc + 1]) != RBC_GET_ANEXT ||
       RBC_OP(words[pc + 2]) != RBC_GET_AWAITABLE || RBC_OP(words[pc + 3]) != RBC_AWAIT ||
       RBC_OP(words[pc + 4]) != RBC_END_TRY || RBC_OP(words[pc + 5]) != RBC_MOVE ||
       RBC_OP(words[pc + 6]) != RBC_JUMP)
        return false;
    const unsigned a = RBC_A(words[pc + 1]), w = RBC_A(words[pc + 2]);
    if(RBC_B(words[pc + 2]) != a || RBC_A(words[pc + 3]) != w || RBC_B(words[pc + 5]) != w) return false;
    const int32_t h = pc + RBC_SBX(words[pc]), body = pc + 6 + RBC_SBX(words[pc + 6]);
    if(h <= pc + 6 || h + 1 >= n || body < 0 || body >= n || RBC_OP(words[h]) != RBC_HANDLE_EXCEPTION ||
       RBC_OP(words[h + 1]) != RBC_END_ASYNC_FOR)
        return false;
    const int32_t after = h + 1 + RBC_SBX(words[h + 1]);
    return after >= 0 && after < n;
}
REG_TC_FUNC(reg_h_async_for);
REG_TC_FUNC(reg_h_yield_resume_jit);
#if TINYPY_REGVM_PROFILED_SET
REG_TC_FUNC(reg_hp_async_for);
REG_TC_FUNC(reg_hp_yield_resume_jit);
#endif
static RegEntry* reg_tc_entries_build(RegCode* body, int kind) {
    const int32_t n = body->code.length;
    RegEntry* entries = py_malloc((size_t)(n > 0 ? n : 1) * sizeof(RegEntry));
    if(entries == NULL) c11__abort("out of memory building the dispatch entries");
    const RegBytecode* words = (const RegBytecode*)body->code.data;
    const int32_t* ips = reg_code_ips(body);
    const int32_t nips = reg_code_nips(body);
    for(int32_t i = 0; i < n; i++) {
        entries[i].fn = kind == REG_ENTRIES_SLOW
                            ? reg_tc_slow
                            : reg_tc_copy(RBC_OP(words[i]), i, kind == REG_ENTRIES_PROFILED);
        entries[i].inst = words[i];
        entries[i].source = i < nips ? ips[i] : -1;
        /* The step of an `async for`: one handler for its seven instructions
         * when the iterator turns out to be an async generator (async_for in
         * regvm_handlers.inc). The words stay what they are: slow mode, and
         * the handler itself whenever it cannot take the step, run them. */
        if(kind != REG_ENTRIES_SLOW && reg_async_for_step(words, n, i)) {
#if TINYPY_REGVM_PROFILED_SET
            entries[i].fn = kind == REG_ENTRIES_PROFILED ? reg_hp_async_for : reg_h_async_for;
#else
            entries[i].fn = reg_h_async_for;
#endif
        }
        /* A generator's resumption asks the JIT only in code it may compile. */
        if(kind != REG_ENTRIES_SLOW && RBC_OP(words[i]) == RBC_YIELD_RESUME && !body->no_jit) {
#if TINYPY_REGVM_PROFILED_SET
            entries[i].fn = kind == REG_ENTRIES_PROFILED ? reg_hp_yield_resume_jit : reg_h_yield_resume_jit;
#else
            entries[i].fn = reg_h_yield_resume_jit;
#endif
        }
    }
    return entries;
}
static TINYPY_INLINE const RegEntry* reg_tc_entries_for(RegCode* body) {
    if(TINYPY_REGVM_UNLIKELY(body->handlers == NULL))
        body->handlers = reg_tc_entries_build(body, REG_ENTRIES_PLAIN);
    return (const RegEntry*)body->handlers;
}
static TINYPY_REGVM_COLD const RegEntry* reg_tc_slow_entries_for(RegCode* body) {
    if(body->slow_handlers == NULL) body->slow_handlers = reg_tc_entries_build(body, REG_ENTRIES_SLOW);
    return (const RegEntry*)body->slow_handlers;
}
#if TINYPY_REGVM_PROFILED_SET
static TINYPY_INLINE const RegEntry* reg_tc_prof_entries_for(RegCode* body) {
    if(TINYPY_REGVM_UNLIKELY(body->prof_handlers == NULL))
        body->prof_handlers = reg_tc_entries_build(body, REG_ENTRIES_PROFILED);
    return (const RegEntry*)body->prof_handlers;
}
/* The entries an activation should run: profiling while the body is cold. */
#define REG_WANT_PROFILING() (REG_JIT_ACTIVE && rc->function_jit_state == (uint8_t)REG_JIT_COLD)
#define REG_ENTRIES_FOR_START()                                                                    \
    (slow_checks ? reg_tc_slow_entries_for(rc)                                                     \
                 : REG_PROFILING_RUNTIME ? reg_tc_prof_entries_for(rc) : reg_tc_entries_for(rc))
#else
#define REG_ENTRIES_FOR_START() (slow_checks ? reg_tc_slow_entries_for(rc) : reg_tc_entries_for(rc))
#endif
/* What never changes for a generator: is its frame one the interpreter runs,
 * and with what. Once per generator. */
static TINYPY_REGVM_NOINLINE bool reg_gen_prepare(Generator* gen, PyObject* obj) {
    RegCode* code = reg_gen_runnable(gen, obj);
    if(code == NULL) return false;
    py_Frame* gframe = gen->frame;
    py_TValue* const slots = (py_TValue*)obj->flex;
    RegGenExec* gx = (RegGenExec*)gen->run;
    gx->ex.regcode = code;
    gx->ex.ips = reg_code_ips(code);
    gx->ex.sites = reg_code_sites(code);
    gx->ex.resume_state = &gx->rs;
    gx->ex.consts = (const py_TValue*)gframe->co->consts.data;
    gx->ex.names = (const py_Name*)gframe->co->names.data;
    gx->ex.length = code->code.length;
    gx->ex.next_ip = NULL;
    gx->ex.branch_here = 0;
    /* Compiled when the JIT may (RegCode::no_jit): its back edges ask it, and
     * the first of them in a resumption moves to the profiling entries while
     * the code is cold (REG_REFRESH_PROFILE). */
    gx->ex.jit = !code->no_jit && tinypy_current_vm->regjit_hooks != NULL;
    gx->ex.profile = false;
    gx->ex.gen_back = 0;
    gx->ex.inner = NULL;
    gx->rs.pc = 0;
    gx->rs.throwing = false;
    gx->rs.yielded = false;
    gx->ex.gen = gx;
    gx->object = obj;
    gx->generator = gen;
    gx->R = gframe->locals;
    gx->rs.sent = &slots[1];
    (void)reg_tc_entries_for(code); /* its dispatch entries exist from here on */
    gen->run_ready = true;
    return true;
}

/*
 * Enter generator `obj` from the instruction at `ip` of the running frame:
 * false (nothing done) when it cannot run here, and the caller resumes it
 * the ordinary way, which also reports what is wrong with it. `sent`: NULL
 * for None. `back` handles the outcome (RegExec::gen_back), `value` a plain
 * YIELD when the resumer has a handler for just that (else NULL).
 *
 * Its registers stay where they are, the object's slots; the value stack
 * only grows by what it calls, from this frame's limit. The frame is not
 * counted as a call: a chain of generators each waiting for the next may be
 * deeper than the recursion limit (see generator_resume()).
 */
static TINYPY_INLINE bool reg_gen_enterable(const RegExec* ex, const VM* self, const Generator* gen, py_Ref sent) {
    return !ex->slow && (unsigned)gen->state <= 1u && (gen->state != 0 || sent == NULL || py_isnone(sent)) &&
           !reg_slow_checks(self) && self->generator_depth < TINYPY_MAX_GENERATOR_DEPTH;
}

/* The switch itself, for a generator that is enterable and prepared. */
static TINYPY_INLINE void reg_gen_switch(RegExec* ex, VM* self, py_Frame* frame, py_TValue* R, const RegEntry* ip,
                                         RegBytecode inst, const RegEntry* ipbase, PyObject* obj, Generator* gen,
                                         py_Ref sent, RegHandler back, RegHandler value, RegGenSwitch* to) {
    RegGenExec* gx = (RegGenExec*)gen->run;
    py_Frame* gframe = gen->frame;
    if(sent != NULL) ((py_TValue*)obj->flex)[1] = *sent;
    gen->state = 3;
    gframe->f_back = frame;
    self->top_frame = gframe;
    self->generator_depth++;
    gx->ex.limit = ex->limit;
    gx->ex.slow = false;
    gx->ex.root = ex->root;
    gx->parent_ex = ex;
    gx->parent_frame = frame;
    gx->parent_R = R;
    gx->parent_ip = ip;
    gx->parent_ipbase = ipbase;
    gx->parent_inst = inst;
    gx->back = back;
    gx->value = value;
    ex->root->inner = gx;

    to->ex = &gx->ex;
    to->frame = gframe;
    to->R = gx->R;
    to->ipbase = (const RegEntry*)gx->ex.regcode->handlers; /* built by reg_gen_prepare() */
    to->ip = to->ipbase + gen->resume_pc;
}

static TINYPY_INLINE bool reg_gen_enter(RegExec* ex, VM* self, py_Frame* frame, py_TValue* R, const RegEntry* ip,
                                        RegBytecode inst, const RegEntry* ipbase, PyObject* obj, py_Ref sent,
                                        RegHandler back, RegHandler value, RegGenSwitch* to) {
    Generator* gen = Generator__of(obj);
    if(!reg_gen_enterable(ex, self, gen, sent)) return false;
    if(TINYPY_REGVM_UNLIKELY(!gen->run_ready) && !reg_gen_prepare(gen, obj)) return false;
    reg_gen_switch(ex, self, frame, R, ip, inst, ipbase, obj, gen, sent, back, value, to);
    return true;
}

/* The innermost frame of the activation returned `res`: settle it and give
 * the outcome to the instruction that entered it. */
static TINYPY_REGVM_NOINLINE FrameResult reg_gen_leave(VM* self, RegExec* root, FrameResult res) {
    RegGenExec* gx = root->inner;
    PyObject* obj = gx->object;
    Generator* gen = gx->generator;
    py_TValue* const slots = (py_TValue*)obj->flex;
    RegExec* pex = gx->parent_ex;
    root->inner = pex->gen;
    self->generator_depth--;
    py_newnone(&slots[1]);
    self->stack.sp = pex->limit;
    if(res == RES_YIELD) {
        gen->resume_pc = gx->rs.pc;
        gen->yielded = gx->rs.yielded;
        gen->state = 1;
        tinypy_generator_suspended(gen, &self->suspend_clock);
        self->top_frame = gx->parent_frame;
        pex->gen_back = REG_GEN_SUSPENDED;
    } else {
        /* RETURN or the unwinder popped the frame, ended it and counted one
         * call less: it was not counted as one. */
        self->recursion_depth++;
        gen->frame = NULL;
        gen->state = 2;
        memset(slots + TINYPY_GENERATOR_SAVED, 0, (size_t)gen->count * sizeof(py_TValue));
        if(res == RES_ERROR) {
            tinypy_generator_stop_escaped(obj->type, self->stack.sp);
            pex->gen_back = REG_GEN_FAILED;
        } else {
            pex->gen_back = REG_GEN_RETURNED;
        }
    }
    const RegEntry* pip = gx->parent_ip;
    return gx->back(pex, self, gx->parent_frame, gx->parent_R, pip, gx->parent_inst, gx->parent_ipbase);
}

/* What reg_run() returns for the handler chain's result. */
static TINYPY_INLINE FrameResult reg_tc_finish(VM* self, RegExec* ex, FrameResult res) {
    while(TINYPY_REGVM_UNLIKELY(ex->inner != NULL)) res = reg_gen_leave(self, ex, res);
    return res;
}

/* The outcome an instruction is re-entered with: 1 a value (or a suspension
 * passing through), 0 finished, -1 an exception. */
static TINYPY_INLINE int reg_gen_outcome(RegExec* ex) {
    const int8_t back = ex->gen_back;
    ex->gen_back = 0;
    return back == REG_GEN_SUSPENDED ? 1 : back == REG_GEN_RETURNED ? 0 : -1;
}

/*
 * A generator resumed from C (next(), sum(), a `for` in compiled code...):
 * the caller is not an instruction, but the frame can be entered as if it
 * were. These two stand for the resumer's handlers: they end the handler
 * chain, which returns to RegVM__resume_generator_direct().
 */
static TINYPY_REGVM_PRESERVE_NONE FrameResult reg_h_resumed_value(REG_HANDLER_PARAMS) {
    (void)ex; (void)self; (void)frame; (void)R; (void)ip; (void)inst; (void)ipbase;
    return RES_YIELD;
}
static TINYPY_REGVM_PRESERVE_NONE FrameResult reg_h_resumed_back(REG_HANDLER_PARAMS) {
    (void)self; (void)frame; (void)R; (void)ip; (void)inst; (void)ipbase;
    const int outcome = reg_gen_outcome(ex);
    return outcome > 0 ? RES_YIELD : outcome == 0 ? RES_RETURN : RES_ERROR;
}

int RegVM__resume_generator_direct(VM* self, PyObject* object, py_Ref sent) {
    /* Where the native stack ends is what bounds C code that resumes
     * generators that call C code that resumes generators: unknown, the
     * ordinary resume counts each as a call instead. */
    if(TINYPY_REGVM_UNLIKELY(self->c_stack_limit == 0 || VM__c_stack_low(self) ||
                         self->stack.end - self->stack.sp < TINYPY_MAX_CO_VARNAMES))
        return REG_RESUME_NOT_TAKEN;
    /* The activation's own state: what the frames inside it read of it. */
    RegExec rex;
    rex.limit = self->stack.sp;
    rex.slow = false;
    rex.gen_back = 0;
    rex.gen = NULL;
    rex.root = &rex;
    rex.inner = NULL;
    RegGenSwitch to;
    if(!reg_gen_enter(&rex, self, self->top_frame, NULL, NULL, 0, NULL, object, sent, reg_h_resumed_back,
                      reg_h_resumed_value, &to))
        return REG_RESUME_NOT_TAKEN;
    const FrameResult res = reg_tc_finish(self, &rex, to.ip->fn(to.ex, self, to.frame, to.R, to.ip, to.ip->inst, to.ipbase));
    return res == RES_YIELD ? 1 : res == RES_RETURN ? 0 : -1;
}
#else /* switch / threaded */
/*
 * The loop modes run a generator inside the activation too: reg_run()'s
 * loop goes on with the generator's frame, code and registers in place of
 * the resumer's, which wait here, in the generator object (Generator::run).
 * A frame that leaves (REG_LEAVE: a yield, a return, an exception no handler
 * of its own takes) goes through `reg_leave`, which, while a generator frame
 * is the innermost, settles it as generator_resume() would, puts the
 * resumer's state back and runs its instruction again with the outcome in
 * `gen_back`.
 */
typedef struct RegGenLoop {
    struct RegGenLoop* outer;  /* the generator frame around this one, in the same activation */
    py_Frame* parent_frame;
    py_TValue* parent_R;
    RegCode* parent_rc;
    RegResume* parent_resume;
    int32_t parent_here;
    RegBytecode parent_inst;
    bool parent_jit, parent_profile;
    uint8_t kind;              /* REG_GEN_KIND_* */
    /* What never changes (reg_loop_gen_prepare). */
    RegCode* code;
    PyObject* object;
    Generator* generator;
    py_TValue* R;
    RegResume rs;
} RegGenLoop;
_Static_assert(sizeof(RegGenLoop) <= sizeof(((Generator*)0)->run), "Generator::run holds a RegGenLoop");

static TINYPY_REGVM_NOINLINE bool reg_loop_gen_prepare(Generator* gen, PyObject* obj) {
    RegCode* code = reg_gen_runnable(gen, obj);
    if(code == NULL) return false;
    RegGenLoop* gl = (RegGenLoop*)gen->run;
    gl->code = code;
    gl->object = obj;
    gl->generator = gen;
    gl->R = gen->frame->locals;
    gl->rs.sent = &((py_TValue*)obj->flex)[1];
    gl->rs.pc = 0;
    gl->rs.throwing = false;
    gl->rs.yielded = false;
    gen->run_ready = true;
    return true;
}

/* May `gen` run inside this activation now (reg_gen_enterable() of the other mode)? */
static TINYPY_INLINE bool reg_loop_gen_enterable(const VM* self, bool slow, Generator* gen, PyObject* obj,
                                                 py_Ref sent) {
    return !slow && (unsigned)gen->state <= 1u && (gen->state != 0 || sent == NULL || py_isnone(sent)) &&
           !reg_slow_checks(self) && self->generator_depth < TINYPY_MAX_GENERATOR_DEPTH &&
           (gen->run_ready || reg_loop_gen_prepare(gen, obj));
}

static TINYPY_INLINE int reg_loop_gen_outcome(int8_t* gen_back) {
    const int8_t back = *gen_back;
    *gen_back = 0;
    return back == REG_GEN_SUSPENDED ? 1 : back == REG_GEN_RETURNED ? 0 : -1;
}

#define REG_LEAVE(res)                                                                             \
    do {                                                                                           \
        leave_result = (res);                                                                      \
        goto reg_leave;                                                                            \
    } while(0)
#define REG_GEN_BACK gen_back
#define REG_GEN_OUTCOME() reg_loop_gen_outcome(&gen_back)
#define REG_GEN_ENTER(OBJECT, SENT, NAME, KIND, ON_ENTERED)                                        \
    do {                                                                                           \
        PyObject* const _obj = (OBJECT);                                                           \
        Generator* const _gen = Generator__of(_obj);                                               \
        py_Ref const _sent = (SENT);                                                               \
        if(reg_loop_gen_enterable(self, slow_checks, _gen, _obj, _sent)) {                         \
            RegGenLoop* const _gl = (RegGenLoop*)_gen->run;                                        \
            py_Frame* const _gframe = _gen->frame;                                                 \
            if(_sent != NULL) ((py_TValue*)_obj->flex)[1] = *_sent;                                \
            ON_ENTERED;                                                                            \
            _gen->state = 3;                                                                       \
            _gframe->f_back = frame;                                                               \
            self->top_frame = _gframe;                                                             \
            self->generator_depth++;                                                               \
            _gl->outer = inner;                                                                    \
            _gl->parent_frame = frame;                                                             \
            _gl->parent_R = R;                                                                     \
            _gl->parent_rc = rc;                                                                   \
            _gl->parent_resume = resume;                                                           \
            _gl->parent_here = here;                                                               \
            _gl->parent_inst = inst;                                                               \
            _gl->parent_jit = jit_enabled;                                                         \
            _gl->parent_profile = profile_enabled;                                                 \
            _gl->kind = (uint8_t)(KIND);                                                           \
            inner = _gl;                                                                           \
            frame = _gframe;                                                                       \
            R = _gl->R;                                                                            \
            rc = _gl->code;                                                                        \
            resume = &_gl->rs;                                                                     \
            code = (RegBytecode*)rc->code.data;                                                    \
            runtime_sites = reg_code_sites(rc);                                                    \
            source_ip = reg_code_ips(rc);                                                          \
            code_length = rc->code.length;                                                         \
            /* compiled when a loop of it never suspends (RegCode::no_jit) */                      \
            jit_enabled = self->regjit_hooks != NULL && !rc->no_jit && !slow_checks;              \
            profile_enabled = jit_enabled && rc->function_jit_state == (uint8_t)REG_JIT_COLD;    \
            pc_limit = code_length;                                                                \
            pc = _gen->resume_pc;                                                                  \
            goto reg_loop;                                                                         \
        }                                                                                          \
    } while(0)
#define REG_FAIL()                                                                                 \
    do {                                                                                           \
        if(TINYPY_REGVM_LIKELY(frame->exc_stack.length == 0))                                          \
            REG_LEAVE(RegVM__slow_error(self, frame, source_ip[here]));                            \
        goto reg_fail;                                                                             \
    } while(0)
#define REG_UNWIND() goto reg_unwind
#define REG_ENTER_SLOW_MODE_PROLOGUE() REG_ENTER_SLOW_MODE()
#define REG_HANDLES(opcode) case opcode:
#define REG_HANDLER_BODY {
#define REG_LABEL(label) reg_##label:;
#define REG_HANDLER_END }
#define REG_COLD_BEGIN(name) REG_LABEL(name)
#define REG_GOTO(label) goto reg_##label
#define REG_SET_OP(newop) (op = (RegOpcode)(newop))
#define REG_REDISPATCH_AS(newop)                                                                   \
    do {                                                                                           \
        inst = (inst & ~UINT32_C(0xFF)) | (uint32_t)(newop);                                       \
        op = (RegOpcode)(newop);                                                                   \
        goto reg_redispatch;                                                                       \
    } while(0)
#define REG_HANDLERS_DECLARE()
#if TINYPY_REGVM_LAZY_DECODE
#define REG_DECODE_OPERANDS() ((void)0)
#else
#define REG_DECODE_OPERANDS()                                                                      \
    do {                                                                                           \
        A = RBC_A(inst);                                                                           \
        B = RBC_B(inst);                                                                           \
        C = RBC_C(inst);                                                                           \
    } while(0)
#endif
#if TINYPY_REGVM_DISPATCH_THREADED
#define REG_HANDLER_BEGIN(name) reg_op_##name:
/*
 * Slow mode is entered by pointing `dispatch` at a table whose every entry is
 * the loop head (pc_limit == 0 then diverts each instruction): the fast path
 * tests no flag.
 */
#define REG_ENTER_SLOW_MODE()                                                                      \
    do {                                                                                           \
        slow_checks = true; pc_limit = 0; REG_JIT_OFF();                                           \
        dispatch = reg_dispatch_slow;                                                              \
    } while(0)
#define REG_DISPATCH_NEXT()                                                                        \
    do {                                                                                           \
        here = pc;                                                                                 \
        inst = code[pc++];                                                                         \
        op = RBC_OP(inst);                                                                         \
        REG_DECODE_OPERANDS();                                                                     \
        goto* dispatch[op];                                                                        \
    } while(0)
#else
#define REG_HANDLER_BEGIN(name)
#define REG_ENTER_SLOW_MODE()                                                                      \
    do { slow_checks = true; pc_limit = 0; REG_JIT_OFF(); } while(0)
/* Must stay a bare `break`: it leaves the switch, not a do/while wrapper. */
#define REG_DISPATCH_NEXT() break
#endif
#endif /* dispatch mode */

#if TINYPY_REGVM_DISPATCH_TAILCALL
#if TINYPY_REGVM_PROFILED_SET
/* The profiling set: feedback recorded; a backedge that finds the body no longer cold moves on. */
#define REG_SET_TAG p
#define REG_SET_TABLE reg_tcp_table
#define REG_PROFILING true
#define REG_REFRESH_PROFILE()                                                                      \
    do {                                                                                           \
        if(!REG_WANT_PROFILING()) REG_MOVE_TO_ENTRIES(reg_tc_entries_for(rc));                    \
    } while(0)
#include "regvm_handlers.inc"
#undef REG_SET_TAG
#undef REG_SET_TABLE
#undef REG_PROFILING
#undef REG_REFRESH_PROFILE
#endif
/* The plain set. */
#define REG_SET_TAG
#define REG_SET_TABLE reg_tc_table
#define REG_PROFILING false
#if TINYPY_REGVM_PROFILED_SET
#define REG_REFRESH_PROFILE()                                                                      \
    do {                                                                                           \
        if(REG_WANT_PROFILING()) REG_MOVE_TO_ENTRIES(reg_tc_prof_entries_for(rc));                \
    } while(0)
#else
#define REG_REFRESH_PROFILE() ((void)0)
#endif
#include "regvm_handlers.inc"

REG_TC_FUNC(reg_tc_unreachable) {
    REG_TC_PROLOGUE();
    c11__unreachable();
}
REG_TC_FUNC(reg_tc_fail) {
    REG_TC_PROLOGUE();
    reg_push_traceback(self, frame, ip->source);
    REG_UNWIND();
}
/* The exception is recorded in the traceback (or re-raised): find a handler. */
REG_TC_FUNC(reg_tc_unwind) {
    REG_TC_PROLOGUE();
    self->curr_function = NULL;
    if(frame->exc_stack.length > 0) {
        int32_t handler = Frame__find_handler(frame, &self->unhandled_exc);
        if(handler >= 0) {
            self->stack.sp = frame_limit;
            REG_JUMP_ABS(handler);
            REG_DISPATCH_NEXT();
        }
    }
    return RegVM__unwind_frame(self, frame);
}
/* Slow mode: trace/watchdog step, then the instruction through the fast table. */
REG_TC_FUNC(reg_tc_slow) {
    REG_TC_PROLOGUE();
    if(TINYPY_REGVM_UNLIKELY((uint32_t)here >= (uint32_t)code_length))
        c11__abort("register bytecode fell off the end without RETURN");
    switch(reg_slow_prelude(self, frame, rc, R, here)) {
        case REG_SLOW_FAIL: REG_FAIL();
        case REG_SLOW_DONE: REG_DISPATCH_NEXT();
        default: break;
    }
    TINYPY_REGVM_MUSTTAIL return reg_tc_table[op](REG_HANDLER_ARGS);
}
#pragma GCC diagnostic push
#pragma clang diagnostic ignored "-Winitializer-overrides"
#define X(opcode, name) [opcode] = reg_h_##name,
static const RegHandler reg_tc_table[RBC__COUNT] = {[0 ... RBC__COUNT - 1] = reg_tc_unreachable,
                                                    REG_HANDLER_LIST(X)};
#undef X
#if TINYPY_REGVM_REPLICAS >= 2
#define X(opcode, base, replica) [opcode] = reg_h_##replica,
static const RegHandler reg_tc_replica[TINYPY_REGVM_REPLICAS - 1][RBC__COUNT] = {
    {REG_HANDLER_REPLICAS(X, 1)},
#if TINYPY_REGVM_REPLICAS >= 3
    {REG_HANDLER_REPLICAS(X, 2)},
#endif
#if TINYPY_REGVM_REPLICAS >= 4
    {REG_HANDLER_REPLICAS(X, 3)},
#endif
};
#undef X
#endif
#if TINYPY_REGVM_PROFILED_SET
#define X(opcode, name) [opcode] = reg_hp_##name,
static const RegHandler reg_tcp_table[RBC__COUNT] = {[0 ... RBC__COUNT - 1] = reg_tc_unreachable,
                                                     REG_HANDLER_LIST(X)};
#undef X
#if TINYPY_REGVM_REPLICAS >= 2
#define X(opcode, base, replica) [opcode] = reg_hp_##replica,
static const RegHandler reg_tcp_replica[TINYPY_REGVM_REPLICAS - 1][RBC__COUNT] = {
    {REG_HANDLER_REPLICAS(X, 1)},
#if TINYPY_REGVM_REPLICAS >= 3
    {REG_HANDLER_REPLICAS(X, 2)},
#endif
#if TINYPY_REGVM_REPLICAS >= 4
    {REG_HANDLER_REPLICAS(X, 3)},
#endif
};
#undef X
#endif
#endif
#pragma GCC diagnostic pop
#endif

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
static TINYPY_REGVM_HOT TINYPY_REGVM_ALIGN64 FrameResult reg_run(VM* self, RegCode* rc_in, int32_t start_pc,
                                                         RegResume* resume_in) {
    py_Frame* frame = self->top_frame;
    if(TINYPY_REGVM_UNLIKELY(self->recursion_depth >= self->max_recursion_depth || VM__c_stack_low(self))) {
        py_exception(tp_RecursionError, "maximum recursion depth exceeded");
        return RegVM__slow_error(self, frame, frame->ip);
    }

    const bool special_frame = frame->is_locals_special;
    py_TValue* R = special_frame ? frame->p0 : frame->locals;
    /* A generator's registers are not on the value stack
     * (FRAME_STORAGE_DETACHED): what it calls goes above whoever resumed it. */
    py_TValue* const frame_limit_in = TINYPY_REGVM_UNLIKELY(frame->storage_kind == (uint8_t)FRAME_STORAGE_DETACHED)
                                          ? self->stack.sp
                                          : R + rc_in->nregs;
    if(TINYPY_REGVM_UNLIKELY(frame_limit_in > self->stack.end)) {
        py_exception(tp_RecursionError, "value stack overflow");
        return RegVM__slow_error(self, frame, frame->ip);
    }
    /* A fresh module/exec frame's registers are uninitialized stack memory. */
    if(special_frame && start_pc < 0) memset(R, 0, (size_t)rc_in->nregs * sizeof(py_TValue));
    self->stack.sp = frame_limit_in;

    RegBytecode* code = (RegBytecode*)rc_in->code.data;
#if TINYPY_REGVM_DISPATCH_TAILCALL
    RegExec ex_storage;
    RegExec* const ex = &ex_storage;
    (void)special_frame;
    ex->regcode = rc_in;
    ex->limit = frame_limit_in;
    ex->ips = reg_code_ips(rc_in);
    ex->sites = reg_code_sites(rc_in);
    ex->resume_state = resume_in;
    ex->consts = (const py_TValue*)frame->co->consts.data;
    ex->names = (const py_Name*)frame->co->names.data;
    ex->length = rc_in->code.length;
    ex->branch_here = 0;
    ex->gen_back = 0;
    ex->gen = NULL;
    ex->root = ex;
    ex->inner = NULL;
#else
    /* Not constants: the loop goes on in a generator's frame and comes back (RegGenLoop). */
    RegCode* rc = rc_in;
    RegResume* resume = resume_in;
    py_TValue* const frame_limit = frame_limit_in;
    RegRuntimeSite* runtime_sites = reg_code_sites(rc);
    const int32_t* source_ip = reg_code_ips(rc);
    int32_t code_length = rc->code.length;
    RegGenLoop* inner = NULL; /* the innermost generator frame running in this activation */
    int8_t gen_back = 0;      /* REG_GEN_*: what it left with, for the instruction that entered it */
    FrameResult leave_result;
    (void)runtime_sites;
#endif
    /*
     * Tracing or a watchdog makes every instruction take reg_slow_step(). It is
     * re-read after CALL, through which Python code enables it; once on, it
     * stays on for the rest of this activation (reg_slow_step() tolerates it
     * being switched off again). Instead of a per-instruction flag test, slow
     * mode diverts the dispatch itself (pc_limit = 0 in the loop modes, the
     * slow table otherwise).
     */
#if !TINYPY_REGVM_DISPATCH_TAILCALL
    bool
#endif
    slow_checks = reg_slow_checks(self);
    /*
     * Entries and backedges are routed to the JIT whenever it is attached (and
     * the body may be compiled), but per-op feedback is collected only while
     * this code is still cold: once it has been compiled (or rejected) the
     * profile has served its purpose.
     */
#if !TINYPY_REGVM_DISPATCH_TAILCALL
    bool
#endif
    jit_enabled = self->regjit_hooks != NULL && !rc->no_jit && !slow_checks;
#if !TINYPY_REGVM_DISPATCH_TAILCALL
    bool
#endif
    profile_enabled = jit_enabled && rc->function_jit_state == (uint8_t)REG_JIT_COLD;
    int32_t pc = start_pc < 0 ? 0 : start_pc;
    int32_t here = pc;
#if TINYPY_REGVM_DISPATCH_TAILCALL
    (void)here;
#else
    int32_t pc_limit = slow_checks ? 0 : code_length;
    RegBytecode inst;
    RegOpcode op;
#if TINYPY_REGVM_LAZY_DECODE
    /* Operands are extracted where a handler reads them: nothing but `inst`
     * stays live across the dispatch jump. */
#define A RBC_A(inst)
#define B RBC_B(inst)
#define C RBC_C(inst)
#else
    uint8_t A, B, C;
#endif
#if TINYPY_REGVM_DISPATCH_THREADED
    /*
     * Threaded dispatch: every handler that ends in REG_DISPATCH_NEXT() decodes
     * the next instruction and jumps straight to its handler, giving each one
     * its own indirect branch. Opcodes without an entry go through the switch,
     * so a missing entry is only slower, never wrong.
     */
#pragma GCC diagnostic push
#if defined(__clang__)
#pragma clang diagnostic ignored "-Winitializer-overrides"
#else
#pragma GCC diagnostic ignored "-Woverride-init"
#endif
#define X(opcode, name) [opcode] = &&reg_op_##name,
    static const void* const reg_dispatch[RBC__COUNT] = {[0 ... RBC__COUNT - 1] = &&reg_dispatch_switch,
                                                         REG_HANDLER_LIST(X)};
#undef X
    static const void* const reg_dispatch_slow[RBC__COUNT] = {[0 ... RBC__COUNT - 1] = &&reg_slow_entry};
#pragma GCC diagnostic pop
    const void* const* dispatch = slow_checks ? reg_dispatch_slow : reg_dispatch;
#endif
#endif

    if(resume != NULL && resume->throwing && RBC_OP(code[pc]) != RBC_AWAIT) {
        /*
         * An exception thrown into a suspended frame is raised at its
         * suspension point: the YIELD before pc, or the definition line when
         * the frame never started. AWAIT instead forwards it to its iterator.
         */
        resume->throwing = false;
        reg_push_traceback(self, frame, pc > 0 ? source_ip[pc - 1] : -1);
#if TINYPY_REGVM_DISPATCH_TAILCALL
        {
            const RegEntry* ipbase = REG_ENTRIES_FOR_START();
            const RegEntry* ip = ipbase + pc;
            return reg_tc_finish(self, ex, reg_tc_unwind(ex, self, frame, R, ip, ip->inst, ipbase));
        }
#else
        goto reg_unwind;
#endif
    }

    if(REG_JIT_ACTIVE && start_pc < 0) {
        if(REG_PROFILING_RUNTIME) RegJit__profiled_entry(self, REG_DECL, rc);
        if(rc->function_jit_state == (uint8_t)REG_JIT_COMPILED) {
            RegJitExit exit;
            if(source_ip != NULL && reg_code_has_ips(rc)) frame->ip = source_ip[0];
            if(RegJit__enter_function(self, frame, rc, &exit)) {
                FrameResult jit_result;
                if(reg_apply_jit_exit(self, frame, rc, &exit, &pc, &jit_result)) return jit_result;
                if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self))) REG_ENTER_SLOW_MODE_PROLOGUE();
            }
        }
        if(REG_JIT_ACTIVE) REG_REFRESH_PROFILE_PROLOGUE();
    }
    (void)jit_enabled; (void)profile_enabled;

#if TINYPY_REGVM_DISPATCH_TAILCALL
    {
        /* A normal call: this frame (and `ex`) outlives the handler chain. */
        const RegEntry* ipbase = REG_ENTRIES_FOR_START();
        const RegEntry* ip = ipbase + pc;
        return reg_tc_finish(self, ex, ip->fn(ex, self, frame, R, ip, ip->inst, ipbase));
    }
#else
#if TINYPY_REGVM_DISPATCH_THREADED
    /* Not through the label below: `pc` may be where native code left this
     * frame (entered above at the function's start), and `here` is not. */
    goto reg_loop;
reg_slow_entry:
    /* REG_DISPATCH_NEXT() already consumed the instruction: the slow path runs it. */
    pc = here;
#endif
reg_loop:
    while(TINYPY_REGVM_LIKELY((uint32_t)pc < (uint32_t)pc_limit)) {
    reg_dispatch_one:
        here = pc;
        inst = code[pc++];
        op = RBC_OP(inst);
        TINYPY_REGVM_ASSUME((unsigned)op < RBC__COUNT);
        REG_DECODE_OPERANDS();
#if TINYPY_REGVM_DISPATCH_THREADED
    reg_dispatch_switch:
#endif
    reg_redispatch:
        switch(op) {
#include "regvm_handlers.inc"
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
    leave_result = RegVM__unwind_frame(self, frame);
reg_leave:
    if(TINYPY_REGVM_LIKELY(inner == NULL)) return leave_result;
    {
        /* The innermost generator frame left: what generator_resume() does
         * after its run, then the instruction that entered it, again. */
        RegGenLoop* const gl = inner;
        Generator* const left = gl->generator;
        py_TValue* const slots = (py_TValue*)gl->object->flex;
        inner = gl->outer;
        self->generator_depth--;
        py_newnone(&slots[1]);
        self->stack.sp = frame_limit;
        if(leave_result == RES_YIELD) {
            left->resume_pc = gl->rs.pc;
            left->yielded = gl->rs.yielded;
            left->state = 1;
            tinypy_generator_suspended(left, &self->suspend_clock);
            self->top_frame = gl->parent_frame;
            gen_back = REG_GEN_SUSPENDED;
        } else {
            /* RETURN or the unwinder popped the frame, ended it and counted
             * one call less: it was not counted as one. */
            self->recursion_depth++;
            left->frame = NULL;
            left->state = 2;
            memset(slots + TINYPY_GENERATOR_SAVED, 0, (size_t)left->count * sizeof(py_TValue));
            if(leave_result == RES_ERROR) {
                tinypy_generator_stop_escaped(gl->object->type, self->stack.sp);
                gen_back = REG_GEN_FAILED;
            } else {
                gen_back = REG_GEN_RETURNED;
            }
        }
        frame = gl->parent_frame;
        R = gl->parent_R;
        rc = gl->parent_rc;
        resume = gl->parent_resume;
        code = (RegBytecode*)rc->code.data;
        runtime_sites = reg_code_sites(rc);
        source_ip = reg_code_ips(rc);
        code_length = rc->code.length;
        /* Slow mode, once on, is the whole activation's. */
        jit_enabled = gl->parent_jit && !slow_checks;
        profile_enabled = gl->parent_profile && !slow_checks;
        pc_limit = slow_checks ? 0 : code_length;
        here = gl->parent_here;
        pc = here + 1;
        inst = gl->parent_inst;
        op = RBC_OP(inst);
        REG_DECODE_OPERANDS();
        switch(gl->kind) {
            case REG_GEN_KIND_FOR: goto reg_gen_for;
            case REG_GEN_KIND_AWAIT: goto reg_gen_await;
            default: goto reg_gen_delegate;
        }
    }
#if TINYPY_REGVM_LAZY_DECODE
#undef A
#undef B
#undef C
#endif
#undef REG_DECODE_OPERANDS
#endif
}

#if TINYPY_REGVM_DISPATCH_TAILCALL
#undef rc
#undef frame_limit
#undef source_ip
#undef runtime_sites
#undef resume
#undef slow_checks
#undef jit_enabled
#undef profile_enabled
#undef code_length
#undef op
#undef A
#undef B
#undef C
#undef REG_TC_FUNC
#undef REG_TC_PROLOGUE
#undef REG_COLD_ATTR
#undef reg_h_generic_binary
#undef reg_h_for_specialized
#undef reg_hp_generic_binary
#undef reg_hp_for_specialized
#undef REG_HNAME
#undef REG_HNAME_
#undef REG_HNAME__
#undef REG_SET_TAG
#undef REG_SET_TABLE
#undef REG_MOVE_TO_ENTRIES
#undef REG_ENTRIES_FOR_START
#ifdef REG_WANT_PROFILING
#undef REG_WANT_PROFILING
#endif
#undef REG_DECLARE_ONE
#undef REG_DECLARE_R1
#undef REG_DECLARE_R2
#undef REG_DECLARE_R3
#endif
#undef REG_CURRENT_FN
#undef REG_SET_BRANCH_HERE
#undef REG_LOAD_BRANCH_HERE
#undef REG_PEEK_WORD
#undef REG_FETCH_WORD
#undef REG_SKIP
#undef REG_SET_NEXT_FROM_HERE
#undef REG_WORD_HERE
#undef REG_NEXT_INDEX
#undef REG_JUMP_ABS
#undef REG_SOURCE_IP
#undef REG_ENTER_SLOW_MODE_PROLOGUE
#undef REG_DECL
#undef REG_CONSTS
#undef REG_NAMES
#undef REG_VARNAMES
#undef REG_FUNC_DECLS
#undef REG_HANDLER_BEGIN
#undef REG_COLD_BEGIN
#undef REG_GC_DUE
#undef REG_HANDLES
#undef REG_HANDLER_BODY
#undef REG_LABEL
#undef REG_HANDLER_END
#undef REG_GOTO
#undef REG_SET_OP
#undef REG_REDISPATCH_AS
#undef REG_HANDLERS_DECLARE
#undef REG_DISPATCH_NEXT
#undef REG_ENTER_SLOW_MODE
#undef REG_UNWIND
#undef REG_FAST_TRUTH
#undef REG_CMP_BRANCH_TAKE
#undef REG_FOR_STORE_ITEM
#undef REG_FOR_UNPACK_ITEM
#undef REG_BRANCH_REL
#undef REG_FAIL
#undef REG_SYNC_IP
#undef REG_JIT_ACTIVE
#undef REG_PROFILING
#undef REG_JIT_OFF
#undef REG_REFRESH_PROFILE
#undef REG_PROFILING_RUNTIME
#undef REG_REFRESH_PROFILE_PROLOGUE
#undef REG_ATTR_OBJECT
#undef REG_ATTR_NAME


FrameResult VM__run_top_frame(VM* self) {
    RegCode* code;
    if(TINYPY_REGVM_UNLIKELY(!RegVM__can_run_frame(self->top_frame, &code)))
        return reg_cannot_run(self, self->top_frame);
    return reg_run(self, code, -1, NULL);
}
