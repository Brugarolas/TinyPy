#include "tinypy/tinypy.h"

#include "tinypy/common/utils.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/objects/iterator.h"
#include "tinypy/common/sstream.h"
#include <limits.h>

static py_Type compact_type(const py_TValue* value) {
    return !value->is_ptr &&
                   (value->type == tp_bool || value->type == tp_int || value->type == tp_float)
               ? value->type
               : 0;
}

static void list_select_type(List* self, py_Type type) {
    self->item_type = type;
    self->elem_size = type == tp_bool                      ? 1
                      : type == tp_int || type == tp_float ? 8
                                                           : sizeof(py_TValue);
}

void List__ctor(List* self, int inline_bytes) {
    self->data = self->inline_buf;
    self->length = 0;
    self->capacity = 0;
    self->elem_size = sizeof(py_TValue);
    self->item_type = 0;
    self->exposed = false;
    self->inline_bytes = (uint8_t)inline_bytes;
    self->lazy = false;
}

/* Blocks the lists of the process hold, counted where asserts are compiled
 * in: gc.stats()['list_blocks'], for tests that look for leaks. Every buffer
 * of a list is allocated and freed through these. */
#ifndef NDEBUG
long tinypy__list_blocks;
#define List__COUNT_BLOCKS(n) (tinypy__list_blocks += (n))
#else
#define List__COUNT_BLOCKS(n) ((void)0)
#endif

static TINYPY_INLINE void* List__malloc(size_t bytes) {
    void* p = py_malloc(bytes);
    if(p != NULL) List__COUNT_BLOCKS(1);
    return p;
}

static TINYPY_INLINE void List__free(void* p) {
    if(p == NULL) return;
    List__COUNT_BLOCKS(-1);
    py_free(p);
}

/*
 * The list takes a buffer outside its object, of `bytes`: they count toward
 * the next collection, and from here on the list has something to free when
 * it dies. A list made by list_alloc() is not registered for finalization
 * when it is created (TypePointer::lazy_dtor): most short lists keep their
 * items inside the object for as long as they live. Its payload starts the
 * object's flex (no slots), which is how the object is found.
 */
static void List__owns(List* self, size_t bytes) {
    if(!self->lazy) {
        if(bytes != 0 && c11__vector_growth_hook != NULL) c11__vector_growth_hook(bytes);
        return;
    }
    self->lazy = false;
    PyObject* owner = (PyObject*)((char*)self - offsetof(PyObject, flex));
    assert(owner->type == tp_list && owner->slots == 0);
    ManagedHeap__first_block(owner, bytes);
}

/* The inline buffer for `bytes` of items: none when they do not fit. */
static int list_inline_bytes(size_t bytes) {
    if(bytes == 0) return 0;
    if(bytes <= 16) return 16;
    if(bytes <= TINYPY_LIST_INLINE_MAX) return TINYPY_LIST_INLINE_MAX;
    return 0;
}

static List* list_alloc(py_OutRef out, int inline_bytes) {
    List* ud = py_newobject(out, tp_list, 0, (int)sizeof(List) + inline_bytes);
    List__ctor(ud, inline_bytes);
    ud->lazy = !(out->_obj->gc_marked & (TINYPY_GC_FINALIZE | TINYPY_GC_LARGE));
    return ud;
}

void tinypy_newlist_sized(py_OutRef out, int count, int elem_size) {
    list_alloc(out, list_inline_bytes((size_t)count * (size_t)elem_size));
}

void List__dtor(List* self) {
    if(!List__is_inline(self)) List__free(self->data);
    self->data = self->inline_buf;
    self->length = 0;
    self->capacity = 0;
}

void List__release(List* self) { List__dtor(self); }

void List__reserve(List* self, int capacity) {
    if(capacity <= self->capacity) return;
    if(List__is_inline(self)) {
        const int inline_capacity = self->inline_bytes / self->elem_size;
        if(capacity <= inline_capacity) {
            self->capacity = inline_capacity;
            return;
        }
    }
    if(capacity < 4) capacity = 4; /* the heap minimum, kept for speed */
    const size_t bytes = (size_t)capacity * (size_t)self->elem_size;
    if(List__is_inline(self)) {
        void* data = List__malloc(bytes);
        if(data == NULL) c11__abort("List__reserve(): out of memory");
        memcpy(data, self->inline_buf, (size_t)self->length * (size_t)self->elem_size);
        self->data = data;
        List__owns(self, bytes);
    } else {
        self->data = py_realloc(self->data, bytes);
        if(self->data == NULL) c11__abort("List__reserve(): out of memory");
        if(c11__vector_growth_hook != NULL)
            c11__vector_growth_hook(bytes - (size_t)self->capacity * (size_t)self->elem_size);
    }
    self->capacity = capacity;
}

void List__grow(List* self) {
    /* The first growth of an inline list takes the whole inline buffer. */
    List__reserve(self, self->capacity ? c11_vector__nextcap(&self->vector) : 1);
}

