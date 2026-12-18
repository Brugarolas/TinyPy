#include "tinypy/compiler/hir_version.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_ssa.h"
#include "tinypy/compiler/arena.h"

#include <string.h>

/* Bounds on the duplicated code: lowering time and register code grow with it. */
#define VERSION_MAX_SOURCE 2048
#define VERSION_MAX_BODY 160
#define VERSION_MAX_LOOPS 4
/* How far back the range(...) call's callee may be (its arguments). */
#define VERSION_MAX_CALL_SPAN 48

typedef struct VersionOp {
    uint16_t opcode, immediate;
    int32_t target; /* absolute source ID of a branch, else -1 */
    BytecodeEx location;
    int32_t origin; /* source ID in the persistent CodeObject */
    bool generic;   /* part of a generic copy: never versioned again */
} VersionOp;

static bool version_flow(const CodeObject* co, const VersionOp* op, PyHirFlow* flow) {
    const PyHirSourceOp source = {op->opcode, op->immediate, op->target, op->location.lineno,
                                  op->location.iblock};
    return PyHirCfg__flow_source(co, &source, flow);
}

static bool is_binary(uint16_t op) { return op >= OP_BINARY_ADD && op <= OP_COMPARE_GE; }

/* The callee of the CALL at `call`, walking the straight-line operations that
 * produced its window (callee, self/NULL slot, arguments); -1 if unknown. */
static int32_t version_callee(const CodeObject* co, const VersionOp* ops, const uint8_t* targeted,
                              int32_t call) {
    const uint16_t arg = ops[call].immediate;
    if(arg >> 8) return -1; /* keyword arguments */
    int32_t need = (int32_t)(arg & 255u) + 2;
    for(int32_t j = call - 1; j >= 0 && call - j <= VERSION_MAX_CALL_SPAN; --j) {
        if(targeted[j + 1]) return -1; /* a join inside the window */
        PyHirFlow flow;
        if(!version_flow(co, &ops[j], &flow) || !flow.has_fallthrough || flow.has_branch) return -1;
        const int32_t produced = flow.required_depth + flow.fall_effect;
        if(produced < 0) return -1;
        if(produced >= need) return produced == 1 && need == 1 ? j : -1;
        need += flow.required_depth - produced;
    }
    return -1;
}

/* Numeric literals: the only constants whose type a fact can carry. */
static bool numeric_literal(const CodeObject* co, const VersionOp* op) {
    if(op->opcode == OP_LOAD_SMALL_INT) return true;
    if(op->opcode != OP_LOAD_CONST || op->immediate >= co->consts.length) return false;
    const py_Type type = c11__getitem(py_TValue, &co->consts, op->immediate).type;
    return type == tp_int || type == tp_float;
}

/*
 * Worth a fast copy only if some binary operation of the body computes on
 * values derived from the induction variable and numeric literals alone
 * (directly or through locals assigned from them): those are the operations
 * SCCP can make dispatch-free. A local the body reads but only ever assigns
 * derived values (an accumulator, a loop invariant, an outer induction
 * variable) is derived too behind an entry guard that checks it holds an int
 * or a float (OP_GUARD_NUMERIC_LOCAL): at most VERSION_MAX_GUARDS of them,
 * and only those that feed such an operation. A linear walk with a simulated
 * operand stack is enough for a heuristic (the guards and SCCP keep the code
 * correct whatever it decides); calls forget every derived local.
 */
#define VERSION_MAX_GUARDS 4

static unsigned popcount64(uint64_t x) {
    unsigned n = 0;
    for(; x; x &= x - 1) ++n;
    return n;
}

/* Operations that never run code (or that SCCP can prove do not, on the
 * derived values the walk tracks): the rest may call. */
static bool version_inert(uint16_t op) {
    switch((Opcode)op) {
        case OP_LOAD_FAST: case OP_STORE_FAST: case OP_DELETE_FAST: case OP_LOAD_CONST:
        case OP_LOAD_SMALL_INT: case OP_LOAD_NONE: case OP_LOAD_TRUE: case OP_LOAD_FALSE:
        case OP_LOAD_ELLIPSIS: case OP_LOAD_NULL: case OP_NO_OP: case OP_POP_TOP: case OP_DUP_TOP:
        case OP_DUP_TOP_TWO: case OP_ROT_TWO: case OP_ROT_THREE: case OP_BUILD_TUPLE: case OP_BUILD_LIST:
        case OP_IS_OP: case OP_JUMP_FORWARD: case OP_LOOP_CONTINUE: case OP_LOOP_BREAK: case OP_STORE_GLOBAL:
        case OP_LOAD_GLOBAL: case OP_LOAD_NONLOCAL:
            return true;
        default: return false;
    }
}

