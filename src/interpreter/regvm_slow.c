#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/regvm_slow.h"

#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/fastpath.h"
#include "tinypy/interpreter/pattern.h"
#include "tinypy/objects/error.h"
#include "tinypy/objects/exception.h"
#include "tinypy/objects/iterator.h"
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/typeinfo.h"

#include <assert.h>

py_Name RegVM__inplace_name(RegOpcode op) {
    switch(op) {
        case RBC_ADD: return __iadd__;
        case RBC_SUB: return __isub__;
        case RBC_MUL: return __imul__;
        case RBC_TRUEDIV: return __itruediv__;
        case RBC_FLOORDIV: return __ifloordiv__;
        case RBC_MOD: return __imod__;
        case RBC_POW: return __ipow__;
        case RBC_LSHIFT: return __ilshift__;
        case RBC_RSHIFT: return __irshift__;
        case RBC_BITAND: return __iand__;
        case RBC_BITOR: return __ior__;
        case RBC_BITXOR: return __ixor__;
        case RBC_MATMUL: return __imatmul__;
        default: return NULL;
    }
}

TINYPY_CEVAL_COLD bool RegVM__slow_inplace(RegOpcode op, py_Ref out, py_Ref lhs, py_Ref rhs) {
    py_Name name = RegVM__inplace_name(op);
    py_Ref method = name ? py_tpfindmagic(lhs->type, name) : NULL;
    if(method) {
        /* Keep both operands alive even when a descriptor binds the hook. */
        py_push(lhs);
        py_push(rhs);
        py_Ref args = py_peek(-2);
        bool ok = tinypy_call_descriptor(method, args, args + 1, NULL);
        if(ok && py_retval()->type == tp_NotImplementedType)
            ok = RegVM__slow_binary(op, out, args, args + 1);
        else if(ok) *out = *py_retval();
        py_shrink(2);
        return ok;
    }
    return RegVM__slow_binary(op, out, lhs, rhs);
}

static TINYPY_INLINE int slow_type_equality(VM* vm, py_Type type) {
    py_TypeInfo* ti = c11__at(TypePointer, &vm->types, type)->ti;
    return ti->equality_version == vm->type_version ? ti->equality : tinypy_type_equality_resolve(ti);
}

/*
 * `lhs == rhs` when no Python code can run for it: 1 equal, 0 different, -1
 * not decided here. A None on either side of a value whose equality is
 * object's or a builtin type's is never equal to it; a left operand with
 * object's equality is equal to what it is identical to (tinypy_stack_binaryop
 * reaches the same answers through the method calls).
 */
int RegVM__quick_equal(py_Ref lhs, py_Ref rhs) {
    VM* vm = tinypy_current_vm;
    if(rhs->type == tp_NoneType || lhs->type == tp_NoneType) {
        py_Ref other = rhs->type == tp_NoneType ? lhs : rhs;
        if(other->type == tp_NoneType) return 1;
        if(other->type == tp_nil) return -1;
        return slow_type_equality(vm, other->type) != TINYPY_EQUALITY_OTHER ? 0 : -1;
    }
    if(lhs->is_ptr && slow_type_equality(vm, lhs->type) == TINYPY_EQUALITY_IDENTITY)
        return rhs->is_ptr && rhs->_obj == lhs->_obj;
    return -1;
}