void List__extend_raw(List* self, const void* items, int count) {
    if(count <= 0) return;
    if(self->length + count > self->capacity) {
        int capacity = self->capacity ? c11_vector__nextcap(&self->vector) : 1;
        if(capacity < self->length + count) capacity = self->length + count;
        List__reserve(self, capacity);
    }
    memcpy((char*)self->data + (size_t)self->length * (size_t)self->elem_size,
           items,
           (size_t)count * (size_t)self->elem_size);
    self->length += count;
}

void List__move(List* dst, List* src) {
    assert(dst->length == 0 && List__is_inline(dst));
    const int dst_inline = dst->inline_bytes;
    dst->length = src->length;
    dst->capacity = src->capacity;
    dst->elem_size = src->elem_size;
    dst->item_type = src->item_type;
    dst->exposed = src->exposed;
    if(List__is_inline(src)) {
        const size_t used = (size_t)src->length * (size_t)src->elem_size;
        if(used <= (size_t)dst_inline) {
            memcpy(dst->inline_buf, src->inline_buf, used);
            dst->data = dst->inline_buf;
            dst->capacity = dst_inline / dst->elem_size;
        } else {
            int capacity = src->length < 4 ? 4 : src->length;
            const size_t bytes = (size_t)capacity * (size_t)dst->elem_size;
            dst->data = List__malloc(bytes);
            if(dst->data == NULL) c11__abort("List__move(): out of memory");
            memcpy(dst->data, src->inline_buf, used);
            dst->capacity = capacity;
            List__owns(dst, bytes);
        }
    } else {
        List__owns(dst, 0);
        dst->data = src->data;
    }
    const bool lazy = src->lazy;
    List__ctor(src, src->inline_bytes);
    src->lazy = lazy;
}

void tinypy_list_generalize(List* self) {
    if(self->item_type == 0) return;
    const int n = self->length;
    if((size_t)n * sizeof(py_TValue) <= self->inline_bytes) {
        /* The general values fit inline: convert through a scratch copy. */
        py_TValue tmp[TINYPY_LIST_INLINE_MAX / sizeof(py_TValue)];
        for(int i = 0; i < n; i++)
            List__load(self, i, &tmp[i]);
        if(!List__is_inline(self)) {
            List__free(self->data);
            self->data = self->inline_buf;
        }
        memcpy(self->inline_buf, tmp, (size_t)n * sizeof(py_TValue));
        list_select_type(self, 0);
        self->capacity = self->inline_bytes / sizeof(py_TValue);
        return;
    }
    if(self->capacity < 4) self->capacity = 4;
    const size_t bytes = (size_t)self->capacity * sizeof(py_TValue);
    List__owns(self, 0);
    py_TValue* data = List__malloc(bytes);
    if(data == NULL) c11__abort("list generalization: out of memory");
    for(int i = 0; i < n; i++)
        List__load(self, i, &data[i]);
    const size_t before = List__is_inline(self) ? 0 : (size_t)self->capacity * (size_t)self->elem_size;
    if(c11__vector_growth_hook != NULL) c11__vector_growth_hook(bytes - before);
    if(!List__is_inline(self)) List__free(self->data);
    self->data = data;
    list_select_type(self, 0);
}

/* Select storage before the first append; exact types remain distinct. */
static void list_prepare_value(List* self, const py_TValue* value) {
    py_Type type = compact_type(value);
    if(self->length == 0 && !self->exposed && self->item_type != type) {
        List__release(self);
        list_select_type(self, type);
    } else if(self->item_type != 0 && self->item_type != type) {
        tinypy_list_generalize(self);
    }
}

void tinypy_list_read(py_Ref self, int index, py_OutRef out) {
    List__load(py_touserdata(self), index, out);
}

void py_newlist(py_OutRef out) {
    list_alloc(out, 0);
}

void py_newlistn(py_OutRef out, int n) {
    List* ud = list_alloc(out, list_inline_bytes((size_t)n * sizeof(py_TValue)));
    List__reserve(ud, n);
    ud->length = n;
    ud->exposed = true; /* The C caller initializes the general-value cells. */
}

void tinypy_list_from_values(py_OutRef out, const py_TValue* values, int count) {
    /* A register destination may overlap one of the source values. */
    py_TValue result;
    py_Type type = count ? compact_type(&values[0]) : 0;
    for(int i = 1; type && i < count; i++)
        if(compact_type(&values[i]) != type) type = 0;
    const int elem_size = type == tp_bool ? 1 : type ? 8 : (int)sizeof(py_TValue);
    List* list = list_alloc(&result, list_inline_bytes((size_t)count * (size_t)elem_size));
    list_select_type(list, type);
    List__reserve(list, count);
    for(int i = 0; i < count; i++)
        List__store(list, i, &values[i]);
    list->length = count;
    *out = result;
}

py_Ref py_list_data(py_Ref self) {
    List* ud = py_touserdata(self);
    tinypy_list_generalize(ud);
    ud->exposed = true;
    /* A caller may retain this mutable pointer across collections. */
    PyObject* obj = self->_obj;
    if(!(obj->gc_marked & TINYPY_GC_RESCAN)) {
        obj->gc_marked |= TINYPY_GC_RESCAN;
        if(obj->gc_marked & TINYPY_GC_MARK_MASK)
            c11_vector__push(PyObject*, &tinypy_current_vm->heap.marker.rescan, obj);
    }
    return ud->data;
}

