/*
 * bytearray: a mutable sequence of bytes. The payload is a plain vector of
 * unsigned char (no references: nothing for the collector to trace).
 * Instances of a class derived from it also have a namespace, as list's.
 */
#include "tinypy/tinypy.h"

#include <limits.h>
#include <string.h>

#include "tinypy/common/sstream.h"
#include "tinypy/common/utils.h"
#include "tinypy/common/vector.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/vm.h"

typedef struct {
    c11_vector /*T=unsigned char*/ bytes;
} ByteArray;

static void ByteArray__dtor(void* ud) { c11_vector__dtor(&((ByteArray*)ud)->bytes); }

static ByteArray* bytearray_alloc(py_OutRef out, py_Type cls) {
    ByteArray* self = py_newobject(out, cls, cls == tp_bytearray ? 0 : -1, sizeof(ByteArray));
    c11_vector__ctor(&self->bytes, sizeof(unsigned char));
    return self;
}

static bool is_bytearray(py_Ref v) { return v->type == tp_bytearray || (v->is_ptr && py_isinstance(v, tp_bytearray)); }

/* The bytes of a bytes or bytearray value. */
static bool bytes_view(py_Ref v, const unsigned char** data, int* size) {
    if(v->type == tp_bytes) {
        *data = py_tobytes(v, size);
        return true;
    }
    if(is_bytearray(v)) {
        const ByteArray* other = py_touserdata(v);
        *data = other->bytes.data;
        *size = other->bytes.length;
        return true;
    }
    return false;
}

/* An int in range(256), as the element of a bytearray. */
static bool byte_value(py_Ref v, unsigned char* out) {
    if(v->type != tp_int) return TypeError("'%t' object cannot be interpreted as an integer", v->type);
    if(v->_i64 < 0 || v->_i64 > 255) return ValueError("byte must be in range(0, 256)");
    *out = (unsigned char)v->_i64;
    return true;
}

static void bytearray_append_raw(ByteArray* self, const unsigned char* data, int size) {
    if(size > 0) c11_vector__extend(&self->bytes, data, size);
}

/* The bytes of any source are appended: bytes, a bytearray, or an iterable of ints. */
static bool bytearray_extend_from(py_Ref self, py_Ref source) {
    const unsigned char* data;
    int size;
    if(bytes_view(source, &data, &size)) {
        if(source->is_ptr && self->is_ptr && source->_obj == self->_obj) {
            /* b.extend(b): the source moves while it grows */
            unsigned char* copy = py_malloc((size_t)size + 1);
            memcpy(copy, data, (size_t)size);
            bytearray_append_raw(py_touserdata(self), copy, size);
            py_free(copy);
        } else {
            bytearray_append_raw(py_touserdata(self), data, size);
        }
        return true;
    }
    if(!py_iter(source)) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    /* all or nothing: the items are checked before the first is stored */
    c11_vector fresh;
    c11_vector__ctor(&fresh, sizeof(unsigned char));
    bool ok = true;
    while(ok) {
        const int res = py_next(iterator);
        if(res == 0) break;
        unsigned char byte = 0;
        ok = res > 0 && byte_value(py_retval(), &byte);
        if(ok) c11_vector__push(unsigned char, &fresh, byte);
    }
    if(ok) bytearray_append_raw(py_touserdata(self), fresh.data, fresh.length);
    c11_vector__dtor(&fresh);
    py_pop();
    return ok;
}

static bool bytearray__new__(int argc, py_Ref argv) {
    (void)argc; /* __init__ gives it its bytes */
    bytearray_alloc(py_retval(), py_totype(argv));
    return true;
}

