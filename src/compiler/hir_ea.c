#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_ea.h"
#include "tinypy/compiler/hir_class.h"
#include "tinypy/compiler/arena.h"

static bool aggregate(const PyHirSsaOp* op, unsigned width) {
    return (op->opcode == OP_BUILD_TUPLE || op->opcode == OP_BUILD_LIST) &&
           op->arg == width && op->operand_count == width && op->result_count == 1;
}

static bool unpack_site(const PyHirCfg* cfg, int32_t ip) {
    const CodeObject* co = cfg->source;
    if(ip+1 >= co->source_words.length || cfg->depth[ip] == PY_HIR_DEPTH_UNKNOWN ||
       cfg->leader[ip+1] || !co->source_locations.data || co->source_words.length <= ip+1) return false;


    /* The immediately following store is an actual instruction and preserves
     * the unpack's source-line event after scalar projection. */
    return PyHirSource__header(co, ip).opcode == OP_UNPACK_SEQUENCE && PyHirSource__header(co, ip).immediate >= 1 &&
           PyHirSource__header(co, ip).immediate <= PY_HIR_EA_MAX_WIDTH &&
           (PyHirSource__header(co, ip+1).opcode == OP_STORE_FAST || PyHirSource__header(co, ip+1).opcode == OP_STORE_GLOBAL ||
            PyHirSource__header(co, ip+1).opcode == OP_STORE_NAME) &&
           PyHirSource__same_location(co, ip, ip+1);
}

static bool join_candidate(const PyHirCfg* cfg) {

    bool build = false, join = false;
    for(int32_t ip=0; ip<cfg->source->source_words.length; ++ip) {
        if(cfg->depth[ip] == PY_HIR_DEPTH_UNKNOWN) continue;
        if((PyHirSource__header(cfg->source, ip).opcode == OP_BUILD_LIST || PyHirSource__header(cfg->source, ip).opcode == OP_BUILD_TUPLE) &&
           PyHirSource__header(cfg->source, ip).immediate >= 1 && PyHirSource__header(cfg->source, ip).immediate <= PY_HIR_EA_MAX_WIDTH) build = true;
        if(cfg->leader[ip] && unpack_site(cfg,ip)) join = true;
        if(build && join) return true;
    }
    return false;
}

static void add(PyHirValueId id, uint8_t* virtuals, PyHirValueId* work, uint32_t* count) {
    if(!virtuals[id]) { virtuals[id] = 1; work[(*count)++] = id; }
}

/* Validate every use and edge, including paths SCCP may subsequently remove.
 * No aliases enter locals, heap, calls, comparisons, other allocations or
 * backedges. No virtual survives an observing operation. Distinct incoming
 * allocations may share scalar slots only because at most one is live. */
static bool validate(const PyHirSsa* s, const uint8_t* v, int32_t unpack,
                     unsigned width, const PyHirRewrite* plan, uint8_t* occupied, bool publish) {
    const PyHirCfg* cfg = s->cfg;
    for(int32_t b=0; b<cfg->block_count; ++b) {
        const PyHirBlock* block = &cfg->blocks[b];
        const PyHirSsaBlock* sb = &s->blocks[b];
        unsigned active = 0;
        for(int32_t j=0; j<block->parameter_count; ++j) active += v[sb->parameter_base+j];
        if(active > 1) return false;
        for(int32_t ip=block->start; ip<block->end; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            bool uses = false;
            for(unsigned j=0; j<op->operand_count; ++j) uses |= v[s->operands[op->operand_base+j]] != 0;
            bool family_site = active || ip == unpack || (op->result_count && v[op->result_base]);
            if(family_site) {
                if(!publish && occupied[ip]) return false;
                if(publish) occupied[ip] = 1;
            }
            if(ip == unpack) {
                if(active != 1 || !uses || plan[ip].kind != PY_HIR_KEEP) return false;
                active = 0;
            } else if(uses) return false;
            else if(op->result_count && v[op->result_base]) {
                if(active || !aggregate(op,width) || plan[ip].kind != PY_HIR_KEEP) return false;
                active = 1;
            } else if(active && (op->effects & ~PY_HIR_EFFECT_CONTROL)) return false;
        }
        if(active && !block->successor_count) return false;
        for(unsigned e=0; e<block->successor_count; ++e) {
            const PyHirSsaEdge* edge = &sb->edges[e];
            int32_t target = block->successors[e].block;
            PyHirValueId base = s->blocks[target].parameter_base;
            unsigned outgoing = 0;
            for(unsigned j=0; j<edge->argument_count; ++j) {
                uint8_t flag = v[s->operands[edge->argument_base+j]];
                if(flag != v[base+j]) return false;
                outgoing += flag;
            }
            if(outgoing != active || (outgoing && target <= b)) return false;
        }
    }
    return true;
}

static uint8_t plan_join(const PyHirSsa* s, FrontendArena* scratch,
                         PyHirRewrite* plan, uint8_t* live_params, uint8_t* occupied) {
    if(s->opaque_control) return 0;
    const PyHirCfg* cfg = s->cfg;
    uint32_t np = PyHirOpt__parameter_count(cfg);
    if(!np || !live_params || !join_candidate(cfg)) return 0;
    size_t nv = (size_t)s->value_count+1;
    uint32_t* head = FrontendArena__calloc(scratch,(size_t)np+1,sizeof(*head));
    uint32_t* next = FrontendArena__alloc(scratch,((size_t)s->operand_count+1)*sizeof(*next));
    uint32_t* owner = FrontendArena__calloc(scratch,nv,sizeof(*owner));
    uint8_t* v = FrontendArena__calloc(scratch,nv,1);
    PyHirValueId* work = FrontendArena__alloc(scratch,nv*sizeof(*work));
    if(!head || !next || !owner || !v || !work || !occupied) return 0;
    for(int32_t b=0; b<cfg->block_count; ++b) {
        const PyHirBlock* block = &cfg->blocks[b];
        for(int32_t ip=block->start; ip<block->end; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            for(unsigned j=0; j<op->result_count; ++j) owner[op->result_base+j] = (uint32_t)ip+1;
        }
        for(unsigned e=0; e<block->successor_count; ++e) {
            const PyHirSsaEdge* edge = &s->blocks[b].edges[e];
            PyHirValueId base = s->blocks[block->successors[e].block].parameter_base;
            for(unsigned j=0; j<edge->argument_count; ++j) {
                uint32_t pos = edge->argument_base+j+1;
                next[pos] = head[base+j]; head[base+j] = pos;
            }
        }
    }
    /* Bound unsuccessful searches as well as successful analysis. */
    unsigned attempts = 0;
    uint8_t max_width = 0;
    for(int32_t ip=0; ip<cfg->source->source_words.length && attempts<8; ++ip) {
        if(!cfg->leader[ip] || !unpack_site(cfg,ip) || !s->ops[ip].present ||
           s->ops[ip].operand_count != 1) continue;
        PyHirValueId root = s->operands[s->ops[ip].operand_base];
        if(root > np || !root) continue;
        ++attempts;
        memset(v,0,nv);
        uint32_t count = 0;
        unsigned width = s->ops[ip].arg;
        bool valid = true, found = false;
        add(root,v,work,&count);
        while(count && valid) {
            PyHirValueId id = work[--count];
            if(id <= np) {
                if(!head[id]) { valid = false; break; }
                for(uint32_t pos=head[id]; pos; pos=next[pos]) add(s->operands[pos-1],v,work,&count);
            } else if(owner[id] && aggregate(&s->ops[owner[id]-1],width) &&
                      s->ops[owner[id]-1].result_base == id) found = true;
            else valid = false;
        }
        if(!valid || !found || !validate(s,v,ip,width,plan,occupied,false)) continue;
        /* Mark the lifetime before publishing any rewrites. A later family
         * can reuse the bank only when its live source intervals are disjoint. */
        if(!validate(s,v,ip,width,plan,occupied,true)) return max_width;
        for(PyHirValueId id=1; id<=np; ++id) if(v[id]) live_params[id-1] = 0;
        for(PyHirValueId id=np+1; id<=s->value_count; ++id) {
            if(!v[id]) continue;
            plan[owner[id]-1] = (PyHirRewrite){.kind=PY_HIR_VIRTUAL_BUILD,.inputs=(uint8_t)width};
        }
        plan[ip] = (PyHirRewrite){.kind=PY_HIR_VIRTUAL_UNPACK,.inputs=(uint8_t)width};
        if(width > max_width) max_width = (uint8_t)width;
    }
    return max_width;
}