py_Ref py_list_getitem(py_Ref self, int i) { return py_list_data(self) + i; }

void py_list_setitem(py_Ref self, int i, py_Ref val) {
    List* ud = py_touserdata(self);
    py_TValue value = *val; /* val may point into the buffer being replaced. */
    PyObject__write_barrier_value(self->_obj, val);
    if(!List__store(ud, i, &value)) {
        tinypy_list_generalize(ud);
        List__store(ud, i, &value);
    }
}

void py_list_delitem(py_Ref self, int i) {
    List* ud = py_touserdata(self);
    char* at = (char*)ud->data + (size_t)i * ud->elem_size;
    memmove(at, at + ud->elem_size, (size_t)(ud->length - i - 1) * ud->elem_size);
    ud->length--;
}

int py_list_len(py_Ref self) {
    List* ud = py_touserdata(self);
    return ud->length;
}

void py_list_swap(py_Ref self, int i, int j) {
    List* list = py_touserdata(self);
    char tmp[sizeof(py_TValue)];
    char* a = (char*)list->data + (size_t)i * list->elem_size;
    char* b = (char*)list->data + (size_t)j * list->elem_size;
    memcpy(tmp, a, list->elem_size);
    memcpy(a, b, list->elem_size);
    memcpy(b, tmp, list->elem_size);
}

void py_list_append(py_Ref self, py_Ref val) {
    List* ud = py_touserdata(self);
    py_TValue value = *val;
    PyObject__write_barrier_value(self->_obj, val);
    list_prepare_value(ud, &value);
    if(ud->length == ud->capacity) List__grow(ud);
    List__store(ud, ud->length++, &value);
}

py_ItemRef py_list_emplace(py_Ref self) {
    List* ud = py_touserdata(self);
    py_list_data(self);
    /* The caller stores into the new item. */
    PyObject__write_barrier(self->_obj);
    if(ud->length == ud->capacity) List__grow(ud);
    return (py_TValue*)ud->data + ud->length++;
}

void py_list_clear(py_Ref self) {
    List* ud = py_touserdata(self);
    c11_vector__clear(&ud->vector);
}

void py_list_insert(py_Ref self, int i, py_Ref val) {
    List* ud = py_touserdata(self);
    py_TValue value = *val;
    PyObject__write_barrier_value(self->_obj, val);
    list_prepare_value(ud, &value);
    if(ud->length == ud->capacity) List__grow(ud);
    char* at = (char*)ud->data + (size_t)i * ud->elem_size;
    memmove(at + ud->elem_size, at, (size_t)(ud->length - i) * ud->elem_size);
    List__store(ud, i, &value);
    ud->length++;
}

////////////////////////////////
bool tinypy_list__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_i64 res = py_list_len(py_arg(0));
    py_newint(py_retval(), res);
    return true;
}

static bool list__eq__(int argc, py_Ref argv) {
    return tinypy_wrapper__arrayequal(tp_list, argc, argv);
}

static bool list__lt__(int argc, py_Ref argv) { return tinypy_wrapper__arraycompare(tp_list, 0, argc, argv); }
static bool list__le__(int argc, py_Ref argv) { return tinypy_wrapper__arraycompare(tp_list, 1, argc, argv); }
static bool list__gt__(int argc, py_Ref argv) { return tinypy_wrapper__arraycompare(tp_list, 2, argc, argv); }
static bool list__ge__(int argc, py_Ref argv) { return tinypy_wrapper__arraycompare(tp_list, 3, argc, argv); }

static bool list__ne__(int argc, py_Ref argv) {
    if(!list__eq__(argc, argv)) return false;
    if(py_isbool(py_retval())) {
        bool res = py_tobool(py_retval());
        py_newbool(py_retval(), !res);
    }
    return true;
}

/* `list.__init__(self, iterable=())`, for classes derived from list: list
 * itself is filled by `__new__`, and its `__init__` is never looked up
 * (tinypy_tpresolvemagics), so `list(x)` stays one native call. */
bool tinypy_list__init__(int argc, py_Ref argv) {
    if(argc > 2) return TypeError("list expected at most 1 argument, got %d", argc - 1);
    List* self = py_touserdata(argv);
    self->length = 0;
    if(argc == 2 && !tinypy_list_extend(2, argv)) return false;
    py_newnone(py_retval());
    return true;
}

