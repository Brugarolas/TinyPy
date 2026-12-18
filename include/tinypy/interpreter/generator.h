#pragma once

#include "tinypy/interpreter/frame.h"
#include "tinypy/tinypy.h"

/*
 * Generators, coroutines and async generators: a suspended register-VM frame.
 * While suspended, `frame` is owned here and its registers (from the callable
 * slot to the end of the register window) are saved in slot 0; slot 1 roots
 * the value being sent in.
 */
typedef struct Generator{
    py_Frame* frame;
    int state; /* 0 created, 1 suspended, 2 closed, 3 running */
    bool awaited;  /* a native await/asend currently drives it */
    bool yielded;  /* last suspension was a YIELD (not an AWAIT inside the body) */
    int32_t resume_pc; /* register-bytecode pc to resume at */
} Generator;

void tinypy_newgenerator(py_Ref out, py_Frame* frame, py_TValue* begin, py_TValue* end);

void Generator__dtor(Generator* ud);
py_Type tinypy_coroutine__register(void);
py_Type tinypy_coroutine_wrapper__register(void);
py_Type tinypy_async_generator__register(void);
py_Type tinypy_async_generator_asend__register(void);
bool tinypy_getawaitable(py_Ref value);
int tinypy_resume_iterator(py_Ref iterator, py_Ref sent, bool throwing);
