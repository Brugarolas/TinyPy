#include "tinypy/compiler/hir_dominance.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir_locals.h"

#define DOM_MAX_OPS PY_HIR_OPT_MAX_OPS
#define DOM_ARCS_PER_POINT 4u

typedef struct PointArcs { PyHirArc arcs[DOM_ARCS_PER_POINT]; unsigned count; } PointArcs;

static bool add(PointArcs* a,uint32_t target,PyHirArcKind kind) {
    if(a->count>=DOM_ARCS_PER_POINT) return false;
    a->arcs[a->count++]=(PyHirArc){.target=target,.kind=(uint8_t)kind};
    return true;
}

/* The handler-entry edge is deliberately retained as an overapproximation:
 * its reachability is part of the structural CFG even for non-throwing try
 * bodies. Every protected operation also has its own exceptional edge. */
static bool point_arcs(const PyHirSsa* s,uint32_t node,uint32_t exit,PointArcs* a) {
    *a=(PointArcs){0};
    if(!node || node==exit) return true;
    int32_t ip=(int32_t)((node-1u)/2u);
    if(!s->ops[ip].present) return true;
    Opcode op=(Opcode)PyHirSource__header(s->cfg->source,ip).opcode;
    PyHirFlow flow;
    if(!PyHirCfg__flow_at(s->cfg->source,ip,&flow)) return false;
    const PyHirControlOp* c=s->control ? &s->control->ops[ip] : NULL;
    if(node&1u) {
        uint32_t handler=c && c->handler_ip>=0 ? PyHirDom__before(c->handler_ip) : exit;
        PyHirFrameEffect f=PyHirObserve__at(s,ip);
        if(op!=OP_YIELD_VALUE && (flow.has_fallthrough || flow.has_branch || op==OP_RETURN_VALUE))
            if(!add(a,PyHirDom__completed(ip),PY_HIR_ARC_COMPLETE)) return false;
        if(handler!=exit || (f.flags&(PY_HIR_OBSERVE_EXCEPTION|PY_HIR_OBSERVE_WATCHDOG|PY_HIR_OBSERVE_TRACE)))
            if(!add(a,handler,PY_HIR_ARC_EXCEPTION)) return false;
        if(c && c->resume_ip>=0) {
            uint32_t target=PyHirDom__before(c->resume_ip);
            /* Await delegates throw to the iterator; only a plain YIELD
             * throws directly into the enclosing handler. */
            if(!add(a,target,PY_HIR_ARC_RESUME) ||
               !add(a,op==OP_YIELD_VALUE ? handler : target,PY_HIR_ARC_RESUME_THROW)) return false;
        }
    } else {
        if(op==OP_YIELD_VALUE) return true;
        if(op==OP_RETURN_VALUE) return add(a,exit,PY_HIR_ARC_EXIT);
        if(flow.has_fallthrough && !add(a,PyHirDom__before(ip+1),PY_HIR_ARC_NORMAL)) return false;
        if(flow.has_branch && !add(a,PyHirDom__before((int32_t)flow.target),
              op==OP_BEGIN_TRY ? PY_HIR_ARC_HANDLER_ENTRY : PY_HIR_ARC_BRANCH)) return false;
    }
    return true;
}

typedef struct Walk { uint32_t node, next; } Walk;

/* Simple Lengauer-Tarjan link/eval with iterative path compression.
 * IDs are graph nodes; semidominators are DFS preorder numbers. */
static uint32_t evaluate(uint32_t v,uint32_t* ancestor,uint32_t* label,
                         const uint32_t* semi,uint32_t* path) {
    uint32_t count=0,x=v;
    while(ancestor[x] && ancestor[ancestor[x]]) {
        path[count++]=x; x=ancestor[x];
    }
    while(count) {
        x=path[--count]; uint32_t p=ancestor[x];
        if(semi[label[p]]<semi[label[x]]) label[x]=label[p];
        ancestor[x]=ancestor[p];
    }
    return label[v];
}

