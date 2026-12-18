#include "tinypy/tinypy.h"
#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_ssa.h"
#include "tinypy/compiler/hir_dominance.h"
#include "tinypy/compiler/hir_locals.h"
#include "tinypy/compiler/arena.h"
#include <stdbool.h>

static bool disassemble(CodeObject* co) {
    const int32_t n = PyHirSource__count(co);
    if(n < 0) return RuntimeError("invalid source HIR");
    FrontendArena arena = {0};
    uint8_t* targets = FrontendArena__calloc(&arena, n ? (size_t)n : 1, 1);
    if(!targets) {
        FrontendArena__destroy(&arena);
        return RuntimeError("out of memory while disassembling");
    }
    for(int32_t i = 0; i < n; ++i) {
        PyHirSourceOp op;
        if(!PyHirSource__get(co, i, &op)) {
            FrontendArena__destroy(&arena);
            return RuntimeError("invalid source HIR operation %d", i);
        }
        if(op.target >= 0) targets[op.target] = 1;
    }

    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    int prev_line = -1;
    for(int i = 0; i < n; i++) {
        PyHirSourceOp op;
        if(!PyHirSource__get(co, i, &op)) {
            c11_sbuf__dtor(&ss);
            FrontendArena__destroy(&arena);
            return RuntimeError("invalid source HIR operation %d", i);
        }

        char line[16] = "";
        if(op.line == prev_line) {
            // do nothing
        } else {
            snprintf(line, sizeof(line), "%d", op.line);
            if(prev_line != -1) c11_sbuf__write_char(&ss, '\n');
            prev_line = op.line;
        }

        const char* pointer = targets[i] ? "->" : "";

        char buf[32];
        snprintf(buf, sizeof(buf), "%-8s%-3s%-3d ", line, pointer, i);
        c11_sbuf__write_cstr(&ss, buf);

        c11_sbuf__write_cstr(&ss, tinypy_opname(op.opcode));
        c11_sbuf__write_char(&ss, ' ');
        int padding = 24 - strlen(tinypy_opname(op.opcode));
        for(int j = 0; j < padding; j++)
            c11_sbuf__write_char(&ss, ' ');

        do {
            if(op.target >= 0) {
                tinypy_sprintf(&ss, "%d (to %d)", op.target - i, op.target);
                break;
            }

            c11_sbuf__write_int(&ss, op.immediate);
            switch(op.opcode) {
                case OP_LOAD_CONST: {
                    py_Ref value = c11__at(py_TValue, &co->consts, op.immediate);
                    if(py_repr(value)) {
                        tinypy_sprintf(&ss, " (%v)", py_tosv(py_retval()));
                    } else {
                        c11_sbuf__dtor(&ss);
                        FrontendArena__destroy(&arena);
                        return false;
                    }
                    break;
                }
                case OP_FORMAT_STRING:
                case OP_IMPORT_PATH: {
                    py_Ref path = c11__at(py_TValue, &co->consts, op.immediate);
                    tinypy_sprintf(&ss, " (%q)", py_tosv(path));
                    break;
                }
                case OP_LOAD_NAME: case OP_LOAD_NAME_AS_INT:
                case OP_LOAD_GLOBAL:
                case OP_LOAD_NONLOCAL:
                case OP_STORE_GLOBAL:
                case OP_LOAD_ATTR:
                case OP_LOAD_SELF_ATTR:
                case OP_LOAD_METHOD:
                case OP_STORE_ATTR:
                case OP_STORE_SELF_ATTR:
                case OP_DELETE_ATTR:
                case OP_BEGIN_CLASS:
                case OP_DELETE_GLOBAL:
                case OP_STORE_CLASS_ATTR: {
                    py_Name name = c11__getitem(py_Name, &co->names, op.immediate);
                    tinypy_sprintf(&ss, " (%n)", name);
                    break;
                }
                case OP_LOAD_FAST:
                case OP_STORE_FAST:
                case OP_DELETE_FAST: {
                    py_Name name = c11__getitem(py_Name, &co->varnames, op.immediate);
                    tinypy_sprintf(&ss, " (%n)", name);
                    break;
                }
                case OP_LOAD_FUNCTION: {
                    const FuncDecl* decl = c11__getitem(FuncDecl*, &co->func_decls, op.immediate);
                    tinypy_sprintf(&ss, " (%s)", decl->code.name->data);
                    break;
                }
#define CASE_BINARY_OP(label, op, rop)                                                             \
    case label: {                                                                                  \
        tinypy_sprintf(&ss, " (%s)", tinypy_op2str(op));                                                   \
        break;                                                                                     \
    }
                    CASE_BINARY_OP(OP_BINARY_ADD, __add__, __radd__)
                    CASE_BINARY_OP(OP_BINARY_SUB, __sub__, __rsub__)
                    CASE_BINARY_OP(OP_BINARY_MUL, __mul__, __rmul__)
                    CASE_BINARY_OP(OP_BINARY_TRUEDIV, __truediv__, __rtruediv__)
                    CASE_BINARY_OP(OP_BINARY_FLOORDIV, __floordiv__, __rfloordiv__)
                    CASE_BINARY_OP(OP_BINARY_MOD, __mod__, __rmod__)
                    CASE_BINARY_OP(OP_BINARY_POW, __pow__, __rpow__)
                    CASE_BINARY_OP(OP_BINARY_LSHIFT, __lshift__, 0)
                    CASE_BINARY_OP(OP_BINARY_RSHIFT, __rshift__, 0)
                    CASE_BINARY_OP(OP_BINARY_AND, __and__, 0)
                    CASE_BINARY_OP(OP_BINARY_OR, __or__, 0)
                    CASE_BINARY_OP(OP_BINARY_XOR, __xor__, 0)
                    CASE_BINARY_OP(OP_BINARY_MATMUL, __matmul__, 0)
                    CASE_BINARY_OP(OP_COMPARE_LT, __lt__, __gt__)
                    CASE_BINARY_OP(OP_COMPARE_LE, __le__, __ge__)
                    CASE_BINARY_OP(OP_COMPARE_EQ, __eq__, __eq__)
                    CASE_BINARY_OP(OP_COMPARE_NE, __ne__, __ne__)
                    CASE_BINARY_OP(OP_COMPARE_GT, __gt__, __lt__)
                    CASE_BINARY_OP(OP_COMPARE_GE, __ge__, __le__)
#undef CASE_BINARY_OP
            }
        } while(0);

        if(i != n - 1) c11_sbuf__write_char(&ss, '\n');
    }

    c11_string* output = c11_sbuf__submit(&ss);
    tinypy_current_vm->callbacks.print(output->data);
    tinypy_current_vm->callbacks.print("\n");
    c11_string__delete(output);
    FrontendArena__destroy(&arena);
    return true;
}

