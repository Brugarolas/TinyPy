/*
 * The builtins that were Python code in python/builtins.py: all, any, sum,
 * enumerate, zip, map, filter, reversed, sorted, ascii, dir, help, complex and
 * the iterator of iter(callable, sentinel). Native, they cost nothing at
 * start (the Python file was compiled at every one) and step faster.
 *
 * The four iterators are objects of slots only (the GC traces those):
 *   enumerate: [iterator, count]      zip: [tuple of iterators, strict]
 *   map: [function, tuple of iterators]      filter: [function or None, iterator]
 */
#include "tinypy/tinypy.h"

#include <string.h>

#include "tinypy/common/sstream.h"
#include "tinypy/common/utils.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/vm.h"

/* Item `i` of an exact list or tuple in a stack slot (a list keeps its
 * representation: no py_list_data). False past the end. */
static bool sequence_item(py_Ref seq, int i, py_OutRef out) {
    if(seq->type == tp_list) {
        if(i >= py_list_len(seq)) return false;
        tinypy_list_read(seq, i, out);
        return true;
    }
    if(i >= py_tuple_len(seq)) return false;
    *out = *py_tuple_getitem(seq, i);
    return true;
}

/* all(iterable) / any(iterable) */
static bool all_any(int argc, py_Ref argv, bool is_all) {
    PY_CHECK_ARGC(1);
    if(argv->type == tp_list || argv->type == tp_tuple) {
        py_StackRef item = py_pushtmp();
        for(int i = 0; sequence_item(argv, i, item); i++) {
            const int truth = py_bool(item);
            if(truth < 0) {
                py_pop();
                return false;
            }
            if(truth != (int)is_all) {
                py_pop();
                py_newbool(py_retval(), !is_all);
                return true;
            }
        }
        py_pop();
        py_newbool(py_retval(), is_all);
        return true;
    }
    if(!py_iter(argv)) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    py_StackRef item = py_pushtmp();
    while(true) {
        const int res = py_next(iterator);
        if(res < 0) {
            py_shrink(2);
            return false;
        }
        if(res == 0) break;
        *item = *py_retval(); /* never the return slot itself: a call would overwrite it */
        const int truth = py_bool(item);
        if(truth < 0) {
            py_shrink(2);
            return false;
        }
        if(truth != (int)is_all) {
            py_shrink(2);
            py_newbool(py_retval(), !is_all);
            return true;
        }
    }
    py_shrink(2);
    py_newbool(py_retval(), is_all);
    return true;
}

static bool builtins_all(int argc, py_Ref argv) { return all_any(argc, argv, true); }
static bool builtins_any(int argc, py_Ref argv) { return all_any(argc, argv, false); }

/* acc (a stack slot) += item, as the `+` operator would. */
static bool sum_step(py_StackRef acc, py_Ref item) {
    if(acc->type == tp_int && item->type == tp_int) {
        int64_t r;
        if(tinypy_i64_add(acc->_i64, item->_i64, &r)) {
            acc->_i64 = r;
            return true;
        }
    } else if(acc->type == tp_float && item->type == tp_float) {
        acc->_f64 += item->_f64;
        return true;
    } else if(acc->type == tp_float && item->type == tp_int) {
        acc->_f64 += (double)item->_i64;
        return true;
    }
    if(!py_binaryop(acc, item, __add__, __radd__)) return false;
    *acc = *py_retval();
    return true;
}

/* sum(iterable, start=0) */
static bool builtins_sum(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    /* CPython refuses these (and their subclasses) before it takes any item */
    const py_Type start = py_arg(1)->type;
    if(start != tp_int && start != tp_float) {
        if(py_issubclass(start, tp_str)) return TypeError("sum() can't sum strings [use ''.join(seq) instead]");
        if(py_issubclass(start, tp_bytes)) return TypeError("sum() can't sum bytes [use b''.join(seq) instead]");
        if(py_issubclass(start, tp_bytearray))
            return TypeError("sum() can't sum bytearray [use b''.join(seq) instead]");
    }
    py_StackRef acc = py_pushtmp();
    *acc = *py_arg(1);
    if(argv->type == tp_list || argv->type == tp_tuple) {
        py_StackRef item = py_pushtmp();
        for(int i = 0; sequence_item(argv, i, item); i++) {
            if(!sum_step(acc, item)) {
                py_shrink(2);
                return false;
            }
        }
        py_pop();
    } else {
        if(!py_iter(argv)) {
            py_pop();
            return false;
        }
        py_StackRef iterator = py_pushtmp();
        *iterator = *py_retval();
        py_StackRef item = py_pushtmp();
        while(true) {
            const int res = py_next(iterator);
            if(res == 0) break;
            if(res > 0) {
                *item = *py_retval();
                if(sum_step(acc, item)) continue;
            }
            py_shrink(3);
            return false;
        }
        py_shrink(2);
    }
    py_assign(py_retval(), acc);
    py_pop();
    return true;
}

