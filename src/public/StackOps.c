#include "tinypy/tinypy.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/jitbridge.h"

TINYPY_INLINE py_Ref(py_peek)(int i) {
    assert(i <= 0);
    return tinypy_current_vm->stack.sp + i;
}

TINYPY_INLINE void(py_push)(py_Ref src) {
    VM* vm = tinypy_current_vm;
    *vm->stack.sp++ = *src;
}

TINYPY_INLINE void(py_pushnil)() {
    VM* vm = tinypy_current_vm;
    py_newnil(vm->stack.sp++);
}

TINYPY_INLINE void(py_pushnone)() {
    VM* vm = tinypy_current_vm;
    py_newnone(vm->stack.sp++);
}

TINYPY_INLINE void py_pushname(py_Name name) {
    VM* vm = tinypy_current_vm;
    py_newint(vm->stack.sp++, (uintptr_t)name);
}

TINYPY_INLINE void(py_pop)() {
    VM* vm = tinypy_current_vm;
    vm->stack.sp--;
}

TINYPY_INLINE void(py_shrink)(int n) {
    VM* vm = tinypy_current_vm;
    vm->stack.sp -= n;
}

TINYPY_INLINE py_Ref(py_pushtmp)() {
    /* Empty until the caller fills it: the collector traces every slot below
     * the stack pointer, and what an earlier call left there may be gone. */
    VM* vm = tinypy_current_vm;
    py_Ref slot = vm->stack.sp++;
    py_newnil(slot);
    return slot;
}

TINYPY_INLINE bool py_pushmethod(py_Name name) {
    bool ok = tinypy_loadmethod(py_peek(-1), name);
    if(ok) tinypy_current_vm->stack.sp++;
    return ok;
}

bool py_pusheval(const char* expr, py_GlobalRef module) {
    bool ok = py_exec(expr, "<string>", EVAL_MODE, module);
    if(!ok) return false;
    py_push(py_retval());
    return true;
}

TINYPY_INLINE bool py_vectorcall(uint16_t argc, uint16_t kwargc) {
    return VM__vectorcall(tinypy_current_vm, argc, kwargc) != RES_ERROR;
}

bool py_call(py_Ref f, int argc, py_Ref argv) {
    if(f->type == tp_nativefunc) {
        return py_callcfunc(f->_cfunc, argc, argv);
    } else {
        VM* vm = tinypy_current_vm;
        if(f->type == tp_function && vm->regjit_hooks != NULL && vm->regjit_hooks->call != NULL) {
            int result = vm->regjit_hooks->call(vm, f, argc, argv);
            if(result >= 0) return result != 0;
        }
        py_push(f);
        py_pushnil();
        for(int i = 0; i < argc; i++)
            py_push(py_offset(argv, i));
        bool ok = py_vectorcall(argc, 0);
        return ok;
    }
}

#ifndef NDEBUG
bool py_callcfunc(py_CFunction f, int argc, py_Ref argv) {
    if(py_checkexc()) {
        const char* name = py_tpname(tinypy_current_vm->unhandled_exc.type);
        c11__abort("unhandled exception `%s` was set!", name);
    }
    py_StackRef p0 = py_peek(0);
    // NOTE: sometimes users are using `py_retval()` to pass `argv`
    // It will be reset to `nil` and cause an exception
    py_newnil(py_retval());
    bool ok = f(argc, argv);
    if(!ok) {
        if(!py_checkexc()) { c11__abort("py_CFunction returns `false` but no exception is set!"); }
        return false;
    }
    if(py_peek(0) != p0) {
        c11__abort("py_CFunction corrupts the stack! Did you forget to call `py_pop()`?");
    }
    if(py_isnil(py_retval())) {
        c11__abort(
            "py_CFunction returns nothing! Did you forget to call `py_newnone(py_retval())`?");
    }
    if(py_checkexc()) {
        const char* name = py_tpname(tinypy_current_vm->unhandled_exc.type);
        c11__abort("py_CFunction returns `true`, but `%s` was set!", name);
    }
    return true;
}
#endif

bool py_tpcall(py_Type type, int argc, py_Ref argv) {
    return py_call(py_tpobject(type), argc, argv);
}

bool py_binaryop(py_Ref lhs, py_Ref rhs, py_Name op, py_Name rop) {
    py_push(lhs);
    py_push(rhs);
    bool ok = tinypy_stack_binaryop(tinypy_current_vm, op, rop);
    py_shrink(2);
    return ok;
}

