#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_locals.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir_observe.h"

#define LOCAL_MAX_SLOTS 64u
#define LOCAL_MAX_DEFS 65536u
#define LOCAL_MAX_ARGS 65536u
#define LOCAL_MAX_BLOCKS 8193u

static bool same_line(const CodeObject* co, int32_t a, int32_t b) {
    if(a < 0 || b < 0 || a >= co->source_words.length || b >= co->source_words.length || !co->source_locations.data)
        return false;

    return PyHirSource__same_location(co, a, b);
}

/* A same-line forward edge may carry local versions to a block parameter.
 * Backedges, exceptional entries and new source locations conservatively
 * reload the frame. The graph is valid for normal execution; tracing can
 * mutate even same-line bindings, so consumers require a slow-path guard. */
static void entry_barriers(const PyHirCfg* cfg, uint8_t* entries) {
    memset(entries,0,(size_t)cfg->block_count);
    entries[0] = 1;
    for(int32_t b=0; b<cfg->block_count; ++b) {
        const PyHirBlock* block = &cfg->blocks[b];
        for(unsigned e=0; e<block->successor_count; ++e) {
            PyHirEdge edge = block->successors[e];
            if(edge.block <= b || edge.kind == PY_HIR_EDGE_HANDLER_ENTRY || block->start == block->end ||
               !same_line(cfg->source,block->end-1,cfg->blocks[edge.block].start)) entries[edge.block] = 1;
        }
    }
}

/* Clobber before a non-entry operation of a block. */
static bool inner_barrier(const CodeObject* co, int32_t ip) {
    Opcode current=(Opcode)PyHirSource__header(co,ip).opcode;
    /* AWAIT/YIELD_FROM can be re-entered, while YIELD resumes at the next
     * operation. Re-read frame slots at these points even on the same line. */
    if(current==OP_AWAIT || current==OP_YIELD_FROM ||
       (ip>0 && PyHirSource__header(co,ip-1).opcode==OP_YIELD_VALUE)) return true;
    return !same_line(co, ip-1, ip);
}

static bool before_barrier(const PyHirBlock* b, const CodeObject* co, int32_t ip, bool entry) {
    Opcode current=(Opcode)PyHirSource__header(co,ip).opcode;
    if(ip == b->start && current!=OP_AWAIT && current!=OP_YIELD_FROM &&
       !(ip>0 && PyHirSource__header(co,ip-1).opcode==OP_YIELD_VALUE)) return entry;
    return inner_barrier(co, ip);
}

static bool after_barrier(Opcode op) {
    return PyHirObserve__after_clobber(op);
}

static bool counts(const PyHirSsa* s, uint32_t* defs, uint32_t* args) {
    const PyHirCfg* cfg = s->cfg;
    const CodeObject* co = cfg->source;
    if(co->nlocals <= 0 || co->nlocals > (int)LOCAL_MAX_SLOTS ||
       cfg->block_count <= 0 || (unsigned)cfg->block_count > LOCAL_MAX_BLOCKS) return false;
    uint8_t entries[LOCAL_MAX_BLOCKS];
    entry_barriers(cfg,entries);
    uint64_t nd = (uint64_t)cfg->block_count, na = 0;
    for(int32_t b=0; b<cfg->block_count; ++b) {
        const PyHirBlock* block = &cfg->blocks[b];
        na += (unsigned)co->nlocals * block->successor_count;
        for(unsigned e=0;e<block->successor_count;++e)
            if(block->successors[e].kind==PY_HIR_EDGE_HANDLER_ENTRY) ++nd;
        for(int32_t ip=block->start; ip<block->end; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            if(before_barrier(block,co,ip,entries[b])) ++nd;
            if(after_barrier((Opcode)op->opcode)) ++nd;
            if(op->opcode == OP_STORE_FAST || op->opcode == OP_DELETE_FAST) ++nd;
            if(nd > LOCAL_MAX_DEFS || na > LOCAL_MAX_ARGS) return false;
        }
    }
    if(nd > LOCAL_MAX_DEFS || na > LOCAL_MAX_ARGS) return false;
    *defs = (uint32_t)nd; *args = (uint32_t)na;
    return true;
}

static bool define(PyHirLocals* l, uint32_t* cursor, uint16_t slot, PyHirLocalKind kind,
                   int32_t ip, PyHirValueId operand, bool verify) {
    if(*cursor >= l->def_count) return false;
    PyHirLocalDef* d = &l->defs[++*cursor];
    if(verify) return d->slot == slot && d->kind == kind && d->source_ip == ip && d->operand == operand;
    *d = (PyHirLocalDef){.operand=operand,.source_ip=ip,.slot=slot,.kind=(uint8_t)kind};
    return true;
}

