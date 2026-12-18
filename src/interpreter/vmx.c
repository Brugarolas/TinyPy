#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/shape.h"
#include <assert.h>

bool tinypy_wrapper__self(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), argv);
    return true;
}

int py_replinput(char* buf, int max_size) {
    buf[0] = '\0';  // reset first char because we check '@' at the beginning

    int size = 0;
    bool multiline = false;
    printf(">>> ");

    while(true) {
        int c = tinypy_current_vm->callbacks.getchr();
        if(c == EOF) return -1;

        if(c == '\n') {
            char last = '\0';
            if(size > 0) last = buf[size - 1];
            if(multiline) {
                if(last == '\n') {
                    break;  // 2 consecutive newlines to end multiline input
                } else {
                    printf("... ");
                }
            } else {
                if(last == ':' || last == '(' || last == '[' || last == '{' || buf[0] == '@') {
                    printf("... ");
                    multiline = true;
                } else {
                    break;
                }
            }
        }

        if(size == max_size - 1) {
            buf[size] = '\0';
            return size;
        }

        buf[size++] = c;
    }

    buf[size] = '\0';
    return size;
}

py_Ref py_name2ref(py_Name name) {
    assert(name != NULL);
    CachedNames* d = &tinypy_current_vm->cached_names;
    py_Ref res = CachedNames__try_get(d, name);
    if(res != NULL) return res;
    // not found, create a new one
    py_newstrv(py_tmpr0(), py_name2sv(name));
    CachedNames__set(d, name, py_tmpr0());
    return CachedNames__try_get(d, name);
}

void PyObject__dtor(PyObject* self) {
    py_Dtor dtor = c11__getitem(TypePointer, &tinypy_current_vm->types, self->type).dtor;
    if(dtor) dtor(PyObject__userdata(self));
    if(self->slots == TINYPY_OBJ_DICT_SLOTS) {
        NameDict* dict = PyObject__dict(self);
        NameDict__dtor(dict);
    } else if(self->slots == TINYPY_OBJ_SHAPED_SLOTS) {
        ShapeStorage__delete(ShapeObject__storage(self));
    }
}

ManagedHeapSwpetInfo* ManagedHeapSwpetInfo__new() {
    ManagedHeapSwpetInfo* self = py_malloc(sizeof(ManagedHeapSwpetInfo));
    memset(self, 0, sizeof(ManagedHeapSwpetInfo));
    self->types_length = tinypy_current_vm->types.length;
    self->small_types = py_malloc(sizeof(int) * self->types_length);
    self->large_types = py_malloc(sizeof(int) * self->types_length);
    for(int i = 0; i < self->types_length; i++) {
        self->small_types[i] = 0;
        self->large_types[i] = 0;
    }
    self->start_ns = time_ns();
    return self;
}

void ManagedHeapSwpetInfo__delete(ManagedHeapSwpetInfo* self) {
    py_free(self->small_types);
    py_free(self->large_types);
    memset(self, 0, sizeof(ManagedHeapSwpetInfo));
    py_free(self);
}
