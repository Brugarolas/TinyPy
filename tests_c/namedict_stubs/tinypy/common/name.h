#pragma once
#include "tinypy/tinypy.h"
static inline uint64_t tinypy_name_hash(py_Name name) { return name->hash; }
