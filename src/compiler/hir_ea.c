#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_ea.h"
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

#if PK_HIR_ADVANCED_EA && PK_HIR_DIRECT_LOWER && !PK_ENABLE_WATCHDOG
/* A cheap filter, separate from the cross-block merge pass. The actual
 * decision uses SSA use counts, not a bytecode pattern alone. */
static bool linear_candidate(const PyHirCfg* cfg) {
    const CodeObject* co=cfg->source;
#if PK_HIR_LOCAL_EA
    bool has_store=false, has_unpack=false;
#endif
    for(int32_t ip=0;ip+1<co->source_words.length;++ip) {
#if PK_HIR_LOCAL_EA
        has_unpack |= unpack_site(cfg,ip);
        if(has_store && has_unpack) return true;
#endif
        if(cfg->depth[ip]==PY_HIR_DEPTH_UNKNOWN) continue;
        PyHirSourceHeader h=PyHirSource__header(co,ip);
        if((h.opcode!=OP_BUILD_TUPLE && h.opcode!=OP_BUILD_LIST) ||
           !h.immediate || h.immediate>PY_HIR_EA_MAX_WIDTH) continue;
        Opcode next=(Opcode)PyHirSource__header(co,ip+1).opcode;
        if(next==OP_DUP_TOP || next==OP_DUP_TOP_TWO) return true;
#if PK_HIR_LOCAL_EA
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

#if PK_HIR_LOCAL_EA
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
#if PK_HIR_LOCAL_EA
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
#if PK_HIR_LOCAL_EA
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
#if PK_HIR_ADVANCED_EA && PK_HIR_DIRECT_LOWER && !PK_ENABLE_WATCHDOG
    return linear_candidate(cfg);
#else
    return false;
#endif
}

uint8_t PyHirEa__plan(const PyHirSsa* s,FrontendArena* scratch,
                     PyHirRewrite* plan,uint8_t* live_params) {
    if(s->opaque_control || !PyHirEa__candidate(s->cfg)) return 0;
    uint8_t* occupied=FrontendArena__calloc(scratch,(size_t)s->cfg->source->source_words.length,1);
    if(!occupied) return 0;
    uint8_t width=plan_join(s,scratch,plan,live_params,occupied);
#if PK_HIR_ADVANCED_EA && PK_HIR_DIRECT_LOWER && !PK_ENABLE_WATCHDOG
    uint8_t extra=plan_linear(s,scratch,plan,occupied);
    if(extra>width) width=extra;
#endif
    return width;
}
