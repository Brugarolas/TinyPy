#pragma once

#include "tinypy/compiler/hir_source.h"
#include "tinypy/common/serialize.h"

/* The on-disk 1.1 format is unchanged. Only this codec knows how source
 * operations and source locations are represented in that format. */
void PyHirWire__write(c11_serializer* s, const CodeObject* co);
bool PyHirWire__read(c11_deserializer* d, CodeObject* co);