bool tinypy_loadmethod(py_StackRef self, py_Name name) {
    // NOTE: `out` and `out_self` may overlap with `self`
    py_Type type;

    if(name == __new__) {
        // __new__ acts like a @staticmethod
        if(self->type == tp_type) {
            // T.__new__(...)
            type = py_totype(self);
        } else if(self->type == tp_super) {
            // super().__new__(...): the __new__ after the proxy's class in the receiver's MRO
            const py_Type start = *(py_Type*)py_touserdata(self);
            py_Ref receiver = py_getslot(self, 0);
            const py_TypeInfo* owner = tinypy_typeinfo(receiver->type == tp_type ? py_totype(receiver) : receiver->type);
            const int at = tinypy_mro_index(owner, start);
            py_Ref cls_var = at < 0 ? NULL : tinypy_tpfindname_from(owner, at + 1, name);
            if(cls_var == NULL) return false;
            if(cls_var->type == tp_staticmethod) cls_var = py_getslot(cls_var, 0);
            self[0] = *cls_var;
            self[1] = *py_NIL();
            return true;
        } else {
            // invalid usage of `__new__`
            return false;
        }
        py_Ref cls_var = py_tpfindmagic(type, name);
        if(cls_var) {
            /* (written as a static method, it is the function it wraps) */
            if(cls_var->type == tp_staticmethod) cls_var = py_getslot(cls_var, 0);
            self[0] = *cls_var;
            self[1] = *py_NIL();
            return true;
        }
        return false;
    }

    py_TValue self_bak;  // to avoid overlapping
    /* super(): the lookup starts after the proxy's class in the instance's MRO. */
    const py_TypeInfo* super_owner = NULL;
    int super_from = 0;
    if(py_istype(self, tp_super)) {
        const py_Type start = *(py_Type*)py_touserdata(self);
        // BUG: here we modify `self` which refers to the stack directly
        // If `tinypy_loadmethod` fails, `self` will be corrupted
        self_bak = *py_getslot(self, 0);
        super_owner = tinypy_typeinfo(self_bak.type == tp_type ? py_totype(&self_bak) : self_bak.type);
        const int at = tinypy_mro_index(super_owner, start);
        if(at < 0) return false;
        super_from = at + 1;
        type = super_from < super_owner->mro_count ? super_owner->mro[super_from] : tp_object;
    } else {
        type = self->type;
        self_bak = *self;
    }

    py_TypeInfo* ti = tinypy_typeinfo(type);
    if(self->type != tp_super && ti->getattribute) return false;

    /*
     * `Class.name(...)`: the class's own MRO comes before its metaclass, whose
     * methods (e.g. type.__getitem__ for `dict[int]`) only apply when the class
     * does not define the name. Read from a class, functions stay unbound.
     */
    py_Ref meta_var = type == tp_type && self_bak.type == tp_type ? tinypy_tpfindname(ti, name) : NULL;
    /* ...except metaclass data descriptors, as in py_getattr(). */
    if(type == tp_type && self_bak.type == tp_type && !tinypy_is_data_descriptor(meta_var)) {
        py_Ref attr = tinypy_tpfindname(py_touserdata(&self_bak), name);
        if(attr != NULL) {
            switch(attr->type) {
                case tp_staticmethod:
                    self[0] = *py_getslot(attr, 0);
                    self[1] = *py_NIL();
                    return true;
                case tp_classmethod:
                    self[0] = *py_getslot(attr, 0);
                    self[1] = self_bak;
                    return true;
                default:
                    if(tinypy_descrtype(attr)->descr_get != NULL) return false;
                    self[0] = *attr;
                    self[1] = *py_NIL();
                    return true;
            }
        }
    }

    if(ti->getunboundmethod) {
        bool ok = ti->getunboundmethod(self, name);
        if(ok) {
            assert(py_retval()->type == tp_nativefunc || py_retval()->type == tp_function);
            self[0] = *py_retval();
            self[1] = self_bak;
            return true;
        } else {
            return false;
        }
    }

    py_Ref cls_var = super_owner ? tinypy_tpfindname_from(super_owner, super_from, name)
                                 : tinypy_tpfindname(ti, name);
    if(cls_var != NULL) {
        // Methods are non-data descriptors: an instance attribute with the same
        // name shadows them. Let the caller fall back to a full getattr.
        if(type == self_bak.type && self_bak.type != tp_type && self_bak.is_ptr &&
           PyObject__has_namespace(self_bak._obj) && py_getdict(&self_bak, name) != NULL) {
            return false;
        }
        /* super() with a class receiver (a classmethod): functions stay
         * unbound and classmethods bind to that class; with an instance,
         * classmethods bind to the instance's class. */
        const bool class_receiver = super_owner != NULL && self_bak.type == tp_type;
        switch(cls_var->type) {
            case tp_function:
            case tp_nativefunc: {
                self[0] = *cls_var;
                self[1] = class_receiver ? *py_NIL() : self_bak;
                break;
            }
            case tp_staticmethod:
                self[0] = *py_getslot(cls_var, 0);
                self[1] = *py_NIL();
                break;
            case tp_classmethod:
                self[0] = *py_getslot(cls_var, 0);
                self[1] = class_receiver ? self_bak : super_owner ? super_owner->self : ti->self;
                break;
            default: return false;
        }
        return true;
    }
    return false;
}

bool tinypy_callmagic(py_Name name, int argc, py_Ref argv) {
    assert(argc >= 1);
    // assert(py_ismagicname(name));
    py_Ref tmp = py_tpfindmagic(argv->type, name);
    if(!tmp) return AttributeError(argv, name);
    return py_call(tmp, argc, argv);
}
