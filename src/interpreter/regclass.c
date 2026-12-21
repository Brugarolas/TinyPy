/*
 * Classes whose instances the lowering may keep virtual (hir_class.h): the
 * VM's registry, the qualification check, the speculation a lowering asks for
 * and the recheck when a namespace changes.
 */
#include "tinypy/compiler/hir_class.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/vm.h"

#include <stdio.h>
#include <string.h>

typedef struct PyHirClassTable {
    uint8_t count;
    PyHirClass* entries[PY_HIR_CLASS_MAX]; /* entries[id - 1] */
} PyHirClassTable;

/* __init__'s body, from its source operations: stores of its arguments (or
 * scalar constants) into attributes of self, then `return None`. Fills the
 * fields in first-store order; false if the body does anything else. */
static bool class_init_fields(const FuncDecl* decl, unsigned argc, PyHirClass* c) {
    const CodeObject* co = &decl->code;
    const int32_t n = co->source_words.length;
    if(n < 1 || n > 64 || PyHirSource__count(co) != n) return false;
    enum { SELF = -2, NONE = -3 };
    int value = NONE, object = NONE; /* argument index, SELF, -1 (constant) or NONE */
    py_TValue constant;
    uint8_t used = 0; /* arguments stored into some field */
    c->field_count = 0;
    for(int32_t ip = 0; ip < n; ++ip) {
        const PyHirSourceHeader h = PyHirSource__header(co, ip);
        int loaded = NONE;
        switch((Opcode)h.opcode) {
            case OP_NO_OP: continue;
            case OP_LOAD_FAST:
                if(h.immediate > argc) return false;
                loaded = h.immediate == 0 ? SELF : (int)h.immediate - 1;
                break;
            case OP_LOAD_SMALL_INT: py_newint(&constant, (int16_t)h.immediate); loaded = -1; break;
            case OP_LOAD_NONE: py_newnone(&constant); loaded = -1; break;
            case OP_LOAD_TRUE: case OP_LOAD_FALSE: py_newbool(&constant, h.opcode == OP_LOAD_TRUE); loaded = -1; break;
            case OP_LOAD_CONST: {
                if(h.immediate >= co->consts.length) return false;
                constant = c11__getitem(py_TValue, &co->consts, h.immediate);
                if(constant.type != tp_int && constant.type != tp_float && constant.type != tp_bool &&
                   constant.type != tp_NoneType) return false;
                loaded = -1;
                break;
            }
            case OP_STORE_SELF_ATTR: case OP_STORE_ATTR: {
                if(h.opcode == OP_STORE_ATTR ? object != SELF : value == NONE || object != NONE) return false;
                if(h.opcode == OP_STORE_ATTR) object = NONE;
                if(value == NONE || value == SELF || h.immediate >= co->names.length) return false;
                const py_Name name = c11__getitem(py_Name, &co->names, h.immediate);
                PyHirClassField* field = NULL;
                for(unsigned i = 0; i < c->field_count; ++i)
                    if(c->fields[i].name == name) field = &c->fields[i];
                if(!field) {
                    if(c->field_count >= PY_HIR_CLASS_MAX_FIELDS) return false;
                    field = &c->fields[c->field_count++];
                    field->name = name;
                }
                field->component = (int8_t)value;
                if(value >= 0) py_newnil(&field->constant);
                else field->constant = constant;
                value = NONE;
                continue;
            }
            case OP_RETURN_VALUE:
                /* `return` without a value (any immediate but BC_NOARG), or `return None`. */
                if(value != NONE || object != NONE) {
                    if(h.immediate != BC_NOARG || object != NONE || value != -1 || constant.type != tp_NoneType)
                        return false;
                } else if(h.immediate == BC_NOARG) return false;
                goto done;
            default: return false;
        }
        /* At most a value then self on the operand stack. */
        if(value == NONE) value = loaded;
        else if(object == NONE && loaded == SELF) object = SELF;
        else return false;
    }
    return false;
done:
    /* Each argument in one field at most: a materialization calls the class
     * again with the fields' current values. */
    for(unsigned i = 0; i < c->field_count; ++i) {
        const int k = c->fields[i].component;
        if(k < 0) continue;
        if(used & (1u << k)) return false;
        used |= (uint8_t)(1u << k);
    }
    return true;
}

/* Does `ti` still construct its instances as `c` says (same __init__)? With
 * c->init NULL, analyzes the current __init__ for `argc` arguments into c. */
static bool class_qualifies(VM* vm, py_TypeInfo* ti, unsigned argc, PyHirClass* c) {
    if(!ti->is_python || ti->getattribute || ti->setattribute || ti->has_del || ti->self.type != tp_type ||
       argc > PY_HIR_CLASS_MAX_ARGS) return false;
    if(ti->magics_version != vm->type_version) tinypy_tpresolvemagics(ti);
    if(ti->cached_new.type != tp_nativefunc || ti->cached_new._cfunc != tinypy__object_new ||
       ti->cached_init.type != tp_function) return false;
    const Function* init = py_touserdata(&ti->cached_init);
    if(init->cfunc || !init->decl || init->decl->type != FuncType_SIMPLE ||
       init->decl->args.length != (int)argc + 1) return false;
    if(c->init) {
        if(init->decl != c->init) return false;
    } else if(!class_init_fields(init->decl, argc, c)) return false;
    /* A data descriptor (a property, say) would intercept the stores and reads. */
    for(unsigned i = 0; i < c->field_count; ++i) {
        py_Ref cls_var = tinypy_tpfindname(ti, c->fields[i].name);
        if(cls_var && tinypy_is_data_descriptor(cls_var)) return false;
    }
    return true;
}

