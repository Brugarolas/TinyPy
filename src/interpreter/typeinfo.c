#include <stdlib.h>
#include <string.h>
#include "tinypy/common/utils.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/interpreter/vm.h"
#include <assert.h>
#include <string.h>

_Static_assert((TINYPY_MAGIC_CACHE_SIZE & (TINYPY_MAGIC_CACHE_SIZE - 1)) == 0,
               "TINYPY_MAGIC_CACHE_SIZE must be a power of two");

static inline size_t tinypy_magic_cache_index(py_Name name) {
    uintptr_t x = (uintptr_t)name;
    x >>= 3;
    x ^= x >> 11;
    return (size_t)x & (TINYPY_MAGIC_CACHE_SIZE - 1);
}

void tinypy_tpresolvemagics(py_TypeInfo* ti) {
    assert(!ti->building);
    py_Ref f = tinypy_tpfindname(ti, __new__);
    assert(f != NULL);  // `object.__new__` is always reachable
    /* `__new__` is a static method whether it says so or not: written as
     * one (`@staticmethod`, or `cls.__new__ = staticmethod(f)` after the
     * class was made) it is called as the function it wraps. */
    if(f->type == tp_staticmethod) f = py_getslot(f, 0);
    ti->cached_new = *f;
    py_Ref g = tinypy_tpfindname(ti, __init__);
    /* list and set are filled by their __new__; their __init__ exists for subclasses. */
    if(g != NULL && (ti->index == tp_list || ti->index == tp_set)) g = NULL;
    ti->cached_init = g ? *g : *py_NIL();
    ti->magics_version = tinypy_current_vm->type_version;
}

py_ItemRef tinypy_tpfindname(py_TypeInfo* ti, py_Name name) {
    assert(ti != NULL);
    py_Ref res = py_getdict(&ti->self, name);
    if(res) return res;
    const TypePointer* types = (const TypePointer*)tinypy_current_vm->types.data;
    for(int i = 1; i < ti->mro_count; i++) {
        res = py_getdict(&types[ti->mro[i]].ti->self, name);
        if(res) return res;
    }
    return NULL;
}

py_ItemRef tinypy_tpfindname_from(const py_TypeInfo* ti, int from, py_Name name) {
    const TypePointer* types = (const TypePointer*)tinypy_current_vm->types.data;
    for(int i = from; i < ti->mro_count; i++) {
        py_Ref res = py_getdict(&types[ti->mro[i]].ti->self, name);
        if(res) return res;
    }
    return NULL;
}

int tinypy_mro_index(const py_TypeInfo* ti, py_Type cls) {
    for(int i = 0; i < ti->mro_count; i++) {
        if(ti->mro[i] == cls) return i;
    }
    return -1;
}

/* mro = [self] + base's MRO; bases = [base]. */
static void type_single_base_mro(py_TypeInfo* self, py_Type base) {
    free(self->mro);
    free(self->bases);
    const py_TypeInfo* base_ti = base ? tinypy_typeinfo(base) : NULL;
    const int n = base_ti ? base_ti->mro_count : 0;
    self->mro = (py_Type*)malloc((size_t)(n + 1) * sizeof(py_Type));
    self->mro[0] = self->index;
    if(n) memcpy(self->mro + 1, base_ti->mro, (size_t)n * sizeof(py_Type));
    self->mro_count = n + 1;
    self->bases = (py_Type*)malloc(sizeof(py_Type));
    self->bases[0] = base;
    self->base_count = base ? 1 : 0;
}

/*
 * C3 linearization: merge the bases' MROs and the list of bases, taking at
 * each step the first head that appears in no other sequence's tail.
 */
static bool mro_linearize(py_Type self_index, const py_Type* bases, int count, py_Type** out_mro, int* out_n) {
    int total = 1 + count;
    for(int i = 0; i < count; i++) total += tinypy_typeinfo(bases[i])->mro_count;
    py_Type* out = (py_Type*)malloc((size_t)total * sizeof(py_Type));
    /* The sequences: each base's MRO, then the bases themselves. */
    const int nseq = count + 1;
    const py_Type** seq = (const py_Type**)malloc((size_t)nseq * sizeof(py_Type*));
    int* len = (int*)malloc((size_t)nseq * sizeof(int));
    int* pos = (int*)calloc((size_t)nseq, sizeof(int));
    if(out == NULL || seq == NULL || len == NULL || pos == NULL) {
        free(out); free(seq); free(len); free(pos);
        return false;
    }
    for(int i = 0; i < count; i++) {
        const py_TypeInfo* b = tinypy_typeinfo(bases[i]);
        seq[i] = b->mro;
        len[i] = b->mro_count;
    }
    seq[count] = bases;
    len[count] = count;
    int n = 0;
    out[n++] = self_index;
    bool ok = true;
    while(true) {
        bool remaining = false;
        py_Type pick = 0;
        bool found = false;
        for(int i = 0; i < nseq && !found; i++) {
            if(pos[i] >= len[i]) continue;
            remaining = true;
            const py_Type head = seq[i][pos[i]];
            bool in_tail = false;
            for(int j = 0; j < nseq && !in_tail; j++) {
                for(int k = pos[j] + 1; k < len[j]; k++) {
                    if(seq[j][k] == head) {
                        in_tail = true;
                        break;
                    }
                }
            }
            if(!in_tail) {
                pick = head;
                found = true;
            }
        }
        if(!remaining) break;
        if(!found) {
            ok = false;
            break;
        }
        out[n++] = pick;
        for(int i = 0; i < nseq; i++) {
            if(pos[i] < len[i] && seq[i][pos[i]] == pick) pos[i]++;
        }
    }
    free(seq); free(len); free(pos);
    if(!ok) {
        free(out);
        return false;
    }
    *out_mro = out;
    *out_n = n;
    return true;
}

