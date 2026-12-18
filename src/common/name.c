#if TINYPY_ENABLE_CUSTOM_SNAME == 0

#include "tinypy/common/name.h"
#include "tinypy/common/str.h"
#include "tinypy/tinypy.h"
#include "tinypy/common/threads.h"
#include <assert.h>

typedef struct NameBucket NameBucket;

typedef struct NameBucket {
    NameBucket* next;
    uint64_t hash;
    int size;     // size of the data excluding the null-terminator
    char data[];  // null-terminated data
} NameBucket;

static struct {
    NameBucket* table[0x10000];
#if TINYPY_ENABLE_THREADS
    atomic_flag lock;
#endif
} tinypy_string_table;

#define MAGIC_METHOD(x) py_Name x;
#include "tinypy/xmacros/magics.h"
#undef MAGIC_METHOD

void tinypy_names_initialize() {
#define MAGIC_METHOD(x) x = py_name(#x);
#include "tinypy/xmacros/magics.h"
#undef MAGIC_METHOD
}

void tinypy_names_finalize() {
    for(int i = 0; i < 0x10000; i++) {
        NameBucket* p = tinypy_string_table.table[i];
        while(p) {
            NameBucket* next = p->next;
            py_free(p);
            p = next;
        }
        tinypy_string_table.table[i] = NULL;
    }
}

py_Name py_namev(c11_sv name) {
#if TINYPY_ENABLE_THREADS
    while(atomic_flag_test_and_set(&tinypy_string_table.lock)) {
        c11_thrd__yield();
    }
#endif
    uint64_t hash = c11_sv__hash(name);
    int index = hash & 0xFFFF;
    NameBucket* p = tinypy_string_table.table[index];
    NameBucket* prev = NULL;
    bool found = false;
    while(p) {
        c11_sv p_sv = {p->data, p->size};
        if(p->hash == hash && c11__sveq(p_sv, name)) {
            found = true;
            break;
        }
        prev = p;
        p = p->next;
    }
    if(found) {
#if TINYPY_ENABLE_THREADS
        atomic_flag_clear(&tinypy_string_table.lock);
#endif
        return (py_Name)p;
    }

    NameBucket* bucket = py_malloc(sizeof(NameBucket) + name.size + 1);
    bucket->next = NULL;
    bucket->hash = hash;
    bucket->size = name.size;
    memcpy(bucket->data, name.data, name.size);
    bucket->data[name.size] = '\0';
    if(prev == NULL) {
        tinypy_string_table.table[index] = bucket;
    } else {
        assert(prev->next == NULL);
        prev->next = bucket;
    }
#if TINYPY_ENABLE_THREADS
    atomic_flag_clear(&tinypy_string_table.lock);
#endif
    return (py_Name)bucket;
}

c11_sv py_name2sv(py_Name index) {
    NameBucket* p = (NameBucket*)index;
    return (c11_sv){p->data, p->size};
}

py_Name py_name(const char* name) {
    c11_sv sv;
    sv.data = name;
    sv.size = strlen(name);
    return py_namev(sv);
}

const char* py_name2str(py_Name index) {
    NameBucket* p = (NameBucket*)index;
    return p->data;
}

uint64_t tinypy_name_hash(py_Name index) {
    assert(index != NULL);
    return ((NameBucket*)index)->hash;
}

#endif