/* The function whose code is being lowered (RegVM__ensure_code runs from a
 * call that already set curr_function, or for the top frame). */
static const Function* class_lowering_function(VM* vm, const CodeObject* co) {
    if(vm->curr_function && vm->curr_function->type == tp_function) {
        const Function* fn = py_touserdata(vm->curr_function);
        if(fn->decl && &fn->decl->code == co) return fn;
    }
    py_Frame* frame = vm->top_frame;
    if(frame && frame->p0 && frame->p0->type == tp_function) {
        const Function* fn = py_touserdata(frame->p0);
        if(fn->decl && &fn->decl->code == co) return fn;
    }
    return NULL;
}

static uint8_t class_speculate(const CodeObject* co, uint16_t load_opcode, uint16_t name, unsigned argc) {
    VM* vm = tinypy_current_vm;
    if(!vm || !co || name >= co->names.length || argc > PY_HIR_CLASS_MAX_ARGS ||
       (load_opcode != OP_LOAD_GLOBAL && load_opcode != OP_LOAD_NONLOCAL)) return 0;
    const Function* fn = class_lowering_function(vm, co);
    if(!fn) return 0;
    const py_Name key = c11__getitem(py_Name, &co->names, name);
    /* The lookup order of LOAD_NONLOCAL (a closure cell first) and LOAD_GLOBAL. */
    py_Ref value = NULL;
    if(load_opcode == OP_LOAD_NONLOCAL && fn->closure) value = NameDict__try_get(fn->closure, key);
    if(!value && fn->globals.type == tp_module) value = py_getdict((py_Ref)&fn->globals, key);
    if(!value && fn->globals.type != tp_module) return 0; /* a dict: leave it alone */
    if(!value) value = py_getdict(vm->builtins, key);
    if(!value || value->type != tp_type) return 0;
    py_TypeInfo* ti = py_touserdata(value);
    PyHirClassTable* table = vm->hir_classes;
    if(ti->virtual_id) {
        const PyHirClass* c = table ? table->entries[ti->virtual_id - 1] : NULL;
        return c && c->argc == argc ? c->id : 0;
    }
    if(table) /* registered once and no longer qualifying: never again */
        for(unsigned i = 0; i < table->count; ++i)
            if(table->entries[i]->type == ti->index) return 0;
    if(table && table->count >= PY_HIR_CLASS_MAX) return 0;
    PyHirClass candidate;
    memset(&candidate, 0, sizeof(candidate));
    if(!class_qualifies(vm, ti, argc, &candidate)) return 0;
    if(!table) {
        table = py_malloc(sizeof(*table));
        if(!table) return 0;
        memset(table, 0, sizeof(*table));
        vm->hir_classes = table;
    }
    PyHirClass* c = py_malloc(sizeof(*c));
    if(!c) return 0;
    *c = candidate;
    c->type = ti->index;
    c->argc = (uint8_t)argc;
    c->id = (uint8_t)(table->count + 1u);
    c->init = ((const Function*)py_touserdata(&ti->cached_init))->decl;
    TINYPY_INCREF(c->init);
    table->entries[table->count++] = c;
    ti->virtual_id = c->id;
    /* What the guards compare the class with (OP_GUARD_CTOR). */
    py_setdict(vm->builtins, PyHirClass__guard_name(c->id), &ti->self);
    return c->id;
}

static const PyHirClass* class_get(uint8_t id) {
    VM* vm = tinypy_current_vm;
    PyHirClassTable* table = vm ? vm->hir_classes : NULL;
    return table && id >= 1 && id <= table->count ? table->entries[id - 1] : NULL;
}

static py_Name class_guard_name(uint8_t id) {
    char name[24];
    snprintf(name, sizeof(name), "__vclass_%u__", (unsigned)id);
    return py_name(name);
}

void RegVM__classes_install(void) {
    static const PyHirClassHooks hooks = {class_speculate, class_get, class_guard_name};
    PyHirClass__install(&hooks);
}

void RegVM__class_changed(VM* self, py_Type type) {
    PyHirClassTable* table = self->hir_classes;
    bool dropped = false;
    for(unsigned i = 0; table && i < table->count; ++i) {
        PyHirClass* c = table->entries[i];
        py_TypeInfo* ti = tinypy_typeinfo(c->type);
        if(!ti->virtual_id) continue;
        bool affected = false;
        for(py_TypeInfo* t = ti; t && !affected; t = t->base_ti) affected = t->index == type;
        if(!affected || class_qualifies(self, ti, c->argc, c)) continue;
        ti->virtual_id = 0;
        py_setdict(self->builtins, PyHirClass__guard_name(c->id), py_None());
        dropped = true;
    }
    /* Virtual instances of it exist only in fast copies: they leave at their
     * next resume guard, their instances materialized as constructed. */
    if(dropped) RegVM__force_all_frames(self);
}

void RegVM__classes_destroy(VM* self) {
    PyHirClassTable* table = self->hir_classes;
    if(!table) return;
    for(unsigned i = 0; i < table->count; ++i) {
        TINYPY_DECREF(table->entries[i]->init);
        py_free(table->entries[i]);
    }
    py_free(table);
    self->hir_classes = NULL;
}

/* An instance of `c` built as its __init__ would, from the arguments in
 * `args` (RegVM__force_frame). */
void RegVM__class_build(const PyHirClass* c, const py_TValue* args, py_OutRef out) {
    py_newobject(out, c->type, TINYPY_OBJ_SHAPED_SLOTS, 0);
    for(unsigned i = 0; i < c->field_count; ++i) {
        const PyHirClassField* f = &c->fields[i];
        py_TValue value = f->component >= 0 ? args[f->component] : f->constant;
        py_setdict(out, f->name, &value);
    }
}