static bool solve(PyHirDominance* d,FrontendArena* tmp) {
    uint32_t n=d->node_count;
    uint32_t* pred=FrontendArena__calloc(tmp,(size_t)n+1,sizeof(*pred));
    uint32_t* sources=FrontendArena__alloc(tmp,(size_t)d->arc_count*sizeof(*sources));
    uint32_t* cursor=FrontendArena__alloc(tmp,(size_t)n*sizeof(*cursor));
    uint32_t* vertex=FrontendArena__alloc(tmp,(size_t)n*sizeof(*vertex));
    uint32_t* semi=FrontendArena__calloc(tmp,n,sizeof(*semi));
    uint32_t* label=FrontendArena__alloc(tmp,(size_t)n*sizeof(*label));
    uint32_t* parent=FrontendArena__calloc(tmp,n,sizeof(*parent));
    uint32_t* ancestor=FrontendArena__calloc(tmp,n,sizeof(*ancestor));
    uint32_t* bucket=FrontendArena__calloc(tmp,n,sizeof(*bucket));
    uint32_t* next=FrontendArena__calloc(tmp,n,sizeof(*next));
    Walk* stack=FrontendArena__alloc(tmp,(size_t)n*sizeof(*stack));
    if(!pred||!sources||!cursor||!vertex||!semi||!label||!parent||!ancestor||!bucket||!next||!stack) return false;
    for(uint32_t e=0;e<d->arc_count;++e) ++pred[d->arcs[e].target+1u];
    for(uint32_t i=1;i<=n;++i) pred[i]+=pred[i-1];
    memcpy(cursor,pred,(size_t)n*sizeof(*cursor));
    for(uint32_t i=1;i<n;++i)
        for(uint32_t e=d->offsets[i];e<d->offsets[i+1];++e) sources[cursor[d->arcs[e].target]++]=i;
    uint32_t sp=1,count=1;
    semi[1]=1; vertex[1]=1; label[1]=1; stack[0]=(Walk){1,d->offsets[1]};
    while(sp) {
        Walk* w=&stack[sp-1];
        if(w->next==d->offsets[w->node+1]) { --sp; continue; }
        uint32_t v=d->arcs[w->next++].target;
        if(!semi[v]) {
            semi[v]=++count; vertex[count]=v; label[v]=v; parent[v]=w->node;
            stack[sp++]=(Walk){v,d->offsets[v]};
        }
    }
    /* The DFS tree is complete; cursor is now reusable compression scratch. */
    for(uint32_t i=count;i>1;--i) {
        uint32_t w=vertex[i];
        for(uint32_t e=pred[w];e<pred[w+1];++e) {
            uint32_t v=sources[e];
            if(!semi[v]) continue;
            uint32_t u=evaluate(v,ancestor,label,semi,cursor);
            if(semi[u]<semi[w]) semi[w]=semi[u];
        }
        uint32_t sv=vertex[semi[w]];
        next[w]=bucket[sv]; bucket[sv]=w;
        uint32_t p=parent[w]; ancestor[w]=p;
        for(uint32_t v=bucket[p];v;v=next[v]) {
            uint32_t u=evaluate(v,ancestor,label,semi,cursor);
            d->idom[v]=semi[u]<semi[v] ? u : p;
        }
        bucket[p]=0;
    }
    d->idom[1]=1;
    for(uint32_t i=2;i<=count;++i) {
        uint32_t w=vertex[i];
        if(d->idom[w]!=vertex[semi[w]]) d->idom[w]=d->idom[d->idom[w]];
    }
    /* Reuse the bucket lists for the dominator tree's Euler intervals. */
    memset(bucket,0,(size_t)n*sizeof(*bucket));
    for(uint32_t i=2;i<n;++i) if(semi[i]) {
        uint32_t p=d->idom[i];
        if(!p || p==i) return false;
        next[i]=bucket[p]; bucket[p]=i;
    }
    uint32_t clock=1;
    d->preorder[1]=clock++; stack[0]=(Walk){1,bucket[1]}; sp=1;
    while(sp) {
        Walk* w=&stack[sp-1];
        if(!w->next) { d->subtree_end[w->node]=clock; --sp; continue; }
        uint32_t v=w->next; w->next=next[v];
        if(d->preorder[v]) return false;
        d->preorder[v]=clock++; stack[sp++]=(Walk){v,bucket[v]};
    }
    return clock==count+1u;
}