/* calls, when given: [ip - h] the operation may run code. keep: calls forget
 * nothing (the loop gets resume guards after them, which keep the facts). */
static bool version_walk(const CodeObject* co, const VersionOp* ops, int32_t h, int32_t end,
                         uint64_t self, uint64_t guarded, uint64_t carried, uint64_t* dirty, uint64_t* used,
                         uint8_t* calls, bool keep) {
    enum { DEPTH = 64, NONE = 0xff };
    /* Per operand: derived scalar, tuple/list of derived values, numeric
     * literal, the local it was loaded from. */
    uint8_t derived[DEPTH], aggregate[DEPTH], literal[DEPTH], source[DEPTH];
    uint64_t deps[DEPTH], local_deps[64];
    int32_t depth = 0;
    uint64_t known = self | guarded, aggregates = carried;
    bool profitable = false, falls = true;
    /* Forward jumps inside the body: the state at a target is the
     * intersection of the states that reach it (a call on one arm of an
     * `if` does not clobber the other arm). */
    uint64_t at_known[VERSION_MAX_BODY], at_aggregates[VERSION_MAX_BODY];
    int32_t at_depth[VERSION_MAX_BODY];
    uint8_t at_set[VERSION_MAX_BODY];
    if(end - h > VERSION_MAX_BODY) return false;
    memset(at_set, 0, (size_t)(end - h));
    *dirty = *used = 0;
    for(unsigned i = 0; i < 64; ++i) local_deps[i] = (guarded >> i) & 1u ? UINT64_C(1) << i : 0;
    for(int32_t ip = h + 2; ip < end; ++ip) {
        const VersionOp* op = &ops[ip];
        PyHirFlow flow;
        if(!version_flow(co, op, &flow) || flow.required_depth > DEPTH) return false;
        if(at_set[ip - h]) {
            if(falls) {
                known &= at_known[ip - h];
                aggregates &= at_aggregates[ip - h];
            } else {
                known = at_known[ip - h];
                aggregates = at_aggregates[ip - h];
                depth = at_depth[ip - h];
            }
        }
        falls = flow.has_fallthrough;
        uint8_t value = 0, agg = 0, lit = 0, from = NONE;
        uint64_t value_deps = 0;
        bool may_call = !version_inert(op->opcode);
        if(depth >= 1 && (op->opcode == OP_POP_JUMP_IF_FALSE || op->opcode == OP_POP_JUMP_IF_TRUE ||
                          op->opcode == OP_JUMP_IF_TRUE_OR_POP || op->opcode == OP_JUMP_IF_FALSE_OR_POP))
            may_call = !derived[depth - 1]; /* a compare of derived values: a bool */
        if(op->opcode == OP_LOAD_FAST && op->immediate < 64) {
            value = (known >> op->immediate) & 1u;
            agg = (aggregates >> op->immediate) & 1u;
            value_deps = local_deps[op->immediate];
            from = (uint8_t)op->immediate;
        } else if(numeric_literal(co, op)) {
            value = lit = 1;
        } else if(is_binary(op->opcode) && depth >= 2) {
            const int32_t x = depth - 2, y = depth - 1;
            value = derived[x] && derived[y];
            value_deps = deps[x] | deps[y];
            may_call = !value;
            if(value) {
                profitable = true;
                *used |= value_deps;
            }
        } else if((op->opcode == OP_BUILD_TUPLE || op->opcode == OP_BUILD_LIST) && op->immediate >= 1 &&
                  op->immediate <= PY_HIR_EA_MAX_WIDTH && depth >= (int32_t)op->immediate) {
            agg = 1;
            for(int32_t j = depth - (int32_t)op->immediate; j < depth; ++j) {
                agg &= derived[j];
                value_deps |= deps[j];
            }
        } else if(op->opcode == OP_LOAD_SUBSCR && depth >= 2) {
            /* A constant index into a tuple/list of derived values (SCCP projects it). */
            value = aggregate[depth - 2] && literal[depth - 1];
            value_deps = deps[depth - 2];
            may_call = !value;
        } else if(op->opcode == OP_STORE_SUBSCR && depth >= 3) {
            const uint8_t local = source[depth - 2];
            if(local != NONE && !(derived[depth - 3] && literal[depth - 1] && aggregate[depth - 2]))
                aggregates &= ~(UINT64_C(1) << local);
            may_call = !(literal[depth - 1] && aggregate[depth - 2]);
        } else if(op->opcode == OP_STORE_FAST && op->immediate < 64) {
            const uint64_t bit = UINT64_C(1) << op->immediate;
            known &= ~bit;
            aggregates &= ~bit;
            local_deps[op->immediate] = 0;
            if(depth >= 1 && derived[depth - 1]) {
                known |= bit;
                local_deps[op->immediate] = deps[depth - 1];
            } else {
                *dirty |= bit;
                if(depth >= 1 && aggregate[depth - 1]) {
                    aggregates |= bit;
                    local_deps[op->immediate] = deps[depth - 1];
                }
            }
        } else if(op->opcode == OP_DELETE_FAST && op->immediate < 64) {
            known &= ~(UINT64_C(1) << op->immediate);
            aggregates &= ~(UINT64_C(1) << op->immediate);
            *dirty |= UINT64_C(1) << op->immediate;
        } else if((op->opcode == OP_CALL || op->opcode == OP_CALL_VARGS) && !keep) {
            known = aggregates = 0;
        }
        if(calls) calls[ip - h] = may_call;
        if(flow.has_branch && op->target > ip && op->target < end) {
            const int32_t t = op->target - h;
            const int32_t branch_depth = depth - flow.required_depth + flow.required_depth + flow.branch_effect;
            if(!at_set[t]) {
                at_set[t] = 1;
                at_known[t] = known;
                at_aggregates[t] = aggregates;
                at_depth[t] = branch_depth < 0 ? 0 : branch_depth > DEPTH ? DEPTH : branch_depth;
            } else {
                at_known[t] &= known;
                at_aggregates[t] &= aggregates;
            }
        }
        /* Apply the operation's stack effect (fallthrough shape). */
        const int32_t pops = flow.required_depth;
        const int32_t pushes = flow.required_depth + (flow.has_fallthrough ? flow.fall_effect : flow.branch_effect);
        depth = depth > pops ? depth - pops : 0;
        for(int32_t j = 0; j < pushes && depth < DEPTH; ++j, ++depth) {
            const bool one = pushes == 1;
            derived[depth] = value && one;
            aggregate[depth] = agg && one;
            literal[depth] = lit && one;
            source[depth] = one ? from : NONE;
            deps[depth] = one ? value_deps : 0;
        }
    }
    return profitable;
}