/* ------------------------------------------------------------------------- */
/* enumerate                                                                  */

/* enumerate(iterable, start=0) */
static bool enumerate__new__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    if(!tinypy_isinteger(py_arg(2)))
        return TypeError("'%t' object cannot be interpreted as an integer", py_arg(2)->type);
    if(!py_iter(py_arg(1))) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    py_newobject(py_retval(), tp_enumerate, 2, 0);
    py_setslot(py_retval(), 0, iterator);
    py_setslot(py_retval(), 1, py_arg(2));
    py_pop();
    return true;
}

/* The next (count, item) into out[0], out[1]: 1, 0 at the end, -1 on error. */
static int enumerate_step(py_Ref self, py_Ref out) {
    const int res = py_next(py_getslot(self, 0));
    if(res <= 0) return res;
    py_Ref count = py_getslot(self, 1);
    if(count->type == tp_int && count->_i64 != INT64_MAX) {
        out[1] = *py_retval();
        out[0] = *count;
        count->_i64++;
        return 1;
    }
    /* beyond int64: the count goes on as Python's `+` does */
    py_StackRef item = py_pushtmp();
    *item = *py_retval();
    py_StackRef current = py_pushtmp();
    *current = *py_getslot(self, 1);
    py_TValue one;
    py_newint(&one, 1);
    const bool ok = py_binaryop(current, &one, __add__, __radd__);
    if(ok) {
        py_setslot(self, 1, py_retval());
        out[0] = *current;
        out[1] = *item;
    }
    py_shrink(2);
    return ok ? 1 : -1;
}

int enumerate__iternext(py_Ref self) {
    py_StackRef pair = py_pushtmp();
    py_newnil(pair);
    py_newnil(py_pushtmp());
    const int res = enumerate_step(self, pair);
    if(res > 0) {
        py_Ref items = py_newtuple(py_retval(), 2);
        items[0] = pair[0];
        items[1] = pair[1];
    } else if(res == 0) {
        py_newnil(py_retval());
    }
    py_shrink(2);
    return res;
}
TINYPY_DEFINE_NEXT_WRAPPER(enumerate)

/* ------------------------------------------------------------------------- */
/* zip                                                                        */

/* zip(*iterables, strict=False) */
static bool zip__new__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    const int strict = py_bool(py_arg(2));
    if(strict < 0) return false;
    const int count = py_tuple_len(py_arg(1));
    py_StackRef iterators = py_pushtmp();
    py_newtuple(iterators, count);
    for(int i = 0; i < count; i++) {
        if(!py_iter(py_tuple_getitem(py_arg(1), i))) {
            py_pop();
            return false;
        }
        *py_tuple_getitem(iterators, i) = *py_retval();
    }
    py_newobject(py_retval(), tp_zip, 2, 0);
    py_setslot(py_retval(), 0, iterators);
    py_newbool(py_getslot(py_retval(), 1), strict);
    py_pop();
    return true;
}

static int zip_length_error(int index, const char* how) {
    /* argument `index` + 1 against the ones before it */
    if(index == 1) ValueError("zip() argument 2 is %s than argument 1", how);
    else ValueError("zip() argument %d is %s than arguments 1-%d", index + 1, how, index);
    return -1;
}

/* The next items into `out` (as many as iterators): 1, 0 at the end, -1 on error. */
static int zip_step(py_Ref self, py_Ref out) {
    py_Ref iterators = py_getslot(self, 0);
    const int count = py_tuple_len(iterators);
    if(count == 0) return 0;
    for(int i = 0; i < count; i++) {
        const int res = py_next(py_tuple_getitem(py_getslot(self, 0), i));
        if(res < 0) return -1;
        if(res > 0) {
            out[i] = *py_retval();
            continue;
        }
        if(!py_tobool(py_getslot(self, 1))) return 0;
        /* strict: all of them end together */
        if(i > 0) return zip_length_error(i, "shorter");
        for(int j = 1; j < count; j++) {
            const int more = py_next(py_tuple_getitem(py_getslot(self, 0), j));
            if(more < 0) return -1;
            if(more > 0) return zip_length_error(j, "longer");
        }
        return 0;
    }
    return 1;
}