#if TINYPY_HIR_ADVANCED_EA && TINYPY_HIR_DIRECT_LOWER && !TINYPY_ENABLE_WATCHDOG
/* A cheap filter, separate from the cross-block merge pass. The actual
 * decision uses SSA use counts, not a bytecode pattern alone. */
static bool linear_candidate(const PyHirCfg* cfg) {
    const CodeObject* co=cfg->source;
#if TINYPY_HIR_LOCAL_EA
    bool has_store=false, has_unpack=false;
#endif
    for(int32_t ip=0;ip+1<co->source_words.length;++ip) {
#if TINYPY_HIR_LOCAL_EA
        has_unpack |= unpack_site(cfg,ip);
        if(has_store && has_unpack) return true;
#endif
        if(cfg->depth[ip]==PY_HIR_DEPTH_UNKNOWN) continue;
        PyHirSourceHeader h=PyHirSource__header(co,ip);
        if((h.opcode!=OP_BUILD_TUPLE && h.opcode!=OP_BUILD_LIST) ||
           !h.immediate || h.immediate>PY_HIR_EA_MAX_WIDTH) continue;
        Opcode next=(Opcode)PyHirSource__header(co,ip+1).opcode;
        if(next==OP_DUP_TOP || next==OP_DUP_TOP_TWO) return true;
#if TINYPY_HIR_LOCAL_EA
        has_store |= next==OP_STORE_FAST;
        if(has_store && has_unpack) return true;
#endif
    }
    return false;
}

static bool free_site(const PyHirRewrite* plan,const uint8_t* occupied,int32_t ip) {
    return !occupied[ip] && plan[ip].kind==PY_HIR_KEEP;
}

/* The identity of an aggregate with multiple uses is unobservable until
 * its first escaping use. All prior projections must be exact builtin
 * unpacking. Restrict the lifetime to one block and source location,
 * and permit only scalar frame stores and shuffle placeholders in between.
 * Every operand use, including edge arguments, is counted independently. */
static bool plan_multi(const PyHirSsa* s,const PyHirBlock* b,int32_t start,
                       const uint32_t* uses,PyHirRewrite* plan,uint8_t* occupied) {
    const PyHirSsaOp* build=&s->ops[start];
    const unsigned width=build->arg;
    const PyHirValueId id=build->result_base;
    uint32_t remaining=uses[id];
    if(remaining<2 || remaining>16) return false;
    int32_t projections[16]; unsigned count=0;
    int32_t escape=-1,end=-1;
    for(int32_t ip=start+1;ip<b->end && ip-start<=64;++ip) {
        const PyHirSsaOp* op=&s->ops[ip];
        if(!free_site(plan,occupied,ip) ||
           !PyHirSource__same_location(s->cfg->source,start,ip)) return false;
        unsigned hits=0;
        for(unsigned j=0;j<op->operand_count;++j) hits+=s->operands[op->operand_base+j]==id;
        if(hits) {
            if(hits!=1 || !remaining || op->operand_count!=1) return false;
            --remaining;
            if(op->opcode==OP_UNPACK_SEQUENCE && op->arg==width &&
               op->result_count==width && unpack_site(s->cfg,ip)) {
                projections[count++]=ip;
            } else if(!remaining && count &&
                      (op->opcode==OP_STORE_FAST || op->opcode==OP_STORE_GLOBAL ||
                       op->opcode==OP_STORE_NAME || op->opcode==OP_RETURN_VALUE)) {
                escape=ip;
            } else return false;
            if(!remaining) { end=ip; break; }
        } else if(op->opcode!=OP_NO_OP && op->opcode!=OP_STORE_FAST) return false;
    }
    if(end<0 || !count || (count<2 && escape<0)) return false;
    plan[start]=(PyHirRewrite){.kind=PY_HIR_VIRTUAL_BUILD,.inputs=(uint8_t)width};
    for(unsigned j=0;j<count;++j) {
        bool last=escape<0 && j+1==count;
        plan[projections[j]]=(PyHirRewrite){.kind=last?PY_HIR_VIRTUAL_UNPACK:PY_HIR_VIRTUAL_PEEK,
                                           .inputs=(uint8_t)width};
    }
    if(escape>=0) plan[escape]=(PyHirRewrite){.kind=PY_HIR_VIRTUAL_MATERIALIZE,
                                             .inputs=(uint8_t)width,.value=(uint16_t)build->opcode};
    for(int32_t ip=start;ip<=end;++ip) occupied[ip]=1;
    return true;
}

#if TINYPY_HIR_LOCAL_EA
/* Prove that the virtual binding cannot be inspected on the unchecked
 * path. A checked path materializes it normally and performs real unpacking
 * (including user-defined iteration if a debugger replaced the local).
 * We never leave this block with an unmaterialized local unless returning.
 * No call, allocation, exception, backedge or suspension is crossed. */
static bool plan_local(const PyHirSsa* s,const PyHirBlock* b,int32_t start,
                        const uint32_t* uses,PyHirRewrite* plan,uint8_t* occupied) {
    const PyHirCfg* cfg=s->cfg;
    const CodeObject* co=cfg->source;
    if(b->end-start<5) return false;
    const PyHirSsaOp* build=&s->ops[start],*store=build+1,*load=build+2,*unpack=build+3;
    unsigned width=build->arg,slot=store->arg;
    if(store->opcode!=OP_STORE_FAST || store->operand_count!=1 || slot>=(unsigned)co->nlocals ||
       load->opcode!=OP_LOAD_FAST || load->arg!=slot || load->result_count!=1 ||
       unpack->opcode!=OP_UNPACK_SEQUENCE || unpack->arg!=width ||
       unpack->operand_count!=1 || unpack->result_count!=width ||
       s->operands[store->operand_base]!=build->result_base || uses[build->result_base]!=1 ||
       s->operands[unpack->operand_base]!=load->result_base || uses[load->result_base]!=1 ||
       !PyHirSource__same_location(co,start,start+1) ||
       !PyHirSource__same_location(co,start+2,start+3) || !unpack_site(cfg,start+3)) return false;
    for(int32_t ip=start+1;ip<=start+3;++ip) if(!free_site(plan,occupied,ip)) return false;
    int32_t end=-1;
    for(int32_t ip=start+4;ip<b->end && ip-start<=64;++ip) {
        const PyHirSsaOp* op=&s->ops[ip];
        if(!free_site(plan,occupied,ip)) return false;
        switch((Opcode)op->opcode) {
            case OP_STORE_FAST:
                if(op->arg==slot) end=ip;
                break;
            case OP_LOAD_FAST:
                if(op->arg==slot || !PyHirCfg__read_bound(cfg,ip)) return false;
                break;
            case OP_NO_OP: case OP_LOAD_NONE: case OP_LOAD_TRUE: case OP_LOAD_FALSE:
            case OP_LOAD_SMALL_INT: case OP_LOAD_CONST: case OP_LOAD_ELLIPSIS: break;
            case OP_RETURN_VALUE:
                if(ip+1!=b->end || b->successor_count) return false;
                end=ip; break;
            default: return false;
        }
        if(end>=0) break;
    }
    if(end<0) return false;
    plan[start]=(PyHirRewrite){.kind=PY_HIR_VIRTUAL_LOCAL_BUILD,.inputs=(uint8_t)width,.value=(uint16_t)slot};
    for(int32_t ip=start+1;ip<=start+3;++ip) plan[ip]=(PyHirRewrite){.kind=PY_HIR_VIRTUAL_LOCAL_SKIP};
    /* The scalar bank is occupied until the unpack. Mark the whole proven
     * lifetime as unavailable for another optional aggregate family. */
    for(int32_t ip=start;ip<=end;++ip) occupied[ip]=1;
    return true;
}

/* Forward, path-sensitive escape analysis. All predecessors of a virtual
 * merge must carry the same binding. Mixed-state joins are rejected. */