static bool version_resume(const CodeObject* co, const VersionOp* ops, int32_t h, int32_t end,
                           const uint8_t* calls, uint8_t* resume);

/* What the entry of a versioned loop checks, and where its fast copy resumes. */
typedef struct VersionPlan {
    uint64_t guards;          /* numeric local guards */
    uint64_t carried;         /* tuple local guards: bindings carried into the loop */
    uint8_t width[64];        /* their widths */
    uint8_t resume[VERSION_MAX_BODY];
} VersionPlan;

/*
 * A tuple carried over from before the loop: a local assigned before it,
 * read in the body by constant subscripts, and rebound in the body only by
 * `BUILD_TUPLE n; STORE_FAST` (n <= 8). A tuple local guard at entry checks
 * that it holds an exact tuple of n numbers; scalar banks then keep it in
 * registers across iterations (hir_ea.c). At most two.
 */
static uint64_t version_carried(const CodeObject* co, const VersionOp* ops, int32_t h, int32_t end,
                                uint64_t before, uint8_t* width) {
    uint64_t rebound = 0, other = 0, projected = 0;
    for(int32_t ip = h + 2; ip < end; ++ip) {
        const VersionOp* op = &ops[ip];
        if(op->immediate >= 64) continue;
        const uint64_t bit = UINT64_C(1) << op->immediate;
        if(op->opcode == OP_STORE_FAST) {
            const VersionOp* build = &ops[ip - 1];
            if(build->opcode == OP_BUILD_TUPLE && build->immediate >= 1 && build->immediate <= PY_HIR_EA_MAX_WIDTH &&
               !(rebound & bit)) {
                rebound |= bit;
                width[op->immediate] = (uint8_t)build->immediate;
            } else other |= bit;
        } else if(op->opcode == OP_DELETE_FAST) {
            other |= bit;
        } else if(op->opcode == OP_LOAD_FAST && ip + 2 < end && numeric_literal(co, &ops[ip + 1]) &&
                  ops[ip + 2].opcode == OP_LOAD_SUBSCR) {
            projected |= bit;
        }
    }
    uint64_t carried = rebound & projected & before & ~other;
    while(popcount64(carried) > 2) carried &= carried - 1;
    return carried;
}