/* bytearray(source=None, encoding=None) */
static bool bytearray__init__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    ByteArray* self = py_touserdata(argv);
    c11_vector__clear(&self->bytes);
    py_Ref source = py_arg(1);
    if(py_isnone(source)) {
        /* empty */
    } else if(source->type == tp_int) {
        if(source->_i64 < 0) return ValueError("negative count");
        if(source->_i64 > INT32_MAX) return py_exception(tp_MemoryError, "bytearray is too large");
        const int count = (int)source->_i64;
        c11_vector__reserve(&self->bytes, count);
        if(count > 0) memset(self->bytes.data, 0, (size_t)count);
        self->bytes.length = count;
    } else if(source->type == tp_str) {
        if(py_isnone(py_arg(2))) return TypeError("string argument without an encoding");
        const c11_sv text = py_tosv(source);
        bytearray_append_raw(self, (const unsigned char*)text.data, text.size);
    } else if(!bytearray_extend_from(argv, source)) {
        return false;
    }
    py_newnone(py_retval());
    return true;
}

static bool bytearray__len__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newint(py_retval(), ((ByteArray*)py_touserdata(argv))->bytes.length);
    return true;
}

/* A bytes object with the current contents, in `out`. */
static void bytearray_snapshot(py_Ref self, py_OutRef out) {
    const int size = ((ByteArray*)py_touserdata(self))->bytes.length;
    unsigned char* dst = py_newbytes(out, size);
    const ByteArray* ud = py_touserdata(self);
    if(size > 0) memcpy(dst, ud->bytes.data, (size_t)size);
}

static bool bytearray__bytes__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    bytearray_snapshot(argv, py_retval());
    return true;
}

/* The bytes object's own method `name`, applied to the current contents. */
static bool bytearray_as_bytes(py_Ref self, const char* name) {
    py_StackRef bytes = py_pushtmp();
    bytearray_snapshot(self, bytes);
    py_push(bytes);
    bool ok = py_pushmethod(py_name(name)) && py_vectorcall(0, 0);
    py_pop();
    return ok;
}

static bool bytearray_decode(int argc, py_Ref argv) {
    if(argc > 2) return TypeError("decode() takes at most 1 argument (%d given)", argc - 1);
    return bytearray_as_bytes(argv, "decode");
}

static bool bytearray_hex(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return bytearray_as_bytes(argv, "hex");
}

static bool bytearray__repr__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef bytes = py_pushtmp();
    bytearray_snapshot(argv, bytes);
    bool ok = py_repr(bytes);
    if(ok) {
        c11_sbuf buf;
        c11_sbuf__ctor(&buf);
        c11_sbuf__write_cstr(&buf, py_tpname(argv->type));
        c11_sbuf__write_char(&buf, '(');
        c11_sbuf__write_sv(&buf, py_tosv(py_retval()));
        c11_sbuf__write_char(&buf, ')');
        c11_sbuf__py_submit(&buf, py_retval());
    }
    py_pop();
    return ok;
}

static bool bytearray__eq__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const unsigned char* data;
    int size;
    if(!bytes_view(py_arg(1), &data, &size)) {
        py_newnotimplemented(py_retval());
        return true;
    }
    const ByteArray* self = py_touserdata(argv);
    py_newbool(py_retval(), self->bytes.length == size && (size == 0 || memcmp(self->bytes.data, data, (size_t)size) == 0));
    return true;
}

static bool bytearray__ne__(int argc, py_Ref argv) {
    if(!bytearray__eq__(argc, argv)) return false;
    if(py_retval()->type == tp_bool) py_newbool(py_retval(), !py_tobool(py_retval()));
    return true;
}

static bool bytearray__contains__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const ByteArray* self = py_touserdata(argv);
    const unsigned char* have = self->bytes.data;
    const int length = self->bytes.length;
    bool found = false;
    const unsigned char* data;
    int size;
    if(py_arg(1)->type == tp_int) {
        const py_i64 value = py_arg(1)->_i64;
        found = value >= 0 && value <= 255 && length > 0 && memchr(have, (int)value, (size_t)length) != NULL;
    } else if(bytes_view(py_arg(1), &data, &size)) {
        found = size == 0;
        for(int i = 0; !found && i + size <= length; i++) found = memcmp(have + i, data, (size_t)size) == 0;
    }
    py_newbool(py_retval(), found);
    return true;
}