static bool plan_partial(const PyHirSsa* s,int32_t first,int32_t start,
                         const uint32_t* uses,PyHirRewrite* plan,uint8_t* occupied,
                         uint8_t* marks,uint32_t* incoming,const uint32_t* preds) {
    const PyHirCfg* cfg=s->cfg;
    const PyHirBlock* b=&cfg->blocks[first];
    const PyHirSsaOp* build=&s->ops[start];
    if(start+1>=b->end) return false;
    const PyHirSsaOp* store=build+1;
    unsigned width=build->arg,slot=store->arg;
    if(store->opcode!=OP_STORE_FAST || store->operand_count!=1 ||
       slot>=(unsigned)cfg->source->nlocals || uses[build->result_base]!=1 ||
       s->operands[store->operand_base]!=build->result_base ||
       !free_site(plan,occupied,start+1) ||
       !PyHirSource__same_location(cfg->source,start,start+1)) return false;
    size_t n=(size_t)cfg->source->source_words.length;
    memset(marks,0,n); memset(incoming,0,(size_t)cfg->block_count*sizeof(*incoming));
    marks[start]=PY_HIR_PEA_START; marks[start+1]=PY_HIR_PEA_SKIP;
    unsigned budget=256,projected=0,ended=0,flushed=0;
    for(int32_t k=first;k<cfg->block_count;++k) {
        if(k!=first && !incoming[k]) continue;
        if(k!=first && incoming[k]!=preds[k]) return false;
        b=&cfg->blocks[k]; bool active=true;
        for(int32_t ip=k==first?start+2:b->start;ip<b->end;++ip) {
            if(!budget-- || !free_site(plan,occupied,ip)) return false;
            const PyHirSsaOp* op=&s->ops[ip];
            if(op->opcode==OP_LOAD_FAST && op->arg==slot && ip+1<b->end &&
               op->result_count==1 && uses[op->result_base]==1) {
                const PyHirSsaOp* next=op+1;
                if(next->opcode==OP_UNPACK_SEQUENCE && next->arg==width &&
                   next->result_count==width && next->operand_count==1 &&
                   s->operands[next->operand_base]==op->result_base &&
                   free_site(plan,occupied,ip+1) && unpack_site(cfg,ip+1) &&
                   PyHirSource__same_location(cfg->source,ip,ip+1)) {
                    marks[ip]=PY_HIR_PEA_SKIP; marks[++ip]=PY_HIR_PEA_PROJECT;
                    ++projected; continue;
                }
            }
            if((op->opcode==OP_STORE_FAST && op->arg==slot) || op->opcode==OP_RETURN_VALUE) {
                marks[ip]=PY_HIR_PEA_END; ++ended; active=false; break;
            }
            bool safe=false;
            switch((Opcode)op->opcode) {
                case OP_NO_OP: case OP_LOAD_NONE: case OP_LOAD_TRUE: case OP_LOAD_FALSE:
                case OP_LOAD_SMALL_INT: case OP_LOAD_CONST: case OP_LOAD_ELLIPSIS:
                case OP_STORE_FAST: case OP_IS_OP: case OP_JUMP_FORWARD: safe=true; break;
                case OP_LOAD_FAST: safe=op->arg!=slot && PyHirCfg__read_bound(cfg,ip); break;
                case OP_POP_JUMP_IF_TRUE: case OP_POP_JUMP_IF_FALSE:
                    if(s->fact_meta && op->operand_count==1) {
                        PyHirFact f=PyHirSsa__fact(s,s->operands[op->operand_base]);
                        safe=f.defined && f.types && !(f.types & ~PY_HIR_T_FAST_TRUTH);
                    }
                    break;
                default: break;
            }
            if(ip+1==b->end) for(unsigned e=0;e<b->successor_count;++e)
                if(b->successors[e].block<=k) safe=false;
            if(!safe) { marks[ip]=PY_HIR_PEA_FLUSH; ++flushed; active=false; break; }
            marks[ip]=PY_HIR_PEA_ACTIVE;
        }
        if(active) {
            if(!b->successor_count) return false;
            for(unsigned e=0;e<b->successor_count;++e) {
                int32_t dst=b->successors[e].block;
                if(dst<=k) return false;
                ++incoming[dst];
            }
        }
    }
    if(!projected || !ended || !flushed) return false;
    uint16_t data=(uint16_t)(slot | ((unsigned)build->opcode<<8));
    for(size_t ip=(size_t)start;ip<n;++ip) if(marks[ip]) {
        plan[ip]=(PyHirRewrite){.kind=marks[ip],.inputs=(uint8_t)width,.value=data};
        occupied[ip]=1;
    }
    return true;
}

/*
 * Unguarded scalar replacement where the frame is clean: after a versioned
 * range loop's guard and before any call (SCCP's `traced`, hir_sccp.inc).
 * There no trace event reaches the frame and no code that could read its
 * locals runs, so a tuple or list bound to a local by `p = (a, b)` (or an
 * instance of a virtual class by `p = C(a, b)`, hir_class.h) can live in the
 * bank registers while p's slot keeps a stale value, with no guard and no
 * checked copy (the generic copy of the loop is the checked path). SCCP
 * proved each `p[k]` / `p[k] = v` (`p.f` / `p.f = v`) a builtin, in-range
 * projection. A tuple built for one component alone is flattened into the
 * bank (nested tuples: `p[i][j]` reads one register).
 *
 * A forward analysis over the whole function tracks, per program point,
 * whether p's slot may hold the real binding (SC_REAL) or a stale value
 * (SC_STALE) and whether the bank holds its components on every path
 * (SC_BANK). Projections read the bank; stores into a list write it; any
 * other use of p, or an operation that may run Python code while the slot
 * may be stale, materializes the binding first (only possible where the slot
 * is stale on every path); a store to p ends the binding. The bank still
 * holds the components after materializing: forever for a tuple, until
 * something may change it for a list or an instance (sc_writes). So `if c:
 * saved = p` merges a materialized and a virtual path. The stale slot may
 * cross the loop's backedge: nothing reads it before p is rebound.
 */
/* SC_UNSURE: since an operation that may run Python code, the frame may have
 * been inspected (the binding materialized, maybe rebound); a resume guard
 * (OP_GUARD_RESUME) clears it on its fallthrough. */
enum { SC_REAL = 1u, SC_STALE = 2u, SC_BANK = 4u, SC_REACHED = 8u, SC_UNSURE = 16u };
#define SC_STATE (SC_REAL | SC_STALE | SC_BANK | SC_UNSURE)

typedef struct ScalarWork {
    const PyHirSsa* s;
    int32_t start;      /* the BUILD (or CALL); start + 1 is the STORE_FAST */
    unsigned slot, width;
    bool list;          /* mutable: a list or an instance */
    /* An instance of a virtual class (hir_class.h): the CALL's window is the
     * bank (class, nil slot, arguments); its callee's load at `callee`. */
    const PyHirClass* cls;
    int32_t callee;
    /* Nested tuples: the START's operands (a tuple or list's components; an
     * instance's class, nil slot and arguments), each one's first bank
     * register, and the width of a tuple built for it alone in the START's
     * block (inner_ip, its BUILD), whose items the bank holds instead. */
    unsigned outer;
    uint8_t offset[PY_HIR_EA_MAX_WIDTH], inner[PY_HIR_EA_MAX_WIDTH];
    int32_t inner_ip[PY_HIR_EA_MAX_WIDTH];
    /* A flag register says whether the binding is virtual: it can then be
     * materialized conditionally, and (with resume) stay virtual across
     * operations that may run code, materialized by RegVM__force_frame. */
    bool flag, resume;
    uint8_t* in;        /* [block] entry state */
    /* Decisions (filled by the final pass only). */
    PyHirRewrite* rewrite; /* [ip] kind PY_HIR_KEEP: unchanged */
    uint8_t* bank;      /* [ip] PY_HIR_BANK_PIN / PY_HIR_BANK_FLUSH */
    unsigned scalar_uses;
} ScalarWork;

/* Global and closure lookups and global stores never run Python code
 * (Frame__getglobal / Frame__setglobal; hir_sccp.inc agrees). */
