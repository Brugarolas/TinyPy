#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir.h"
#include "tinypy/compiler/hir_control.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir_locals.h"

static uint32_t state_at(int32_t ip) { return ((uint32_t)ip+1u)<<1; }
static int32_t begin_ip(uint32_t state) { return (int32_t)(state>>1)-1; }

static bool valid_state(const PyHirControl* c, const PyHirSsa* s, uint32_t state) {
    if(!state) return true;
    int32_t begin = begin_ip(state);
    return state != PY_HIR_CONTROL_UNSET && begin >= 0 && begin < s->cfg->source->source_words.length &&
           s->ops[begin].present && s->ops[begin].opcode == OP_BEGIN_TRY &&
           c->parent[begin] != PY_HIR_CONTROL_UNSET;
}

static uint32_t catching(const PyHirControl* c, uint32_t state) {
    return state && (state&1u) ? c->catching_parent[begin_ip(state)] : state;
}

static int32_t block_at(const PyHirCfg* cfg, int32_t ip) {
    int32_t lo=0, hi=cfg->block_count;
    while(lo<hi) {
        int32_t mid=lo+(hi-lo)/2;
        if(cfg->blocks[mid].start < ip) lo=mid+1;
        else hi=mid;
    }
    return lo<cfg->block_count && cfg->blocks[lo].start==ip ? lo : -1;
}

/* BEGIN_TRY is a block terminator. Locate its normal edge, which copies
 * the handler prefix into canonical slots. This is provenance only: the
 * exceptional edge reads the real slots, not the original optimistic SSA. */
static PyHirValueId canonical_origin(const PyHirSsa* s, uint32_t state, unsigned slot) {
    if(!state) return 0;
    int32_t ip=begin_ip(state), lo=0, hi=s->cfg->block_count;
    while(lo<hi) {
        int32_t mid=lo+(hi-lo)/2;
        if(s->cfg->blocks[mid].end<=ip) lo=mid+1;
        else hi=mid;
    }
    if(lo>=s->cfg->block_count || s->cfg->blocks[lo].end!=ip+1) return 0;
    const PyHirBlock* b=&s->cfg->blocks[lo];
    for(unsigned e=0;e<b->successor_count;++e) {
        if(b->successors[e].kind!=PY_HIR_EDGE_FALLTHROUGH) continue;
        const PyHirSsaEdge* edge=&s->blocks[lo].edges[e];
        if(slot>=edge->argument_count || edge->argument_base>=s->operand_count ||
           slot>=s->operand_count-edge->argument_base) return 0;
        return s->operands[edge->argument_base+slot];
    }
    return 0;
}

static bool same_op(const PyHirControlOp* a, const PyHirControlOp* b) {
    return a->state_before==b->state_before && a->handler_state==b->handler_state &&
           a->handler_ip==b->handler_ip && a->handler_depth==b->handler_depth &&
           a->resume_ip==b->resume_ip && a->resume_depth==b->resume_depth;
}