static bool list__new__(int argc, py_Ref argv) {
    const py_Type cls = py_totype(argv);
    if(cls != tp_list) {
        /* A subclass instance: a namespace for its attributes, then the list.
         * `__init__` (list's or its own) gives it its items. */
        List* ud = py_newobject(py_retval(), cls, -1, (int)sizeof(List));
        List__ctor(ud, 0);
        return true;
    }
    if(argc == 1) {
        py_newlist(py_retval());
        return true;
    }
    if(argc == 2) {
        if(py_arg(1)->type == tp_list) {
            List* source = py_touserdata(py_arg(1));
            List* target = list_alloc(py_retval(), list_inline_bytes((size_t)source->length * (size_t)source->elem_size));
            list_select_type(target, source->item_type);
            List__extend_raw(target, source->data, source->length);
            return true;
        }
        py_TValue* p;
        int length = tinypy_arrayview(py_arg(1), &p);
        if(length != -1) {
            tinypy_list_from_values(py_retval(), p, length);
            return true;
        }

        if(!py_iter(py_arg(1))) return false;

        py_Ref iter = py_pushtmp();
        py_Ref list = py_pushtmp();
        *iter = *py_retval();
        py_newlist(list);
        while(true) {
            int res = py_next(iter);
            if(res == -1) {
                py_shrink(2);
                return false;
            }
            if(!res) break;
            py_list_append(list, py_retval());
        }
        *py_retval() = *list;
        py_shrink(2);
        return true;
    }
    return TypeError("list() takes at most 1 argument");
}

bool tinypy_list__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    List* self = py_touserdata(py_arg(0));
    py_Ref _1 = py_arg(1);
    if(_1->type == tp_int) {
        py_i64 index = py_toint(py_arg(1));
        if(!tinypy__normalize_index_of(&index, self->length, "list index")) return false;
        List__load(self, (int)index, py_retval());
        return true;
    } else if(_1->type == tp_slice) {
        int start, stop, step;
        bool ok = tinypy__parse_int_slice(_1, self->length, &start, &stop, &step);
        if(!ok) return false;
        py_newlist(py_retval());
        List* list = py_touserdata(py_retval());
        list_select_type(list, self->item_type);
        TINYPY_SLICE_LOOP(i, start, stop, step) {
            List__extend_raw(list, (char*)self->data + (size_t)i * self->elem_size, 1);
        }
        return true;
    } else if(_1->type == tp_bigint) {
        return IndexError("cannot fit 'int' into an index-sized integer");
    } else {
        return TypeError("list indices must be integers");
    }
}

/* Is index `i` one of the slice's (already normalized by tinypy__parse_int_slice)? */
static bool slice_selects(int i, int start, int stop, int step) {
    if(step > 0) return i >= start && i < stop && (i - start) % step == 0;
    return i <= start && i > stop && (start - i) % -step == 0;
}

/* list[slice] = iterable. A plain slice is replaced by any number of items;
 * an extended one (a step) item by item, and the counts must agree. */
static bool list_assign_slice(py_Ref list, py_Ref slice, py_Ref iterable) {
    /* The items first: the iterable may be this list, or run code that changes it. */
    py_StackRef values = py_pushtmp();
    py_newlist(values);
    if(!py_iter(iterable)) {
        py_clearexc(NULL);
        py_pop();
        return TypeError("must assign iterable to extended slice");
    }
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    while(true) {
        int status = py_next(iterator);
        if(status < 0) {
            py_shrink(2);
            return false;
        }
        if(status == 0) break;
        py_list_append(values, py_retval());
    }
    py_pop();
    List* self = py_touserdata(list);
    int start, stop, step;
    if(!tinypy__parse_int_slice(slice, self->length, &start, &stop, &step)) {
        py_pop();
        return false;
    }
    const int count = py_list_len(values);
    py_TValue item;
    if(step != 1) {
        int selected = 0;
        TINYPY_SLICE_LOOP(i, start, stop, step) selected++;
        if(selected != count) {
            py_pop();
            return ValueError("attempt to assign sequence of size %d to extended slice of size %d", count, selected);
        }
        int k = 0;
        TINYPY_SLICE_LOOP(i, start, stop, step) py_list_setitem(list, i, py_list_getitem(values, k++));
        py_pop();
        return true;
    }
    if(stop < start) stop = start;
    py_StackRef tail = py_pushtmp();
    py_newlist(tail);
    for(int i = stop; i < self->length; i++) {
        self = py_touserdata(list);
        List__load(self, i, &item);
        py_list_append(tail, &item);
    }
    self = py_touserdata(list);
    self->length = start;
    for(int i = 0; i < count; i++) py_list_append(list, py_list_getitem(values, i));
    const int rest = py_list_len(tail);
    for(int i = 0; i < rest; i++) py_list_append(list, py_list_getitem(tail, i));
    py_shrink(2);
    return true;
}

bool tinypy_list__setitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    if(py_istype(py_arg(1), tp_slice)) {
        if(!list_assign_slice(py_arg(0), py_arg(1), py_arg(2))) return false;
        py_newnone(py_retval());
        return true;
    }
    if(py_arg(1)->type == tp_bigint) return IndexError("cannot fit 'int' into an index-sized integer");
    PY_CHECK_ARG_TYPE(1, tp_int);
    List* self = py_touserdata(py_arg(0));
    py_i64 index = py_toint(py_arg(1));
    if(!tinypy__normalize_index_of(&index, self->length, "list assignment index")) return false;
    py_list_setitem(py_arg(0), (int)index, py_arg(2));
    py_newnone(py_retval());
    return true;
}