TINYPY_CEVAL_COLD bool RegVM__slow_binary(RegOpcode op, py_Ref out, py_Ref lhs, py_Ref rhs) {
    bool ok;
    if(op == RBC_CMP_EQ || op == RBC_CMP_NE) {
        const int equal = RegVM__quick_equal(lhs, rhs);
        if(equal >= 0) {
            py_newbool(out, op == RBC_CMP_EQ ? equal : !equal);
            return true;
        }
    }
    switch(op) {
        case RBC_ADD: ok = py_binaryadd(lhs, rhs); break;
        case RBC_SUB: ok = py_binarysub(lhs, rhs); break;
        case RBC_MUL: ok = py_binarymul(lhs, rhs); break;
        case RBC_TRUEDIV: ok = py_binarytruediv(lhs, rhs); break;
        case RBC_FLOORDIV: ok = py_binaryfloordiv(lhs, rhs); break;
        case RBC_MOD: ok = py_binarymod(lhs, rhs); break;
        case RBC_POW: ok = py_binarypow(lhs, rhs); break;
        case RBC_LSHIFT: ok = py_binarylshift(lhs, rhs); break;
        case RBC_RSHIFT: ok = py_binaryrshift(lhs, rhs); break;
        case RBC_BITAND: ok = py_binaryand(lhs, rhs); break;
        case RBC_BITOR: ok = py_binaryor(lhs, rhs); break;
        case RBC_BITXOR: ok = py_binaryxor(lhs, rhs); break;
        case RBC_MATMUL: ok = py_binarymatmul(lhs, rhs); break;
        case RBC_CMP_LT: ok = py_lt(lhs, rhs); break;
        case RBC_CMP_LE: ok = py_le(lhs, rhs); break;
        case RBC_CMP_EQ: ok = py_eq(lhs, rhs); break;
        case RBC_CMP_NE: ok = py_ne(lhs, rhs); break;
        case RBC_CMP_GT: ok = py_gt(lhs, rhs); break;
        case RBC_CMP_GE: ok = py_ge(lhs, rhs); break;
        default: c11__unreachable();
    }
    if(!ok) return false;
    *out = *py_retval();
    return true;
}

TINYPY_CEVAL_COLD bool RegVM__slow_contains(py_Ref out, py_Ref container, py_Ref needle, bool invert) {
    py_Ref magic = py_tpfindmagic(container->type, __contains__);
    if(magic == NULL) return TypeError("'%t' type does not support '__contains__'", container->type);

    py_TValue args[2] = {*container, *needle};
    if(!py_call(magic, 2, args)) return false;
    int truth = tinypy_ceval_bool(py_retval());
    if(truth < 0) return false;
    py_newbool(out, invert ? !truth : truth);
    return true;
}

TINYPY_CEVAL_COLD bool RegVM__slow_build_imag(VM* self, py_Ref out, py_Ref value) {
    py_Ref f = py_getdict(self->builtins, py_name("complex"));
    assert(f != NULL);
    py_TValue args[2];
    py_newint(&args[0], 0);
    args[1] = *value;
    if(!py_call(f, 2, args)) return false;
    *out = *py_retval();
    return true;
}

TINYPY_CEVAL_COLD bool RegVM__slow_build_string(VM* self, py_Ref out, py_Ref begin, uint8_t count) {
    c11_sbuf ss;
    c11_sbuf__ctor(&ss);
    for(uint8_t i = 0; i < count; i++) {
        /* A field is format(value, ''): str(), unless a class has its own __format__. */
        const py_Type type = begin[i].type;
        if(!(type == tp_str || type == tp_int || type == tp_float || type == tp_bool || type == tp_NoneType
                 ? py_str(begin + i) : tinypy_format_spec(begin + i, (c11_sv){"", 0}))) {
            c11_sbuf__dtor(&ss);
            return false;
        }
        c11_sbuf__write_sv(&ss, py_tosv(&self->last_retval));
    }
    c11_sbuf__py_submit(&ss, out);
    return true;
}

/* Materialize an iterable in a rooted list. Fixed unpacking reads at most one
 * extra item, so an infinite iterator still reports "too many values". */
static bool unpack_iterable(py_Ref src, py_Ref out, int limit) {
    if(!py_iter(src)) return false;
    py_push(py_retval());
    py_Ref iterator = py_peek(-1);
    py_newlist(out);
    int status = 0;
    while(limit < 0 || py_list_len(out) < limit) {
        status = py_next(iterator);
        if(status <= 0) break;
        py_list_append(out, py_retval());
    }
    py_pop();
    return status >= 0;
}