static bool replay_block(PyHirControl* c, const PyHirSsa* s, int32_t b,
                         uint32_t* output, bool verify) {
    const PyHirCfg* cfg = s->cfg;
    const CodeObject* co = cfg->source;

    const PyHirBlock* block = &cfg->blocks[b];
    uint32_t state = c->entry[b];
    if(!valid_state(c,s,state)) return false;
    /* Every operation of a try body shares its handler: decode it once. */
    uint32_t cached_handler = 0;
    int32_t cached_ip = -1, cached_depth = -1;
    for(int32_t ip=block->start; ip<block->end; ++ip) {
        Opcode opcode = (Opcode)PyHirSource__header(co, ip).opcode;
        uint32_t handler = catching(c,state);
        if(!valid_state(c,s,handler) || (handler&1u)) return false;
        PyHirControlOp effect = {.state_before=state,.handler_state=handler,
                                 .handler_ip=-1,.handler_depth=-1,.resume_ip=-1,.resume_depth=-1};
        if(handler) {
            if(handler != cached_handler) {
                PyHirFlow flow;
                if(!PyHirCfg__flow_at(co,begin_ip(handler),&flow) || !flow.has_branch ||
                   flow.target<0 || flow.target>=co->source_words.length ||
                   cfg->depth[flow.target]<0) return false;
                cached_handler = handler;
                cached_ip = (int32_t)flow.target;
                cached_depth = cfg->depth[cached_ip];
            }
            effect.handler_ip=cached_ip;
            effect.handler_depth=cached_depth;
            if(verify) {
                int32_t target=block_at(cfg,effect.handler_ip);
                if(target<0 || c->entry[target]!=handler) return false;
            }
        }
        if(opcode == OP_YIELD_VALUE || opcode == OP_AWAIT || opcode == OP_YIELD_FROM) {
            effect.resume_ip=opcode==OP_YIELD_VALUE ? ip+1 : ip;
            if(effect.resume_ip>=co->source_words.length || cfg->depth[effect.resume_ip]<0) return false;
            effect.resume_depth=cfg->depth[effect.resume_ip];
        }
        if(verify) { if(!same_op(&c->ops[ip],&effect)) return false; }
        else c->ops[ip]=effect;
        switch(opcode) {
            case OP_BEGIN_TRY:
                if(verify) {
                    if(c->parent[ip]!=state || c->catching_parent[ip]!=handler) return false;
                } else {
                    if(c->parent[ip]!=PY_HIR_CONTROL_UNSET) return false;
                    c->parent[ip]=state; c->catching_parent[ip]=handler;
                }
                state=state_at(ip);
                break;
            case OP_HANDLE_EXCEPTION:
                if(!state || (state&1u)) return false;
                state|=1u;
                break;
            case OP_RE_RAISE: case OP_END_ASYNC_FOR:
                if(!state || !(state&1u)) return false;
                state=c->parent[begin_ip(state)];
                break;
            case OP_END_TRY:
                if(!state) return false;
                state=c->parent[begin_ip(state)];
                break;
            default: break;
        }
        if(!valid_state(c,s,state)) return false;
    }
    *output=state;
    return true;
}

/* State IDs are implicit ranges, not an array of per-edge TValue objects.
 * This keeps nested try blocks linear in the number of source operations,
 * rather than multiplying scratch memory by the number of local slots. */
static bool snapshot_replay(PyHirControl* c, const PyHirSsa* s, bool verify) {
    const PyHirCfg* cfg=s->cfg;
    const uint32_t locals=(uint32_t)cfg->source->nlocals;
    uint32_t next=s->value_count, cursor=0;
    /* The operand stack is only replayed to save suspension operands. */
    const bool track=verify || c->resume_operand_count>0;
    for(int32_t b=0;b<cfg->block_count;++b) {
        const PyHirBlock* block=&cfg->blocks[b];
        PyHirValueId stack[256]; unsigned depth=(unsigned)block->parameter_count;
        if(depth>256) return false;
        if(track) for(unsigned j=0;j<depth;++j) stack[j]=s->blocks[b].parameter_base+j;
        for(int32_t ip=block->start;ip<block->end;++ip) {
            PyHirControlOp* op=&c->ops[ip];
            uint32_t eb=0, rb=0, at=0;
            if(op->handler_ip>=0) {
                uint32_t count=locals+(uint32_t)op->handler_depth+1u;
                if(next>UINT32_MAX-count) return false;
                eb=next+1u; next+=count;
            }
            if(op->resume_ip>=0) {
                unsigned saved=(unsigned)op->resume_depth;
                uint32_t count=locals+saved+2u;
                if(saved>depth || cursor>c->resume_operand_count || saved>c->resume_operand_count-cursor || next>UINT32_MAX-count) return false;
                rb=next+1u; next+=count; at=cursor;
                if(saved) {
                    if(verify) {
                        if(memcmp(c->resume_operands+cursor,stack,saved*sizeof(*stack))) return false;
                    } else memcpy(c->resume_operands+cursor,stack,saved*sizeof(*stack));
                }
                cursor+=saved;
            }
            if(verify) {
                PyHirPayloadInputs inputs;
                if(op->exception_base!=eb || op->resume_base!=rb || op->resume_operand_base!=at ||
                   !PyHirControl__payload_inputs(c,s,ip,&inputs)) return false;
            } else {
                op->exception_base=eb; op->resume_base=rb; op->resume_operand_base=at;
            }
            if(track && ip+1<block->end && !PyHirSsa__advance(s,ip,stack,&depth)) return false;
        }
    }
    if(cursor!=c->resume_operand_count ||
       (uint64_t)next+3u*(uint64_t)cfg->source->source_words.length>UINT32_MAX) return false;
    if(verify) return c->state_value_count==next-s->value_count && c->payload_base==next+1u;
    c->state_value_count=next-s->value_count;
    c->payload_base=next+1u;
    return true;
}