static bool version_plan(const CodeObject* co, const VersionOp* ops, int32_t h, int32_t end, VersionPlan* plan) {
    const unsigned induction = ops[h + 1].immediate;
    if(induction >= 64) return false;
    const uint64_t self = UINT64_C(1) << induction;
    /* Candidates: locals the body reads that are bound on entry. A local the
     * body assigns must also be assigned before the loop (else the guard
     * would just send the first entry to the generic copy). */
    uint64_t before = 0, stored = 0, loaded = 0, deleted = 0;
    for(int32_t ip = 0; ip < h; ++ip)
        if(ops[ip].opcode == OP_STORE_FAST && ops[ip].immediate < 64) before |= UINT64_C(1) << ops[ip].immediate;
    for(int32_t ip = h + 2; ip < end; ++ip) {
        const uint64_t bit = ops[ip].immediate < 64 ? UINT64_C(1) << ops[ip].immediate : 0;
        if(ops[ip].opcode == OP_LOAD_FAST) loaded |= bit;
        else if(ops[ip].opcode == OP_STORE_FAST) stored |= bit;
        else if(ops[ip].opcode == OP_DELETE_FAST) deleted |= bit;
    }
    plan->carried = version_carried(co, ops, h, end, before, plan->width) & ~self;
    uint64_t guarded = loaded & ~self & ~deleted & ~(stored & ~before) & ~plan->carried;
    /* A loop that binds a tuple or list to a local gets resume guards after
     * its calls (version_resume): there calls forget no fact. */
    bool keep = false;
    for(int32_t ip = h + 2; ip + 1 < end && !keep; ++ip)
        keep = (ops[ip].opcode == OP_BUILD_TUPLE || ops[ip].opcode == OP_BUILD_LIST) && ops[ip].immediate >= 1 &&
               ops[ip].immediate <= PY_HIR_EA_MAX_WIDTH && ops[ip + 1].opcode == OP_STORE_FAST;
    /* Greatest consistent set: drop guards the body assigns a non-derived
     * value or that feed no derived operation; each round only shrinks it. */
    for(;;) {
        uint64_t dirty, used;
        const bool profitable = version_walk(co, ops, h, end, self, guarded, plan->carried, &dirty, &used, NULL, keep);
        uint64_t next = guarded & ~dirty & used;
        if(next == guarded) {
            if(popcount64(guarded) <= VERSION_MAX_GUARDS) {
                plan->guards = guarded;
                if(!profitable) return false;
                uint8_t calls[VERSION_MAX_BODY];
                uint64_t ignored_dirty, ignored_used;
                memset(calls, 0, sizeof(calls));
                if(!version_walk(co, ops, h, end, self, guarded, plan->carried, &ignored_dirty, &ignored_used, calls, keep))
                    return false;
                return version_resume(co, ops, h, end, calls, plan->resume);
            }
            while(popcount64(next) > VERSION_MAX_GUARDS) next &= next - 1; /* keep the highest slots */
        }
        guarded = next;
    }
}

/*
 * Resume guards (OP_GUARD_RESUME) in the fast copy, after code that may run
 * Python code: at each statement boundary (no operand of the body on the
 * stack), and inside an expression before a constant subscript of a local
 * the body binds to a tuple or list, or before such a binding's BUILD (its
 * edges carry the operands like any branch). Passing one proves nothing
 * inspected the frame since the range guard (RegVM__force_frame sets X), so
 * the loop stays clean across calls and scalar banks stay virtual
 * (hir_ea.c). Only in loops that bind a new tuple or list to a local, the
 * only ones that profit. resume[i]: a guard before body operation h + i
 * (jumps to it land on the guard).
 */