/* The contents as a list of ints in `out`, and back: slices use the list's own rules. */
static void bytearray_to_list(py_Ref self, py_OutRef out) {
    const int length = ((ByteArray*)py_touserdata(self))->bytes.length;
    py_newlistn(out, length);
    const ByteArray* ud = py_touserdata(self);
    py_TValue* items = py_list_data(out);
    for(int i = 0; i < length; i++) py_newint(&items[i], ((const unsigned char*)ud->bytes.data)[i]);
}

static bool bytearray_from_list(py_Ref self, py_Ref list) {
    const int length = py_list_len(list);
    c11_vector fresh;
    c11_vector__ctor(&fresh, sizeof(unsigned char));
    bool ok = true;
    for(int i = 0; ok && i < length; i++) {
        py_TValue item;
        tinypy_list_read(list, i, &item);
        unsigned char byte = 0;
        ok = byte_value(&item, &byte);
        if(ok) c11_vector__push(unsigned char, &fresh, byte);
    }
    if(ok) {
        ByteArray* ud = py_touserdata(self);
        c11_vector__dtor(&ud->bytes);
        ud->bytes = fresh;
    } else {
        c11_vector__dtor(&fresh);
    }
    return ok;
}

static bool bytearray__getitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const ByteArray* self = py_touserdata(argv);
    if(py_arg(1)->type == tp_int) {
        py_i64 index = py_arg(1)->_i64;
        if(!tinypy__normalize_index_of(&index, self->bytes.length, "bytearray index")) return false;
        py_newint(py_retval(), ((const unsigned char*)self->bytes.data)[index]);
        return true;
    }
    if(py_arg(1)->type != tp_slice)
        return TypeError("bytearray indices must be integers or slices, not %t", py_arg(1)->type);
    int start, stop, step;
    if(!tinypy__parse_int_slice(py_arg(1), self->bytes.length, &start, &stop, &step)) return false;
    py_StackRef out = py_pushtmp();
    ByteArray* result = bytearray_alloc(out, tp_bytearray);
    self = py_touserdata(argv);
    for(int i = start; step > 0 ? i < stop : i > stop; i += step)
        c11_vector__push(unsigned char, &result->bytes, ((const unsigned char*)self->bytes.data)[i]);
    py_assign(py_retval(), out);
    py_pop();
    return true;
}

static bool bytearray__setitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    ByteArray* self = py_touserdata(argv);
    if(py_arg(1)->type == tp_int) {
        py_i64 index = py_arg(1)->_i64;
        unsigned char byte;
        if(!tinypy__normalize_index_of(&index, self->bytes.length, "bytearray index") || !byte_value(py_arg(2), &byte))
            return false;
        ((unsigned char*)self->bytes.data)[index] = byte;
        py_newnone(py_retval());
        return true;
    }
    if(py_arg(1)->type != tp_slice)
        return TypeError("bytearray indices must be integers or slices, not %t", py_arg(1)->type);
    /* b[i:j:k] = values: as the list of its ints would take them */
    py_StackRef list = py_pushtmp();
    bytearray_to_list(argv, list);
    py_StackRef values = py_pushtmp();
    bool ok = py_tpcall(tp_list, 1, py_arg(2));
    if(ok) {
        *values = *py_retval();
        ok = py_setitem(list, py_arg(1), values) && bytearray_from_list(argv, list);
    }
    py_shrink(2);
    if(ok) py_newnone(py_retval());
    return ok;
}

static bool bytearray__delitem__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_StackRef list = py_pushtmp();
    bytearray_to_list(argv, list);
    const bool ok = py_delitem(list, py_arg(1)) && bytearray_from_list(argv, list);
    py_pop();
    if(ok) py_newnone(py_retval());
    return ok;
}

static bool bytearray_append(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    unsigned char byte;
    if(!byte_value(py_arg(1), &byte)) return false;
    ByteArray* self = py_touserdata(argv);
    c11_vector__push(unsigned char, &self->bytes, byte);
    py_newnone(py_retval());
    return true;
}

