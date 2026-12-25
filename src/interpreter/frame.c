#include "tinypy/compiler/hir_source.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/frame.h"
#include "tinypy/common/memorypool.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/objects/base.h"
#include "tinypy/objects/codeobject.h"
#include "tinypy/objects/exception.h"
#include "tinypy/tinypy.h"
#include <stdbool.h>
#include <assert.h>

void FastLocals__to_dict(py_TValue* locals, const CodeObject* co) {
    py_StackRef dict = py_pushtmp();
    py_newdict(dict);
    c11__foreach(c11_smallmap_n2d_KV, &co->varnames_inv, entry) {
        /* Hidden locals of inline comprehensions (`.x`, `.1`); `.0` is a
         * generator expression's argument. */
        const char* name = py_name2str(entry->key);
        if(name[0] == '.' && !(name[1] == '0' && name[2] == '\0')) continue;
        py_TValue* value = &locals[entry->value];
        if(value->type == tp_cell) value = py_getslot(value, 0);
        if(!py_isnil(value)) {
            bool ok = py_dict_setitem(dict, py_name2ref(entry->key), value);
            assert(ok);
            (void)ok;
        }
    }
    py_assign(py_retval(), dict);
    py_pop();
}

static void Frame__init(py_Frame* self,
                        const CodeObject* co,
                        py_StackRef p0,
                        py_GlobalRef module,
                        py_Ref globals,
                        py_Ref locals,
                        bool is_locals_special,
                        FrameStorageKind storage_kind) {
    assert(module->type == tp_module);
    assert(globals->type == tp_module || globals->type == tp_dict);
    if(is_locals_special) {
        assert(locals->type == tp_nil || locals->type == tp_locals || locals->type == tp_dict);
    }
    self->f_back = NULL;
    self->co = co;
    self->p0 = p0;
    self->module = module;
    self->globals = globals;
    self->locals = locals;
    self->is_locals_special = is_locals_special;
    self->ip = -1;
    self->storage_kind = (uint8_t)storage_kind;
    c11_vector__ctor(&self->exc_stack, sizeof(FrameExcInfo));
}

py_Frame* Frame__new(const CodeObject* co,
                     py_StackRef p0,
                     py_GlobalRef module,
                     py_Ref globals,
                     py_Ref locals,
                     bool is_locals_special) {
    py_Frame* self = FixedMemoryPool__alloc(&tinypy_current_vm->pool_frame);
    Frame__init(self,
                co,
                p0,
                module,
                globals,
                locals,
                is_locals_special,
                FRAME_STORAGE_POOL);
    return self;
}

void Frame__delete(py_Frame* self) {
    /* A frame left from inside a handler (return, a generator dropped there). */
    if(self->exc_stack.length > 0) {
        const FrameExcInfo* entries = self->exc_stack.data;
        for(int i = 0; i < self->exc_stack.length; i++)
            if(!py_isnil(&entries[i].exc)) tinypy_current_vm->handled_exceptions--;
    }
    c11_vector__dtor(&self->exc_stack);
    if(self->storage_kind == FRAME_STORAGE_POOL) {
        FixedMemoryPool__dealloc(&tinypy_current_vm->pool_frame, self);
    }
}

int32_t Frame__find_handler(py_Frame* self, py_Ref exc) {
    FrameExcInfo* p = self->exc_stack.data;
    for(int i = self->exc_stack.length - 1; i >= 0; i--) {
        if(py_isnil(&p[i].exc)) {
            // A nil `exc` means RBC_HANDLE_EXCEPTION has not run for this entry,
            // i.e. we are still inside its `try` body, so it can take over.
            // Anything raised from an `except <expr>` or from a handler body
            // finds `exc` already set and falls through to the outer entry.
            /* Handled here: a later re-raise starts a fresh caller chain. */
            if(exc->is_ptr) ((BaseException*)py_touserdata(exc))->skip_caller_frame = false;
            return p[i].handler;
        }
        tinypy_current_vm->handled_exceptions--;
        self->exc_stack.length--;
    }
    return -1;
}