/* Inspecting a function must not execute it or publish a different RegCode
 * while a caller is running native code. */
static CodeObject* dis_target(py_Ref value, FuncDecl** decl) {
    *decl = NULL;
    if(py_istype(value, tp_function)) {
        Function* fn = py_touserdata(value);
        *decl = fn->decl;
        return *decl ? &(*decl)->code : NULL;
    }
    if(py_istype(value, tp_code)) return py_touserdata(value);
    return NULL;
}

static void dis_publish(c11_sbuf* ss) {
    c11_string* text = c11_sbuf__submit(ss);
    tinypy_current_vm->callbacks.print(text->data);
    tinypy_current_vm->callbacks.print("\n");
    c11_string__delete(text);
    py_newnone(py_retval());
}

static bool dis_dis(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    FuncDecl* decl;
    CodeObject* co = dis_target(argv, &decl);
    if(!co) return TypeError("dis() expected a function or code object");
    if(!disassemble(co)) return false;
    py_newnone(py_retval());
    return true;
}

static void dis_ids(c11_sbuf* ss, const PyHirValueId* values, PyHirValueId base, unsigned count) {
    c11_sbuf__write_char(ss, '(');
    for(unsigned i = 0; i < count; ++i) {
        if(i) c11_sbuf__write_cstr(ss, ", ");
        tinypy_sprintf(ss, "v%d", (int)(values ? values[i] : base + i));
    }
    c11_sbuf__write_char(ss, ')');
}

