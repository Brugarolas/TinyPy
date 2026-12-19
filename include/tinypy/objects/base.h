#pragma once

#include "tinypy/tinypy.h"

#include <string.h>
#include <assert.h>

typedef struct PyObject PyObject;
typedef struct VM VM;
extern TINYPY_THREAD_LOCAL VM* tinypy_current_vm;

/*
 * 16 bytes: an 8-byte header (type, is_ptr, `extra`) and an 8-byte payload.
 * General list storage, tuples, dict entries, instance slots and frames use
 * arrays of these. Homogeneous primitive lists store raw payloads instead
 * (interpreter/types.h). Wider payloads use the
 * bytes from `extra` on: inline strings (str.h: size in `extra`, up to
 * TINYPY_INLINE_STR_MAX bytes from offset 8) and vec3/vec3i (12 bytes from
 * offset 4, vmath.c). vec4i is a heap object.
 */
typedef struct py_TValue {
    py_Type type;
    bool is_ptr;
    int extra;

    union {
        int64_t _i64;
        double _f64;
        bool _bool;
        py_CFunction _cfunc;
        PyObject* _obj;
        c11_vec2 _vec2;
        c11_vec2i _vec2i;
        c11_color32 _color32;
        void* _ptr;
        char _chars[8];
    };
} py_TValue;

/* The longest string kept inside a py_TValue: its c11_string (int size, then
 * the bytes and a NUL) starts at `extra`. */
#define TINYPY_INLINE_STR_MAX ((int)(16 - 4 - sizeof(int) - 1))

/* Internal translation units know TValue's layout. Keep the opaque public
 * C-API functions available, including when their addresses are taken. */
#ifndef TINYPY_NO_INLINE_ACCESSORS
static inline py_i64 tinypy__inline_toint(py_Ref self) {
    assert(self->type == tp_int);
    return self->_i64;
}
static inline double tinypy__inline_tofloat(py_Ref self) {
    assert(self->type == tp_float);
    return self->_f64;
}
static inline bool tinypy__inline_tobool(py_Ref self) {
    assert(self->type == tp_bool);
    return self->_bool;
}
#define py_toint(self) tinypy__inline_toint((self))
#define py_tofloat(self) tinypy__inline_tofloat((self))
#define py_tobool(self) tinypy__inline_tobool((self))
#endif

/*
 * Inline scalar constructors for the interpreter. The first word (type,
 * is_ptr = false, extra = 0) is one 8-byte store and payloads are written as
 * whole words, so copying a freshly created value never stalls on store
 * forwarding from narrower stores. The exported functions stay available as
 * (py_newint)(...) etc.
 */
#if !defined(TINYPY_NO_INLINE_VALUES) && !(defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
static inline void tinypy__scalar_header(py_TValue* out, py_Type type) {
    uint64_t word = (uint16_t)type;
    memcpy(out, &word, sizeof(word));
}
static inline void tinypy__inline_newint(py_TValue* out, int64_t val) {
    tinypy__scalar_header(out, tp_int);
    out->_i64 = val;
}
static inline void tinypy__inline_newfloat(py_TValue* out, double val) {
    tinypy__scalar_header(out, tp_float);
    out->_f64 = val;
}
static inline void tinypy__inline_newbool(py_TValue* out, bool val) {
    tinypy__scalar_header(out, tp_bool);
    out->_i64 = val ? 1 : 0;
}
static inline void tinypy__inline_newscalar(py_TValue* out, py_Type type) {
    tinypy__scalar_header(out, type);
    out->_i64 = 0;
}
#define py_newint(out, val) tinypy__inline_newint((out), (val))
#define py_newfloat(out, val) tinypy__inline_newfloat((out), (val))
#define py_newbool(out, val) tinypy__inline_newbool((out), (val))
#define py_newnone(out) tinypy__inline_newscalar((out), tp_NoneType)
#define py_newnil(out) tinypy__inline_newscalar((out), tp_nil)
#endif