static bool list__delitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    List* self = py_touserdata(py_arg(0));

    if(py_istype(py_arg(1), tp_slice)) {
        int start, stop, step;
        bool ok = tinypy__parse_int_slice(py_arg(1), self->length, &start, &stop, &step);
        if(!ok) return false;
        if(step != 1) {
            /* Keep the items the slice does not select. */
            py_StackRef kept = py_pushtmp();
            py_newlist(kept);
            py_TValue item;
            for(int i = 0; i < self->length; i++) {
                if(slice_selects(i, start, stop, step)) continue;
                self = py_touserdata(py_arg(0));
                List__load(self, i, &item);
                py_list_append(kept, &item);
            }
            self = py_touserdata(py_arg(0));
            self->length = 0;
            const int count = py_list_len(kept);
            for(int i = 0; i < count; i++) py_list_append(py_arg(0), py_list_getitem(kept, i));
            py_pop();
            py_newnone(py_retval());
            return true;
        }
        int n = stop - start;
        if(n > 0) {
            char* p = self->data;
            memmove(p + (size_t)start * self->elem_size,
                    p + (size_t)stop * self->elem_size,
                    (size_t)(self->length - stop) * self->elem_size);
            self->length -= n;
        }
        py_newnone(py_retval());
        return true;
    }

    if(py_arg(1)->type == tp_bigint) return IndexError("cannot fit 'int' into an index-sized integer");
    PY_CHECK_ARG_TYPE(1, tp_int);
    py_i64 index = py_toint(py_arg(1));
    if(!tinypy__normalize_index_of(&index, self->length, "list assignment index")) return false;
    py_list_delitem(py_arg(0), (int)index);
    py_newnone(py_retval());
    return true;
}

static bool list__add__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref _0 = py_arg(0);
    py_Ref _1 = py_arg(1);
    if(py_isinstance(_1, tp_list)) {
        List* list_0 = py_touserdata(_0);
        List* list_1 = py_touserdata(_1);
        List* list = list_alloc(py_retval(),
                                list_0->item_type == list_1->item_type
                                    ? list_inline_bytes((size_t)(list_0->length + list_1->length) * (size_t)list_0->elem_size)
                                    : 0);
        if(list_0->item_type == list_1->item_type) {
            list_select_type(list, list_0->item_type);
            List__extend_raw(list, list_0->data, list_0->length);
            List__extend_raw(list, list_1->data, list_1->length);
        } else {
            py_TValue value;
            for(int i = 0; i < list_0->length; i++) {
                List__load(list_0, i, &value);
                py_list_append(py_retval(), &value);
            }
            for(int i = 0; i < list_1->length; i++) {
                List__load(list_1, i, &value);
                py_list_append(py_retval(), &value);
            }
        }
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool list__mul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref _0 = py_arg(0);
    py_Ref _1 = py_arg(1);
    if(py_istype(_1, tp_int) || py_istype(_1, tp_bool)) { /* (a bool: an int in Python) */
        py_i64 n = py_istype(_1, tp_bool) ? (py_tobool(_1) ? 1 : 0) : py_toint(_1);
        List* list_0 = py_touserdata(_0);
        const size_t total = n > 0 ? (size_t)n * (size_t)list_0->length * (size_t)list_0->elem_size : 0;
        List* list = list_alloc(py_retval(), n > 0 && n <= TINYPY_LIST_INLINE_MAX ? list_inline_bytes(total) : 0);
        if(n <= 0 || list_0->length == 0) return true;
        if(n > INT_MAX / list_0->length ||
           (uint64_t)n > SIZE_MAX / (unsigned)list_0->elem_size / (unsigned)list_0->length)
            return ValueError("repeated list is too long");
        const int length = (int)n * list_0->length;
        list_select_type(list, list_0->item_type);
        List__reserve(list, length);
        /* Reserve once and double the initialized prefix. This preserves
         * shallow references without a call/growth check for every repeat.
         * Raw buffer allocation/copying cannot execute Python or collect. */
        char* data = list->data;
        if(list_0->length == 1 && list->item_type == tp_bool) {
            memset(data, *(uint8_t*)list_0->data, (size_t)length);
            list->length = length;
            return true;
        }
        int copied = list_0->length;
        memcpy(data, list_0->data, (size_t)copied * list->elem_size);
        while(copied < length) {
            const int chunk = copied < length - copied ? copied : length - copied;
            memcpy(data + (size_t)copied * list->elem_size, data, (size_t)chunk * list->elem_size);
            copied += chunk;
        }
        list->length = length;
    } else {
        py_newnotimplemented(py_retval());
    }
    return true;
}

static bool list__rmul__(int argc, py_Ref argv) { return list__mul__(argc, argv); }

bool tinypy_list_append(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_list_append(py_arg(0), py_arg(1));
    py_newnone(py_retval());
    return true;
}