bool PyHirDom__build(PyHirDominance* out,FrontendArena* arena,const PyHirSsa* s) {
    if(!out) return false;
    *out=(PyHirDominance){0};
    if(!arena||!s||!s->cfg||!s->cfg->source||s->cfg->source->source_words.length<1||
       (unsigned)s->cfg->source->source_words.length>DOM_MAX_OPS||(TINYPY_HIR_VERIFY&&!PyHirSsa__verify(s))) return false;
    PyHirDominance d={0};
    d.exit=PyHirDom__before(s->cfg->source->source_words.length); d.node_count=d.exit+1u;
    uint32_t n=d.node_count;
    d.offsets=FrontendArena__calloc(arena,(size_t)n+1,sizeof(*d.offsets));
    d.idom=FrontendArena__calloc(arena,n,sizeof(*d.idom));
    d.preorder=FrontendArena__calloc(arena,n,sizeof(*d.preorder));
    d.subtree_end=FrontendArena__calloc(arena,n,sizeof(*d.subtree_end));
    if(!d.offsets||!d.idom||!d.preorder||!d.subtree_end) return false;
    for(uint32_t i=0;i<n;++i) {
        PointArcs a;
        if(!point_arcs(s,i,d.exit,&a)) return false;
        d.offsets[i+1]=d.offsets[i]+a.count;
    }
    d.arc_count=d.offsets[n];
    d.arcs=FrontendArena__alloc(arena,(size_t)d.arc_count*sizeof(*d.arcs));
    if(!d.arcs) return false;
    for(uint32_t i=0;i<n;++i) {
        PointArcs a;
        if(!point_arcs(s,i,d.exit,&a)) return false;
        for(unsigned j=0;j<a.count;++j) {
            uint32_t v=a.arcs[j].target;
            if(!v || v>=n || (v!=d.exit && !s->ops[(v-1u)/2u].present)) return false;
            d.arcs[d.offsets[i]+j]=a.arcs[j];
        }
    }
    FrontendArena tmp={.minimum_capacity=1024};
    bool ok=solve(&d,&tmp);
    FrontendArena__destroy(&tmp);
    if(ok) *out=d;
    return ok;
}

bool PyHirDom__dominates(const PyHirDominance* d,uint32_t a,uint32_t b) {
    return d && d->preorder && d->subtree_end && a<d->node_count && b<d->node_count &&
        d->preorder[a] && d->preorder[b]>=d->preorder[a] && d->preorder[b]<d->subtree_end[a];
}

/* Rebuild the graph and fixed point independently of supplied tables.
 * This is a diagnostic verifier, not a second analysis in the hot path. */
bool PyHirDom__verify(const PyHirDominance* d,const PyHirSsa* s) {
    if(!d||!d->offsets||!d->arcs||!d->idom||!d->preorder||!d->subtree_end) return false;
    FrontendArena tmp={.minimum_capacity=1024}; PyHirDominance ref;
    bool ok=PyHirDom__build(&ref,&tmp,s) && d->node_count==ref.node_count &&
        d->arc_count==ref.arc_count && d->exit==ref.exit;
    if(ok) {
        size_t bytes=(size_t)d->node_count*sizeof(uint32_t);
        ok=!memcmp(d->offsets,ref.offsets,bytes+sizeof(uint32_t)) &&
           !memcmp(d->idom,ref.idom,bytes) && !memcmp(d->preorder,ref.preorder,bytes) &&
           !memcmp(d->subtree_end,ref.subtree_end,bytes);
        for(uint32_t i=0;ok && i<d->arc_count;++i)
            ok=d->arcs[i].target==ref.arcs[i].target && d->arcs[i].kind==ref.arcs[i].kind;
    }
    FrontendArena__destroy(&tmp); return ok;
}

static bool value_available(const PyHirDominance* d,const PyHirSsa* s,
                            const uint32_t* definitions,PyHirValueId id,uint32_t point) {
    return id && id<=s->value_count && definitions[id] &&
        PyHirDom__dominates(d,definitions[id],point);
}

static bool has_arc(const PyHirDominance* d,uint32_t from,uint32_t to,PyHirArcKind kind) {
    if(from>=d->node_count || to>=d->node_count) return false;
    for(uint32_t e=d->offsets[from];e<d->offsets[from+1];++e)
        if(d->arcs[e].target==to && d->arcs[e].kind==kind) return true;
    return false;
}