static bool set_id(uint32_t* field, uint32_t value, bool verify) {
    if(verify) return *field == value;
    *field = value;
    return true;
}

static bool clobber(PyHirLocals* l, uint32_t* cursor, uint32_t* state, uint32_t* field,
                    int32_t ip, bool enabled, bool verify) {
    if(!set_id(field, enabled ? (*cursor+1u)<<PY_HIR_LOCAL_SLOT_BITS : 0, verify)) return false;
    if(!enabled) return true;
    if(!define(l,cursor,PY_HIR_LOCAL_ALL_SLOTS,PY_HIR_LOCAL_OPAQUE,ip,0,verify)) return false;
    for(uint16_t j=0; j<l->slots; ++j) state[j] = (*cursor<<PY_HIR_LOCAL_SLOT_BITS) | j;
    return true;
}

static bool replay(PyHirLocals* l, const PyHirSsa* s, bool verify) {
    const PyHirCfg* cfg = s->cfg;
    const CodeObject* co = cfg->source;
    uint32_t d=0, a=0;
    uint8_t entries[LOCAL_MAX_BLOCKS];
    entry_barriers(cfg,entries);
    for(int32_t b=0; b<cfg->block_count; ++b) {
        if(!set_id(&l->blocks[b].parameter_base,(d+1u)<<PY_HIR_LOCAL_SLOT_BITS,verify) ||
           !define(l,&d,PY_HIR_LOCAL_ALL_SLOTS,PY_HIR_LOCAL_PARAMETER,cfg->blocks[b].start,0,verify)) return false;
    }
    for(int32_t b=0; b<cfg->block_count; ++b) {
        const PyHirBlock* block = &cfg->blocks[b];
        uint32_t state[LOCAL_MAX_SLOTS];
        for(uint16_t j=0; j<l->slots; ++j) state[j] = l->blocks[b].parameter_base+j;
        for(int32_t ip=block->start; ip<block->end; ++ip) {
            const PyHirSsaOp* op = &s->ops[ip];
            PyHirLocalOp* lo = &l->ops[ip];
            Opcode opcode = (Opcode)op->opcode;
            if(!clobber(l,&d,state,&lo->before,ip,before_barrier(block,co,ip,entries[b]),verify)) return false;
            bool read = opcode == OP_LOAD_FAST || opcode == OP_DELETE_FAST ||
                        opcode == OP_LOAD_SELF_ATTR || opcode == OP_STORE_SELF_ATTR;
            bool write = opcode == OP_STORE_FAST || opcode == OP_DELETE_FAST;
            uint16_t slot = (opcode == OP_LOAD_SELF_ATTR || opcode == OP_STORE_SELF_ATTR) ? 0 : op->arg;
            if((read || write) && slot >= l->slots) return false;
            if(!set_id(&lo->read,read ? state[slot] : 0,verify) ||
               !set_id(&lo->write,write ? ((d+1u)<<PY_HIR_LOCAL_SLOT_BITS)|slot : 0,verify)) return false;
            if(write) {
                PyHirValueId operand = 0;
                if(opcode == OP_STORE_FAST) {
                    if(op->operand_count != 1 || op->operand_base >= s->operand_count) return false;
                    operand = s->operands[op->operand_base];
                }
                if(!define(l,&d,slot,opcode == OP_STORE_FAST ? PY_HIR_LOCAL_STORE : PY_HIR_LOCAL_UNBOUND,
                           ip,operand,verify)) return false;
                state[slot] = (d<<PY_HIR_LOCAL_SLOT_BITS)|slot;
            }
            if(!clobber(l,&d,state,&lo->after,ip,after_barrier(opcode),verify)) return false;
        }
        for(unsigned e=0; e<2; ++e) {
            bool present = e < block->successor_count;
            if(!set_id(&l->blocks[b].argument_base[e],present ? a : 0,verify)) return false;
            if(!present) continue;
            if(a > l->argument_count || l->slots > l->argument_count-a) return false;
            /* The synthetic handler-entry edge represents all actual
             * throws, not the frame at registration. Use a fresh opaque
             * version for every slot; real edges bind this parameter via
             * PyHirControl__edge_value. Never forward a normal store. */
            uint32_t opaque=0;
            if(block->successors[e].kind==PY_HIR_EDGE_HANDLER_ENTRY) {
                if(!define(l,&d,PY_HIR_LOCAL_ALL_SLOTS,PY_HIR_LOCAL_OPAQUE,
                           block->end-1,0,verify)) return false;
                opaque=d<<PY_HIR_LOCAL_SLOT_BITS;
            }
            for(uint16_t j=0; j<l->slots; ++j)
                if(!set_id(&l->arguments[a++],opaque ? opaque+j : state[j],verify)) return false;
        }
    }
    return d == l->def_count && a == l->argument_count;
}