static bool version_resume(const CodeObject* co, const VersionOp* ops, int32_t h, int32_t end,
                           const uint8_t* calls, uint8_t* resume) {
    const int32_t body = end - h;
    memset(resume, 0, (size_t)body);
    uint64_t binds = 0;
    for(int32_t ip = h + 2; ip + 1 < end; ++ip)
        if((ops[ip].opcode == OP_BUILD_TUPLE || ops[ip].opcode == OP_BUILD_LIST) && ops[ip].immediate >= 1 &&
           ops[ip].immediate <= PY_HIR_EA_MAX_WIDTH && ops[ip + 1].opcode == OP_STORE_FAST &&
           ops[ip + 1].immediate < 64) binds |= UINT64_C(1) << ops[ip + 1].immediate;
    if(!binds) return true;
    uint8_t at_dirty[VERSION_MAX_BODY], at_set[VERSION_MAX_BODY];
    int32_t at_depth[VERSION_MAX_BODY];
    memset(at_set, 0, (size_t)body);
    int32_t depth = 0;
    bool dirty = false, falls = true;
    for(int32_t ip = h + 2; ip < end; ++ip) {
        const VersionOp* op = &ops[ip];
        PyHirFlow flow;
        if(!version_flow(co, op, &flow)) return false;
        if(at_set[ip - h]) {
            if(falls) dirty |= at_dirty[ip - h];
            else {
                dirty = at_dirty[ip - h];
                depth = at_depth[ip - h];
            }
        }
        /* Needs a clean frame: a binding's BUILD, or any read of its local (a
         * constant subscript reads the bank; anything else materializes it,
         * which keeps a tuple's components in the bank only when clean). */
        const bool wants = ip + 1 < end &&
            (((op->opcode == OP_BUILD_TUPLE || op->opcode == OP_BUILD_LIST) && ops[ip + 1].opcode == OP_STORE_FAST &&
              ops[ip + 1].immediate < 64 && ((binds >> ops[ip + 1].immediate) & 1u)) ||
             (op->opcode == OP_LOAD_FAST && op->immediate < 64 && ((binds >> op->immediate) & 1u)));
        if(dirty && (depth == 0 || wants)) {
            resume[ip - h] = 1;
            dirty = false;
        }
        dirty |= calls[ip - h] != 0;
        if(flow.has_branch && op->target > ip && op->target < end) {
            const int32_t t = op->target - h;
            if(!at_set[t]) {
                at_set[t] = 1;
                at_dirty[t] = dirty;
                at_depth[t] = depth + flow.branch_effect;
            } else at_dirty[t] |= dirty;
        }
        depth += flow.has_fallthrough ? flow.fall_effect : flow.branch_effect;
        if(depth < 0) depth = 0;
        falls = flow.has_fallthrough;
    }
    return true;
}

/* A `for x in range(...)` loop headed by the FOR_ITER at `h`: returns its
 * end (the FOR_ITER exit), or -1. Only structured loops: entered through
 * GET_ITER, left only through jumps, closed by a jump to the header. */
static int32_t version_candidate(const CodeObject* co, const VersionOp* ops, int32_t count,
                                 const uint8_t* targeted, int32_t h, py_Name range, VersionPlan* plan) {
    if(ops[h].opcode != OP_FOR_ITER || ops[h].generic || h < 3 || ops[h - 1].opcode != OP_GET_ITER ||
       ops[h - 2].opcode != OP_CALL) return -1;
    const int32_t end = ops[h].target;
    if(end <= h + 2 || end > count || end - h > VERSION_MAX_BODY) return -1;
    const VersionOp* last = &ops[end - 1];
    if((last->opcode != OP_JUMP_FORWARD && last->opcode != OP_LOOP_CONTINUE) || last->target != h) return -1;
    if(ops[h + 1].opcode != OP_STORE_FAST) return -1;
    const int32_t callee = version_callee(co, ops, targeted, h - 2);
    if(callee < 0 || ops[callee + 1].opcode != OP_LOAD_NULL) return -1;
    const uint16_t kind = ops[callee].opcode;
    if(kind != OP_LOAD_GLOBAL && kind != OP_LOAD_NONLOCAL && kind != OP_LOAD_NAME) return -1;
    if(ops[callee].immediate >= co->names.length ||
       c11__getitem(py_Name, &co->names, ops[callee].immediate) != range) return -1;
    if(!version_plan(co, ops, h, end, plan)) return -1;
    /* Nothing outside the loop may jump into it, not even to its header. */
    for(int32_t ip = 0; ip < count; ++ip) {
        if(ip >= h && ip < end) continue;
        if(ops[ip].target >= h && ops[ip].target < end) return -1;
    }
    return end;
}