static bool verify_state_bindings(const PyHirDominance* d,const PyHirSsa* s,
                                  const uint32_t* definitions,int32_t ip,bool resume) {
    const PyHirControlOp* c=&s->control->ops[ip];
    const int32_t target=resume ? c->resume_ip : c->handler_ip;
    if(target<0) return true;
    const uint32_t before=PyHirDom__before(ip), entry=PyHirDom__before(target);
    if(!has_arc(d,before,entry,resume ? PY_HIR_ARC_RESUME : PY_HIR_ARC_EXCEPTION)) return false;
    if(resume) {
        uint32_t throwing=s->ops[ip].opcode==OP_YIELD_VALUE ?
            (c->handler_ip<0 ? d->exit : PyHirDom__before(c->handler_ip)) : entry;
        if(!has_arc(d,before,throwing,PY_HIR_ARC_RESUME_THROW)) return false;
    }
    uint32_t count=PyHirControl__edge_count(s->control,s,ip,resume);
    uint32_t slots=(uint32_t)s->cfg->source->nlocals;
    uint32_t base=resume ? c->resume_base : c->exception_base;
    if(count!=slots+(uint32_t)(resume ? c->resume_depth : c->handler_depth)+(resume ? 2u : 1u)) return false;
    for(uint32_t j=0;j<count;++j) {
        PyHirStateValue v;
        if(!PyHirControl__edge_value(s->control,s,ip,resume,j,&v) ||
           v.id!=base+j || v.target_ip!=target) return false;
        switch(v.kind) {
            case PY_HIR_STATE_LOCAL: {
                if(j>=slots || v.slot!=j) return false;
                if(s->locals) {
                    const PyHirLocalDef* def=PyHirLocals__definition(s->locals,v.target_local);
                    if(!def || (def->kind!=PY_HIR_LOCAL_PARAMETER && def->kind!=PY_HIR_LOCAL_OPAQUE) ||
                       def->source_ip!=target) return false;
                } else if(v.target_local) return false;
                break;
            }
            case PY_HIR_STATE_CANONICAL: {
                /* Provenance is consumed at registration, not at the throw. */
                uint32_t registration=PyHirDom__before((int32_t)(c->handler_state>>1)-1);
                if(resume || !value_available(d,s,definitions,v.canonical_origin,registration) ||
                   !v.target_operand || v.target_operand>s->value_count ||
                   definitions[v.target_operand]!=entry || v.target_operand==v.canonical_origin) return false;
                break;
            }
            case PY_HIR_STATE_SAVED_OPERAND:
                if(!resume || !value_available(d,s,definitions,v.saved_operand,before) ||
                   !v.target_operand || v.target_operand>s->value_count ||
                   (v.target_operand!=v.saved_operand && definitions[v.target_operand]!=entry)) return false;
                break;
            case PY_HIR_STATE_EXCEPTION:
                if(resume || j+1u!=count || v.target_payload!=s->control->payload_base+3u*((c->handler_state>>1)-1u)) return false;
                break;
            case PY_HIR_STATE_SENT:
                if(!resume || j+2u!=count || v.target_payload!=s->control->payload_base+3u*(uint32_t)ip+1u) return false;
                break;
            case PY_HIR_STATE_THROWING:
                if(!resume || j+1u!=count || v.target_payload!=s->control->payload_base+3u*(uint32_t)ip+2u) return false;
                break;
            default: return false;
        }
    }
    return true;
}

static bool verify_value_points(const PyHirDominance* d,const PyHirSsa* s,
                                uint32_t* definitions) {
    const PyHirCfg* cfg=s->cfg;
    for(int32_t b=0;b<cfg->block_count;++b) {
        const PyHirBlock* block=&cfg->blocks[b];
        for(int32_t j=0;j<block->parameter_count;++j)
            definitions[s->blocks[b].parameter_base+(unsigned)j]=PyHirDom__before(block->start);
        for(int32_t ip=block->start;ip<block->end;++ip) {
            const PyHirSsaOp* op=&s->ops[ip];
            for(unsigned j=0;j<op->result_count;++j)
                definitions[op->result_base+j]=PyHirDom__completed(ip);
        }
    }
    for(int32_t b=0;b<cfg->block_count;++b) {
        const PyHirBlock* block=&cfg->blocks[b];
        for(int32_t ip=block->start;ip<block->end;++ip) {
            const PyHirSsaOp* op=&s->ops[ip];
            uint32_t before=PyHirDom__before(ip);
            if(!d->idom[before]) return false;
            for(unsigned j=0;j<op->operand_count;++j)
                if(!value_available(d,s,definitions,s->operands[op->operand_base+j],before)) return false;
            if(!s->control) continue;
            if(!verify_state_bindings(d,s,definitions,ip,false) ||
               !verify_state_bindings(d,s,definitions,ip,true)) return false;
        }
        if(block->start==block->end) continue;
        int32_t last=block->end-1;
        uint32_t point=PyHirDom__completed(last);
        if(s->ops[last].opcode==OP_YIELD_VALUE) point=PyHirDom__before(last);
        for(unsigned e=0;e<block->successor_count;++e) {
            const PyHirSsaEdge* edge=&s->blocks[b].edges[e];
            if(block->successors[e].kind==PY_HIR_EDGE_HANDLER_ENTRY) continue;
            for(unsigned j=0;j<edge->argument_count;++j)
                if(!value_available(d,s,definitions,s->operands[edge->argument_base+j],point)) return false;
        }
    }
    return true;
}