static bool list__repr__(int argc, py_Ref argv) {
    List* self = py_touserdata(py_arg(0));
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    c11_sbuf__write_char(&buf, '[');
    for(int i = 0; i < self->length; i++) {
        py_TValue val;
        List__load(self, i, &val);
        bool ok = py_repr(&val);
        if(!ok) {
            c11_sbuf__dtor(&buf);
            return false;
        }
        c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
        self = py_touserdata(py_arg(0)); /* __repr__ may have collected. */
        if(i != self->length - 1) c11_sbuf__write_cstr(&buf, ", ");
    }
    c11_sbuf__write_char(&buf, ']');
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

bool tinypy_list_extend(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    List* self = py_touserdata(py_arg(0));
    if(py_arg(1)->type == tp_list) {
        List* source = py_touserdata(py_arg(1));
        int length = source->length;
        if(length > INT_MAX - self->length) return ValueError("extended list is too long");
        PyObject__write_barrier(py_arg(0)->_obj);
        if(self->length == 0 && !self->exposed && self->item_type != source->item_type) {
            List__release(self);
            list_select_type(self, source->item_type);
        }
        if(self->item_type == source->item_type) {
            List__reserve(self, self->length + length);
            /* Re-read source->data after reserve: extend(self) may realloc. */
            if(length)
                memcpy((char*)self->data + (size_t)self->length * self->elem_size,
                       source->data,
                       (size_t)length * self->elem_size);
            self->length += length;
        } else {
            for(int i = 0; i < length; i++) {
                py_TValue value;
                List__load(source, i, &value);
                py_list_append(py_arg(0), &value);
            }
        }
    } else if(py_arg(1)->type == tp_tuple) {
        int length = py_tuple_len(py_arg(1));
        for(int i = 0; i < length; i++)
            py_list_append(py_arg(0), py_tuple_getitem(py_arg(1), i));
    } else {
        if (!py_iter(py_arg(1))) return false;
        py_StackRef tmp_iter = py_pushtmp();
        py_assign(tmp_iter, py_retval());
        while(true) {
            int res = py_next(tmp_iter);
            if (res == 0) break;
            if(res == -1) {
                py_pop();
                return false;
            }
            assert(res == 1);
            /* py_next may have collected: log the list again if needed. */
            py_list_append(py_arg(0), py_retval());
        }
        py_pop();
    }
    py_newnone(py_retval());
    return true;
}

static bool list__iadd__(int argc, py_Ref argv) {
    if(!tinypy_list_extend(argc, argv)) return false;
    py_assign(py_retval(), argv);
    return true;
}

static bool list__imul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(py_arg(1)->type != tp_int && py_arg(1)->type != tp_bool) {
        py_newnotimplemented(py_retval());
        return true;
    }
    py_i64 n = py_arg(1)->type == tp_bool ? py_tobool(py_arg(1)) : py_toint(py_arg(1));
    List* list = py_touserdata(argv);
    if(n <= 0) py_list_clear(argv);
    else if(n > 1 && list->length) {
        if(n > INT_MAX / list->length ||
           (uint64_t)n > SIZE_MAX / (unsigned)list->elem_size / (unsigned)list->length)
            return ValueError("repeated list is too long");
        int copied = list->length, length = (int)n * copied;
        List__reserve(list, length);
        char* data = list->data;
        while(copied < length) {
            int chunk = copied < length - copied ? copied : length - copied;
            memcpy(data + (size_t)copied * list->elem_size, data, (size_t)chunk * list->elem_size);
            copied += chunk;
        }
        list->length = length;
    }
    py_assign(py_retval(), argv);
    return true;
}

static bool list_count(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    int count = 0;
    for(int i = 0; i < py_list_len(py_arg(0)); i++) {
        py_TValue value;
        tinypy_list_read(py_arg(0), (int)i, &value);
        int res = py_equal(&value, py_arg(1));
        if(res == -1) return false;
        if(res) count++;
    }
    py_newint(py_retval(), count);
    return true;
}

static bool list_clear(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_list_clear(py_arg(0));
    py_newnone(py_retval());
    return true;
}

static bool list_copy(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    List* self = py_touserdata(py_arg(0));
    List* list = list_alloc(py_retval(), list_inline_bytes((size_t)self->length * (size_t)self->elem_size));
    list_select_type(list, self->item_type);
    List__extend_raw(list, self->data, self->length);
    return true;
}

static bool list_index(int argc, py_Ref argv) {
    if(argc > 3) return TypeError("index() takes at most 3 arguments");
    py_i64 start = 0;
    if(argc == 3) {
        PY_CHECK_ARG_TYPE(2, tp_int);
        start = py_toint(py_arg(2));
        if(start < 0) start += py_list_len(py_arg(0));
        if(start < 0) start = 0;
    }
    for(py_i64 i = start; i < py_list_len(py_arg(0)); i++) {
        py_TValue value;
        tinypy_list_read(py_arg(0), (int)i, &value);
        int res = py_equal(&value, py_arg(1));
        if(res == -1) return false;
        if(res) {
            py_newint(py_retval(), i);
            return true;
        }
    }
    return ValueError("list.index(x): x not in list");
}

static bool list_reverse(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int n = py_list_len(py_arg(0));
    for(int i = 0; i < n / 2; i++)
        py_list_swap(py_arg(0), i, n - i - 1);
    py_newnone(py_retval());
    return true;
}

static bool list_remove(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    for(int i = 0; i < py_list_len(py_arg(0)); i++) {
        py_TValue value;
        tinypy_list_read(py_arg(0), (int)i, &value);
        int res = py_equal(&value, py_arg(1));
        if(res == -1) return false;
        if(res) {
            py_list_delitem(py_arg(0), i);
            py_newnone(py_retval());
            return true;
        }
    }
    return ValueError("list.remove(x): x not in list");
}