int zip__iternext(py_Ref self) {
    const int count = py_tuple_len(py_getslot(self, 0));
    py_StackRef items = tinypy_current_vm->stack.sp;
    for(int i = 0; i < count; i++) py_newnil(py_pushtmp());
    const int res = zip_step(self, items);
    if(res > 0) {
        py_Ref out = py_newtuple(py_retval(), count);
        memcpy(out, items, (size_t)count * sizeof(py_TValue));
    } else if(res == 0) {
        py_newnil(py_retval());
    }
    py_shrink(count);
    return res;
}
TINYPY_DEFINE_NEXT_WRAPPER(zip)

/* `for a, b in <enumerate, or zip of two>`: the two values written to out[0],
 * out[1] with no tuple. 1, 0 at the end, -1 on error, -2: not such an iterator. */
int tinypy_pair_iternext2(py_Ref self, py_Ref out) {
    if(self->type != tp_enumerate && (self->type != tp_zip || py_tuple_len(py_getslot(self, 0)) != 2)) return -2;
    py_StackRef pair = py_pushtmp();
    py_newnil(pair);
    py_newnil(py_pushtmp());
    const int res = self->type == tp_enumerate ? enumerate_step(self, pair) : zip_step(self, pair);
    if(res > 0) {
        out[0] = pair[0];
        out[1] = pair[1];
    }
    py_shrink(2);
    return res;
}

/* ------------------------------------------------------------------------- */
/* map and filter                                                             */

/* map(function, iterable, *iterables) */
static bool map__new__(int argc, py_Ref argv) {
    if(argc < 3) return TypeError("map() must have at least two arguments.");
    const int count = argc - 2;
    py_StackRef iterators = py_pushtmp();
    py_newtuple(iterators, count);
    for(int i = 0; i < count; i++) {
        if(!py_iter(py_arg(2 + i))) {
            py_pop();
            return false;
        }
        *py_tuple_getitem(iterators, i) = *py_retval();
    }
    py_newobject(py_retval(), tp_map, 2, 0);
    py_setslot(py_retval(), 0, py_arg(1));
    py_setslot(py_retval(), 1, iterators);
    py_pop();
    return true;
}

int map__iternext(py_Ref self) {
    const int count = py_tuple_len(py_getslot(self, 1));
    py_StackRef args = tinypy_current_vm->stack.sp;
    for(int i = 0; i < count; i++) py_newnil(py_pushtmp());
    for(int i = 0; i < count; i++) {
        const int res = py_next(py_tuple_getitem(py_getslot(self, 1), i));
        if(res <= 0) {
            py_shrink(count);
            if(res == 0) py_newnil(py_retval());
            return res;
        }
        args[i] = *py_retval();
    }
    const bool ok = py_call(py_getslot(self, 0), count, args);
    py_shrink(count);
    return ok ? 1 : -1;
}
TINYPY_DEFINE_NEXT_WRAPPER(map)

/* filter(function or None, iterable) */
static bool filter__new__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    if(!py_iter(py_arg(2))) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    py_newobject(py_retval(), tp_filter, 2, 0);
    py_setslot(py_retval(), 0, py_arg(1));
    py_setslot(py_retval(), 1, iterator);
    py_pop();
    return true;
}

int filter__iternext(py_Ref self) {
    py_StackRef item = py_pushtmp();
    py_StackRef verdict = py_pushtmp();
    while(true) {
        const int res = py_next(py_getslot(self, 1));
        if(res <= 0) {
            py_shrink(2);
            if(res == 0) py_newnil(py_retval());
            return res;
        }
        *item = *py_retval();
        *verdict = *item;
        py_Ref function = py_getslot(self, 0);
        if(!py_isnone(function)) {
            if(!py_call(function, 1, item)) {
                py_shrink(2);
                return -1;
            }
            *verdict = *py_retval();
        }
        const int truth = py_bool(verdict);
        if(truth < 0) {
            py_shrink(2);
            return -1;
        }
        if(truth) {
            py_assign(py_retval(), item);
            py_shrink(2);
            return 1;
        }
    }
}
TINYPY_DEFINE_NEXT_WRAPPER(filter)