TINYPY_CEVAL_COLD bool RegVM__slow_unpack_sequence(py_Ref src, py_Ref dst, uint8_t expected) {
    py_TValue* p;
    int length;
    switch(src->type) {
        case tp_tuple:
            length = py_tuple_len(src);
            p = py_tuple_data(src);
            break;
        case tp_list:
            length = py_list_len(src);
            if(length != expected) break;
            /* The destination can overlap the source register. */
            {
                py_TValue source = *src;
                for(int i = 0; i < length; i++)
                    tinypy_list_read(&source, i, &dst[i]);
            }
            return true;
        case tp_vec2i: {
            length = 2;
            if(expected != length) break;
            c11_vec2i val = py_tovec2i(src);
            py_newint(dst + 0, val.x);
            py_newint(dst + 1, val.y);
            return true;
        }
        case tp_vec2: {
            length = 2;
            if(expected != length) break;
            c11_vec2 val = py_tovec2(src);
            py_newfloat(dst + 0, val.x);
            py_newfloat(dst + 1, val.y);
            return true;
        }
        case tp_vec3i: {
            length = 3;
            if(expected != length) break;
            c11_vec3i val = py_tovec3i(src);
            py_newint(dst + 0, val.x);
            py_newint(dst + 1, val.y);
            py_newint(dst + 2, val.z);
            return true;
        }
        case tp_vec3: {
            length = 3;
            if(expected != length) break;
            c11_vec3 val = py_tovec3(src);
            py_newfloat(dst + 0, val.x);
            py_newfloat(dst + 1, val.y);
            py_newfloat(dst + 2, val.z);
            return true;
        }
        default: {
            py_Ref items = py_pushtmp();
            py_newnone(items);
            bool ok = unpack_iterable(src, items, (int)expected + 1);
            if(ok) {
                length = py_list_len(items);
                if(length != expected) ok = ValueError("expected %d values to unpack, got %d", expected, length);
                else
                    for(int i = 0; i < length; i++)
                        tinypy_list_read(items, i, &dst[i]);
            }
            py_pop();
            return ok;
        }
    }

    if(length != expected) return ValueError("expected %d values to unpack, got %d", expected, length);
    for(int i = 0; i < length; i++) dst[i] = p[i];
    return true;
}

TINYPY_CEVAL_COLD bool RegVM__slow_unpack_ex(py_Ref src, py_Ref dst, uint8_t prefix, uint8_t suffix) {
    /* Keep the source alive when the destination overlaps it; iterator calls
     * and GC may move it before the outputs are committed. */
    py_push(src);
    py_Ref source = py_peek(-1);
    py_Ref items = py_pushtmp();
    py_newnone(items);
    bool ok = true;
    if(source->type == tp_tuple || source->type == tp_list) *items = *source;
    else ok = unpack_iterable(source, items, -1);
    py_Ref rest = py_pushtmp();
    if(ok) {
        py_TValue* p;
        int length = tinypy_arrayview(items, &p);
        int exceed = length - prefix - suffix;
        if(exceed < 0) ok = ValueError("not enough values to unpack");
        else {
            py_newlistn(rest, exceed);
            tinypy_arrayview(items, &p);
            for(int i = 0; i < exceed; i++) py_list_setitem(rest, i, p + prefix + i);
            for(int i = 0; i < prefix; i++) dst[i] = p[i];
            dst[prefix] = *rest;
            for(int i = 0; i < suffix; i++) dst[prefix + 1 + i] = p[length - suffix + i];
        }
    }
    py_shrink(3);
    return ok;
}

static int match_pattern(py_Ref subject, py_Ref pattern, py_Ref captures);