static void version_targets(const VersionOp* ops, int32_t count, uint8_t* targeted) {
    memset(targeted, 0, (size_t)count + 1);
    for(int32_t ip = 0; ip < count; ++ip)
        if(ops[ip].target >= 0 && ops[ip].target <= count) targeted[ops[ip].target] = 1;
}

/*
 *   [0, h)  guards  fast copy of [h, end)  generic copy of [h, end)  [end, count)
 * The guards run once, on entry: numeric local guards, then the range guard;
 * the fast copy loops on its own FOR_ITER. A failing guard jumps to the
 * generic FOR_ITER with the iterator. Slow mode only begins after a call, so
 * the fast copy stays untraced until one.
 */
static VersionOp* version_loop(FrontendArena* arena, const VersionOp* ops, int32_t count,
                               int32_t h, int32_t end, const VersionPlan* plan, int32_t* added) {
    const uint8_t* resume = plan->resume;
    const int32_t body = end - h, prefix = (int32_t)(popcount64(plan->guards) + popcount64(plan->carried)) + 1;
    int32_t resumes = 0;
    for(int32_t i = 0; i < body; ++i) resumes += resume[i] != 0;
    const int32_t fast = h + prefix, fast_len = body + resumes, generic = fast + fast_len;
    VersionOp* out = FrontendArena__alloc(arena, (size_t)(count + prefix + fast_len) * sizeof(*out));
    if(!out) return NULL;
    /* Where a jump to body operation i lands in the fast copy (its resume
     * guard, if any), and where the operation itself goes. */
    int32_t land[VERSION_MAX_BODY], at_op[VERSION_MAX_BODY];
    for(int32_t i = 0, pos = fast; i < body; ++i) {
        land[i] = pos;
        pos += resume[i] != 0;
        at_op[i] = pos++;
    }
#define SHIFT(t) ((t) < h ? (t) : (t) + prefix + fast_len)
    for(int32_t ip = 0; ip < h; ++ip) {
        out[ip] = ops[ip];
        if(out[ip].target >= 0) out[ip].target = SHIFT(ops[ip].target);
    }
    int32_t at = h;
    for(uint64_t g = plan->guards; g; g &= g - 1) {
        unsigned slot = 0;
        while(!((g >> slot) & 1u)) ++slot;
        out[at++] = (VersionOp){OP_GUARD_NUMERIC_LOCAL, (uint16_t)slot, generic, ops[h].location, ops[h].origin, false};
    }
    for(uint64_t g = plan->carried; g; g &= g - 1) {
        unsigned slot = 0;
        while(!((g >> slot) & 1u)) ++slot;
        out[at++] = (VersionOp){OP_GUARD_TUPLE_LOCAL, (uint16_t)(slot | ((plan->width[slot] - 1u) << 8)), generic,
                                ops[h].location, ops[h].origin, false};
    }
    out[at] = (VersionOp){OP_GUARD_RANGE_LOOP, 0, generic, ops[h].location, ops[h].origin, false};
    for(int32_t i = 0; i < body; ++i) {
        const VersionOp* op = &ops[h + i];
        VersionOp f = *op, g = *op;
        if(op->target >= 0) {
            const int32_t t = op->target;
            const bool inside = t >= h && t < end;
            f.target = inside ? land[t - h] : SHIFT(t);
            g.target = inside ? generic + (t - h) : SHIFT(t);
        }
        g.generic = true;
        if(resume[i])
            out[land[i]] = (VersionOp){OP_GUARD_RESUME, 0, generic + i, op->location, op->origin, false};
        out[at_op[i]] = f;
        out[generic + i] = g;
    }
    for(int32_t ip = end; ip < count; ++ip) {
        out[ip + prefix + fast_len] = ops[ip];
        if(ops[ip].target >= 0) out[ip + prefix + fast_len].target = SHIFT(ops[ip].target);
    }
#undef SHIFT
    *added = prefix + fast_len;
    return out;
}