/* ------------------------------------------------------------------------- */
/* iter(callable, sentinel)                                                   */

static py_Type tp_callable_iterator;

bool tinypy_callable_iterator(py_Ref callable, py_Ref sentinel) {
    py_newobject(py_retval(), tp_callable_iterator, 2, 0);
    py_setslot(py_retval(), 0, callable);
    py_setslot(py_retval(), 1, sentinel);
    return true;
}

static int callable_iterator__iternext(py_Ref self) {
    if(py_isnil(py_getslot(self, 0))) {
        py_newnil(py_retval());
        return 0; /* the sentinel came: it stays exhausted */
    }
    if(!py_call(py_getslot(self, 0), 0, NULL)) return -1;
    py_StackRef value = py_pushtmp();
    *value = *py_retval();
    const int equal = py_equal(value, py_getslot(self, 1));
    if(equal == 0) py_assign(py_retval(), value);
    py_pop();
    if(equal < 0) return -1;
    if(equal) {
        py_newnil(py_getslot(self, 0));
        py_newnil(py_retval());
        return 0;
    }
    return 1;
}
TINYPY_DEFINE_NEXT_WRAPPER(callable_iterator)

/* ------------------------------------------------------------------------- */
/* reversed, sorted, ascii, dir, help, complex                                */

/*
 * reversed(seq): the object's own __reversed__(), or an iterator that reads
 * seq[len - 1] down to seq[0] (the sequence protocol: __len__ and
 * __getitem__). Slots: the sequence, the next index (-1: exhausted).
 */
static bool reversed__new__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref seq = py_arg(1);
    py_Ref own = py_tpfindmagic(seq->type, py_name("__reversed__"));
    if(own != NULL) {
        if(py_isnone(own)) return TypeError("'%t' object is not reversible", seq->type);
        return py_call(own, 1, seq);
    }
    if(py_tpfindmagic(seq->type, __len__) == NULL || py_tpfindmagic(seq->type, __getitem__) == NULL)
        return TypeError("'%t' object is not reversible", seq->type);
    if(!py_len(seq)) return false;
    const py_i64 length = py_toint(py_retval());
    py_newobject(py_retval(), tp_reversed, 2, 0);
    py_setslot(py_retval(), 0, seq);
    py_newint(py_getslot(py_retval(), 1), length - 1);
    return true;
}

/* dict.__reversed__ (and its views'): the keys (values, items) as they are now, last first. */
static bool mapping__reversed__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!py_tpcall(tp_list, 1, argv)) return false;
    py_StackRef list = py_pushtmp();
    *list = *py_retval();
    const int length = py_list_len(list);
    py_newobject(py_retval(), tp_reversed, 2, 0);
    py_setslot(py_retval(), 0, list);
    py_newint(py_getslot(py_retval(), 1), length - 1);
    py_pop();
    return true;
}

int reversed__iternext(py_Ref self) {
    py_Ref seq = py_getslot(self, 0);
    py_Ref next = py_getslot(self, 1);
    const py_i64 index = next->_i64;
    if(index < 0) {
        py_newnil(py_retval());
        return 0;
    }
    if(seq->type == tp_list || seq->type == tp_tuple) {
        /* A list that shrank below the index has nothing more to give. */
        const int length = seq->type == tp_list ? py_list_len(seq) : py_tuple_len(seq);
        if(index >= length) {
            next->_i64 = -1;
            py_newnil(py_retval());
            return 0;
        }
        if(seq->type == tp_list) tinypy_list_read(seq, (int)index, py_retval());
        else *py_retval() = *py_tuple_getitem(seq, (int)index);
        next->_i64 = index - 1;
        return 1;
    }
    py_TValue key;
    py_newint(&key, index);
    py_StackRef holder = py_pushtmp();
    *holder = *self; /* __getitem__ may run Python: the iterator stays reachable */
    const bool ok = py_getitem(seq, &key);
    py_Ref it = holder;
    if(ok) {
        py_getslot(it, 1)->_i64 = index - 1;
        py_pop();
        return 1;
    }
    if(py_matchexc(tp_IndexError) || py_matchexc(tp_StopIteration)) {
        py_clearexc(NULL);
        py_getslot(it, 1)->_i64 = -1;
        py_pop();
        py_newnil(py_retval());
        return 0;
    }
    py_pop();
    return -1;
}
TINYPY_DEFINE_NEXT_WRAPPER(reversed)