static bool list_pop(int argc, py_Ref argv) {
    py_i64 index;
    if(argc == 1) {
        index = -1;
    } else if(argc == 2) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        index = py_toint(py_arg(1));
    } else {
        return TypeError("pop() takes at most 2 arguments");
    }
    List* self = py_touserdata(py_arg(0));
    if(self->length == 0) return IndexError("pop from empty list");
    if(!tinypy__normalize_index_of(&index, self->length, "pop index")) return false;
    List__load(self, (int)index, py_retval());
    py_list_delitem(py_arg(0), (int)index);
    return true;
}

static bool list_insert(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    PY_CHECK_ARG_TYPE(1, tp_int);
    List* self = py_touserdata(py_arg(0));
    py_i64 index = py_toint(py_arg(1));
    if(index < 0) index += self->length;
    if(index < 0) index = 0;
    if(index > self->length) index = self->length;
    py_list_insert(py_arg(0), (int)index, py_arg(2));
    py_newnone(py_retval());
    return true;
}

static int lt_with_key(const void* a_, const void* b_, void* extra) {
    py_TValue* a = (py_TValue*)a_;
    py_TValue* b = (py_TValue*)b_;
    py_TValue* key = (py_TValue*)extra;
    if(!key) return py_less(a, b);
    VM* vm = tinypy_current_vm;
    // project a
    py_push(key);
    py_pushnil();
    py_push(a);
    if(!py_vectorcall(1, 0)) return -1;
    py_push(py_retval());
    // project b
    py_push(key);
    py_pushnil();
    py_push(b);
    if(!py_vectorcall(1, 0)) return -1;
    py_push(py_retval());
    // binary op
    bool ok = tinypy_stack_binaryop(vm, __lt__, __gt__);
    if(!ok) return -1;
    py_shrink(2);
    return py_bool(py_retval());
}

typedef struct {
    py_Type type;
    py_Ref key;
} CompactSort;

/* The merge buffer of a list this long or shorter is cells of the value stack. */
#define LIST_SORT_STACK_CELLS 128

/*
 * c11__stable_sort() for general values: the same merges in the same order,
 * through a buffer of the caller's (`n` cells, see tinypy_list_sort), with
 * the items moved as the values they are. An item is in `items`, in the
 * buffer or in both whenever a comparison runs, and the buffer holds nothing
 * but copies of items and what it held at the start.
 */
static bool list_merge_sort(py_TValue* items, py_TValue* buffer, int n, py_Ref key) {
    for(int seg = 1; seg < n; seg *= 2) {
        for(int at = 0; at < n - seg; at += 2 * seg) {
            py_TValue *a = items + at, *b = a + seg;
            py_TValue *const a_end = b, *const b_end = at + 2 * seg < n ? b + seg : items + n;
            py_TValue* r = buffer;
            while(a < a_end && b < b_end) {
                const int res = lt_with_key(b, a, key);
                if(res == -1) return false;
                if(res == 0) *r++ = *a++; /* !(b < a): a first, and equal items keep their order */
                else *r++ = *b++;
            }
            while(a < a_end) *r++ = *a++;
            while(b < b_end) *r++ = *b++;
            memcpy(items + at, buffer, (size_t)(b_end - (items + at)) * sizeof(py_TValue));
        }
    }
    return true;
}

static int lt_compact(const void* a, const void* b, void* extra) {
    CompactSort* sort = extra;
    List view = {.data = (void*)a, .item_type = sort->type};
    py_TValue va, vb;
    List__load(&view, 0, &va);
    view.data = (void*)b;
    List__load(&view, 0, &vb);
    return lt_with_key(&va, &vb, sort->key);
}

