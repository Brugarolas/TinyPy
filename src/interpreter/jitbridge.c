#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/memo.h"
#include "tinypy/interpreter/types.h"

#include <string.h>

bool RegJit__construct(VM* vm, py_Type type, int argc, py_Ref argv) {
    return vm->regjit_hooks != NULL && vm->regjit_hooks->construct != NULL &&
           vm->regjit_hooks->construct(vm, type, argc, argv);
}

void RegJit__class_moved(VM* vm, const struct ShapeArena* arena) {
    if(vm != NULL && vm->regjit_hooks != NULL && vm->regjit_hooks->class_moved != NULL)
        vm->regjit_hooks->class_moved(vm, arena, vm->regjit_userdata);
}

void RegJit__set_hooks(VM* vm, const RegJitHooks* hooks, void* userdata) {
    if(vm == NULL) return;
    vm->regjit_hooks = hooks;
    vm->regjit_userdata = userdata;
}

void RegJit__force_frame(VM* vm, py_Frame* frame) {
    if(vm == NULL || frame == NULL || vm->regjit_hooks == NULL || vm->regjit_hooks->force == NULL)
        return;
    vm->regjit_hooks->force(vm, frame, vm->regjit_userdata);
}

void RegJit__release_code(VM* vm, RegCode* code) {
    if(code == NULL || code->jit_code == NULL) return;
    if(vm != NULL && vm->regjit_hooks != NULL && vm->regjit_hooks->release != NULL) {
        vm->regjit_hooks->release(vm, code, vm->regjit_userdata);
    }
    code->jit_code = NULL;
}

uint64_t RegJit__args_kind(const py_TValue* args, unsigned argc) {
    uint64_t hash = UINT64_C(0x9E3779B97F4A7C15);
    for(unsigned i = 0; i < argc; i++) {
        const py_TValue* value = &args[i];
        uint64_t type = (uint64_t)(uint16_t)value->type;
        if(value->type == tp_list) {
            type |= (uint64_t)(uint16_t)((const List*)py_touserdata((py_Ref)value))->item_type << 16;
        } else if(value->type == tp_tuple && py_tuple_len((py_Ref)value) > 0) {
            type |= (uint64_t)(uint16_t)py_tuple_getitem((py_Ref)value, 0)->type << 16;
        }
        hash = (hash ^ type) * UINT64_C(0x100000001B3);
    }
    return hash != 0 ? hash : 1;
}

/*
 * A call of a function that is profiled begins (RegCode::jit_profile_kind).
 * A function called with ints and with floats in turn, whose loops are short
 * (hot after several calls), had both at every site when its code was asked
 * for, and code compiled from both is for neither: its entries left, the
 * second code was compiled from the same two, and the function ended up
 * with the interpreter. So a profile is of the calls of one kind, the first
 * that came; a call of another is not put down (its frame is
 * RegCode::jit_profile_skip, which the profile's records look at). When
 * only others come (REG_PROFILE_OTHERS in a row), the profile begins again
 * with theirs; a function that goes on like that (REG_PROFILE_SWITCHES) is
 * profiled as it comes.
 */
static void profiled_entry(VM* vm, const FuncDecl* decl, RegCode* code) {
    const py_Frame* frame = vm->top_frame;
    code->jit_profile_skip = NULL;
    code->jit_profile_asks = 0;
    code->jit_profile_asked = -1;
    if(code->jit_code != NULL && vm->regjit_hooks->profiled_call != NULL) {
        vm->regjit_hooks->profiled_call(vm, code, false, vm->regjit_userdata);
        if(code->function_jit_state != (uint8_t)REG_JIT_COLD) return;
    }
    if(frame == NULL || decl->type != FuncType_SIMPLE || frame->co != &decl->code || frame->locals == NULL ||
       frame->is_locals_special || decl->args.length > code->nregs)
        return;
    if(!code->jit_profile_fixed && code->jit_profile_switches >= REG_PROFILE_SWITCHES) return;
    const uint64_t kind = RegJit__args_kind(frame->locals, (unsigned)decl->args.length);
    if(code->jit_profile_kind == 0) code->jit_profile_kind = kind;
    if(kind == code->jit_profile_kind) {
        code->jit_profile_others = 0;
        return;
    }
    if(code->jit_profile_fixed) {
        /* For a second code: the first one is for this call, most likely. */
        code->jit_profile_skip = frame;
        if(code->jit_code != NULL && vm->regjit_hooks->profiled_call != NULL)
            vm->regjit_hooks->profiled_call(vm, code, true, vm->regjit_userdata);
        return;
    }
    if(++code->jit_profile_others >= REG_PROFILE_OTHERS) {
        RegProfile__forget_sites(code);
        code->jit_profile_others = 0;
        /* (The last time: of no kind from now on.) */
        code->jit_profile_kind = ++code->jit_profile_switches < REG_PROFILE_SWITCHES ? kind : 0;
        return;
    }
    code->jit_profile_skip = frame;
}