bool PyHirDom__verify_values(const PyHirDominance* d,const PyHirSsa* s) {
    if(!d || !d->idom || !d->preorder || !d->subtree_end || !d->offsets || !d->arcs || !s || !s->cfg ||
       !s->cfg->source || d->exit!=PyHirDom__before(s->cfg->source->source_words.length) ||
       d->node_count!=d->exit+1u || !PyHirSsa__verify(s)) return false;
    FrontendArena tmp={.minimum_capacity=1024};
    uint32_t* definitions=FrontendArena__calloc(&tmp,(size_t)s->value_count+1,sizeof(*definitions));
    bool ok=definitions && verify_value_points(d,s,definitions);
    FrontendArena__destroy(&tmp);
    return ok;
}

uint16_t PyHirFrameLiveness__fast_flags(const PyHirSsa* s, int32_t ip) {
    PyHirFrameEffect f=PyHirObserve__at(s,ip);
    uint16_t flags=f.flags & (uint16_t)~PY_HIR_OBSERVE_TRACE;
    /* Only scalar truth/identity facts from the operand SSA can remove
     * dynamic effects. Local propagation must not refine these facts. */
    if(s->ops[ip].effects==0 || s->ops[ip].effects==PY_HIR_EFFECT_CONTROL)
        flags &= (uint16_t)~(PY_HIR_OBSERVE_CALLBACK|PY_HIR_OBSERVE_GC|
                            PY_HIR_OBSERVE_EXCEPTION|PY_HIR_OBSERVE_FRAME);
    /* A definitely-bound ordinary load emits no CHECK_BOUND in RegVM. */
    if(s->ops[ip].opcode==OP_LOAD_FAST && PyHirCfg__read_bound(s->cfg,ip))
        flags &= (uint16_t)~PY_HIR_OBSERVE_EXCEPTION;
    /* The VM can collect on backward branches, even unconditional ones. */
    if(s->ops[ip].effects & PY_HIR_EFFECT_CONTROL) {
        PyHirFlow flow;
        if(!PyHirCfg__flow_at(s->cfg->source,ip,&flow) ||
           (flow.has_branch && flow.target<=ip)) flags |= PY_HIR_OBSERVE_GC;
    }
    return flags;
}