static bool sc_global(const PyHirSsaOp* op) {
    return op->opcode == OP_STORE_GLOBAL || op->opcode == OP_LOAD_GLOBAL || op->opcode == OP_LOAD_NONLOCAL;
}

/* May run Python code or suspend. */
static bool sc_calls(const PyHirSsaOp* op) {
    return !sc_global(op) && (op->effects & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_SUSPEND));
}

/* Neither runs Python code nor touches a frame slot other than plain locals. */
static bool sc_safe(const PyHirSsaOp* op) {
    if(sc_global(op)) return true;
    switch((Opcode)op->opcode) {
        case OP_LOAD_FAST: case OP_STORE_FAST: case OP_DELETE_FAST: return true;
        default: break;
    }
    return !(op->effects & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_SUSPEND |
                            PY_HIR_EFFECT_READ_FRAME | PY_HIR_EFFECT_WRITE_FRAME));
}

/* May write an existing heap object (one some local may name). */
static bool sc_writes(const PyHirSsaOp* op) {
    if(!(op->effects & PY_HIR_EFFECT_WRITE_HEAP)) return false;
    switch((Opcode)op->opcode) {
        case OP_BUILD_TUPLE: case OP_BUILD_LIST: case OP_STORE_GLOBAL: return false;
        case OP_CALL: return (op->effects & PY_HIR_EFFECT_CALL) != 0; /* a guarded construction: fresh */
        default: return true;
    }
}

/* `LOAD_FAST slot; key; LOAD_SUBSCR|STORE_SUBSCR` at ip that SCCP proved a
 * builtin projection: its normalized index, or -1. */
/* After a projection at `at` of operand i, a flattened tuple: `key;
 * LOAD_SUBSCR` of it with a constant key SCCP proved in range, giving the
 * item's bank register (*last: that subscript), else -1. */
static int sc_nested(const ScalarWork* w, unsigned i, int32_t at, int32_t end, int32_t* last) {
    const PyHirSsa* s = w->s;
    if(!w->inner[i] || at + 2 >= end) return -1;
    const PyHirSsaOp* key = &s->ops[at + 1];
    const PyHirSsaOp* op = &s->ops[at + 2];
    if(op->opcode != OP_LOAD_SUBSCR || op->operand_count != 2 || op->effects != 0 || key->result_count != 1 ||
       s->operands[op->operand_base] != s->ops[at].result_base || s->operands[op->operand_base + 1] != key->result_base)
        return -1;
    const PyHirFact k = PyHirSsa__fact(s, key->result_base);
    if(!k.exact || k.type != tp_int || !k.integer_known) return -1;
    int64_t j = k.integer;
    if(j < 0) j += (int64_t)w->inner[i];
    if(j < 0 || j >= (int64_t)w->inner[i]) return -1;
    *last = at + 2;
    return w->offset[i] + (int)j;
}

static int sc_projection(const ScalarWork* w, int32_t ip, int32_t end, Opcode* kind, int32_t* last) {
    const PyHirSsa* s = w->s;
    if(ip + 2 >= end) return -1;
    const PyHirSsaOp* load = &s->ops[ip];
    const PyHirSsaOp* key = &s->ops[ip + 1];
    const PyHirSsaOp* op = &s->ops[ip + 2];
    const unsigned base = op->opcode == OP_STORE_SUBSCR ? 1u : 0u;
    if(load->opcode != OP_LOAD_FAST || load->arg != w->slot || load->result_count != 1 ||
       key->result_count != 1 || (op->opcode != OP_LOAD_SUBSCR && op->opcode != OP_STORE_SUBSCR) ||
       op->operand_count != base + 2u || s->operands[op->operand_base + base] != load->result_base ||
       s->operands[op->operand_base + base + 1u] != key->result_base) return -1;
    /* SCCP's marks: a builtin projection has no effects, a list store only writes. */
    if(op->opcode == OP_LOAD_SUBSCR ? op->effects != 0 : op->effects != PY_HIR_EFFECT_WRITE_HEAP) return -1;
    const PyHirFact k = PyHirSsa__fact(s, key->result_base);
    if(!k.exact || k.type != tp_int || !k.integer_known) return -1;
    int64_t i = k.integer;
    if(i < 0) i += (int64_t)w->outer;
    if(i < 0 || i >= (int64_t)w->outer) return -1;
    *kind = (Opcode)op->opcode;
    *last = ip + 2;
    /* A flattened tuple: only an item of it reads the bank. */
    if(w->inner[i]) return op->opcode == OP_LOAD_SUBSCR ? sc_nested(w, (unsigned)i, ip + 2, end, last) : -1;
    return w->offset[i];
}

/* `LOAD_FAST slot; LOAD_ATTR f` or `LOAD_FAST slot; STORE_ATTR f` at ip on an
 * instance binding, which SCCP proved a field access (no effects, or a heap
 * write only): the field's bank register for an argument's field, else
 * -2 - field for a constant's; -1 if not a field access. */
static int sc_attr(const ScalarWork* w, int32_t ip, int32_t end, Opcode* kind, int32_t* last) {
    const PyHirSsa* s = w->s;
    if(!w->cls || ip + 1 >= end) return -1;
    const PyHirSsaOp* load = &s->ops[ip];
    const PyHirSsaOp* op = &s->ops[ip + 1];
    const unsigned object = op->opcode == OP_STORE_ATTR ? 1u : 0u;
    if(load->opcode != OP_LOAD_FAST || load->arg != w->slot || load->result_count != 1 ||
       (op->opcode != OP_LOAD_ATTR && op->opcode != OP_STORE_ATTR) || op->operand_count != object + 1u ||
       s->operands[op->operand_base + object] != load->result_base ||
       op->arg >= s->cfg->source->names.length) return -1;
    if(op->opcode == OP_LOAD_ATTR ? op->effects != 0 : op->effects != PY_HIR_EFFECT_WRITE_HEAP) return -1;
    const int field = PyHirClass__field(w->cls, c11__getitem(py_Name, &s->cfg->source->names, op->arg));
    if(field < 0) return -1;
    *kind = (Opcode)op->opcode;
    *last = ip + 1;
    const int k = w->cls->fields[field].component;
    if(k >= 0 && w->inner[2 + k])
        return op->opcode == OP_LOAD_ATTR ? sc_nested(w, 2u + (unsigned)k, ip + 1, end, last) : -1;
    return k >= 0 ? w->offset[2 + k] : -2 - field;
}

/* A constant field's value as a folded load (an int16 or a bool), if any. */
static bool sc_constant(const ScalarWork* w, int field, PyHirRewrite* out) {
    const py_TValue* v = &w->cls->fields[field].constant;
    if(v->type == tp_bool) {
        *out = (PyHirRewrite){.kind = PY_HIR_FOLD_BOOL, .immediate = v->_bool ? 1 : 0};
        return true;
    }
    if(v->type == tp_int && v->_i64 >= INT16_MIN && v->_i64 <= INT16_MAX) {
        *out = (PyHirRewrite){.kind = PY_HIR_FOLD_I16, .immediate = (int16_t)v->_i64};
        return true;
    }
    return false;
}

/* A tuple local guard that loads this binding's components into the bank. */
static bool sc_loads(const ScalarWork* w, const PyHirSsaOp* op) {
    return op->opcode == OP_GUARD_TUPLE_LOCAL && !w->list && (op->arg & 255u) == w->slot &&
           (unsigned)(op->arg >> 8) + 1u == w->width;
}

/* Transfer through block k from state st; with `decide`, record the plan.
 * False: the binding cannot be replaced. */