static bool dis_hir(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    FuncDecl* decl;
    CodeObject* co = dis_target(argv, &decl);
    if(!co) return TypeError("hir() expected a function or code object");
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    if(!PyHirCfg__build(&cfg, &arena, co, PyHirCfg__entry_bound(decl), &error)) {
        FrontendArena__destroy(&arena);
        return RuntimeError("cannot build HIR: %s", error.message);
    }
    PyHirSsa ssa;
    if(!PyHirSsa__build_structural(&ssa, &arena, &cfg)) {
        FrontendArena__destroy(&arena);
        return RuntimeError("HIR SSA unavailable for this body (budget or unsupported control)");
    }
    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    tinypy_sprintf(&ss, "HIR %s: %d blocks, %d values, %d operands (structural, before optimization)\n",
               co->name->data, cfg.block_count, (int)ssa.value_count, (int)ssa.operand_count);
    for(int32_t b = 0; b < cfg.block_count; ++b) {
        const PyHirBlock* block = &cfg.blocks[b];
        const PyHirSsaBlock* sb = &ssa.blocks[b];
        tinypy_sprintf(&ss, "B%d", b);
        dis_ids(&ss, NULL, sb->parameter_base, (unsigned)block->parameter_count);
        c11_sbuf__write_cstr(&ss, ":\n");
        for(int32_t ip = block->start; ip < block->end; ++ip) {
            const PyHirSsaOp* op = &ssa.ops[ip];
            PyHirSourceOp source;
            if(!PyHirSource__get(co, ip, &source)) {
                c11_sbuf__dtor(&ss);
                FrontendArena__destroy(&arena);
                return RuntimeError("invalid source HIR operation %d", ip);
            }
            tinypy_sprintf(&ss, "  @%d line=%d ", ip, source.line);
            if(op->result_count) {
                dis_ids(&ss, NULL, op->result_base, op->result_count);
                c11_sbuf__write_cstr(&ss, " = ");
            }
            c11_sbuf__write_cstr(&ss, tinypy_opname((Opcode)op->opcode));
            dis_ids(&ss, op->operand_count ? ssa.operands + op->operand_base : NULL, 0, op->operand_count);
            if(source.target >= 0) tinypy_sprintf(&ss, " target=@%d", source.target);
            else tinypy_sprintf(&ss, " imm=%d", (int)source.immediate);
            tinypy_sprintf(&ss, " effects=%d\n", (int)op->effects);
        }
        for(unsigned e = 0; e < block->successor_count; ++e) {
            const PyHirEdge* edge = &block->successors[e];
            const PyHirSsaEdge* values = &sb->edges[e];
            const char* kind = edge->kind == PY_HIR_EDGE_FALLTHROUGH ? "fallthrough" :
                               edge->kind == PY_HIR_EDGE_HANDLER_ENTRY ? "handler-entry" : "branch";
            tinypy_sprintf(&ss, "  %s -> B%d", kind, edge->block);
            dis_ids(&ss, values->argument_count ? ssa.operands + values->argument_base : NULL,
                    0, values->argument_count);
            c11_sbuf__write_char(&ss, '\n');
        }
    }
    FrontendArena__destroy(&arena);
    dis_publish(&ss);
    return true;
}

/* Explicit exceptional/resumption edges and operation-level dominance.
 * Inspection never executes the body and never modifies active RegCode. */