void RegJit__resumed(VM* vm, RegCode* code) {
    if(code->function_jit_state != (uint8_t)REG_JIT_COLD || code->jit_profile_kind == 0) return;
    const py_Frame* frame = vm->top_frame;
    if(frame == NULL || frame->is_locals_special || frame->locals == NULL || frame->p0->type != tp_function) return;
    const Function* fn = (const Function*)py_touserdata(frame->p0);
    const FuncDecl* decl = fn->decl;
    if(decl == NULL || &decl->code != frame->co || decl->type != FuncType_SIMPLE || decl->args.length > code->nregs ||
       (!code->jit_profile_fixed && code->jit_profile_switches >= REG_PROFILE_SWITCHES))
        return;
    if(RegJit__args_kind(frame->locals, (unsigned)decl->args.length) != code->jit_profile_kind) {
        code->jit_profile_skip = frame;
        code->jit_profile_asks = 0;
        code->jit_profile_asked = -1;
    } else if(code->jit_profile_skip == (const void*)frame) {
        code->jit_profile_skip = NULL;
    }
}

void RegJit__profiled_entry(VM* vm, FuncDecl* decl, RegCode* code) {
    const bool hot = RegProfile__function_entry(code);
    if(decl != NULL && vm->regjit_hooks != NULL && vm->regjit_hooks->compile != NULL &&
       code->function_jit_state == (uint8_t)REG_JIT_COLD)
        profiled_entry(vm, decl, code);
    if(hot) (void)RegJit__request_function(vm, decl, code);
}

bool RegJit__request_function(VM* vm, FuncDecl* decl, RegCode* code) {
    if(vm == NULL || decl == NULL || code == NULL || vm->regjit_hooks == NULL ||
       vm->regjit_hooks->compile == NULL)
        return false;
    if(code->function_jit_state != (uint8_t)REG_JIT_COLD ||
       code->function_hotness < TINYPY_JIT_FUNCTION_THRESHOLD)
        return code->function_jit_state == (uint8_t)REG_JIT_COMPILED;
    if(code->function_hotness < TINYPY_JIT_FUNCTION_THRESHOLD + TINYPY_MEMO_JIT_DEFER && Memo__defers_jit(code))
        return false;

    RegJitCompileRequest request;
    memset(&request, 0, sizeof(request));
    request.kind = REG_JIT_COMPILE_FUNCTION;
    request.decl = decl;
    request.code = code;
    request.loop_header_pc = -1;
    request.loop_header_source_ip = -1;
    RegProfile__view(code, &request.profile);

    code->function_jit_state = (uint8_t)REG_JIT_REQUESTED;
    bool installed = vm->regjit_hooks->compile(vm, &request, vm->regjit_userdata);
    code->function_jit_state = (uint8_t)(installed ? REG_JIT_COMPILED : REG_JIT_DISABLED);
    code->jit_profile_skip = NULL;
    return installed;
}