static bool sc_block(ScalarWork* w, int32_t k, uint8_t st, bool decide, uint8_t* out) {
    const PyHirSsa* s = w->s;
    const PyHirBlock* b = &s->cfg->blocks[k];
    for(int32_t ip = b->start; ip < b->end; ++ip) {
        const PyHirSsaOp* op = &s->ops[ip];
        if(ip == w->start || ip == w->start + 1) {
            if(decide) {
                w->rewrite[ip] = (PyHirRewrite){.kind = ip == w->start ? PY_HIR_SCALAR_START : PY_HIR_SCALAR_SKIP,
                                                .inputs = (uint8_t)w->width};
                w->bank[ip] |= PY_HIR_BANK_PIN;
            }
            if(ip == w->start + 1) st = SC_STALE | SC_BANK;
            continue;
        }
        /* A construction's callee goes straight into bank register 0 (any
         * binding of this site there before held the same class), its nil
         * slot is never written (a materialization writes it). */
        if(w->cls && decide && ip == w->callee) w->rewrite[ip] = (PyHirRewrite){.kind = PY_HIR_SCALAR_CLASS};
        if(w->cls && decide && ip == w->callee + 1) w->rewrite[ip] = (PyHirRewrite){.kind = PY_HIR_SCALAR_SKIP};
        /* A nested tuple's BUILD: its items go straight into the bank. */
        for(unsigned i = 0; decide && i < w->outer; ++i)
            if(w->inner_ip[i] == ip)
                w->rewrite[ip] = (PyHirRewrite){.kind = PY_HIR_SCALAR_INNER, .immediate = w->offset[i],
                                                .inputs = w->inner[i]};
/* Materialize the binding before ip: needs the bank on every path where the
 * binding is virtual (always true with a flag: the bank stays reserved while
 * it may be). Conditional (on the flag) where the slot may be real already. */
#define SC_FLUSH()                                                                               \
        do {                                                                                     \
            const bool cond_ = (st & (SC_REAL | SC_UNSURE)) != 0;                                \
            if(cond_ ? !w->flag : !(st & SC_BANK)) return false;                                 \
            if(decide) w->bank[ip] |= PY_HIR_BANK_FLUSH | PY_HIR_BANK_PIN | (cond_ ? PY_HIR_BANK_COND : 0u); \
            st = SC_REAL | (!(st & SC_UNSURE) ? (st & SC_BANK) : 0u);                            \
        } while(0)
        Opcode kind = OP_NO_OP;
        int32_t last = ip; /* the subscript or attribute operation that reads or writes the bank */
        int index = w->cls ? sc_attr(w, ip, b->end, &kind, &last) : sc_projection(w, ip, b->end, &kind, &last);
        PyHirRewrite folded = {0};
        /* A constant field: a read folds to its value, if a small one; a
         * store (or another read) is an ordinary use. */
        if(index <= -2 && !(kind == OP_LOAD_ATTR && sc_constant(w, -2 - index, &folded))) index = -1;
        const bool load = kind == OP_LOAD_SUBSCR || kind == OP_LOAD_ATTR;
        if(index != -1 && (load || w->list)) {
            const bool certain = !(st & SC_UNSURE);
            const bool scalar = load ? certain && (st & SC_BANK) : certain && (st & SC_BANK) && !(st & SC_REAL);
            if(decide && (st & (SC_STALE | SC_BANK)))
                for(int32_t j = ip; j <= last; ++j) w->bank[j] |= PY_HIR_BANK_PIN;
            if(scalar) {
                if(decide) {
                    for(int32_t j = ip; j < last; ++j) w->rewrite[j] = (PyHirRewrite){.kind = PY_HIR_SCALAR_SKIP};
                    w->rewrite[last] = index <= -2 ? folded : (PyHirRewrite){
                        .kind = load ? PY_HIR_SCALAR_PROJECT : PY_HIR_SCALAR_STORE,
                        .immediate = (int16_t)index};
                    ++w->scalar_uses;
                }
            } else if(st & SC_STALE) {
                SC_FLUSH(); /* then the real subscript or attribute access */
            }
            if(!scalar && !load) st &= (uint8_t)~SC_BANK; /* a real store: the object changed */
            ip = last;
            continue;
        }
        /* Local guards read the slot too; a tuple local guard of this binding
         * (entering the loop that rebinds it) also loads the bank. */
        const bool reads = ((op->opcode == OP_LOAD_FAST || op->opcode == OP_DELETE_FAST) && op->arg == w->slot) ||
                           ((op->opcode == OP_LOAD_SELF_ATTR || op->opcode == OP_STORE_SELF_ATTR) && w->slot == 0) ||
                           ((op->opcode == OP_GUARD_NUMERIC_LOCAL || op->opcode == OP_GUARD_TUPLE_LOCAL) &&
                            (op->arg & 255u) == w->slot);
        if(decide && sc_loads(w, op)) w->bank[ip] |= PY_HIR_BANK_PIN | PY_HIR_BANK_LOAD;
        const bool kill = op->opcode == OP_STORE_FAST && op->arg == w->slot;
        const bool unsafe = !kill && !reads && !sc_safe(op);
        if(decide && (st & (SC_STALE | SC_BANK))) w->bank[ip] |= PY_HIR_BANK_PIN;
        if((st & SC_STALE) && (reads || (unsafe && !w->resume))) SC_FLUSH();
#undef SC_FLUSH
        /* A real list or instance keeps matching its bank until something
         * may change it: code that runs, or a heap write other than to a
         * fresh object or a global. */
        if(w->list && (st & SC_REAL) && (unsafe || sc_writes(op))) st &= (uint8_t)~SC_BANK;
        if(kill) {
            if(decide && w->flag && (st & SC_STALE)) w->bank[ip] |= PY_HIR_BANK_KILL;
            st = SC_REAL;
        } else if(unsafe && w->resume && (st & (SC_STALE | SC_BANK))) {
            /* The frame may be inspected: the binding may become real (and be
             * rebound) until the next resume guard proves otherwise. */
            st |= SC_UNSURE;
        } else if(sc_calls(op)) st &= ~SC_BANK;
    }
    *out = st;
    return true;
}

static uint8_t sc_join(uint8_t old, uint8_t in) {
    if(!(old & SC_REACHED)) return (uint8_t)(in | SC_REACHED);
    return (uint8_t)(((old | in) & (SC_REAL | SC_STALE | SC_UNSURE)) | (old & in & SC_BANK) | SC_REACHED);
}

/* The state block k passes along its edge e (*out 0: the edge never runs). */
static bool sc_edge(const ScalarWork* w, int32_t k, unsigned e, uint8_t st, uint8_t* out) {
    const PyHirBlock* b = &w->s->cfg->blocks[k];
    const Opcode last = b->end > b->start ? (Opcode)w->s->ops[b->end - 1].opcode : OP_NO_OP;
    const bool fall = b->successors[e].kind == PY_HIR_EDGE_FALLTHROUGH;
    if(last == OP_GUARD_CTOR && !fall && w->s->ops[b->end - 1].effects == 0) {
        *out = 0; /* a covered constructor guard SCCP proved */
        return true;
    }
    /* A branch SCCP folded (PyHirSsa__reachable, PY_HIR_FOLD_BRANCH): the
     * other edge never runs and its blocks are not emitted. */
    const uint8_t truth = b->end > b->start ? w->s->ops[b->end - 1].folded_truth : PY_HIR_TRUTH_UNKNOWN;
    if(truth != PY_HIR_TRUTH_UNKNOWN && (last == OP_POP_JUMP_IF_TRUE || last == OP_POP_JUMP_IF_FALSE ||
                                         last == OP_JUMP_IF_TRUE_OR_POP || last == OP_JUMP_IF_FALSE_OR_POP)) {
        const bool take = (truth == PY_HIR_TRUTH_TRUE) == (last == OP_POP_JUMP_IF_TRUE || last == OP_JUMP_IF_TRUE_OR_POP);
        if(take == fall) {
            *out = 0;
            return true;
        }
    }
    if(last == OP_GUARD_RESUME) {
        /* Passing: X is clear, nothing inspected the frame. Failing: X is
         * set, RegVM__force_frame materialized every virtual binding. */
        st = fall ? (uint8_t)(st & ~SC_UNSURE) : (uint8_t)SC_REAL;
    } else if(last == OP_GUARD_RANGE_LOOP && fall && (st & SC_UNSURE)) {
        return false; /* the guard resets X: an earlier inspection would be forgotten */
    } else if(last == OP_GUARD_TUPLE_LOCAL && fall && sc_loads(w, &w->s->ops[b->end - 1])) {
        st |= SC_BANK; /* the real tuple, and its components in the bank */
    } else if(!fall && (last == OP_GUARD_RANGE_LOOP || last == OP_GUARD_NUMERIC_LOCAL || last == OP_GUARD_TUPLE_LOCAL ||
                        (last == OP_GUARD_CTOR && (w->s->ops[b->end - 1].arg & PY_HIR_CTOR_ENTRY)))) {
        st &= (uint8_t)~SC_BANK; /* to the generic copy: the bank was not loaded there */
    }
    *out = st;
    return true;
}