static bool dis_flow(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    FuncDecl* decl;
    CodeObject* co=dis_target(argv,&decl);
    if(!co) return TypeError("flow() expected a function or code object");
    FrontendArena arena={0};
    PyHirCfg cfg; PyHirCfgError error; PyHirSsa s; PyHirDominance d;
    if(!PyHirCfg__build(&cfg,&arena,co,PyHirCfg__entry_bound(decl),&error) ||
       !PyHirSsa__build_structural(&s,&arena,&cfg) || !PyHirDom__build(&d,&arena,&s) ||
       !PyHirDom__verify_values(&d,&s)) {
        FrontendArena__destroy(&arena);
        return RuntimeError("HIR flow unavailable (budget or unsupported control)");
    }
    PyHirFrameLiveness live;
    bool has_live=PyHirFrameLiveness__build(&live,&arena,&s,&d);
    PyHirLocals locals;
    if(PyHirLocals__build(&locals,&arena,&s)) s.locals=&locals;
    static const char* const kinds[]={"invalid","complete","normal","branch","handler-entry",
        "exception","resume","resume-throw","exit"};
    c11_sbuf ss; c11_sbuf__ctor(&ss);
    tinypy_sprintf(&ss,"HIR flow %s: %d points, %d arcs (p1=entry, p%d=exit)\n",
        co->name->data,(int)d.node_count-1,(int)d.arc_count,(int)d.exit);
    for(uint32_t node=1;node<d.node_count;++node) {
        if(!d.idom[node]) continue;
        if(node==d.exit) { tinypy_sprintf(&ss,"  p%d exit idom=p%d\n",(int)node,(int)d.idom[node]); continue; }
        int32_t ip=(int32_t)((node-1)/2);
        tinypy_sprintf(&ss,"  p%d @%d %s idom=p%d",(int)node,ip,node&1 ? "before" : "completed",(int)d.idom[node]);
        if(node&1) {
            PyHirFrameEffect f=PyHirObserve__at(&s,ip);
            tinypy_sprintf(&ss," observe=%d read=%d write=%d",(int)f.flags,f.read_slot,f.write_slot);
            if(s.control) {
                PyHirPayloadInputs inputs;
                if(PyHirControl__payload_inputs(s.control,&s,ip,&inputs) &&
                   (inputs.exception||inputs.sent||inputs.throwing))
                    tinypy_sprintf(&ss," payload=(v%d,v%d,v%d)",(int)inputs.exception,(int)inputs.sent,(int)inputs.throwing);
            }
        }
        if(has_live) {
            c11_sbuf__write_cstr(&ss," live=(");
            bool first=true;
            for(unsigned slot=0;slot<live.slots;++slot) if(live.live[node]&(UINT64_C(1)<<slot)) {
                if(!first) c11_sbuf__write_cstr(&ss,", ");
                tinypy_sprintf(&ss,"%d",(int)slot); first=false;
            }
            c11_sbuf__write_char(&ss,')');
        }
        c11_sbuf__write_char(&ss,'\n');
        for(uint32_t e=d.offsets[node];e<d.offsets[node+1];++e) {
            PyHirArc a=d.arcs[e];
            tinypy_sprintf(&ss,"    %s -> p%d\n",kinds[a.kind],(int)a.target);
        }
        if((node&1) && s.control) for(unsigned resume=0;resume<2;++resume) {
            uint32_t count=PyHirControl__edge_count(s.control,&s,ip,resume!=0);
            for(uint32_t j=0;j<count;++j) {
                PyHirStateValue v;
                if(!PyHirControl__edge_value(s.control,&s,ip,resume!=0,j,&v)) {
                    c11_sbuf__dtor(&ss); FrontendArena__destroy(&arena);
                    return RuntimeError("invalid HIR edge state at %d",ip);
                }
                /* Numeric IDs are printed unsigned without relying on the
                 * runtime formatter supporting unsigned long conversions. */
                tinypy_sprintf(&ss,"    %s state v%d kind=%d slot=%d target=@%d operand=v%d origin=v%d local=%d payload=v%d\n",
                    resume ? "resume" : "exception",(int)v.id,(int)v.kind,(int)v.slot,v.target_ip,
                    (int)v.target_operand,(int)(resume ? v.saved_operand : v.canonical_origin),(int)v.target_local,(int)v.target_payload);
            }
        }
    }
    FrontendArena__destroy(&arena); dis_publish(&ss); return true;
}

static bool dis_reg(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    FuncDecl* decl;
    CodeObject* co = dis_target(argv, &decl);
    if(!co) return TypeError("reg() expected a function or code object");
    RegCode code;
    RegCode__ctor(&code);
    RegLowerError error;
    bool ok = decl ? RegCode__lower_function(&code, decl, &error) : RegCode__lower(&code, co, &error);
    if(!ok) {
        RegCode__dtor(&code);
        return RuntimeError("cannot lower HIR: %s", error.message);
    }
    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    tinypy_sprintf(&ss, "RegVM %s: nregs=%d nlocals=%d length=%d (fresh lowering)\n",
               co->name->data, (int)code.nregs, co->nlocals, code.code.length);
    for(int32_t pc = 0; pc < code.code.length; ++pc) {
        RegBytecode word = c11__getitem(RegBytecode, &code.code, pc);
        int32_t ip = c11__getitem(int32_t, &code.source_ip, pc);
        PyHirSourceOp source;
        int line = PyHirSource__get(co, ip, &source) ? source.line : -1;
        tinypy_sprintf(&ss, "  %d @%d line=%d %s A=%d B=%d C=%d sBx=%d\n", pc, ip, line,
                   RegOpcode__name(RBC_OP(word)), (int)RBC_A(word), (int)RBC_B(word),
                   (int)RBC_C(word), (int)RBC_SBX(word));
    }
    RegCode__dtor(&code);
    dis_publish(&ss);
    return true;
}

void tinypy__add_module_dis() {
    py_Ref mod = py_newmodule("dis");
    py_bindfunc(mod, "dis", dis_dis);
    py_bindfunc(mod, "hir", dis_hir);
    py_bindfunc(mod, "flow", dis_flow);
    py_bindfunc(mod, "reg", dis_reg);
}