/* sorted(iterable, key=None, reverse=False) */
static bool builtins_sorted(int argc, py_Ref argv) {
    PY_CHECK_ARGC(3);
    if(!py_tpcall(tp_list, 1, argv)) return false;
    py_StackRef args = py_pushtmp();
    *args = *py_retval();
    py_push(py_arg(1));
    py_push(py_arg(2));
    const bool ok = tinypy_list_sort(3, args);
    if(ok) py_assign(py_retval(), args);
    py_shrink(3);
    return ok;
}

/* ascii(obj): repr() with every non-ASCII character escaped. */
static bool builtins_ascii(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(!py_repr(argv)) return false;
    const c11_sv text = py_tosv(py_retval());
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    for(int i = 0; i < text.size;) {
        const unsigned char c = (unsigned char)text.data[i];
        if(c < 0x80) {
            c11_sbuf__write_char(&buf, (char)c);
            i++;
            continue;
        }
        int bytes = c11__u8_header(c, true);
        if(bytes <= 1 || i + bytes > text.size) bytes = 1;
        const unsigned code = bytes == 1 ? c : (unsigned)c11__u8_value(bytes, text.data + i);
        char escaped[16];
        snprintf(escaped, sizeof(escaped), code < 0x100 ? "\\x%02x" : code < 0x10000 ? "\\u%04x" : "\\U%08x", code);
        c11_sbuf__write_cstr(&buf, escaped);
        i += bytes;
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool dir_collect(py_Name name, py_Ref value, void* ctx) {
    (void)value;
    c11_vector__push(py_Name, (c11_vector*)ctx, name);
    return true;
}

static int dir_compare(const void* a, const void* b) {
    return strcmp(py_name2str(*(const py_Name*)a), py_name2str(*(const py_Name*)b));
}

/* dir(obj): a module's names as they are; else the names of the object and of
 * its class and the bases along `__base__`, sorted. */
static bool builtins_dir(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    c11_vector names;
    c11_vector__ctor(&names, sizeof(py_Name));
    const bool is_module = argv->type == tp_module;
    bool ok = true;
    if(is_module || (argv->type != tp_type && argv->is_ptr && PyObject__has_namespace(argv->_obj)))
        ok = py_applydict(argv, dir_collect, &names);
    if(ok && !is_module) {
        py_Type type = argv->type == tp_type ? py_totype(argv) : argv->type;
        while(ok && type != tp_nil) {
            py_TypeInfo* ti = tinypy_typeinfo(type);
            ok = py_applydict(&ti->self, dir_collect, &names);
            type = ti->base;
        }
        if(ok && names.length > 1) {
            qsort(names.data, (size_t)names.length, sizeof(py_Name), dir_compare);
            int kept = 1;
            py_Name* data = names.data;
            for(int i = 1; i < names.length; i++)
                if(data[i] != data[kept - 1]) data[kept++] = data[i];
            names.length = kept;
        }
    }
    if(ok) {
        py_StackRef list = py_pushtmp();
        py_newlist(list);
        for(int i = 0; i < names.length; i++) {
            py_TValue text;
            py_newstr(&text, py_name2str(c11__getitem(py_Name, &names, i)));
            py_list_append(list, &text);
        }
        py_assign(py_retval(), list);
        py_pop();
    }
    c11_vector__dtor(&names);
    return ok;
}

/* help(obj): its docstring, if it has one. */
static bool builtins_help(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_StackRef object = py_pushtmp();
    *object = *argv;
    if(py_getattr(object, py_name("__func__"))) *object = *py_retval();
    else py_clearexc(NULL);
    bool ok = py_getattr(object, py_name("__doc__"));
    if(ok) {
        py_StackRef doc = py_pushtmp();
        *doc = *py_retval();
        const int truth = py_bool(doc);
        ok = truth >= 0 && (!truth || py_str(doc));
        if(ok && truth) {
            tinypy_current_vm->callbacks.print(py_tostr(py_retval()));
            tinypy_current_vm->callbacks.print("\n");
        }
        py_pop();
    }
    py_pop();
    if(ok) py_newnone(py_retval());
    return ok;
}

/* complex(real, imag=0): cmath's class, imported when first used. */
static bool builtins_complex(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    const int found = py_import("cmath");
    if(found <= 0) return found < 0 ? false : py_exception(tp_ImportError, "No module named 'cmath'");
    py_StackRef module = py_pushtmp();
    *module = *py_retval();
    bool ok = py_getattr(module, py_name("complex"));
    if(ok) {
        *module = *py_retval();
        ok = py_call(module, 2, argv);
    }
    py_pop();
    return ok;
}

static py_Type iterator_type(const char* name, py_CFunction next) {
    py_Type type = tinypy_newtype(name, tp_object, NULL, NULL, false, true);
    py_bindmagic(type, __iter__, tinypy_wrapper__self);
    py_bindmagic(type, __next__, next);
    return type;
}

/* enumerate or zip as registered: the constructor and the stepping are the
 * native ones (native code builds and steps them without calling either). */
bool tinypy_pair_type_canonical(py_Type type) {
    if(type != tp_enumerate && type != tp_zip) return false;
    py_Ref make = py_tpfindmagic(type, __new__);
    py_Ref step = py_tpfindmagic(type, __next__);
    py_Ref self = py_tpfindmagic(type, __iter__);
    py_Ref init = py_tpfindmagic(type, __init__);
    if(make == NULL || make->type != tp_function || step == NULL || step->type != tp_nativefunc || self == NULL ||
       self->type != tp_nativefunc || self->_cfunc != tinypy_wrapper__self || init != py_tpfindmagic(tp_object, __init__))
        return false;
    const Function* fn = py_touserdata(make);
    return type == tp_enumerate ? fn->cfunc == enumerate__new__ && step->_cfunc == enumerate__next__
                                : fn->cfunc == zip__new__ && step->_cfunc == zip__next__;
}

/* The iterator types, in the order of their ids. */
void tinypy_builtins_native__register_types(py_Type expected) {
    py_Type type = iterator_type("enumerate", enumerate__next__);
    if(type != expected || type != tp_enumerate) c11__abort("enumerate: unexpected type id");
    py_bind(py_tpobject(type), "__new__(cls, iterable, start=0)", enumerate__new__);
    type = iterator_type("zip", zip__next__);
    if(type != tp_zip) c11__abort("zip: unexpected type id");
    py_bind(py_tpobject(type), "__new__(cls, *iterables, strict=False)", zip__new__);
    type = iterator_type("map", map__next__);
    if(type != tp_map) c11__abort("map: unexpected type id");
    py_bindmagic(type, __new__, map__new__);
    type = iterator_type("filter", filter__next__);
    if(type != tp_filter) c11__abort("filter: unexpected type id");
    py_bindmagic(type, __new__, filter__new__);
    type = iterator_type("reversed", reversed__next__);
    if(type != tp_reversed) c11__abort("reversed: unexpected type id");
    py_bindmagic(type, __new__, reversed__new__);
    py_bindmethod(tp_dict, "__reversed__", mapping__reversed__);
    py_bindmethod(tp_dict_iterator, "__reversed__", mapping__reversed__);
}

/* The functions and the types' names, into the builtins module. */
void tinypy_builtins_native__register(py_Ref builtins) {
    tp_callable_iterator = iterator_type("callable_iterator", callable_iterator__next__);
    py_bindfunc(builtins, "all", builtins_all);
    py_bindfunc(builtins, "any", builtins_any);
    py_bind(builtins, "sum(iterable, start=0)", builtins_sum);
    py_setdict(builtins, py_name("reversed"), py_tpobject(tp_reversed));
    py_bind(builtins, "sorted(iterable, key=None, reverse=False)", builtins_sorted);
    py_bindfunc(builtins, "ascii", builtins_ascii);
    py_bindfunc(builtins, "dir", builtins_dir);
    py_bindfunc(builtins, "help", builtins_help);
    py_bind(builtins, "complex(real, imag=0)", builtins_complex);
    static const py_Type types[] = {tp_enumerate, tp_zip, tp_map, tp_filter};
    for(unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        py_TypeInfo* ti = tinypy_typeinfo(types[i]);
        py_setdict(builtins, ti->name, &ti->self);
    }
}