static bool sc_analyze(ScalarWork* w, int32_t* work, uint8_t* queued) {
    const PyHirCfg* cfg = w->s->cfg;
    const size_t nb = (size_t)cfg->block_count;
    memset(w->in, 0, nb);
    memset(queued, 0, nb);
    w->in[0] = SC_REACHED | SC_REAL;
    int32_t count = 0;
    work[count++] = 0;
    queued[0] = 1;
    /* Each entry state only gains possibilities (and loses the bank): at
     * most a few changes per block. */
    unsigned budget = 8u * (unsigned)nb + 64u;
    while(count) {
        if(!budget--) return false;
        const int32_t k = work[--count];
        queued[k] = 0;
        uint8_t st;
        if(!sc_block(w, k, w->in[k] & SC_STATE, false, &st)) return false;
        const PyHirBlock* b = &cfg->blocks[k];
        for(unsigned e = 0; e < b->successor_count; ++e) {
            const int32_t t = b->successors[e].block;
            uint8_t edge;
            if(!sc_edge(w, k, e, st, &edge)) return false;
            if(!edge) continue;
            const uint8_t next = sc_join(w->in[t], edge);
            if(next == w->in[t]) continue;
            w->in[t] = next;
            if(!queued[t]) { queued[t] = 1; work[count++] = t; }
        }
    }
    return true;
}

/* Analyze and decide one binding in w's mode (w->flag, w->resume). */
static bool sc_try(ScalarWork* w, int32_t* work, uint8_t* queued, int32_t k) {
    const PyHirCfg* cfg = w->s->cfg;
    const PyHirBlock* b = &cfg->blocks[k];
    const size_t n = (size_t)cfg->source->source_words.length;
    memset(w->rewrite, 0, n * sizeof(*w->rewrite));
    memset(w->bank, 0, n);
    w->scalar_uses = 0;
    if(!sc_analyze(w, work, queued)) return false;
    /* Decide each reached block once, from its final entry state. */
    for(int32_t j = 0; j < cfg->block_count; ++j) {
        uint8_t st;
        if(!(w->in[j] & SC_REACHED)) continue;
        if(!sc_block(w, j, w->in[j] & SC_STATE, true, &st)) return false;
    }
    /* Reserve the bank while the components are computed too: a temporary
     * there could not fold into its consumer (bank registers are not
     * block-local temporaries for the register peepholes). */
    for(int32_t ip = b->start; ip < w->start; ++ip) w->bank[ip] |= PY_HIR_BANK_PIN;
    /* Worth it only if the bank replaces a projection and the block that
     * builds the binding never materializes one (it would on every pass:
     * right after the BUILD, or before it, e.g. a previous binding read
     * before the loop rebinds it). */
    if(!w->scalar_uses) return false;
    for(int32_t ip = b->start; ip < b->end; ++ip) if(w->bank[ip] & PY_HIR_BANK_FLUSH) return false;
    return true;
}

/* A component never copied into the bank: its producer in [from, before),
 * if a literal used only there, emits nothing either. */
static void sc_skip_literal(const PyHirSsa* s, int32_t from, int32_t before, PyHirValueId id, const uint32_t* uses,
                            const PyHirRewrite* plan, const uint8_t* occupied, const PyHirBanks* banks,
                            PyHirRewrite* rewrite) {
    for(int32_t ip = before - 1; ip >= from; --ip) {
        const PyHirSsaOp* producer = &s->ops[ip];
        if(producer->result_count != 1 || producer->result_base != id) continue;
        const Opcode op = (Opcode)producer->opcode;
        if((op == OP_LOAD_SMALL_INT || op == OP_LOAD_CONST || op == OP_LOAD_NONE || op == OP_LOAD_TRUE ||
            op == OP_LOAD_FALSE) && uses[id] == 1 && free_site(plan, occupied, ip) && !banks->ops[ip])
            rewrite[ip] = (PyHirRewrite){.kind = PY_HIR_SCALAR_SKIP};
        return;
    }
}