enum { PAYLOAD_EXCEPTION=0, PAYLOAD_SENT=1, PAYLOAD_THROWING=2 };
static PyHirValueId payload(const PyHirControl* c,int32_t ip,unsigned kind) {
    return c->payload_base+3u*(uint32_t)ip+kind;
}

bool PyHirControl__payload_inputs(const PyHirControl* c,const PyHirSsa* s,
                                int32_t ip,PyHirPayloadInputs* out) {
    if(!out) return false;
    *out=(PyHirPayloadInputs){0};
    if(!c||!c->ops||!c->payload_base||!s||!s->cfg||!s->ops||ip<0||
       ip>=s->cfg->source->source_words.length||!s->ops[ip].present) return false;
    switch((Opcode)s->ops[ip].opcode) {
        case OP_HANDLE_EXCEPTION: case OP_PUSH_EXCEPTION: case OP_EXCEPTION_MATCH:
        case OP_RE_RAISE: case OP_END_ASYNC_FOR: {
            uint32_t state=c->ops[ip].state_before;
            if(!state||!valid_state(c,s,state) ||
               ((s->ops[ip].opcode==OP_HANDLE_EXCEPTION) == ((state&1u)!=0))) return false;
            out->exception=payload(c,begin_ip(state),PAYLOAD_EXCEPTION);
            break;
        }
        case OP_YIELD_RESUME:
            if(ip==0||!s->ops[ip-1].present||s->ops[ip-1].opcode!=OP_YIELD_VALUE||
               c->ops[ip-1].resume_ip!=ip) return false;
            out->sent=payload(c,ip-1,PAYLOAD_SENT);
            break;
        case OP_AWAIT: case OP_YIELD_FROM:
            if(c->ops[ip].resume_ip!=ip) return false;
            out->sent=payload(c,ip,PAYLOAD_SENT);
            out->throwing=payload(c,ip,PAYLOAD_THROWING);
            break;
        default: break;
    }
    return true;
}

uint32_t PyHirControl__edge_count(const PyHirControl* c, const PyHirSsa* s,
                                 int32_t ip, bool resume) {
    if(!c || !s || !s->cfg || !c->ops || ip<0 || ip>=s->cfg->source->source_words.length ||
       !s->ops[ip].present || s->cfg->source->nlocals<0) return 0;
    const PyHirControlOp* op=&c->ops[ip];
    int32_t depth=resume ? op->resume_depth : op->handler_depth;
    if(depth<0 || !(resume ? op->resume_base : op->exception_base)) return 0;
    return (uint32_t)s->cfg->source->nlocals+(uint32_t)depth+(resume ? 2u : 1u);
}

bool PyHirControl__edge_value(const PyHirControl* c, const PyHirSsa* s,
                             int32_t ip, bool resume, uint32_t index, PyHirStateValue* out) {
    if(!out) return false;
    *out=(PyHirStateValue){0};
    uint32_t count=PyHirControl__edge_count(c,s,ip,resume);
    if(index>=count || !c->payload_base) return false;
    const PyHirControlOp* op=&c->ops[ip];
    uint32_t locals=(uint32_t)s->cfg->source->nlocals;
    unsigned depth=(unsigned)(resume ? op->resume_depth : op->handler_depth);
    int32_t target=block_at(s->cfg,resume ? op->resume_ip : op->handler_ip);
    PyHirValueId base=resume ? op->resume_base : op->exception_base;
    if(base<=s->value_count || index>UINT32_MAX-base || base+index-s->value_count>c->state_value_count) return false;
    PyHirStateValue value={.id=base+index,.slot=UINT16_MAX,.target_ip=resume ? op->resume_ip : op->handler_ip};
    if(index<locals) {
        value.kind=PY_HIR_STATE_LOCAL; value.slot=(uint16_t)index;
        if(s->locals) {
            /* At an intra-block continuation the frame is reloaded into
             * a fresh opaque version, not the pre-suspension local. */
            if(target>=0) value.target_local=s->locals->blocks[target].parameter_base+index;
            else if(resume && s->locals->ops[op->resume_ip].before)
                value.target_local=s->locals->ops[op->resume_ip].before+index;
        }
    } else if(index-locals<depth) {
        unsigned slot=index-locals;
        value.slot=(uint16_t)slot;
        if(resume) {
            value.kind=PY_HIR_STATE_SAVED_OPERAND;
            if(op->resume_operand_base>=c->resume_operand_count || slot>=c->resume_operand_count-op->resume_operand_base) return false;
            value.saved_operand=c->resume_operands[op->resume_operand_base+slot];
            if(!value.saved_operand || value.saved_operand>s->value_count) return false;
        } else {
            value.kind=PY_HIR_STATE_CANONICAL;
            value.canonical_origin=canonical_origin(s,op->handler_state,slot);
            if(!value.canonical_origin || value.canonical_origin>s->value_count) return false;
        }
        if(target>=0) {
            if(slot>=(unsigned)s->cfg->blocks[target].parameter_count) return false;
            value.target_operand=s->blocks[target].parameter_base+slot;
        } else if(resume) value.target_operand=value.saved_operand;
        else return false;
    } else {
        value.kind=resume ? (index==count-1u ? PY_HIR_STATE_THROWING : PY_HIR_STATE_SENT) : PY_HIR_STATE_EXCEPTION;
        value.target_payload=resume ? payload(c,ip,value.kind==PY_HIR_STATE_SENT ? PAYLOAD_SENT : PAYLOAD_THROWING) :
            payload(c,begin_ip(op->handler_state),PAYLOAD_EXCEPTION);
    }
    *out=value;
    return true;
}