bool PyHirLocals__build(PyHirLocals* out, FrontendArena* arena, const PyHirSsa* s) {
    if(!out) return false;
    *out = (PyHirLocals){0};
    if(!arena || !s || !s->cfg || !s->ops || !s->blocks) return false;
    PyHirLocals l = {0};
    if(!counts(s,&l.def_count,&l.argument_count)) return false;
    l.slots = (uint16_t)s->cfg->source->nlocals;
    l.defs = FrontendArena__calloc(arena,(size_t)l.def_count+1,sizeof(*l.defs));
    l.ops = FrontendArena__calloc(arena,(size_t)s->cfg->source->source_words.length,sizeof(*l.ops));
    l.blocks = FrontendArena__calloc(arena,(size_t)s->cfg->block_count,sizeof(*l.blocks));
    l.arguments = FrontendArena__alloc(arena,((size_t)l.argument_count+1)*sizeof(*l.arguments));
    if(!l.defs || !l.ops || !l.blocks || !l.arguments || !replay(&l,s,false)) return false;
    *out = l;
    return true;
}

bool PyHirLocals__verify(const PyHirLocals* l, const PyHirSsa* s) {
    if(!l || !s || !s->cfg || !l->defs || !l->ops || !l->blocks || !l->arguments ||
       l->slots != s->cfg->source->nlocals) return false;
    uint32_t d,a;
    if(!counts(s,&d,&a) || l->def_count != d || l->argument_count != a) return false;
    PyHirLocals copy = *l;
    return replay(&copy,s,true);
}

/* Version reaching the LOAD_FAST at ip, recomputed without the frame-version
 * graph: walk back through the same block applying exactly the clobbers of
 * replay() in reverse (after-clobber, then write, then before-clobber).
 * Returns the reaching STORE_FAST, or -1 for a parameter/opaque/unbound version. */
static int32_t reaching_store(const PyHirSsa* s, int32_t ip, uint16_t slot) {
    const PyHirCfg* cfg = s->cfg;
    const CodeObject* co = cfg->source;
    /* A block entry reads a parameter (or an opaque clobber): never a store. */
    if(cfg->leader[ip] || inner_barrier(co, ip)) return -1;
    for(int32_t j = ip - 1; j >= 0; --j) {
        const PyHirSsaOp* op = &s->ops[j];
        if(after_barrier((Opcode)op->opcode)) return -1;
        if((op->opcode == OP_STORE_FAST || op->opcode == OP_DELETE_FAST) && op->arg == slot)
            return op->opcode == OP_STORE_FAST ? j : -1;
        if(cfg->leader[j] || inner_barrier(co, j)) return -1;
    }
    return -1;
}

int32_t PyHirLocals__literal_source(const PyHirSsa* s, int32_t ip) {
    const PyHirLocals* l = s->locals;
    const CodeObject* co = s->cfg->source;
    if(ip < 0 || ip+1 >= co->source_words.length || s->cfg->leader[ip+1] || !same_line(co,ip,ip+1)) return -1;

    if(PyHirSource__header(co, ip).opcode != OP_LOAD_FAST || PyHirSource__header(co, ip+1).opcode != OP_UNARY_NOT) return -1;
    const uint16_t slot = s->ops[ip].arg;
    if(slot >= (unsigned)co->nlocals || co->nlocals > (int)LOCAL_MAX_SLOTS) return -1;
    int32_t store = reaching_store(s, ip, slot);
    PyHirValueId operand = 0;
    if(store >= 0) {
        const PyHirSsaOp* st = &s->ops[store];
        if(st->operand_count != 1 || st->operand_base >= s->operand_count) return -1;
        operand = s->operands[st->operand_base];
    }
#if TINYPY_HIR_VERIFY
    /* The scan must agree with the frame-version graph whenever both exist. */
    if(l) {
        const PyHirLocalDef* def = PyHirLocals__definition(l, l->ops[ip].read);
        const bool graph_store = def && def->kind == PY_HIR_LOCAL_STORE;
        if(graph_store != (store >= 0) || (graph_store && (def->source_ip != store || def->operand != operand)))
            c11__abort("HIR local literal scan disagrees with the frame-version graph");
    }
#else
    (void)l;
#endif
    if(store < 1 || store >= ip || s->cfg->leader[store] || !same_line(co,store-1,store) ||
       !same_line(co,store,ip)) return -1;
    const PyHirSsaOp* rhs = &s->ops[store-1];
    if(rhs->result_count != 1 || rhs->result_base != operand) return -1;
    switch((Opcode)rhs->opcode) {
        case OP_LOAD_SMALL_INT: case OP_LOAD_CONST: case OP_LOAD_TRUE:
        case OP_LOAD_FALSE: case OP_LOAD_NONE: return store-1;
        default: return -1;
    }
}
