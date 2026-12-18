#pragma once

#include "tinypy/compiler/hir.h"
#include "tinypy/compiler/hir_source.h"
#include "tinypy/compiler/hir_ssa.h"

#ifndef TINYPY_HIR_PARSER_EAGER
#define TINYPY_HIR_PARSER_EAGER 0
#endif
#ifndef TINYPY_HIR_PARSER_DIAGNOSTICS
#define TINYPY_HIR_PARSER_DIAGNOSTICS 0
#endif

typedef struct PyHirParser {
    FrontendArena arena;
    c11_vector ops; /* PyHirSourceOp */
    PyHirLinearBuilder linear;
} PyHirParser;

void PyHirParser__init(PyHirParser* p, bool record_ssa);
void PyHirParser__destroy(PyHirParser* p);
int32_t PyHirParser__emit(PyHirParser* p, Opcode opcode, uint16_t immediate,
                          int32_t line, int32_t region);
void PyHirParser__patch(PyHirParser* p, int32_t ip, int32_t target);
/* Resolve structured loop edges and publish packed source HIR.
 * False leaves the CodeObject source storage untouched. */
bool PyHirParser__project(PyHirParser* p, CodeObject* co);