bool tinypy_mro_check(const py_Type* bases, int count) {
    if(count <= 1) return true;
    py_Type* mro;
    int n;
    if(!mro_linearize(0, bases, count, &mro, &n)) return false;
    free(mro);
    return true;
}

bool tinypy_type_set_bases(py_TypeInfo* ti, const py_Type* bases, int count) {
    if(count <= 1) {
        type_single_base_mro(ti, count ? bases[0] : 0);
        return true;
    }
    py_Type* mro;
    int n;
    if(!mro_linearize(ti->index, bases, count, &mro, &n)) return false;
    free(ti->mro);
    free(ti->bases);
    ti->mro = mro;
    ti->mro_count = n;
    ti->bases = (py_Type*)malloc((size_t)count * sizeof(py_Type));
    memcpy(ti->bases, bases, (size_t)count * sizeof(py_Type));
    ti->base_count = count;
    return true;
}

void tinypy_type_built(py_TypeInfo* ti) {
    if(!ti->building) return;
    ti->building = false;
    /* Whatever was resolved for it meanwhile predates part of its namespace. */
    ti->magics_version = 0;
    ti->descriptor_version = 0;
    ti->equality_version = 0;
    ti->truth_version = 0;
    memset(ti->magic_cache, 0, sizeof(ti->magic_cache));
}

py_ItemRef tinypy_tpfindmagic_cached(py_TypeInfo* ti, py_Name name) {
    assert(ti != NULL);
    assert(name != NULL);

    VM* vm = tinypy_current_vm;
    assert(!ti->building); /* nothing holds a class that is still being made */
    py_MagicCacheEntry* entry = &ti->magic_cache[tinypy_magic_cache_index(name)];
    uint64_t version = vm->type_version;

    if(entry->name == name && entry->version == version) {
        return entry->value;
    }

    py_ItemRef value = tinypy_tpfindname(ti, name);
    entry->name = name;
    entry->value = value;
    entry->version = version;
    return value;
}

int tinypy_type_equality_resolve(py_TypeInfo* ti) {
    py_ItemRef eq = tinypy_tpfindname(ti, __eq__);
    py_ItemRef ne = tinypy_tpfindname(ti, __ne__);
    int kind = TINYPY_EQUALITY_OTHER;
    if(eq != NULL && ne != NULL && eq->type == tp_nativefunc && ne->type == tp_nativefunc) {
        if(eq->_cfunc == tinypy_object__eq__ && ne->_cfunc == tinypy_object__ne__) {
            kind = TINYPY_EQUALITY_IDENTITY;
        } else {
            switch(ti->index) {
                case tp_int: case tp_float: case tp_bool: case tp_str: case tp_bytes: case tp_list:
                case tp_tuple: case tp_dict: case tp_set: case tp_frozenset: case tp_range:
                    kind = TINYPY_EQUALITY_BUILTIN;
                    break;
                default: break;
            }
        }
    }
    ti->equality = (uint8_t)kind;
    ti->equality_version = tinypy_current_vm->type_version;
    return kind;
}

bool tinypy_type_truth_resolve(py_TypeInfo* ti) {
    ti->always_true = tinypy_tpfindname(ti, __bool__) == NULL && tinypy_tpfindname(ti, __len__) == NULL;
    ti->truth_version = tinypy_current_vm->type_version;
    return ti->always_true;
}

py_TypeInfo* tinypy_descrtype(py_Ref descriptor) {
    py_TypeInfo* ti = tinypy_typeinfo(descriptor->type);
    if(ti->descriptor_version != tinypy_current_vm->type_version) {
        ti->descr_get = tinypy_tpfindname(ti, __get__);
        ti->descr_set = tinypy_tpfindname(ti, __set__);
        ti->descr_delete = tinypy_tpfindname(ti, __delete__);
        ti->descriptor_version = tinypy_current_vm->type_version;
    }
    return ti;
}

bool tinypy_is_data_descriptor(py_Ref descriptor) {
    if(descriptor == NULL) return false;
    if(descriptor->type == tp_property) return true;
    py_TypeInfo* ti = tinypy_descrtype(descriptor);
    return ti->descr_set != NULL || ti->descr_delete != NULL;
}