void Frame__begin_try(py_Frame* self, int32_t handler) {
    FrameExcInfo* info = c11_vector__emplace(&self->exc_stack);
    info->handler = handler;
    py_newnil(&info->exc);
}

FrameExcInfo* Frame__top_exc_info(py_Frame* self) {
    if(self->exc_stack.length == 0) return NULL;
    return &c11_vector__back(FrameExcInfo, &self->exc_stack);
}

py_Ref Frame__handled_exception(const py_Frame* self) {
    /* No handler is running anywhere (VM::handled_exceptions): the usual
     * case, answered without visiting every frame of a deep stack. */
    const bool none = tinypy_current_vm->handled_exceptions == 0;
#ifdef NDEBUG
    if(none) return NULL;
#endif
    for(; self; self = self->f_back) {
        FrameExcInfo* entries = self->exc_stack.data;
        for(int i = self->exc_stack.length - 1; i >= 0; i--)
            if(!py_isnil(&entries[i].exc)) {
                assert(!none);
                return &entries[i].exc;
            }
    }
    return NULL;
}

void Frame__gc_mark(py_Frame* self, c11_vector* p_stack) {
    tinypy__mark_value(self->globals);
    if(self->is_locals_special) tinypy__mark_value(self->locals);
    CodeObject__gc_mark(self->co, p_stack);
    c11__foreach(FrameExcInfo, &self->exc_stack, info) { tinypy__mark_value(&info->exc); }
}

int Frame__lineno(const py_Frame* self) {
    int ip = self->ip;
    if(ip >= 0) {
        return PyHirSource__location(self->co, ip).lineno;
    }
    if(!self->is_locals_special) return self->co->start_line;
    return 0;
}

int Frame__iblock(const py_Frame* self) {
    int ip = self->ip;
    if(ip < 0) return -1;
    return PyHirSource__location(self->co, ip).iblock;
}

int Frame__getglobal(py_Frame* self, py_Name name) {
    if(self->globals->type == tp_module) {
        py_ItemRef item = py_getdict(self->globals, name);
        if(item != NULL) {
            py_assign(py_retval(), item);
            return 1;
        }
        return 0;
    } else {
        return py_dict_getitem(self->globals, py_name2ref(name));
    }
}

bool Frame__setglobal(py_Frame* self, py_Name name, py_TValue* val) {
    if(self->globals->type == tp_module) {
        py_setdict(self->globals, name, val);
        return true;
    } else {
        return py_dict_setitem(self->globals, py_name2ref(name), val);
    }
}

int Frame__delglobal(py_Frame* self, py_Name name) {
    if(self->globals->type == tp_module) {
        bool found = py_deldict(self->globals, name);
        return found ? 1 : 0;
    } else {
        return py_dict_delitem(self->globals, py_name2ref(name));
    }
}

py_StackRef Frame__getlocal_noproxy(py_Frame* self, py_Name name) {
    assert(!self->is_locals_special);
    /* The caller may read or write the slot: no binding of it stays virtual. */
    RegVM__force_frame(tinypy_current_vm, self);
    int index = c11_smallmap_n2d__get(&self->co->varnames_inv, name, -1);
    if(index == -1) return NULL;
    py_Ref value = &self->locals[index];
    if(value->type == tp_cell) {
        /* This mutable C-API pointer may survive a collection. Cells are
         * rescanned while old so raw writes also remain visible to the GC. */
        PyObject__pin(value->_obj);
        return py_getslot(value, 0);
    }
    return value;
}

py_Ref Frame__getclosure(py_Frame* self, py_Name name) {
    if(self->is_locals_special) return NULL;
    assert(self->p0->type == tp_function);
    Function* ud = py_touserdata(self->p0);
    if(ud->closure == NULL) return NULL;
    py_Ref value = NameDict__try_get(ud->closure, name);
    return value && value->type == tp_cell ? py_getslot(value, 0) : value;
}

SourceLocation Frame__source_location(py_Frame* self) {
    SourceLocation loc;
    loc.lineno = Frame__lineno(self);
    loc.src = self->co->src;
    return loc;
}