static bool plan_scalar(const PyHirSsa* s, FrontendArena* scratch, int32_t k, int32_t start,
                        const uint32_t* uses, PyHirRewrite* plan, uint8_t* occupied, PyHirBanks* banks) {
    const PyHirCfg* cfg = s->cfg;
    const PyHirBlock* b = &cfg->blocks[k];
    const PyHirSsaOp* build = &s->ops[start];
    const PyHirSsaOp* store = build + 1;
    const size_t n = (size_t)cfg->source->source_words.length, nb = (size_t)cfg->block_count;
    /* An instance: a guarded construction SCCP proved runs no code. */
    int32_t callee = -1;
    const PyHirClass* cls = NULL;
    if(build->opcode == OP_CALL) {
        const uint8_t id = PyHirSsa__ctor_site(s, start, &callee);
        cls = id ? PyHirClass__get(id) : NULL;
        if(!cls || cls->argc != build->arg || 2u + build->arg > PY_HIR_EA_MAX_WIDTH ||
           (build->effects & (PY_HIR_EFFECT_CALL | PY_HIR_EFFECT_SUSPEND)) ||
           !free_site(plan, occupied, callee) || !free_site(plan, occupied, callee + 1)) return false;
    } else if(!aggregate(build, build->arg) || !build->arg || build->arg > PY_HIR_EA_MAX_WIDTH) return false;
    if(banks->count >= PY_HIR_BANK_MAX || start + 1 >= b->end || store->opcode != OP_STORE_FAST ||
       store->operand_count != 1 || store->arg >= (unsigned)cfg->source->nlocals ||
       s->operands[store->operand_base] != build->result_base ||
       !free_site(plan, occupied, start) || !free_site(plan, occupied, start + 1)) return false;
    /* Clean at the BUILD: no call since the block's clean entry. */
    if(!s->traced || s->traced[k]) return false;
    for(int32_t ip = b->start; ip < start; ++ip) if(sc_calls(&s->ops[ip])) return false;
    ScalarWork w = {.s = s, .start = start, .slot = store->arg, .list = build->opcode != OP_BUILD_TUPLE,
                    .cls = cls, .callee = callee};
    /* Operands built by a BUILD_TUPLE in this block for this alone are
     * flattened (nested tuples), if nothing reads the local from the first
     * of them on (the bank holds the previous binding until the START). */
    w.outer = cls ? 2u + build->arg : build->arg;
    unsigned flat = 0;
    int32_t first = start;
    for(unsigned i = 0; i < w.outer; ++i) {
        w.offset[i] = (uint8_t)flat;
        w.inner[i] = 0;
        w.inner_ip[i] = -1;
        const PyHirValueId id = s->operands[build->operand_base + i];
        for(int32_t j = start - 1; (!cls || i >= 2) && j >= b->start; --j) {
            const PyHirSsaOp* producer = &s->ops[j];
            if(producer->result_count != 1 || producer->result_base != id) continue;
            if(producer->opcode == OP_BUILD_TUPLE && producer->arg >= 1 && producer->operand_count == producer->arg &&
               uses[id] == 1 && free_site(plan, occupied, j) && !banks->ops[j]) {
                w.inner[i] = (uint8_t)producer->arg;
                w.inner_ip[i] = j;
                if(j < first) first = j;
            }
            break;
        }
        flat += w.inner[i] ? w.inner[i] : 1u;
    }
    bool nested = first < start && flat <= PY_HIR_EA_MAX_WIDTH;
    for(int32_t j = first; nested && j < start; ++j)
        nested = !((s->ops[j].opcode == OP_LOAD_FAST || s->ops[j].opcode == OP_DELETE_FAST) && s->ops[j].arg == store->arg) &&
                 !((s->ops[j].opcode == OP_LOAD_SELF_ATTR || s->ops[j].opcode == OP_STORE_SELF_ATTR) && store->arg == 0);
    if(!nested)
        for(unsigned i = 0; i < w.outer; ++i) {
            w.offset[i] = (uint8_t)i;
            w.inner[i] = 0;
            w.inner_ip[i] = -1;
        }
    w.width = nested ? flat : w.outer;
    w.in = FrontendArena__alloc(scratch, nb);
    uint8_t* queued = FrontendArena__alloc(scratch, nb);
    int32_t* work = FrontendArena__alloc(scratch, nb * sizeof(*work));
    w.rewrite = FrontendArena__alloc(scratch, n * sizeof(*w.rewrite));
    w.bank = FrontendArena__alloc(scratch, n);
    if(!w.in || !queued || !work || !w.rewrite || !w.bank) return false;
    /* First without a flag register; then with one (conditional
     * materialization, and virtual across calls where resume guards follow
     * them), which needs a prologue: nothing may jump back to the entry. */
    bool ok = sc_try(&w, work, queued, k);
    if(!ok) {
        bool entry = true;
        for(int32_t j = 0; j < cfg->block_count && entry; ++j)
            for(unsigned e = 0; e < cfg->blocks[j].successor_count; ++e)
                if(cfg->blocks[j].successors[e].block == 0) entry = false;
        w.flag = entry;
        w.resume = entry && cfg->resume_guards;
        ok = entry && sc_try(&w, work, queued, k);
    }
    if(!ok) return false;
    for(size_t ip = 0; ip < n; ++ip) {
        if(w.rewrite[ip].kind != PY_HIR_KEEP && !free_site(plan, occupied, (int32_t)ip)) return false;
        if(w.bank[ip] && (occupied[ip] || banks->ops[ip])) return false;
    }
    /* Components a list store overwrites before anything reads them (in the
     * BUILD's block; a materialization reads them all, and so may anything
     * that runs code) need no copy, and a single-use literal producing one
     * needs no instruction. */
    uint16_t live = (uint16_t)((1u << w.width) - 1u);
    uint16_t decided = 0;
    for(int32_t ip = start + 2; ip < b->end && decided != live; ++ip) {
        if((w.bank[ip] & PY_HIR_BANK_FLUSH) || (w.rewrite[ip].kind == PY_HIR_KEEP && !sc_safe(&s->ops[ip]))) break;
        if(w.rewrite[ip].kind != PY_HIR_SCALAR_PROJECT && w.rewrite[ip].kind != PY_HIR_SCALAR_STORE) continue;
        const uint16_t bit = (uint16_t)(1u << w.rewrite[ip].immediate);
        if(w.rewrite[ip].kind == PY_HIR_SCALAR_STORE && !(decided & bit)) live &= (uint16_t)~bit;
        decided |= bit;
    }
    /* Without a flag (never virtual where the frame may be inspected) and a
     * materialization, only projections read the bank: the rest is dead. */
    bool flushed = false;
    for(size_t ip = 0; ip < n && !flushed; ++ip) flushed = (w.bank[ip] & PY_HIR_BANK_FLUSH) != 0;
    if(!w.flag && !flushed) {
        uint16_t read = 0;
        for(size_t ip = 0; ip < n; ++ip)
            if(w.rewrite[ip].kind == PY_HIR_SCALAR_PROJECT) read |= (uint16_t)(1u << w.rewrite[ip].immediate);
        live &= read;
    }
    /* As masks of the START's operands and of each nested tuple's items
     * (copied by its own BUILD, PY_HIR_SCALAR_INNER: offset | items << 4). */
    uint16_t copied = 0;
    for(unsigned i = 0; i < w.outer; ++i) {
        if(!w.inner[i]) {
            if((live >> w.offset[i]) & 1u) copied |= (uint16_t)(1u << i);
            continue;
        }
        const unsigned items = (live >> w.offset[i]) & ((1u << w.inner[i]) - 1u);
        w.rewrite[w.inner_ip[i]].value = (uint16_t)(w.offset[i] | (items << 4));
        const PyHirSsaOp* inner = &s->ops[w.inner_ip[i]];
        for(unsigned k = 0; k < w.inner[i]; ++k)
            if(!((items >> k) & 1u))
                sc_skip_literal(s, b->start, w.inner_ip[i], s->operands[inner->operand_base + k], uses, plan, occupied,
                                banks, w.rewrite);
    }
    live = copied;
    /* An instance's class is already in place (PY_HIR_SCALAR_CLASS) and its
     * nil slot is only written by a materialization. Only a materialization
     * reads the class (RegVM__force_frame builds from the registered type):
     * without one, the class is not even loaded. */
    if(cls) {
        live &= (uint16_t)~3u;
        if(!flushed) w.rewrite[callee] = (PyHirRewrite){.kind = PY_HIR_SCALAR_SKIP};
    }
    w.rewrite[start].value = live;
    for(unsigned i = cls ? 2u : 0u; i < w.outer; ++i)
        if(!(live & (1u << i)) && !w.inner[i])
            sc_skip_literal(s, b->start, start, s->operands[build->operand_base + i], uses, plan, occupied, banks,
                            w.rewrite);
    /* A constant field read only by a branch SCCP folded: not even loaded. */
    for(size_t ip = 0; cls && ip + 1 < n; ++ip) {
        const PyHirSsaOp* op = &s->ops[ip];
        if((w.rewrite[ip].kind != PY_HIR_FOLD_BOOL && w.rewrite[ip].kind != PY_HIR_FOLD_I16) ||
           op->opcode != OP_LOAD_ATTR || op->result_count != 1 || uses[op->result_base] != 1) continue;
        const PyHirSsaOp* next = &s->ops[ip + 1];
        if(next->operand_count == 1 && s->operands[next->operand_base] == op->result_base &&
           plan[ip + 1].kind == PY_HIR_FOLD_BRANCH)
            w.rewrite[ip] = (PyHirRewrite){.kind = PY_HIR_DROP_VALUE};
    }
    const uint8_t index = banks->count++;
    banks->slot[index] = (uint8_t)w.slot;
    banks->width[index] = (uint8_t)w.width;
    banks->list[index] = w.list;
    banks->cls[index] = cls ? cls->id : 0;
    banks->outer[index] = (uint8_t)w.outer;
    banks->shape[index] = 0;
    for(unsigned i = 0; i < w.outer; ++i) banks->shape[index] |= (uint32_t)w.inner[i] << (4u * i);
    if(w.flag) {
        banks->flagged |= (uint8_t)(1u << index);
        banks->state = true;
    }
    for(size_t ip = 0; ip < n; ++ip) {
        if(w.rewrite[ip].kind != PY_HIR_KEEP) plan[ip] = w.rewrite[ip];
        if(w.bank[ip]) {
            banks->ops[ip] = (uint8_t)(w.bank[ip] | index);
            occupied[ip] = 1;
        }
    }
    return true;
}

/*
 * With try statements (PyHirCfg::handlers_only): the locals a handler may read
 * before writing them, on some path from its entry. An exception reaches a
 * handler from anywhere in its try body with the frame's slots as they are
 * then, so a binding kept virtual there must be one no handler reads. Reads
 * are the code's own (LOAD_FAST, DELETE_FAST): what looks at the frame from
 * outside (locals(), a debugger) sees a binding nothing reads any more as it
 * does on the normal path (RegVM__force_frame builds the live ones only).
 * Bit i: local i; all bits when the function has more than 64.
 */