// sort(self, key=None, reverse=False)
bool tinypy_list_sort(int argc, py_Ref argv) {
    PY_CHECK_ARG_TYPE(2, tp_bool);
    List* self = py_touserdata(py_arg(0));
    py_Ref key = py_arg(1);
    if(py_isnone(key)) key = NULL;

    /* A key/comparison callback may mutate the list and change its storage.
     * Keep the sorting buffer in a separate GC-rooted list, exposing an empty
     * original during callbacks, then restore it even if comparison fails. */
    py_Ref work = py_pushtmp();
    py_newlist(work);
    List* working = py_touserdata(work);
    List__move(working, self);
    if(working->exposed) work->_obj->gc_marked |= TINYPY_GC_RESCAN;
    /* Descending and still stable (equal items keep their order): sort the
     * reversed list ascending, then reverse the result below. */
    if(py_tobool(py_arg(2))) {
        for(int i = 0, n = working->length; i < n / 2; i++) py_list_swap(work, i, n - i - 1);
    }
    CompactSort sort = {working->item_type, key};
    bool ok = true;
    if(working->item_type) {
        /* Numbers and bools as they are: nothing in them for the collector. */
        ok = c11__stable_sort(working->data, working->length, working->elem_size, lt_compact, &sort);
    } else if(working->length > 1) {
        /* The merge keeps copies of the items in its buffer from one
         * comparison to the next, and a comparison or a key is Python code:
         * a collection there moves objects and updates the references it
         * can find. So the buffer is where the collector looks, every cell
         * of it a value from the start (it is traced whole), and not memory
         * of the sort's own, whose copies would be written back as they
         * were: to objects that are somewhere else by then. A short list's
         * is on the value stack. A long one's is a rooted list's storage:
         * malloc'd here and freed below, as the buffer always was, and with
         * no capacity to its name (the collector adds a list's capacity to
         * what the heap holds outside itself, which sets its pace). */
        VM* vm = tinypy_current_vm;
        const int n = working->length;
        py_StackRef scratch = vm->stack.sp;
        py_TValue* cells;
        if(n <= LIST_SORT_STACK_CELLS && vm->stack.end - scratch >= n + TINYPY_MAX_CO_VARNAMES) {
            cells = scratch;
            memset(cells, 0, (size_t)n * sizeof(py_TValue));
            vm->stack.sp = scratch + n;
            ok = list_merge_sort(working->data, cells, n, key);
        } else {
            scratch = py_pushtmp();
            List* buffer = list_alloc(scratch, 0);
            List__owns(buffer, 0);
            cells = List__malloc((size_t)n * sizeof(py_TValue));
            if(cells == NULL) c11__abort("list.sort(): out of memory");
            memset(cells, 0, (size_t)n * sizeof(py_TValue));
            buffer->data = cells;
            buffer->length = n;
            buffer->exposed = true;
            scratch->_obj->gc_marked |= TINYPY_GC_RESCAN; /* written to without a barrier */
            working = py_touserdata(work);
            ok = list_merge_sort(working->data, cells, n, key);
            List__release(py_touserdata(scratch));
        }
        vm->stack.sp = scratch; /* the buffer, and what a failed comparison left above it */
    }

    self = py_touserdata(py_arg(0));
    working = py_touserdata(work);
    bool modified = self->length != 0 || self->capacity != 0;
    bool exposed = self->exposed || working->exposed;
    List__dtor(self);
    List__move(self, working);
    self->exposed = exposed;
    if(exposed) tinypy_list_generalize(self);
    PyObject__write_barrier(py_arg(0)->_obj);
    py_pop();
    if(!ok) return false;
    if(modified) return ValueError("list modified during sort");

    bool reverse = py_tobool(py_arg(2));
    if(reverse) {
        int n = py_list_len(py_arg(0));
        for(int i = 0; i < n / 2; i++)
            py_list_swap(py_arg(0), i, n - i - 1);
    }
    py_newnone(py_retval());
    return true;
}

bool tinypy_list__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    list_iterator* ud = py_newobject(py_retval(), tp_list_iterator, 1, sizeof(list_iterator));
    ud->vec = &((List*)py_touserdata(argv))->vector;
    ud->index = 0;
    py_setslot(py_retval(), 0, argv);  // keep a reference to the object
    return true;
}

static bool list__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return tinypy_arraycontains(py_arg(0), py_arg(1));
}

py_Type tinypy_list__register() {
    py_Type type =
        tinypy_newtype("list", tp_object, NULL, (void (*)(void*))List__dtor, false, false);

    py_bindmagic(type, __len__, tinypy_list__len__);
    py_bindmagic(type, __eq__, list__eq__);
    py_bindmagic(type, __ne__, list__ne__);
    py_bindmagic(type, __new__, list__new__);
    py_bindmagic(type, __init__, tinypy_list__init__);
    py_bindmagic(type, __lt__, list__lt__);
    py_bindmagic(type, __le__, list__le__);
    py_bindmagic(type, __gt__, list__gt__);
    py_bindmagic(type, __ge__, list__ge__);
    py_bindmagic(type, __getitem__, tinypy_list__getitem__);
    py_bindmagic(type, __setitem__, tinypy_list__setitem__);
    py_bindmagic(type, __delitem__, list__delitem__);
    py_bindmagic(type, __add__, list__add__);
    py_bindmagic(type, __iadd__, list__iadd__);
    py_bindmagic(type, __imul__, list__imul__);
    py_bindmagic(type, __mul__, list__mul__);
    py_bindmagic(type, __rmul__, list__rmul__);
    py_bindmagic(type, __repr__, list__repr__);
    py_bindmagic(type, __iter__, tinypy_list__iter__);
    py_bindmagic(type, __contains__, list__contains__);

    py_bindmethod(type, "append", tinypy_list_append);
    py_bindmethod(type, "extend", tinypy_list_extend);
    py_bindmethod(type, "count", list_count);
    py_bindmethod(type, "clear", list_clear);
    py_bindmethod(type, "copy", list_copy);
    py_bindmethod(type, "index", list_index);
    py_bindmethod(type, "reverse", list_reverse);
    py_bindmethod(type, "remove", list_remove);
    py_bindmethod(type, "pop", list_pop);
    py_bindmethod(type, "insert", list_insert);
    py_bind(py_tpobject(type), "sort(self, key=None, reverse=False)", tinypy_list_sort);

    py_setdict(py_tpobject(type), __hash__, py_None());
    return type;
}