static bool bytearray_extend(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!bytearray_extend_from(argv, py_arg(1))) return false;
    py_newnone(py_retval());
    return true;
}

static bool bytearray_insert(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    PY_CHECK_ARG_TYPE(1, tp_int);
    unsigned char byte;
    if(!byte_value(py_arg(2), &byte)) return false;
    ByteArray* self = py_touserdata(argv);
    py_i64 index = py_arg(1)->_i64;
    const int length = self->bytes.length;
    if(index < 0) index += length;
    if(index < 0) index = 0;
    if(index > length) index = length;
    c11_vector__insert(unsigned char, &self->bytes, (int)index, byte);
    py_newnone(py_retval());
    return true;
}

static bool bytearray_pop(int argc, py_Ref argv) {
    if(argc > 2) return TypeError("pop() takes at most 1 argument (%d given)", argc - 1);
    ByteArray* self = py_touserdata(argv);
    py_i64 index = -1;
    if(argc == 2) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        index = py_arg(1)->_i64;
    }
    if(self->bytes.length == 0) return IndexError("pop from empty bytearray");
    if(!tinypy__normalize_index_of(&index, self->bytes.length, "pop index")) return false;
    const unsigned char byte = ((const unsigned char*)self->bytes.data)[index];
    c11_vector__erase(unsigned char, &self->bytes, (int)index);
    py_newint(py_retval(), byte);
    return true;
}

static bool bytearray_clear(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_vector__clear(&((ByteArray*)py_touserdata(argv))->bytes);
    py_newnone(py_retval());
    return true;
}

static bool bytearray_reverse(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    ByteArray* self = py_touserdata(argv);
    unsigned char* data = self->bytes.data;
    for(int i = 0, j = self->bytes.length - 1; i < j; i++, j--) {
        const unsigned char tmp = data[i];
        data[i] = data[j];
        data[j] = tmp;
    }
    py_newnone(py_retval());
    return true;
}

/* A new bytearray with the bytes of `self` and then of `extra` (NULL: none). */
static bool bytearray_concat(py_Ref self, py_Ref extra) {
    py_StackRef out = py_pushtmp();
    bytearray_alloc(out, tp_bytearray);
    const ByteArray* source = py_touserdata(self);
    bytearray_append_raw(py_touserdata(out), source->bytes.data, source->bytes.length);
    const bool ok = extra == NULL || bytearray_extend_from(out, extra);
    if(ok) py_assign(py_retval(), out);
    py_pop();
    return ok;
}

static bool bytearray_copy(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    return bytearray_concat(argv, NULL);
}

static bool bytearray__add__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return bytearray_concat(argv, py_arg(1));
}

static bool bytearray__iadd__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    if(!bytearray_extend_from(argv, py_arg(1))) return false;
    py_assign(py_retval(), argv);
    return true;
}

/* The bytes of `self` `count` times over (count <= 0: none), in a new
 * bytearray or in `self` itself. NotImplemented for a count that is no int. */
static bool bytearray_repeat(py_Ref self, py_Ref count, bool in_place) {
    py_i64 n;
    if(count->type == tp_int) n = py_toint(count);
    else if(count->type == tp_bool) n = py_tobool(count) ? 1 : 0;
    else {
        py_newnotimplemented(py_retval());
        return true;
    }
    const int size = ((const ByteArray*)py_touserdata(self))->bytes.length;
    if(n < 0) n = 0;
    if(size != 0 && n > INT_MAX / size) return ValueError("repeated bytearray is too long");
    py_StackRef out = py_pushtmp();
    ByteArray* result = bytearray_alloc(out, tp_bytearray);
    for(py_i64 i = 0; i < n && size != 0; i++)
        bytearray_append_raw(result, ((const ByteArray*)py_touserdata(self))->bytes.data, size);
    if(in_place) {
        ByteArray* target = py_touserdata(self);
        c11_vector__clear(&target->bytes);
        bytearray_append_raw(target, result->bytes.data, result->bytes.length);
        py_assign(py_retval(), self);
    } else {
        py_assign(py_retval(), out);
    }
    py_pop();
    return true;
}