static uint64_t handler_live_locals(const PyHirSsa* s, FrontendArena* scratch) {
    const PyHirCfg* cfg = s->cfg;
    const int32_t nb = cfg->block_count;
    if(cfg->source->nlocals > 64) return UINT64_MAX;
    uint64_t* use = FrontendArena__calloc(scratch, (size_t)nb, sizeof(*use));
    uint64_t* def = FrontendArena__calloc(scratch, (size_t)nb, sizeof(*def));
    uint64_t* live = FrontendArena__calloc(scratch, (size_t)nb, sizeof(*live));
    if(!use || !def || !live) return UINT64_MAX;
    for(int32_t k = 0; k < nb; ++k) {
        const PyHirBlock* b = &cfg->blocks[k];
        for(int32_t ip = b->start; ip < b->end; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            if(!op->present) continue;
            const uint64_t bit = op->arg < 64 ? UINT64_C(1) << op->arg : 0;
            if(op->opcode == OP_LOAD_FAST || op->opcode == OP_DELETE_FAST) use[k] |= bit & ~def[k];
            if(op->opcode == OP_STORE_FAST || op->opcode == OP_DELETE_FAST) def[k] |= bit;
        }
    }
    for(bool changed = true; changed;) {
        changed = false;
        for(int32_t k = nb - 1; k >= 0; --k) {
            const PyHirBlock* b = &cfg->blocks[k];
            uint64_t out = 0;
            for(unsigned e = 0; e < b->successor_count; ++e) out |= live[b->successors[e].block];
            const uint64_t in = use[k] | (out & ~def[k]);
            if(in != live[k]) {
                live[k] = in;
                changed = true;
            }
        }
    }
    uint64_t read = 0;
    for(int32_t k = 0; k < nb; ++k) {
        const PyHirBlock* b = &cfg->blocks[k];
        for(unsigned e = 0; e < b->successor_count; ++e)
            if(b->successors[e].kind == PY_HIR_EDGE_HANDLER_ENTRY) read |= live[b->successors[e].block];
    }
    return read;
}

static uint8_t plan_scalars(const PyHirSsa* s, FrontendArena* scratch, PyHirRewrite* plan,
                            uint8_t* occupied, PyHirBanks* banks) {
    const PyHirCfg* cfg = s->cfg;
    if(!banks || !banks->ops || !s->traced || (s->opaque_control && !cfg->handlers_only) || !cfg->range_guards) return 0;
    const uint64_t handler_reads = s->opaque_control ? handler_live_locals(s, scratch) : 0;
    /* Resume guards read X even when no binding is planned. */
    if(cfg->resume_guards) banks->state = true;
    uint8_t width = 0;
    unsigned attempts = 0;
    uint32_t* uses = NULL;
    for(int32_t k = 0; k < cfg->block_count && attempts < 8; ++k) {
        if(s->traced[k]) continue;
        const PyHirBlock* b = &cfg->blocks[k];
        for(int32_t ip = b->start; ip + 1 < b->end && attempts < 8; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            int32_t callee;
            if((op->opcode != OP_BUILD_TUPLE && op->opcode != OP_BUILD_LIST &&
                !(op->opcode == OP_CALL && PyHirSsa__ctor_site(s, ip, &callee))) ||
               s->ops[ip + 1].opcode != OP_STORE_FAST) continue;
            if(s->opaque_control && (s->ops[ip + 1].arg >= 64 || ((handler_reads >> s->ops[ip + 1].arg) & 1u))) continue;
            ++attempts;
            if(!uses) {
                uses = FrontendArena__calloc(scratch, (size_t)s->value_count + 1, sizeof(*uses));
                if(!uses) return width;
                for(uint32_t j = 0; j < s->operand_count; ++j)
                    if(s->operands[j] <= s->value_count) ++uses[s->operands[j]];
            }
            if(plan_scalar(s, scratch, k, ip, uses, plan, occupied, banks) && banks->width[banks->count - 1] > width)
                width = banks->width[banks->count - 1];
        }
    }
    return width;
}

#endif

static uint8_t plan_linear(const PyHirSsa* s,FrontendArena* scratch,
                           PyHirRewrite* plan,uint8_t* occupied) {
    if(!linear_candidate(s->cfg)) return 0;
    uint32_t* uses=FrontendArena__calloc(scratch,(size_t)s->value_count+1,sizeof(*uses));
    if(!uses) return 0;
    for(uint32_t i=0;i<s->operand_count;++i) {
        PyHirValueId id=s->operands[i];
        if(id>s->value_count) return 0;
        ++uses[id];
    }
    uint8_t max_width=0;
    unsigned attempts=0;
#if TINYPY_HIR_LOCAL_EA
    uint8_t* marks=NULL;
    uint32_t *preds=NULL,*incoming=NULL;
    unsigned partial_attempts=0;
#endif
    for(int32_t k=0;k<s->cfg->block_count && attempts<128;++k) {
        const PyHirBlock* b=&s->cfg->blocks[k];
        for(int32_t ip=b->start;ip<b->end && attempts<128;++ip) {
            const PyHirSsaOp* op=&s->ops[ip];
            unsigned width=op->arg;
            if(!width || width>PY_HIR_EA_MAX_WIDTH || !aggregate(op,width) ||
               !free_site(plan,occupied,ip)) continue;
            ++attempts;
            bool changed=plan_multi(s,b,ip,uses,plan,occupied);
#if TINYPY_HIR_LOCAL_EA
            if(!changed) changed=plan_local(s,b,ip,uses,plan,occupied);
            if(!changed && ip+1<b->end && s->ops[ip+1].opcode==OP_STORE_FAST && partial_attempts<8) {
                ++partial_attempts;
                if(!marks) {
                    marks=FrontendArena__alloc(scratch,(size_t)s->cfg->source->source_words.length);
                    preds=FrontendArena__calloc(scratch,(size_t)s->cfg->block_count,sizeof(*preds));
                    incoming=FrontendArena__alloc(scratch,(size_t)s->cfg->block_count*sizeof(*incoming));
                    if(preds) for(int32_t j=0;j<s->cfg->block_count;++j)
                        for(unsigned e=0;e<s->cfg->blocks[j].successor_count;++e)
                            ++preds[s->cfg->blocks[j].successors[e].block];
                }
                if(marks && preds && incoming) changed=plan_partial(s,k,ip,uses,plan,occupied,marks,incoming,preds);
            }
#endif
            if(changed && width>max_width) max_width=(uint8_t)width;
        }
    }
    return max_width;
}
#endif

bool PyHirEa__candidate(const PyHirCfg* cfg) {
    if(join_candidate(cfg)) return true;
#if TINYPY_HIR_ADVANCED_EA && TINYPY_HIR_DIRECT_LOWER && !TINYPY_ENABLE_WATCHDOG
#if TINYPY_HIR_LOCAL_EA
    /* Scalar banks: a `BUILD_TUPLE/BUILD_LIST; STORE_FAST` in a function
     * with a versioned range loop. */
    if(cfg->range_guards) {
        const CodeObject* co = cfg->source;
        for(int32_t ip = 0; ip + 1 < co->source_words.length; ++ip) {
            const PyHirSourceHeader h = PyHirSource__header(co, ip);
            if(((h.opcode == OP_BUILD_TUPLE || h.opcode == OP_BUILD_LIST) && h.immediate >= 1 &&
                h.immediate <= PY_HIR_EA_MAX_WIDTH) || h.opcode == OP_GUARD_CTOR) {
                if(h.opcode == OP_GUARD_CTOR || PyHirSource__header(co, ip + 1).opcode == OP_STORE_FAST) return true;
            }
        }
    }
#endif
    return linear_candidate(cfg);
#else
    return false;
#endif
}

uint8_t PyHirEa__plan(const PyHirSsa* s,FrontendArena* scratch,
                     PyHirRewrite* plan,uint8_t* live_params,PyHirBanks* banks) {
    /* With try statements only scalar banks, of bindings no handler reads (plan_scalars). */
    if((s->opaque_control && !s->cfg->handlers_only) || !PyHirEa__candidate(s->cfg)) return 0;
    uint8_t* occupied=FrontendArena__calloc(scratch,(size_t)s->cfg->source->source_words.length,1);
    if(!occupied) return 0;
    uint8_t width=plan_join(s,scratch,plan,live_params,occupied);
#if TINYPY_HIR_ADVANCED_EA && TINYPY_HIR_DIRECT_LOWER && !TINYPY_ENABLE_WATCHDOG
#if TINYPY_HIR_LOCAL_EA
    /* Before the guarded forms: where the frame is clean no guard is needed. */
    uint8_t scalar=plan_scalars(s,scratch,plan,occupied,banks);
    if(scalar>width) width=scalar;
#else
    (void)banks;
#endif
    uint8_t extra=s->opaque_control ? 0 : plan_linear(s,scratch,plan,occupied);
    if(extra>width) width=extra;
#else
    (void)banks;
#endif
    return width;
}