TINYPY_INLINE py_TypeInfo* tinypy_typeinfo(py_Type type) {
#ifndef NDEBUG
    int length = tinypy_current_vm->types.length;
    if(type <= 0 || type >= length) {
        c11__abort("type index %d is out of bounds (0, %d)", type, length);
    }
#endif
    return c11__getitem(TypePointer, &tinypy_current_vm->types, type).ti;
}

static void py_TypeInfo__common_init(py_Name name,
                                     py_Type base,
                                     py_Type index,
                                     const py_GlobalRef module,
                                     void (*dtor)(void*),
                                     bool is_python,
                                     bool is_final,
                                     py_TypeInfo* self,
                                     py_TValue* typeobject) {
    py_TypeInfo* base_ti = base ? tinypy_typeinfo(base) : NULL;
    /* Native subtypes of final types (bigint under int) are the runtime's own. */
    if(base_ti && base_ti->is_final && is_python) {
        c11__abort("type '%s' is not an acceptable base type", py_name2str(base_ti->name));
    }

    self->name = name;
    self->index = index;
    self->base = base;
    self->base_ti = base_ti;
    type_single_base_mro(self, base);

    py_assign(&self->self, typeobject);
    self->module = module ? module : py_NIL();

    if(!dtor && base) dtor = base_ti->dtor;
    self->is_python = is_python;
    self->is_final = is_final;
    self->virtual_id = 0;
    self->has_del = base_ti && base_ti->has_del;
    self->class_statement = false;
    self->is_exception = base_ti && base_ti->is_exception;

    self->getattribute = NULL;
    self->setattribute = NULL;
    self->delattribute = NULL;
    self->getunboundmethod = NULL;

    self->cached_new = *py_NIL();
    self->cached_init = *py_NIL();
    self->building = false;
    self->equality_version = 0;
    self->equality = 0;
    self->truth_version = 0;
    self->always_true = 0;
    self->magics_version = 0;  // never resolved
    memset(self->magic_cache, 0, sizeof(self->magic_cache));
    self->descriptor_version = 0;
    self->descr_get = self->descr_set = self->descr_delete = NULL;
    self->annotations = *py_NIL();
    self->dtor = dtor;
    self->on_end_subclass = NULL;
}

py_Type tinypy_newtype(const char* name,
                   py_Type base,
                   const py_GlobalRef module,
                   void (*dtor)(void*),
                   bool is_python,
                   bool is_final) {
    py_Type index = tinypy_current_vm->types.length;
    py_TypeInfo* self = py_newobject(py_retval(), tp_type, -1, sizeof(py_TypeInfo));
    self->mro = NULL;
    self->bases = NULL;
    py_TypeInfo__common_init(py_name(name),
                             base,
                             index,
                             module,
                             dtor,
                             is_python,
                             is_final,
                             self,
                             py_retval());
    TypePointer* pointer = c11_vector__emplace(&tinypy_current_vm->types);
    pointer->ti = self;
    pointer->dtor = self->dtor;
    pointer->lazy_dtor = false;
    tinypy_type_update_hooks(index);
    /* Native types are rescanned unless audited (VM__ctor); Python classes add
     * only shape-backed attributes, which are barriered. */
    pointer->python_layout = is_python;
    pointer->gc_barriered = is_python && base != 0 &&
                            c11__getitem(TypePointer, &tinypy_current_vm->types, base).gc_barriered;
    pointer->gc_movable = is_python && base != 0 &&
                          c11__getitem(TypePointer, &tinypy_current_vm->types, base).gc_movable;
    return index;
}

py_Type tinypy_newtypewithmode(py_Name name,
                           py_Type base,
                           const py_GlobalRef module,
                           void (*dtor)(void*),
                           bool is_python,
                           bool is_final,
                           enum py_CompileMode mode) {
    if(mode == RELOAD_MODE && module != NULL) {
        py_ItemRef old_class = py_getdict(module, name);
        if(old_class != NULL && py_istype(old_class, tp_type)) {
#ifndef NDEBUG
            const char* name_cstr = py_name2str(name);
            (void)name_cstr;  // avoid unused warning
#endif
            py_cleardict(old_class);
            py_TypeInfo* self = py_touserdata(old_class);
            py_Type index = self->index;
            py_TypeInfo__common_init(name,
                                     base,
                                     index,
                                     module,
                                     dtor,
                                     is_python,
                                     is_final,
                                     self,
                                     &self->self);
            TypePointer* pointer = c11__at(TypePointer, &tinypy_current_vm->types, index);
            pointer->ti = self;
            pointer->dtor = self->dtor;
            pointer->lazy_dtor = false;
            tinypy_type_update_hooks(index);
            pointer->python_layout = is_python;
            pointer->gc_barriered = is_python && base != 0 &&
                                    c11__getitem(TypePointer, &tinypy_current_vm->types, base).gc_barriered;
            pointer->gc_movable = is_python && base != 0 &&
                                  c11__getitem(TypePointer, &tinypy_current_vm->types, base).gc_movable;
            return index;
        }
    }

    return tinypy_newtype(py_name2str(name), base, module, dtor, is_python, is_final);
}