bool PyHirVersion__build(PyHirVersioned* out, const CodeObject* co) {
    memset(out, 0, sizeof(*out));
#if PK_HIR_RANGE_VERSIONING
    if(!co || !co->source_packed || co->is_outline) return false;
    const int32_t n = co->source_words.length;
    if(n < 6 || n > VERSION_MAX_SOURCE / 2 || PyHirSource__count(co) != n) return false;
    /* Cheap filter: a range loop, and no special control (handlers,
     * suspension, classes, context managers): their frame state is opaque. */
    bool any = false;
    for(int32_t ip = 0; ip < n; ++ip) {
        const PyHirSourceHeader h = PyHirSource__header(co, ip);
        if(PyHirCfg__opaque_opcode((Opcode)h.opcode) || h.opcode == OP_GUARD_RANGE_LOOP ||
           h.opcode == OP_GUARD_NUMERIC_LOCAL || h.opcode == OP_GUARD_RESUME || h.opcode == OP_GUARD_TUPLE_LOCAL)
            return false;
        any |= h.opcode == OP_FOR_ITER && ip > 0 && PyHirSource__header(co, ip - 1).opcode == OP_GET_ITER;
    }
    if(!any) return false;

    FrontendArena arena = {.minimum_capacity = 4096};
    VersionOp* ops = FrontendArena__alloc(&arena, (size_t)n * sizeof(*ops));
    uint8_t* targeted = FrontendArena__alloc(&arena, (size_t)VERSION_MAX_SOURCE + 1);
    if(!ops || !targeted) {
        FrontendArena__destroy(&arena);
        return false;
    }
    for(int32_t ip = 0; ip < n; ++ip) {
        const PyHirSourceHeader h = PyHirSource__header(co, ip);
        ops[ip] = (VersionOp){h.opcode, h.immediate, h.target, PyHirSource__location(co, ip), ip, false};
    }
    const py_Name range = py_name("range");
    int32_t count = n;
    unsigned versions = 0;
    version_targets(ops, count, targeted);
    for(int32_t h = 0; h < count && versions < VERSION_MAX_LOOPS; ++h) {
        VersionPlan plan;
        int32_t added = 0;
        const int32_t end = version_candidate(co, ops, count, targeted, h, range, &plan);
        if(end < 0 || count + 3 + VERSION_MAX_GUARDS + 2 * (end - h) > VERSION_MAX_SOURCE) continue;
        VersionOp* next = version_loop(&arena, ops, count, h, end, &plan, &added);
        if(!next) break;
        ops = next;
        count += added;
        ++versions;
        version_targets(ops, count, targeted);
        /* Continue inside the fast copy: its inner loops may be versioned. */
    }
    if(!versions) {
        FrontendArena__destroy(&arena);
        return false;
    }

    /* Packed words and location runs, as PyHirSource__publish stores them. */
    uint32_t* words = FrontendArena__alloc(&arena, (size_t)count * sizeof(*words));
    PyHirLocationRun* runs = FrontendArena__alloc(&arena, (size_t)count * sizeof(*runs));
    int32_t* origin = FrontendArena__alloc(&arena, (size_t)count * sizeof(*origin));
    if(!words || !runs || !origin) {
        FrontendArena__destroy(&arena);
        return false;
    }
    int32_t run_count = 0;
    for(int32_t ip = 0; ip < count; ++ip) {
        const VersionOp* op = &ops[ip];
        const bool branch = PyHirSource__is_branch((Opcode)op->opcode);
        const uint32_t payload = op->opcode == OP_GUARD_NUMERIC_LOCAL ? PY_HIR_GUARD_PAYLOAD(op->target, op->immediate)
                                 : op->opcode == OP_GUARD_TUPLE_LOCAL ? PY_HIR_TUPLE_GUARD_PAYLOAD(op->target, op->immediate)
                                 : branch ? (uint32_t)op->target : op->immediate;
        words[ip] = (uint32_t)op->opcode | (payload << 8);
        origin[ip] = op->origin;
        if(!run_count || runs[run_count - 1].location.lineno != op->location.lineno ||
           runs[run_count - 1].location.iblock != op->location.iblock)
            runs[run_count++] = (PyHirLocationRun){ip, op->location};
    }
    out->view = *co;
    out->view.source_words = (c11_vector){words, count, count, (int)sizeof(uint32_t)};
    out->view.source_locations = (c11_vector){runs, run_count, run_count, (int)sizeof(PyHirLocationRun)};
    out->view.source_packed = true;
    out->view.location_hint = 0;
    out->view.exec_regcode = NULL;
    out->origin = origin;
    out->count = count;
    out->arena = arena;
    return true;
#else
    (void)co;
    return false;
#endif
}

void PyHirVersion__destroy(PyHirVersioned* v) {
    FrontendArena__destroy(&v->arena);
    memset(v, 0, sizeof(*v));
}