bool RegJit__request_loop(VM* vm, FuncDecl* decl, RegCode* code, RegLoopProfile* loop) {
    if(vm == NULL || decl == NULL || code == NULL || loop == NULL || vm->regjit_hooks == NULL ||
       vm->regjit_hooks->compile == NULL)
        return false;
    if(loop->state != REG_JIT_COLD || loop->hotness < TINYPY_JIT_LOOP_THRESHOLD)
        return loop->state == REG_JIT_COMPILED;
    if(loop->hotness < TINYPY_JIT_LOOP_THRESHOLD + TINYPY_MEMO_JIT_DEFER && Memo__defers_jit(code))
        return false;
    if(code->function_jit_state == (uint8_t)REG_JIT_COLD && code->jit_profile_skip != NULL &&
       code->jit_profile_skip == (const void*)vm->top_frame) {
        /* A loop of a call that is not profiled (profiled_entry): the code
         * is to be made in a call of the kind the profile is of, with its
         * frame at hand. Unless this loop goes on and on (it asks again, ten
         * trips later): the call is profiled from here then, as it always
         * was. */
        loop->hotness = 0;
        if(code->jit_profile_asked != loop->header_pc) {
            code->jit_profile_asked = loop->header_pc;
            code->jit_profile_asks = 0;
        }
        if(++code->jit_profile_asks >= REG_PROFILE_ASKS) code->jit_profile_skip = NULL;
        return false;
    }

    RegJitCompileRequest request;
    memset(&request, 0, sizeof(request));
    request.kind = REG_JIT_COMPILE_LOOP;
    request.decl = decl;
    request.code = code;
    request.loop_header_pc = loop->header_pc;
    request.loop_header_source_ip = loop->source_ip;
    RegProfile__view(code, &request.profile);

    loop->state = REG_JIT_REQUESTED;
    bool installed = vm->regjit_hooks->compile(vm, &request, vm->regjit_userdata);
    loop->state = installed ? REG_JIT_COMPILED : REG_JIT_DISABLED;
    /*
     * A compile request always produces code for the whole function, so the
     * function entry is available as well. This also ends per-op profiling for
     * this code (it only runs while the function is still cold).
     */
    if(code->function_jit_state == (uint8_t)REG_JIT_COLD) {
        code->function_jit_state = (uint8_t)(installed ? REG_JIT_COMPILED : REG_JIT_DISABLED);
    }
    return installed;
}

bool RegJit__enter_function(VM* vm,
                            py_Frame* frame,
                            RegCode* code,
                            RegJitExit* exit) {
    if(vm == NULL || frame == NULL || code == NULL || exit == NULL ||
       code->function_jit_state != (uint8_t)REG_JIT_COMPILED || vm->regjit_hooks == NULL ||
       vm->regjit_hooks->enter_function == NULL)
        return false;
    exit->kind = REG_JIT_EXIT_RESUME;
    exit->resume_pc = 0;
    exit->disable = false;
    bool ran = vm->regjit_hooks->enter_function(vm, frame, code, exit, vm->regjit_userdata);
    if(!ran && exit->disable) code->function_jit_state = (uint8_t)REG_JIT_DISABLED;
    return ran;
}

bool RegJit__enter_at(VM* vm, py_Frame* frame, RegCode* code, int32_t pc, RegJitExit* exit) {
    if(vm == NULL || frame == NULL || code == NULL || exit == NULL || vm->regjit_hooks == NULL ||
       vm->regjit_hooks->enter_loop == NULL || code->function_jit_state != (uint8_t)REG_JIT_COMPILED)
        return false;
    exit->kind = REG_JIT_EXIT_RESUME;
    exit->resume_pc = pc;
    exit->disable = false;
    return vm->regjit_hooks->enter_loop(vm, frame, code, pc, exit, vm->regjit_userdata);
}

bool RegJit__enter_loop(VM* vm,
                        py_Frame* frame,
                        RegCode* code,
                        int32_t header_pc,
                        RegJitExit* exit) {
    if(vm == NULL || frame == NULL || code == NULL || exit == NULL || vm->regjit_hooks == NULL ||
       vm->regjit_hooks->enter_loop == NULL)
        return false;
    RegLoopProfile* loop = (RegLoopProfile*)RegProfile__loop(code, header_pc);
    if(loop == NULL || loop->state != REG_JIT_COMPILED) return false;
    exit->kind = REG_JIT_EXIT_RESUME;
    exit->resume_pc = header_pc;
    exit->disable = false;
    bool ran = vm->regjit_hooks->enter_loop(vm, frame, code, header_pc, exit, vm->regjit_userdata);
    if(!ran && exit->disable) loop->state = REG_JIT_DISABLED;
    return ran;
}
