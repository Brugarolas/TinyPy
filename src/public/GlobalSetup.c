#include "tinypy/objects/codeobject.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/tinypy.h"

#include "tinypy/common/utils.h"
#include "tinypy/common/executable_path.h"
#include "tinypy/common/name.h"
#include "tinypy/debugger/dap.h"
#include "tinypy/interpreter/vm.h"
#include <stdlib.h>

#if TINYPY_USE_MIMALLOC
void tinypy_mimalloc_configure(void); /* build/large_blocks.c */
#endif

TINYPY_THREAD_LOCAL VM* tinypy_current_vm;

static bool tinypy_initialized;
static bool tinypy_finalized;

static VM tinypy_default_vm;

/* VM has cache-line aligned members (the value stack): malloc only guarantees
 * 16 bytes, so over-allocate and keep the original pointer just before it. */
static VM* vm_alloc(void) {
    const size_t align = _Alignof(VM);
    char* raw = py_malloc(sizeof(VM) + align + sizeof(void*));
    if(raw == NULL) c11__abort("out of memory");
    uintptr_t start = ((uintptr_t)raw + sizeof(void*) + align - 1) & ~(uintptr_t)(align - 1);
    ((void**)start)[-1] = raw;
    return (VM*)start;
}

static void vm_free(VM* vm) { py_free(((void**)vm)[-1]); }
static VM* tinypy_all_vm[16];
static py_TValue _True, _False, _None, _NIL;
/* mimalloc's functions in the mimalloc build (build/mimalloc_override.h). */
static py_AppCallbacks tinypy_app_callbacks = {
    .malloc = malloc,
    .realloc = realloc,
    .free = free,
};

void py_initialize() {
    c11__rtassert(!tinypy_finalized);

    if(tinypy_initialized) {
        // c11__abort("py_initialize() can only be called once!");
        return;
    }

#if TINYPY_USE_MIMALLOC
    tinypy_mimalloc_configure();
#endif

#if TINYPY_ENABLE_OS
    py_AppCallbacks* callbacks = py_appcallbacks();
    callbacks->debugger_waitforattach = dap_waitforattach;
    callbacks->debugger_status = dap_status;
    callbacks->debugger_exceptionbreakpoint = dap_exceptionbreakpoint;
    callbacks->debugger_exit = dap_exit;
#endif

    tinypy_names_initialize();

    // check endianness
    int x = 1;
    bool is_little_endian = *(char*)&x == 1;
    if(!is_little_endian) c11__abort("is_little_endian != true");

    _Static_assert(sizeof(py_TValue) == 16, "sizeof(py_TValue) != 16");
    _Static_assert(offsetof(py_TValue, _i64) == 8, "offsetof(py_TValue, _i64) != 8");
    _Static_assert(offsetof(py_TValue, extra) == 4, "offsetof(py_TValue, extra) != 4");

    // check sizes
    _Static_assert(sizeof(float) == 4, "");
    _Static_assert(sizeof(double) == 8, "");

    tinypy_current_vm = tinypy_all_vm[0] = &tinypy_default_vm;

    // initialize some convenient references
    py_newbool(&_True, true);
    py_newbool(&_False, false);
    py_newnone(&_None);
    py_newnil(&_NIL);
    VM__ctor(&tinypy_default_vm);

    tinypy_initialized = true;
}

void py_finalize() {
    if(tinypy_finalized) c11__abort("py_finalize() can only be called once!");
    tinypy_finalized = true;

    for(int i = 1; i < 16; i++) {
        VM* vm = tinypy_all_vm[i];
        if(vm) {
            // temp fix https://github.com/tinypy/tinypy/issues/315
            // TODO: refactor VM__ctor and VM__dtor
            tinypy_current_vm = vm;
            VM__dtor(vm);
            vm_free(vm);
        }
    }
    tinypy_current_vm = &tinypy_default_vm;
    VM__dtor(&tinypy_default_vm);
    tinypy_current_vm = NULL;

    tinypy_names_finalize();
}

int VM__index(VM* self) {
    for(int i = 0; i < 16; i++) {
        if(tinypy_all_vm[i] == self) return i;
    }
    return -1;
}

int py_currentvm() { return VM__index(tinypy_current_vm); }

void py_switchvm(int index) {
    if(index < 0 || index >= 16) c11__abort("invalid vm index");
    if(!tinypy_all_vm[index]) {
        tinypy_current_vm = tinypy_all_vm[index] = vm_alloc();
        memset(tinypy_current_vm, 0, sizeof(VM));
        VM__ctor(tinypy_all_vm[index]);
    } else {
        tinypy_current_vm = tinypy_all_vm[index];
    }
}

void py_resetvm() {
    VM* vm = tinypy_current_vm;
    VM__dtor(vm);
    memset(vm, 0, sizeof(VM));
    VM__ctor(vm);
}

void py_resetallvm() {
    for(int i = 0; i < 16; i++) {
        py_switchvm(i);
        py_resetvm();
    }
    py_switchvm(0);
}

void* py_getvmctx() { return tinypy_current_vm->ctx; }

void py_setvmctx(void* ctx) { tinypy_current_vm->ctx = ctx; }

py_Callbacks* py_callbacks() { return &tinypy_current_vm->callbacks; }

py_AppCallbacks* py_appcallbacks() { return &tinypy_app_callbacks; }

/////////////////////////////

void py_sys_setargv(int argc, char** argv) {
    py_GlobalRef sys = py_getmodule("sys");
    py_Ref argv_list = py_getdict(sys, py_name("argv"));
    py_list_clear(argv_list);
    for(int i = 1; i < argc; i++) {
        py_newstr(py_list_emplace(argv_list), argv[i]);
    }
    char executable[4096];
    if(c11_executable_path(executable, sizeof(executable))) {
        py_newstr(py_getdict(sys, py_name("executable")), executable);
    }
}

void py_sys_settrace(py_TraceFunc func, bool reset) {
    TraceInfo* info = &tinypy_current_vm->trace_info;
    info->func = func;
    /* Traced frames must not keep locals virtual (scalar banks). */
    if(func != NULL) RegVM__force_all_frames(tinypy_current_vm);
    if(!reset) return;
    if(info->prev_loc.src) {
        TINYPY_DECREF(info->prev_loc.src);
        info->prev_loc.src = NULL;
    }
    info->prev_loc.lineno = -1;
}

int py_gc_collect() {
    ManagedHeap* heap = &tinypy_current_vm->heap;
    return ManagedHeap__collect(heap);
}

/////////////////////////////

void* py_malloc(size_t size) { return tinypy_app_callbacks.malloc(size); }

void* py_realloc(void* ptr, size_t size) { return tinypy_app_callbacks.realloc(ptr, size); }

void py_free(void* ptr) { tinypy_app_callbacks.free(ptr); }

/////////////////////////////

py_GlobalRef py_True() { return &_True; }

py_GlobalRef py_False() { return &_False; }

py_GlobalRef py_None() { return &_None; }

py_GlobalRef py_NIL() { return &_NIL; }

/////////////////////////////

const char* tinypy_opname(Opcode op) {
    const static char* OP_NAMES[] = {
#define OPCODE(name) #name,
#include "tinypy/xmacros/opcodes.h"
#undef OPCODE
    };
    return OP_NAMES[op];
}