static bool frame_liveness(PyHirFrameLiveness* l,FrontendArena* tmp,
                           const PyHirSsa* s,const PyHirDominance* d,bool fast) {
    uint32_t n=d->node_count;
    uint32_t* pred=FrontendArena__calloc(tmp,(size_t)n+1,sizeof(*pred));
    uint32_t* sources=FrontendArena__alloc(tmp,(size_t)d->arc_count*sizeof(*sources));
    uint32_t* cursor=FrontendArena__alloc(tmp,(size_t)n*sizeof(*cursor));
    uint32_t* work=FrontendArena__alloc(tmp,(size_t)n*sizeof(*work));
    uint8_t* queued=FrontendArena__calloc(tmp,n,1);
    uint64_t* gen=FrontendArena__calloc(tmp,n,sizeof(*gen));
    uint64_t* kill=FrontendArena__calloc(tmp,n,sizeof(*kill));
    if(!pred||!sources||!cursor||!work||!queued||!gen||!kill) return false;
    uint64_t all=l->slots==64 ? UINT64_MAX : (UINT64_C(1)<<l->slots)-1u;
    for(uint32_t e=0;e<d->arc_count;++e) ++pred[d->arcs[e].target+1u];
    for(uint32_t i=1;i<=n;++i) pred[i]+=pred[i-1];
    memcpy(cursor,pred,(size_t)n*sizeof(*cursor));
    for(uint32_t i=1;i<n;++i)
        for(uint32_t e=d->offsets[i];e<d->offsets[i+1];++e) sources[cursor[d->arcs[e].target]++]=i;
    uint32_t count=0;
    for(uint32_t i=1;i<n;++i) if(d->idom[i]) {
        if(i!=d->exit) {
            PyHirFrameEffect f=PyHirObserve__at(s,(int32_t)((i-1u)/2u));
            if(i&1u) {
                gen[i]=(fast ? PyHirFrameLiveness__fast_flags(s,(int32_t)((i-1u)/2u)) : f.flags) ? all : 0;
                if(f.read_slot>=0 && f.read_slot<l->slots) gen[i]|=UINT64_C(1)<<f.read_slot;
                if(f.write_slot>=0 && f.write_slot<l->slots) kill[i]=UINT64_C(1)<<f.write_slot;
            }
        }
        work[count++]=i; queued[i]=1;
    }
    /* The lattice only gains bits, so at most 64 changes per node are
     * possible. Each queued point appears at most once in the worklist. */
    while(count) {
        uint32_t i=work[--count]; queued[i]=0;
        uint64_t next=0;
        for(uint32_t e=d->offsets[i];e<d->offsets[i+1];++e) {
            PyHirArc a=d->arcs[e];
            uint64_t incoming=l->live[a.target];
            if(a.kind==PY_HIR_ARC_COMPLETE) incoming&=~kill[i];
            next|=incoming;
        }
        uint64_t live=gen[i]|next;
        if(live==l->live[i]) continue;
        l->live[i]=live;
        for(uint32_t e=pred[i];e<pred[i+1];++e) {
            uint32_t p=sources[e];
            if(d->idom[p] && !queued[p]) { queued[p]=1; work[count++]=p; }
        }
    }
    return true;
}

static bool build_liveness(PyHirFrameLiveness* out,FrontendArena* arena,
                           const PyHirSsa* s,const PyHirDominance* d,bool fast) {
    if(!out) return false;
    *out=(PyHirFrameLiveness){0};
    if(!arena||!s||!s->cfg||!s->cfg->source||!s->ops||!d||!d->idom||!d->offsets||!d->arcs||
       s->cfg->source->nlocals<0||s->cfg->source->nlocals>64||
       s->cfg->source->source_words.length<1 || (unsigned)s->cfg->source->source_words.length>DOM_MAX_OPS ||
       d->exit!=PyHirDom__before(s->cfg->source->source_words.length)||d->node_count!=d->exit+1u ||
       d->arc_count>DOM_ARCS_PER_POINT*d->node_count || d->offsets[0] ||
       d->offsets[d->node_count]!=d->arc_count) return false;
    for(uint32_t i=0;i<d->node_count;++i)
        if(d->offsets[i]>d->offsets[i+1] || d->offsets[i+1]>d->arc_count) return false;
    for(uint32_t i=0;i<d->arc_count;++i)
        if(!d->arcs[i].target || d->arcs[i].target>=d->node_count) return false;
    PyHirFrameLiveness l={.node_count=d->node_count,.slots=(uint8_t)s->cfg->source->nlocals};
    l.live=FrontendArena__calloc(arena,l.node_count,sizeof(*l.live));
    if(!l.live) return false;
    FrontendArena tmp={.minimum_capacity=1024};
    bool ok=frame_liveness(&l,&tmp,s,d,fast);
    FrontendArena__destroy(&tmp);
    if(ok) *out=l;
    return ok;
}

bool PyHirFrameLiveness__build(PyHirFrameLiveness* out,FrontendArena* arena,
                             const PyHirSsa* s,const PyHirDominance* d) {
    return build_liveness(out,arena,s,d,false);
}
bool PyHirFrameLiveness__build_fast(PyHirFrameLiveness* out,FrontendArena* arena,
                                  const PyHirSsa* s,const PyHirDominance* d) {
    return build_liveness(out,arena,s,d,true);
}
