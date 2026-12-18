/* Exercise the structural HIR with real frontend output, not synthetic opcodes. */
#include "tinypy/compiler/compiler.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/compiler/hir_control.h"
#include "tinypy/compiler/hir_dominance.h"
#include "tinypy/compiler/hir_locals.h"
#include "tinypy/tinypy.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned bodies, special, rejected, catches, resumes;
static unsigned long long state_values, graph_points, graph_arcs, canonical_values, local_targets, payload_targets, payload_uses;
static void walk(const CodeObject* co) {
    FrontendArena arena = {0};
    PyHirCfg cfg;
    PyHirCfgError error;
    PyHirSsa ssa;
    if(PyHirCfg__build(&cfg, &arena, co, 0, &error) && PyHirSsa__has_opaque_control(&cfg)) {
        ++special;
        if(!PyHirSsa__build(&ssa, &arena, &cfg)) {
            ++rejected;
            fprintf(stderr, "Structural HIR rejected %s:%s\n", co->src->filename->data, co->name->data);
        } else {
            assert(ssa.opaque_control && ssa.control && PyHirSsa__verify(&ssa));
            PyHirDominance dom;
            if(!PyHirDom__build(&dom,&arena,&ssa)) { fprintf(stderr,"DOM rejected %s:%s\n",co->src->filename->data,co->name->data); abort(); }
            assert(PyHirDom__verify(&dom,&ssa));
            if(!PyHirDom__verify_values(&dom,&ssa)) {
                fprintf(stderr,"Value dominance rejected %s:%s\n",co->src->filename->data,co->name->data);
                abort();
            }
            PyHirFrameLiveness live;
            if(co->nlocals<=64) assert(PyHirFrameLiveness__build(&live,&arena,&ssa,&dom));
            graph_points+=dom.node_count-1; graph_arcs+=dom.arc_count;
            for(int i = 0; i < co->source_words.length; ++i) {
                if(!ssa.ops[i].present) continue;
                const PyHirControlOp* op = &ssa.control->ops[i];
                PyHirPayloadInputs inputs;
                assert(PyHirControl__payload_inputs(ssa.control,&ssa,i,&inputs));
                payload_uses+=(inputs.exception!=0)+(inputs.sent!=0)+(inputs.throwing!=0);
                catches += op->handler_ip >= 0;
                resumes += op->resume_ip >= 0;
                for(int resume=0; resume<2; ++resume) {
                    uint32_t count=PyHirControl__edge_count(ssa.control,&ssa,i,resume!=0);
                    state_values+=count;
                    for(uint32_t j=0;j<count;++j) {
                        PyHirStateValue value;
                        assert(PyHirControl__edge_value(ssa.control,&ssa,i,resume!=0,j,&value));
                        assert(value.id>ssa.value_count && value.id-ssa.value_count<=ssa.control->state_value_count);
                        if(j<(uint32_t)co->nlocals) {
                            assert(value.kind==PY_HIR_STATE_LOCAL && value.slot==j);
                            if(ssa.locals) {
                                assert(value.target_local && PyHirLocals__definition(ssa.locals,value.target_local));
                                ++local_targets;
                            }
                        }
                        if(value.kind==PY_HIR_STATE_CANONICAL) {
                            assert(value.canonical_origin && value.canonical_origin<=ssa.value_count);
                            assert(value.target_operand && value.target_operand<=ssa.value_count);
                            ++canonical_values;
                        }
                        assert(value.target_ip==(resume ? op->resume_ip : op->handler_ip));
                        if(j==count-1) assert(value.kind==(resume ? PY_HIR_STATE_THROWING : PY_HIR_STATE_EXCEPTION));
                        if(value.kind==PY_HIR_STATE_EXCEPTION || value.kind==PY_HIR_STATE_SENT || value.kind==PY_HIR_STATE_THROWING) {
                            assert(value.target_payload>=ssa.control->payload_base);
                            ++payload_targets;
                        }
                    }
                }
            }
        }
    }
    ++bodies;
    FrontendArena__destroy(&arena);
    for(int i = 0; i < co->func_decls.length; ++i) {
        FuncDecl* decl = c11__getitem(FuncDecl*, &co->func_decls, i);
        walk(&decl->code);
    }
}
static void compile(const char* source, const char* filename) {
    SourceData_ src = SourceData__rcnew(source, filename, EXEC_MODE, false);
    CodeObject co;
    Error* error = tinypy_compile(src, &co);
    if(error) {
        fprintf(stderr, "Compile failed: %s: %s\n", filename, error->msg);
        TINYPY_DECREF(error->src);
        py_free(error);
        TINYPY_DECREF(src);
        exit(1);
    }
    TINYPY_DECREF(src);
    walk(&co);
    CodeObject__dtor(&co);
}
int main(int argc, char** argv) {
    py_initialize();
    compile("def gen(x):\n"
            "    try:\n"
            "        try:\n"
            "            yield x\n"
            "        except ValueError:\n"
            "            yield 2\n"
            "    except Exception:\n"
            "        yield 3\n"
            "async def coro(x):\n"
            "    async with x as y:\n"
            "        async for z in y:\n"
            "            await z\n"
            "            return z\n", "hir_control_smoke.py");
    assert(catches && resumes && !rejected);
    for(int i = 1; i < argc; ++i) {
        FILE* file = fopen(argv[i], "rb");
        if(!file || fseek(file, 0, SEEK_END)) return 1;
        long n = ftell(file);
        if(n < 0 || fseek(file, 0, SEEK_SET)) return 1;
        char* source = malloc((size_t)n + 1);
        if(!source || fread(source, 1, (size_t)n, file) != (size_t)n) return 1;
        fclose(file);
        source[n] = '\0';
        compile(source, argv[i]);
        free(source);
    }
    py_finalize();
    printf("HIR structural control: %u bodies, %u special, %u rejected, %u protected sites, %u resume sites\n", bodies, special, rejected, catches, resumes);
    printf("Implicit edge-state values verified: %llu\n",state_values);
    printf("Dominance graph: %llu points, %llu arcs; %llu canonical origins, %llu local targets\n",
           graph_points,graph_arcs,canonical_values,local_targets);
    printf("VM payloads: %llu incoming bindings, %llu uses\n",payload_targets,payload_uses);
    return rejected ? 1 : 0;
}
