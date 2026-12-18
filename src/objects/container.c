#include "tinypy/objects/container.h"
#include "tinypy/common/name.h"

#define FIXEDHASH_T__SOURCE
#define K py_Name
#define V py_TValue
#define NAME CachedNames
#define hash(key) tinypy_name_hash(key)
#include "tinypy/xmacros/fixedhash.h"
#undef FIXEDHASH_T__SOURCE