bool PyHirControl__build(PyHirControl* out, FrontendArena* arena, const PyHirSsa* s) {
    if(!out) return false;
    *out=(PyHirControl){0};
    if(!arena || !s || !s->cfg || !s->ops) return false;
    const PyHirCfg* cfg=s->cfg;
    size_t n=(size_t)cfg->source->source_words.length, nb=(size_t)cfg->block_count;
    if(!n || n>TINYPY_HIR_DIRECT_MAX_OPS || !nb || nb>n+1 || cfg->source->nlocals<0 || cfg->source->nlocals>UINT16_MAX) return false;
    PyHirControl c={0};
    c.ops=FrontendArena__calloc(arena,n,sizeof(*c.ops));
    c.entry=FrontendArena__alloc(arena,nb*sizeof(*c.entry));
    c.parent=FrontendArena__alloc(arena,n*sizeof(*c.parent));
    c.catching_parent=FrontendArena__calloc(arena,n,sizeof(*c.catching_parent));
    int32_t* work=FrontendArena__alloc(arena,nb*sizeof(*work));
    if(!c.ops || !c.entry || !c.parent || !c.catching_parent || !work) return false;
    for(size_t i=0; i<n; ++i) c.parent[i]=PY_HIR_CONTROL_UNSET;
    for(size_t i=0; i<nb; ++i) c.entry[i]=PY_HIR_CONTROL_UNSET;
    c.entry[0]=0; work[0]=0;
    int32_t count=1;
    while(count) {
        int32_t b=work[--count]; uint32_t state;
        if(!replay_block(&c,s,b,&state,false)) return false;
        const PyHirBlock* block=&cfg->blocks[b];
        for(unsigned e=0; e<block->successor_count; ++e) {
            int32_t target=block->successors[e].block;
            if(c.entry[target]==PY_HIR_CONTROL_UNSET) {
                c.entry[target]=state;
                work[count++]=target;
            } else if(c.entry[target]!=state) return false;
        }
    }
    for(size_t ip=0;ip<n;++ip) {
        if(!s->ops[ip].present || c.ops[ip].resume_ip<0) continue;
        unsigned saved=(unsigned)c.ops[ip].resume_depth;
        if(saved>PY_HIR_STRUCT_MAX_OPERANDS-c.resume_operand_count) return false;
        c.resume_operand_count+=saved;
    }
    c.resume_operands=FrontendArena__alloc(arena,((size_t)c.resume_operand_count+1u)*sizeof(*c.resume_operands));
    if(!c.resume_operands || !snapshot_replay(&c,s,false) || (TINYPY_HIR_VERIFY && !PyHirControl__verify(&c,s))) return false;
    *out=c;
    return true;
}

bool PyHirControl__verify(const PyHirControl* c, const PyHirSsa* s) {
    if(!c || !s || !s->cfg || !c->ops || !c->entry || !c->parent || !c->catching_parent || !c->resume_operands || c->resume_operand_count>PY_HIR_STRUCT_MAX_OPERANDS || c->entry[0]) return false;
    PyHirControl copy=*c;
    const PyHirCfg* cfg=s->cfg;
    for(int32_t b=0; b<cfg->block_count; ++b) {
        uint32_t state;
        if(!replay_block(&copy,s,b,&state,true)) return false;
        const PyHirBlock* block=&cfg->blocks[b];
        for(unsigned e=0; e<block->successor_count; ++e)
            if(c->entry[block->successors[e].block]!=state) return false;
    }
    return snapshot_replay(&copy,s,true);
}