/* Snapshot mapping entries before hashing user keys while building **rest. */
static bool pattern_snapshot_entry(py_Ref key, py_Ref value, void* context) {
    py_Ref items = context;
    py_Ref pair = py_pushtmp();
    py_newtuple(pair, 2);
    py_tuple_setitem(pair, 0, key);
    py_tuple_setitem(pair, 1, value);
    py_list_append(items, pair);
    py_pop();
    return true;
}

/* The builtin types whose instances match one positional sub-pattern as a whole (`int(n)`). */
static bool pattern_matches_self(py_Type type) {
    static const py_Type types[] = {tp_bool, tp_int, tp_float, tp_str, tp_bytes, tp_list, tp_tuple, tp_dict,
                                    tp_set, tp_frozenset, tp_bytearray};
    for(unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        if(py_issubclass(type, types[i])) return true;
    return false;
}

/* Class(positional..., name=pattern...): an instance of the class whose
 * attributes match; positional patterns name attributes through the class's
 * __match_args__. A missing attribute is no match, not an error. */
static int match_class_pattern(py_Ref subject, py_Ref pattern, py_Ref captures, int positional) {
    py_Ref cls = py_tuple_getitem(pattern, 2);
    if(cls->type != tp_type) {
        TypeError("class pattern must refer to a class");
        return -1;
    }
    const py_Type type = py_totype(cls);
    if(!py_isinstance(subject, type)) return 0;
    const int length = py_tuple_len(pattern);
    int at = 3;
    if(positional > 0 && pattern_matches_self(type)) {
        if(positional > 1) {
            TypeError("%t() accepts 1 positional sub-pattern (%d given)", type, positional);
            return -1;
        }
        int result = match_pattern(subject, py_tuple_getitem(pattern, at++), captures);
        if(result != 1) return result;
        positional = 0;
    }
    py_Ref names = positional > 0 ? py_tpfindname(type, py_name("__match_args__")) : NULL;
    if(positional > 0 && (names == NULL || names->type != tp_tuple || py_tuple_len(names) < positional)) {
        TypeError("%t() accepts %d positional sub-patterns (%d given)", type,
                  names != NULL && names->type == tp_tuple ? py_tuple_len(names) : 0, positional);
        return -1;
    }
    for(int i = 0; at < length; i++) {
        py_Ref name;
        if(i < positional) {
            name = py_tuple_getitem(py_tpfindname(type, py_name("__match_args__")), i);
            if(!py_isstr(name)) {
                TypeError("__match_args__ elements must be strings");
                return -1;
            }
        } else name = py_tuple_getitem(pattern, at++);
        py_StackRef p0 = py_peek(0);
        if(!py_getattr(subject, py_namev(py_tosv(name)))) {
            if(!py_matchexc(tp_AttributeError)) return -1;
            py_clearexc(p0);
            return 0;
        }
        py_Ref value = py_pushtmp();
        *value = *py_retval();
        int result = match_pattern(value, py_tuple_getitem(pattern, at++), captures);
        py_pop();
        if(result != 1) return result;
    }
    return 1;
}

static int match_pattern_body(py_Ref subject, py_Ref pattern, py_Ref captures) {
    const int kind = (int)py_toint(py_tuple_getitem(pattern, 0));
    if(kind == TINYPY_PATTERN_WILDCARD) return 1;
    if(kind == TINYPY_PATTERN_SINGLETON) return py_isidentical(subject, py_tuple_getitem(pattern, 1));
    if(kind == TINYPY_PATTERN_VALUE) {
        if(!py_eq(subject, py_tuple_getitem(pattern, 1))) return -1;
        return py_bool(py_retval());
    }
    const int index = (int)py_toint(py_tuple_getitem(pattern, 1));
    if(kind == TINYPY_PATTERN_CAPTURE) {
        py_list_setitem(captures, index, subject);
        return 1;
    }
    if(kind == TINYPY_PATTERN_AS) {
        int result = match_pattern(subject, py_tuple_getitem(pattern, 2), captures);
        if(result == 1) py_list_setitem(captures, index, subject);
        return result;
    }
    if(kind == TINYPY_PATTERN_OR) {
        const int count = py_tuple_len(pattern) - 2;
        for(int i = 0; i < count; i++) {
            int result = match_pattern(subject, py_tuple_getitem(pattern, i + 2), captures);
            if(result != 0) return result;
        }
        return 0;
    }
    if(kind == TINYPY_PATTERN_CLASS) return match_class_pattern(subject, pattern, captures, index);
    if(kind == TINYPY_PATTERN_SEQUENCE) {
        /* Iterators and text are not structural sequences. Assignment
         * unpacking, unlike matching, accepts arbitrary iterables. */
        if(!py_isinstance(subject, tp_list) && !py_isinstance(subject, tp_tuple) &&
           !py_isinstance(subject, tp_range)) return 0;
        /* A range's length too (OverflowError beyond int64, as CPython). */
        if(!py_len(subject)) return -1;
        const uint64_t length = (uint64_t)py_toint(py_retval());
        const int count = py_tuple_len(pattern) - 2;
        if(index < 0 ? length != (uint64_t)count : length < (uint64_t)(count - 1)) return 0;
        /* Destinations must be stable stack slots: generic iteration can run
         * Python and move heap objects while unpacking. */
        py_Ref items = py_pushtmp();
        py_newnone(items);
        for(int i = 1; i < count; i++) py_newnone(py_pushtmp());
        bool ok = index < 0
            ? RegVM__slow_unpack_sequence(subject, items, (uint8_t)count)
            : RegVM__slow_unpack_ex(subject, items, (uint8_t)index, (uint8_t)(count - index - 1));
        int result = ok ? 1 : -1;
        for(int i = 0; result == 1 && i < count; i++)
            result = match_pattern(items + i, py_tuple_getitem(pattern, i + 2), captures);
        py_shrink(count > 0 ? count : 1);
        return result;
    }
    assert(kind == TINYPY_PATTERN_MAPPING);
    if(!py_isinstance(subject, tp_dict)) return 0;
    const int count = (py_tuple_len(pattern) - 2) / 2;
    if(py_dict_len(subject) < count) return 0;
    py_Ref keys = py_pushtmp();
    py_newdict(keys);
    py_Ref values = py_pushtmp();
    py_newtuple(values, count);
    int result = 1;
    for(int i = 0; result == 1 && i < count; i++) {
        py_Ref key = py_tuple_getitem(pattern, 2 + i * 2);
        int found = py_dict_getitem(keys, key);
        if(found != 0) {
            if(found > 0) ValueError("duplicate key in mapping pattern");
            result = -1;
            break;
        }
        /* Reload after a user-defined equality/hash may have collected. */
        key = py_tuple_getitem(pattern, 2 + i * 2);
        if(!py_dict_setitem(keys, key, key)) { result = -1; break; }
        result = py_dict_getitem(subject, py_tuple_getitem(pattern, 2 + i * 2));
        if(result == 1) py_tuple_setitem(values, i, py_retval());
    }
    for(int i = 0; result == 1 && i < count; i++)
        result = match_pattern(py_tuple_getitem(values, i), py_tuple_getitem(pattern, 3 + i * 2), captures);
    if(result == 1 && index >= 0) {
        py_Ref entries = py_pushtmp();
        py_newlist(entries);
        if(!py_dict_apply(subject, pattern_snapshot_entry, entries)) result = -1;
        py_Ref rest = py_pushtmp();
        py_newdict(rest);
        for(int i = 0; result == 1 && i < py_list_len(entries); i++) {
            py_Ref pair = py_list_getitem(entries, i);
            int found = py_dict_getitem(keys, py_tuple_getitem(pair, 0));
            if(found < 0) result = -1;
            else if(found == 0) {
                pair = py_list_getitem(entries, i);
                if(!py_dict_setitem(rest, py_tuple_getitem(pair, 0), py_tuple_getitem(pair, 1))) result = -1;
            }
        }
        if(result == 1) py_list_setitem(captures, index, rest);
        py_shrink(2);
    }
    py_shrink(2);
    return result;
}

static int match_pattern(py_Ref subject, py_Ref pattern, py_Ref captures) {
    py_push(subject);
    py_push(pattern);
    int result = match_pattern_body(py_peek(-2), py_peek(-1), captures);
    py_shrink(2);
    return result;
}

TINYPY_CEVAL_COLD bool RegVM__slow_match_pattern(py_Ref subject, py_Ref recipe, py_Ref out) {
    py_push(subject);
    py_push(recipe);
    py_Ref captures = py_pushtmp();
    const int count = (int)py_toint(py_tuple_getitem(py_peek(-2), 0));
    py_newlistn(captures, count);
    /* py_newlistn leaves elements uninitialized. Matching can execute Python
     * and collect before some or all captures have been assigned. Every slot
     * must contain a valid value before exposing the list to a safepoint. */
    for(int i = 0; i < count; i++) py_newnone(py_list_getitem(captures, i));
    int result = match_pattern(py_peek(-3), py_tuple_getitem(py_peek(-2), 1), captures);
    if(result == 1) *out = *captures;
    else if(result == 0) py_newnone(out);
    py_shrink(3);
    return result >= 0;
}

TINYPY_CEVAL_COLD FrameResult RegVM__unwind_frame(VM* self, py_Frame* frame) {
    self->curr_function = NULL;
    /*
     * The class being defined lives in a register of the frame running its
     * body; it only dies with that frame. An exception that a class body
     * catches from a callee must leave it intact.
     */
    /* "At or above this frame" on the value stack; a generator's registers
     * are its object's slots instead, and only what lies among them is its
     * own (the object's header says how many: Frame__detached_end). */
    const py_TValue* const end = frame->storage_kind == FRAME_STORAGE_DETACHED
                                     ? Frame__detached_end(frame)
                                     : self->stack.end + TINYPY_MAX_CO_VARNAMES;
    while(self->curr_class != NULL && self->curr_class >= frame->p0 && self->curr_class < end)
        self->curr_class = self->outer_class_count ? self->outer_classes[--self->outer_class_count] : NULL;
    VM__pop_frame(self);
    return RES_ERROR;
}

TINYPY_CEVAL_COLD int32_t RegVM__jit_error(VM* self, py_Frame* frame, const RegCode* code) {
    assert(!py_isnil(&self->unhandled_exc));
    py_BaseException__stpush(frame,
                             &self->unhandled_exc,
                             frame->co->src,
                             Frame__lineno(frame),
                             !frame->is_locals_special ? frame->co->name->data : NULL);
    self->curr_function = NULL;
    if(frame->exc_stack.length > 0) {
        const int32_t handler = Frame__find_handler(frame, &self->unhandled_exc);
        if(handler >= 0 && handler < code->code.length) {
            /* A generator's registers are its object's slots: the stack top
             * is whoever resumed it, left alone. */
            if(frame->storage_kind != FRAME_STORAGE_DETACHED) self->stack.sp = frame->locals + code->nregs;
            return handler;
        }
    }
    (void)RegVM__unwind_frame(self, frame);
    return -1;
}

TINYPY_CEVAL_COLD FrameResult RegVM__slow_error(VM* self, py_Frame* frame, int32_t source_ip) {
    frame->ip = source_ip;
    assert(!py_isnil(&self->unhandled_exc));
    py_BaseException__stpush(frame,
                             &self->unhandled_exc,
                             frame->co->src,
                             Frame__lineno(frame),
                             !frame->is_locals_special ? frame->co->name->data : NULL);
    return RegVM__unwind_frame(self, frame);
}