static bool bytearray__mul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return bytearray_repeat(argv, py_arg(1), false);
}

static bool bytearray__imul__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    return bytearray_repeat(argv, py_arg(1), true);
}

/* (bytearray, (bytes,)): what rebuilds it (pickle). */
static bool bytearray__reduce__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef args = py_pushtmp();
    py_Ref item = py_newtuple(args, 1);
    py_newnone(item);
    py_StackRef bytes = py_pushtmp();
    bytearray_snapshot(argv, bytes);
    *py_tuple_getitem(args, 0) = *bytes;
    py_Ref pair = py_newtuple(py_retval(), 2);
    pair[0] = *py_tpobject(argv->type);
    pair[1] = *args;
    py_shrink(2);
    return true;
}

/* Iteration reads the bytearray as it is at each step: [bytearray], then the index. */
static py_Type tp_bytearray_iterator;

static bool bytearray__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    int* index = py_newobject(py_retval(), tp_bytearray_iterator, 1, sizeof(int));
    *index = 0;
    py_setslot(py_retval(), 0, argv);
    return true;
}

static int bytearray_iterator__iternext(py_Ref self) {
    int* index = py_touserdata(self);
    const ByteArray* source = py_touserdata(py_getslot(self, 0));
    if(*index >= source->bytes.length) {
        py_newnil(py_retval());
        return 0;
    }
    py_newint(py_retval(), ((const unsigned char*)source->bytes.data)[(*index)++]);
    return 1;
}
TINYPY_DEFINE_NEXT_WRAPPER(bytearray_iterator)

py_Type tinypy_bytearray__register() {
    py_Type type = tinypy_newtype("bytearray", tp_object, NULL, ByteArray__dtor, false, false);
    py_bindmagic(type, __new__, bytearray__new__);
    py_bind(py_tpobject(type), "__init__(self, source=None, encoding=None)", bytearray__init__);
    py_bindmagic(type, __len__, bytearray__len__);
    py_bindmagic(type, __iter__, bytearray__iter__);
    py_bindmagic(type, __contains__, bytearray__contains__);
    py_bindmagic(type, __getitem__, bytearray__getitem__);
    py_bindmagic(type, __setitem__, bytearray__setitem__);
    py_bindmagic(type, __delitem__, bytearray__delitem__);
    py_bindmagic(type, __eq__, bytearray__eq__);
    py_bindmagic(type, __ne__, bytearray__ne__);
    py_bindmagic(type, __add__, bytearray__add__);
    py_bindmagic(type, __iadd__, bytearray__iadd__);
    py_bindmagic(type, __mul__, bytearray__mul__);
    py_bindmagic(type, __rmul__, bytearray__mul__);
    py_bindmagic(type, __imul__, bytearray__imul__);
    py_bindmagic(type, __repr__, bytearray__repr__);
    py_bindmagic(type, __reduce__, bytearray__reduce__);
    py_bindmethod(type, "__bytes__", bytearray__bytes__);
    py_bindmethod(type, "append", bytearray_append);
    py_bindmethod(type, "extend", bytearray_extend);
    py_bindmethod(type, "insert", bytearray_insert);
    py_bindmethod(type, "pop", bytearray_pop);
    py_bindmethod(type, "clear", bytearray_clear);
    py_bindmethod(type, "reverse", bytearray_reverse);
    py_bindmethod(type, "copy", bytearray_copy);
    py_bindmethod(type, "decode", bytearray_decode);
    py_bindmethod(type, "hex", bytearray_hex);
    py_setdict(py_tpobject(type), __hash__, py_None());

    tp_bytearray_iterator = tinypy_newtype("bytearray_iterator", tp_object, NULL, NULL, false, true);
    py_bindmagic(tp_bytearray_iterator, __iter__, tinypy_wrapper__self);
    py_bindmagic(tp_bytearray_iterator, __next__, bytearray_iterator__next__);
    return type;
}
