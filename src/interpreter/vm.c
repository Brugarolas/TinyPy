#include "tinypy/common/stack_bounds.h"
#include "tinypy/interpreter/bindings.h"
#include "tinypy/jit/native.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/memo.h"
#include "tinypy/interpreter/perf.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/common/memorypool.h"
#include "tinypy/compiler/arena.h"
#include "tinypy/common/utils.h"
#include "tinypy/interpreter/generator.h"
#include "tinypy/interpreter/shape.h"
#include "tinypy/interpreter/modules.h"
#include "tinypy/interpreter/typeinfo.h"
#include "tinypy/objects/base.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/common/_generated.h"
#include "tinypy/objects/exception.h"
#include "tinypy/objects/iterator.h"
#include "tinypy/interpreter/intops.h"
#include "tinypy/tinypy.h"
#include <stdbool.h>
#include <assert.h>

#include <stdio.h>

/* TINYPY_GC_VERIFY=1: every slot of a shaped object the collector marks must
 * hold what its shape node says was ever stored there (Shape::field_type). A
 * store that did not keep the node would let compiled code read the slot as
 * the wrong type; the stress runs find such a store here. */
static bool tinypy_shape_verify;
static void tinypy_shape_verify_object(PyObject* obj, ShapeStorage* storage) {
    for(Shape* node = storage->shape; node != NULL && node->parent != NULL; node = node->parent) {
        const py_TValue* value = &storage->values[node->added_slot];
        if(node->field_type == TINYPY_FIELD_ANY || node->field_type == value->type) continue;
        fprintf(stderr, "shape verify: %s instance, slot %u (%s) holds type %d, its node says %d\n",
                py_tpname(obj->type), (unsigned)node->added_slot, py_name2str(node->added_name), (int)value->type,
                (int)node->field_type);
        abort();
    }
}

static char* tinypy_default_importfile(const char* path, int* data_size) {
#if TINYPY_ENABLE_OS
    FILE* f = fopen(path, "rb");
    if(f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buffer = py_malloc(size + 1);
    size = fread(buffer, 1, size, f);
    buffer[size] = 0;
    fclose(f);
    if(data_size) *data_size = (int)size;
    return buffer;
#else
    return NULL;
#endif
}

static void tinypy_default_print(const char* data) { printf("%s", data); }

static void tinypy_default_flush() { fflush(stdout); }

static int tinypy_default_getchr() { return getchar(); }

void py_profiler_begin() {
    LineProfiler* lp = &tinypy_current_vm->line_profiler;
    TraceInfo* trace_info = &tinypy_current_vm->trace_info;
    if(trace_info->func == NULL) py_sys_settrace(LineProfiler_tracefunc, true);
    c11__rtassert(trace_info->func == LineProfiler_tracefunc);
    LineProfiler__begin(lp);
}

void py_profiler_end() {
    LineProfiler* lp = &tinypy_current_vm->line_profiler;
    LineProfiler__end(lp);
}

void py_profiler_reset() {
    LineProfiler* lp = &tinypy_current_vm->line_profiler;
    LineProfiler__reset(lp);
}

char* py_profiler_report() {
    LineProfiler* lp = &tinypy_current_vm->line_profiler;
    if(lp->enabled) LineProfiler__end(lp);
    c11_string* s = LineProfiler__get_report(lp);
    char* s_dup = c11_strdup(s->data);
    c11_string__delete(s);
    return s_dup;
}

void LineProfiler_tracefunc(py_Frame* frame, enum py_TraceEvent event) {
    LineProfiler* lp = &tinypy_current_vm->line_profiler;
    if(lp->enabled) LineProfiler__tracefunc_internal(lp, frame, event);
}

static int BinTree__cmp_cstr(void* lhs, void* rhs) {
    const char* l = (const char*)lhs;
    const char* r = (const char*)rhs;
    return strcmp(l, r);
}

void VM__ctor(VM* self) {
    {
        const char* verify = getenv("TINYPY_GC_VERIFY");
        tinypy_shape_verify = verify != NULL && verify[0] != '\0' && verify[0] != '0';
    }
    self->top_frame = NULL;
    self->reg_versioned = self->reg_versioned_ready = false;
    self->reg_numeric_unary = false;
    self->hir_classes = NULL;
    RegVM__classes_install();

    const static BinTreeConfig modules_config = {
        .f_cmp = BinTree__cmp_cstr,
        .need_free_key = false,
    };
    BinTree__ctor(&self->modules, "", py_NIL(), &modules_config);
    c11_vector__ctor(&self->types, sizeof(TypePointer));

    self->builtins = NULL;
    self->main = NULL;

    self->callbacks.importfile = tinypy_default_importfile;
    self->callbacks.lazyimport = NULL;
    self->callbacks.print = tinypy_default_print;
    self->callbacks.flush = tinypy_default_flush;
    self->callbacks.getchr = tinypy_default_getchr;

    self->last_retval = *py_NIL();
    self->unhandled_exc = *py_NIL();
    self->bind_source = NULL;
    self->suspend_clock = 0;
    self->handled_exceptions = 0;
    self->type_version = 1;  // 0 means "never resolved" in py_TypeInfo
    self->reg_builtin_version = 0;  // never equal: computed on first use
    self->reg_builtin_flags = 0;
    self->memo_tables = NULL;
    self->memo_builtin_count = 0;

    self->recursion_depth = 0;
    self->max_recursion_depth = 1000;
    self->generator_depth = 0;

    memset(self->reg, 0, sizeof(self->reg));

    self->ctx = NULL;
    self->curr_class = NULL;
    self->outer_class_count = 0;
    self->curr_function = NULL;

    self->regjit_hooks = NULL;
    self->jit_roots = NULL;
    self->compile_roots = NULL;
    self->regjit_userdata = NULL;

    memset(&self->trace_info, 0, sizeof(TraceInfo));
    memset(&self->watchdog_info, 0, sizeof(WatchdogInfo));
    LineProfiler__ctor(&self->line_profiler);

    FixedMemoryPool__ctor(&self->pool_frame, sizeof(py_Frame), 32);

    ManagedHeap__ctor(&self->heap);
    self->stack.begin = ImmixOs__map(TINYPY_VM_STACK_BYTES);
    if(self->stack.begin == NULL) c11__abort("out of memory");
    self->stack.sp = self->stack.begin;
    self->stack.end = self->stack.begin + TINYPY_VM_STACK_SIZE;
    VM__c_stack_bounds(self);
    /* Without the native stack's bounds, the value stack is what ends a
     * runaway recursion before the native one overflows: keep it short. */
    if(self->c_stack_limit == 0 && TINYPY_VM_STACK_SIZE > 16384) self->stack.end = self->stack.begin + 16384;

    CachedNames__ctor(&self->cached_names);

    /* Init Builtin Types */
    // 0: unused
    TypePointer* placeholder = c11_vector__emplace(&self->types);
    placeholder->ti = NULL;
    placeholder->dtor = NULL;
    placeholder->lazy_dtor = false;

#define validate(t, expr)                                                                          \
    if(t != (expr)) abort()

    validate(tp_object, tinypy_newtype("object", tp_nil, NULL, NULL, true, false));
    validate(tp_type, tinypy_newtype("type", tp_object, NULL, NULL, false, true));
    tinypy_object__register();

    validate(tp_int, tinypy_newtype("int", tp_object, NULL, NULL, false, true));
    validate(tp_float, tinypy_newtype("float", tp_object, NULL, NULL, false, true));
    validate(tp_bool, tinypy_newtype("bool", tp_object, NULL, NULL, false, true));
    tinypy_number__register();

    validate(tp_str, tinypy_str__register());
    validate(tp_str_iterator, tinypy_str_iterator__register());

    validate(tp_list, tinypy_list__register());
    validate(tp_tuple, tinypy_tuple__register());
    validate(tp_list_iterator, tinypy_list_iterator__register());
    validate(tp_tuple_iterator, tinypy_tuple_iterator__register());

    validate(tp_slice, tinypy_slice__register());
    validate(tp_range, tinypy_range__register());
    validate(tp_range_iterator, tinypy_range_iterator__register());
    validate(tp_module, tinypy_module__register());

    validate(tp_function, tinypy_function__register());
    validate(tp_nativefunc, tinypy_nativefunc__register());
    validate(tp_boundmethod, tinypy_boundmethod__register());

    validate(tp_super, tinypy_super__register());
    validate(tp_BaseException, tinypy_BaseException__register());
    validate(tp_Exception, tinypy_Exception__register());
    validate(tp_bytes, tinypy_bytes__register());
    validate(tp_bytes_iterator, tinypy_bytes_iterator__register());
    validate(tp_namedict, tinypy_namedict__register());
    validate(tp_locals, tinypy_newtype("locals", tp_object, NULL, NULL, false, true));
    validate(tp_code, tinypy_code__register());

    validate(tp_dict, tinypy_dict__register());
    validate(tp_dict_iterator, tinypy_dict_items__register());

    validate(tp_property, tinypy_property__register());
    validate(tp_star_wrapper, tinypy_newtype("star_wrapper", tp_object, NULL, NULL, false, true));

    validate(tp_staticmethod, tinypy_staticmethod__register());
    validate(tp_classmethod, tinypy_classmethod__register());

    validate(tp_NoneType, tinypy_newtype("NoneType", tp_object, NULL, NULL, false, true));
    validate(tp_NotImplementedType,
             tinypy_newtype("NotImplementedType", tp_object, NULL, NULL, false, true));
    validate(tp_ellipsis, tinypy_newtype("ellipsis", tp_object, NULL, NULL, false, true));
    validate(tp_generator, tinypy_generator__register());
    tinypy_str__register_late();

    self->builtins = tinypy_builtins__register();

    // inject some builtin exceptions: CPython's hierarchy, open to subclasses
#define INJECT_BUILTIN_EXC(name, TBase)                                                            \
    do {                                                                                           \
        py_Type type = tinypy_newtype(#name, TBase, self->builtins, NULL, false, false);               \
        py_setdict(self->builtins, py_name(#name), py_tpobject(type));                             \
        validate(tp_##name, type);                                                                 \
    } while(0)

    INJECT_BUILTIN_EXC(SystemExit, tp_BaseException);
    py_bindproperty(tp_SystemExit, "code", tinypy_SystemExit_code, NULL);
    INJECT_BUILTIN_EXC(KeyboardInterrupt, tp_BaseException);

    validate(tp_StopIteration, tinypy_StopIteration__register());
    py_setdict(self->builtins, py_name("StopIteration"), py_tpobject(tp_StopIteration));

    INJECT_BUILTIN_EXC(LookupError, tp_Exception);
    INJECT_BUILTIN_EXC(ArithmeticError, tp_Exception);
    INJECT_BUILTIN_EXC(SyntaxError, tp_Exception);
    INJECT_BUILTIN_EXC(RuntimeError, tp_Exception);
    INJECT_BUILTIN_EXC(RecursionError, tp_RuntimeError);
    INJECT_BUILTIN_EXC(OSError, tp_Exception);
    INJECT_BUILTIN_EXC(PermissionError, tp_OSError);
    INJECT_BUILTIN_EXC(NotImplementedError, tp_RuntimeError);
    INJECT_BUILTIN_EXC(TypeError, tp_Exception);
    INJECT_BUILTIN_EXC(IndexError, tp_LookupError);
    INJECT_BUILTIN_EXC(ValueError, tp_Exception);
    INJECT_BUILTIN_EXC(TimeoutError, tp_OSError);
    INJECT_BUILTIN_EXC(ZeroDivisionError, tp_ArithmeticError);
    INJECT_BUILTIN_EXC(NameError, tp_Exception);
    INJECT_BUILTIN_EXC(UnboundLocalError, tp_NameError);
    INJECT_BUILTIN_EXC(AttributeError, tp_Exception);
    INJECT_BUILTIN_EXC(ImportError, tp_Exception);
    INJECT_BUILTIN_EXC(AssertionError, tp_Exception);
    INJECT_BUILTIN_EXC(KeyError, tp_LookupError);


    /* Setup Public Builtin Types */
    py_Type public_types[] = {
        tp_object,
        tp_type,
        tp_int,
        tp_float,
        tp_bool,
        tp_str,
        tp_list,
        tp_tuple,
        tp_slice,
        tp_range,
        tp_bytes,
        tp_dict,
        tp_property,
        tp_staticmethod,
        tp_classmethod,
        tp_super,
        tp_BaseException,
        tp_Exception,
    };

    for(int i = 0; i < c11__count_array(public_types); i++) {
        py_TypeInfo* ti = tinypy_typeinfo(public_types[i]);
        py_setdict(self->builtins, ti->name, &ti->self);
    }

    py_newnotimplemented(py_emplacedict(self->builtins, py_name("NotImplemented")));
    ManagedHeap__init_barriered_types();

    tinypy__add_module_stdc();
    tinypy__add_module_vmath();
    tinypy__add_module_array2d();

    validate(tp_coroutine, tinypy_coroutine__register());
    validate(tp_coroutine_wrapper, tinypy_coroutine_wrapper__register());
    validate(tp_async_generator, tinypy_async_generator__register());
    validate(tp_async_generator_asend, tinypy_async_generator_asend__register());
    INJECT_BUILTIN_EXC(StopAsyncIteration, tp_Exception);
    INJECT_BUILTIN_EXC(GeneratorExit, tp_BaseException);
    validate(tp_cell, tinypy_newtype("cell", tp_object, NULL, NULL, false, false));
    /* Ints beyond int64 (intops.h): the same name, so `type(x)` prints int. */
    validate(tp_bigint, tinypy_newtype("int", tp_int, NULL, NULL, false, true));
    INJECT_BUILTIN_EXC(OverflowError, tp_ArithmeticError);
    INJECT_BUILTIN_EXC(MemoryError, tp_Exception);
    validate(tp_traceback, tinypy_traceback__register());
    validate(tp_traceback_frame, tinypy_traceback_frame__register());
    validate(tp_traceback_code, tinypy_traceback_code__register());
    validate(tp_set, tinypy_set__register());
    validate(tp_frozenset, tinypy_frozenset__register());
    py_setdict(self->builtins, py_name("set"), py_tpobject(tp_set));
    py_setdict(self->builtins, py_name("frozenset"), py_tpobject(tp_frozenset));
    tinypy_builtins_native__register_types(tp_enumerate);
    tinypy_ExceptionGroup__register(self->builtins);
    /* The types without a fixed id come last (bytearray's iterator, iter(f, sentinel)'s,
     * a long range's). */
    validate(tp_bytearray, tinypy_bytearray__register());
    py_setdict(self->builtins, py_name("bytearray"), py_tpobject(tp_bytearray));
    tinypy_builtins_native__register(self->builtins);
    tinypy_longrange_iterator__register();
    /* A generator expression passed to one of these runs inline (compiler.c
     * FusedCallExpr) while the name still means the builtin: the call
     * compares what it finds under the name with the builtin kept here, under
     * a name no program can write. */
    static const char* const fusable[] = {"sum", "any", "all", "min", "max", "list", "tuple", "set", "sorted"};
    for(size_t i = 0; i < sizeof(fusable) / sizeof(fusable[0]); i++) {
        char hidden[16];
        snprintf(hidden, sizeof(hidden), "@=%s", fusable[i]);
        py_ItemRef builtin = py_getdict(self->builtins, py_name(fusable[i]));
        assert(builtin != NULL);
        py_setdict(self->builtins, py_name(hidden), builtin);
    }
    py_ItemRef join = py_getdict(py_tpobject(tp_str), py_name("join"));
    assert(join != NULL);
    py_setdict(self->builtins, py_name("@=str.join"), join);

#undef INJECT_BUILTIN_EXC
#undef validate

    /* The rest of CPython's exception names: nothing in C raises or tests
     * these, so they need no fixed index. */
    static const struct {
        const char* name;
        const char* base;
    } more_exceptions[] = {
        {"ModuleNotFoundError", "ImportError"},
        {"EOFError", "Exception"},
        {"FileNotFoundError", "OSError"},
        {"FileExistsError", "OSError"},
        {"IsADirectoryError", "OSError"},
        {"NotADirectoryError", "OSError"},
        {"ConnectionError", "OSError"},
        {"BufferError", "Exception"},
        {"FloatingPointError", "ArithmeticError"},
        {"IndentationError", "SyntaxError"},
        {"ReferenceError", "Exception"},
        {"SystemError", "Exception"},
        {"UnicodeError", "ValueError"},
        {"UnicodeDecodeError", "UnicodeError"},
        {"UnicodeEncodeError", "UnicodeError"},
        {"Warning", "Exception"},
        {"UserWarning", "Warning"},
        {"DeprecationWarning", "Warning"},
        {"RuntimeWarning", "Warning"},
        {"FutureWarning", "Warning"},
    };
    for(int i = 0; i < c11__count_array(more_exceptions); i++) {
        const py_Type base = py_totype(py_getdict(self->builtins, py_name(more_exceptions[i].base)));
        const py_Type type = tinypy_newtype(more_exceptions[i].name, base, self->builtins, NULL, false, false);
        py_setdict(self->builtins, py_name(more_exceptions[i].name), py_tpobject(type));
    }
    py_setdict(self->builtins, py_name("IOError"), py_tpobject(tp_OSError));
    py_setdict(self->builtins, py_name("EnvironmentError"), py_tpobject(tp_OSError));

    // add modules
    tinypy__add_module_os();
    tinypy__add_module_sys();
    tinypy__add_module_io();
    tinypy__add_module_math();
    tinypy__add_module_dis();
    tinypy__add_module_random();
    tinypy__add_module_json();
    tinypy__add_module_gc();
    tinypy__add_module_time();
    tinypy__add_module_easing();
    tinypy__add_module_traceback();
    tinypy__add_module_enum();
    tinypy__add_module_inspect();
    tinypy__add_module_pickle();
    tinypy__add_module_base64();
    tinypy__add_module_importlib();
    tinypy__add_module_unicodedata();

    py__add_module_periphery();  // optional
    tinypy__add_module_tinypy();

    /* Every builtin is native: no Python source is compiled to start (the
     * modules of python/ are compiled when a program imports them). */

    self->main = py_newmodule("__main__");
    Memo__init_vm(self);
    /* Builtin types are complete: from now on their namespace changes refresh it. */
    self->reg_versioned_ready = true;
    RegVM__refresh_versioned(self, 0);

#if defined(TINYPY_ENABLE_JIT) && TINYPY_ENABLE_JIT
    TinyJit__attach(self);
#endif
    RegVM__opstats_init();

    if(py_appcallbacks()->on_vm_ctor) {
        int index = VM__index(self);
        py_appcallbacks()->on_vm_ctor(index);
    }
}

void VM__dtor(VM* self) {
    ManagedHeap__finalize_python(&self->heap);
#if defined(TINYPY_ENABLE_JIT) && TINYPY_ENABLE_JIT
    TinyJit__detach(self);
#endif
    RegVM__opstats_report();
    Memo__report(self);
    ManagedHeap__report(&self->heap);
    FrontendArena__trim_cache();
    if(py_appcallbacks()->on_vm_dtor) {
        int index = VM__index(self);
        py_appcallbacks()->on_vm_dtor(index);
    }

    // reset traceinfo
    py_sys_settrace(NULL, true);
    LineProfiler__dtor(&self->line_profiler);
    /*
     * Type infos live in managed-heap objects, so they are gone after
     * ManagedHeap__dtor. Detach their shape arenas first; the arenas themselves
     * are released only after every object that may use them has died.
     */
    c11_vector shape_arenas;
    c11_vector__ctor(&shape_arenas, sizeof(ShapeArena*));
    for(py_Type i = 1; i < self->types.length; i++) {
        py_TypeInfo* ti = c11__getitem(TypePointer, &self->types, i).ti;
        if(ti == NULL) continue;
        if(ti->shape_arena != NULL) c11_vector__push(ShapeArena*, &shape_arenas, ti->shape_arena);
        free(ti->mro);
        free(ti->bases);
        ti->mro = ti->bases = NULL;
        ti->mro_count = ti->base_count = 0;
    }
    RegVM__classes_destroy(self);
    // destroy all objects
    ManagedHeap__dtor(&self->heap);
    if(self->bind_source != NULL) {
        SourceData_ bind_source = self->bind_source;
        self->bind_source = NULL;
        TINYPY_DECREF(bind_source);
    }
    // clear frames
    while(self->top_frame) {
        VM__pop_frame(self);
    }
    BinTree__dtor(&self->modules);
    FixedMemoryPool__dtor(&self->pool_frame);
    CachedNames__dtor(&self->cached_names);
    /* Release shape metadata after every object using it has died. */
    c11__foreach(ShapeArena*, &shape_arenas, arena) ShapeArena__delete(*arena);
    c11_vector__dtor(&shape_arenas);
    c11_vector__dtor(&self->types);
    ImmixOs__unmap(self->stack.begin, TINYPY_VM_STACK_BYTES);
    self->stack.begin = self->stack.sp = self->stack.end = NULL;
}

void VM__c_stack_bounds(VM* self) {
    void *low, *top;
    self->c_stack_limit = 0;
    self->c_stack_span = UINTPTR_MAX;
    if(!c11_thread_stack_range(&low, &top) || (uintptr_t)top <= (uintptr_t)low) return;
    /* Room below the last call allowed: its own frames, the helpers it runs,
     * a collection, the traceback of the RecursionError. */
    const uintptr_t size = (uintptr_t)top - (uintptr_t)low;
    uintptr_t margin = size / 8;
    if(margin > 256u * 1024u) margin = 256u * 1024u;
    if(margin < 64u * 1024u) margin = size < 128u * 1024u ? size / 2 : 64u * 1024u;
    self->c_stack_limit = (uintptr_t)low + margin;
    self->c_stack_span = (uintptr_t)top - self->c_stack_limit;
}

bool VM__c_stack_exhausted(VM* self, uintptr_t sp) {
    if(self->c_stack_limit == 0) return false;
    /* Below the limit, or on the stack of another thread than the bounds
     * describe: read them again (only here, where a recursion is ending or
     * the VM changed threads), then answer. */
    VM__c_stack_bounds(self);
    return self->c_stack_limit != 0 && sp - self->c_stack_limit > self->c_stack_span;
}

/* A slice's start, stop or step as an int64: a bigint is beyond every
 * length, so its sign is all that counts (CPython clamps it the same way). */
static bool slice_index(py_Ref value, py_i64* out) {
    if(value->type == tp_int) {
        *out = value->_i64;
        return true;
    }
    if(value->type == tp_bigint) {
        *out = tinypy_int_is_negative(value) ? INT64_MIN : INT64_MAX;
        return true;
    }
    return TypeError("slice indices must be integers or None or have an __index__ method");
}

/* A start or stop: negative ones count from the end, then into [min, max]. */
static int slice_clip(py_i64 value, int length, int min, int max) {
    if(value < 0) value += length; /* INT64_MIN + length: no overflow */
    return value < min ? min : value > max ? max : (int)value;
}

bool tinypy__parse_int_slice(py_Ref slice,
                         int length,
                         int* restrict start,
                         int* restrict stop,
                         int* restrict step) {
    if(py_isint(slice)) {
        py_i64 index = py_toint(slice);
        bool ok = tinypy__normalize_index(&index, length);
        if(!ok) return false;
        *start = (int)index;
        *stop = (int)index + 1;
        *step = 1;
        return true;
    }

    if(!py_istype(slice, tp_slice)) c11__abort("tinypy__parse_int_slice(): not a slice object");

    py_Ref s_start = py_getslot(slice, 0);
    py_Ref s_stop = py_getslot(slice, 1);
    py_Ref s_step = py_getslot(slice, 2);

    py_i64 value = 1;
    if(!py_isnone(s_step) && !slice_index(s_step, &value)) return false;
    if(value == 0) return ValueError("slice step cannot be zero");
    /* A step as long as the sequence selects one item, as any longer one
     * does: the loops that add it to an index stay within int. */
    const int most = length > 0 ? length : 1;
    *step = value > most ? most : value < -most ? -most : (int)value;

    if(*step > 0) {
        *start = 0;
        *stop = length;
        if(!py_isnone(s_start)) {
            if(!slice_index(s_start, &value)) return false;
            *start = slice_clip(value, length, 0, length);
        }
        if(!py_isnone(s_stop)) {
            if(!slice_index(s_stop, &value)) return false;
            *stop = slice_clip(value, length, 0, length);
        }
    } else {
        *start = length - 1;
        *stop = -1;
        if(!py_isnone(s_start)) {
            if(!slice_index(s_start, &value)) return false;
            *start = slice_clip(value, length, -1, length - 1);
        }
        if(!py_isnone(s_stop)) {
            if(!slice_index(s_stop, &value)) return false;
            *stop = slice_clip(value, length, -1, length - 1);
        }
    }
    return true;
}

bool tinypy__normalize_index(py_i64* index, int length) {
    return tinypy__normalize_index_of(index, length, "index");
}

/* `what`: "list index", "tuple index", "list assignment index"... */
bool tinypy__normalize_index_of(py_i64* index, int length, const char* what) {
    if(*index < 0) *index += length;
    if(*index < 0 || *index >= length) return IndexError("%s out of range", what);
    return true;
}

static bool
    prepare_py_call(py_TValue* buffer, py_Ref argv, py_Ref p1, int kwargc, const FuncDecl* decl,
                    const py_TValue* defaults) {
    const CodeObject* co = &decl->code;

    py_TValue* t = argv;
    // prepare args
    memset(buffer, 0, co->nlocals * sizeof(py_TValue));
    c11__foreach(int, &decl->args, index) {
        if(t >= p1) break;
        buffer[*index] = *t++;
    }
    // Positional values also fill the parameters with defaults declared
    // before `*`.
    // def f(a, b, c=None)
    // f(1, 2, 3) -> c=3
    for(int j = 0; j < decl->kw_positional && t < p1; j++) {
        buffer[c11__at(FuncDeclKwArg, &decl->kwargs, j)->index] = *t++;
    }

    // handle *args
    if(decl->starred_arg != -1) {
        int exceed_argc = p1 - t;
        py_Ref vargs = &buffer[decl->starred_arg];
        py_Ref data = py_newtuple(vargs, exceed_argc);
        for(int j = 0; j < exceed_argc; j++) {
            data[j] = *t++;
        }
    } else if(t < p1) {
        // not able to consume all args
        return TypeError("too many arguments (%s)", co->name->data);
    }

    if(decl->starred_kwarg != -1) py_newdict(&buffer[decl->starred_kwarg]);

    for(int j = 0; j < kwargc; j++) {
        py_Name key = (py_Name)py_toint(&p1[2 * j]);
        /* Few parameters have a default: scanning them beats the map's
         * binary search (and its call) up to 16; the ones before `/` take
         * no keyword. */
        int index = -1;
        if(decl->kwargs.length <= 16) {
            const FuncDeclKwArg* kws = (const FuncDeclKwArg*)decl->kwargs.data;
            const int first = decl->posonly - decl->args.length;
            for(int k = first > 0 ? first : 0; k < decl->kwargs.length; k++) {
                if(kws[k].key == key) {
                    index = kws[k].index;
                    break;
                }
            }
        } else {
            index = c11_smallmap_n2d__get(&decl->kw_to_index, key, -1);
        }
        // Required parameters are not stored in kw_to_index. The ones before
        // `/` take no keyword: their names are free for **kwargs.
        if(index < 0) {
            for(int k = decl->posonly; k < decl->args.length; k++) {
                const int arg_index = c11__getitem(int, &decl->args, k);
                if(c11__getitem(py_Name, &co->varnames, arg_index) == key) {
                    index = arg_index;
                    break;
                }
            }
        }
        // if key is an explicit key, set as local variable
        if(index >= 0) {
            if(!py_isnil(&buffer[index])) {
                return TypeError("%s() got multiple values for argument '%n'", co->name->data, key);
            }
            buffer[index] = p1[2 * j + 1];
        } else {
            // otherwise, set as **kwargs if possible
            if(decl->starred_kwarg == -1) {
                return TypeError("'%n' is an invalid keyword argument for %s()",
                                 key,
                                 co->name->data);
            } else {
                // add to **kwargs
                bool ok =
                    py_dict_setitem(&buffer[decl->starred_kwarg], py_name2ref(key), &p1[2 * j + 1]);
                if(!ok) return false;
            }
        }
    }

    // Keywords may supply required parameters; defaults fill only unbound slots.
    c11__foreach(int, &decl->args, index) {
        if(py_isnil(&buffer[*index])) {
            py_Name name = c11__getitem(py_Name, &co->varnames, *index);
            return TypeError("%s() missing required argument '%n'", co->name->data, name);
        }
    }
    /* `defaults` (the function's tuple) carries the values evaluated at
     * definition time; without it every default is the declared literal. */
    for(int j = 0; j < decl->kwargs.length; j++) {
        const FuncDeclKwArg* kv = c11__at(FuncDeclKwArg, &decl->kwargs, j);
        if(!py_isnil(&buffer[kv->index])) continue;
        if(kv->required) {
            return TypeError("%s() missing required keyword-only argument '%n'",
                             co->name->data,
                             kv->key);
        }
        buffer[kv->index] = defaults ? defaults[j] : kv->value;
    }
    return true;
}

static const py_TValue* function_defaults(const Function* fn) {
    return fn->defaults.type == tp_tuple ? py_tuple_data((py_Ref)&fn->defaults) : NULL;
}

/*
 * Run a Python function whose parameters are bound at argv, through its memo
 * table (interpreter/memo.h). The frame runs to completion on the C stack.
 */
static TINYPY_REGVM_NOINLINE FrameResult vm_run_memoized(VM* self, Function* fn, py_StackRef p0, py_StackRef argv) {
    MemoCall call;
    const int probe = Memo__probe(self, fn, argv, &call, &self->last_retval);
    if(probe == MEMO_HIT) {
        self->stack.sp = p0;
        return RES_RETURN;
    }
    py_Frame frame;
    Frame__init_native(&frame, &fn->decl->code, p0, fn->module, &fn->globals, argv);
    VM__push_frame(self, &frame);
    FrameResult res = VM__run_top_frame(self);
    if(probe == MEMO_MISS && res == RES_RETURN) Memo__store(&call, &self->last_retval);
    return res;
}

FrameResult VM__vectorcall(VM* self, uint16_t argc, uint16_t kwargc) {
#ifndef NDEBUG
    if(py_checkexc()) {
        const char* name = py_tpname(self->unhandled_exc.type);
        c11__abort("unhandled exception `%s` was set!", name);
    }
#endif

    py_StackRef p1 = self->stack.sp - kwargc * 2;
    py_StackRef p0 = p1 - argc - 2;
    // [callable, <self>, args..., kwargs...]
    //      ^p0                    ^p1      ^_sp

    // handle boundmethod, do a patch
    if(p0->type == tp_boundmethod) {
        assert(py_isnil(p0 + 1));  // self must be NULL
        py_TValue* slots = PyObject__slots(p0->_obj);
        p0[0] = slots[1];  // callable
        p0[1] = slots[0];  // self
        // [unbound, self, args..., kwargs...]
    }

    py_StackRef argv = p0 + 1 + (int)py_isnil(p0 + 1);
    self->curr_function = p0;  // set current function for inspection

    if(p0->type == tp_function) {
        Function* fn = py_touserdata(p0);
        const CodeObject* co = &fn->decl->code;
        const int frame_slots = fn->cfunc ? co->nlocals : RegVM__frame_slots(fn->decl);

        // the callee's locals live on the value stack; make room before any of
        // the paths below writes there
        if(argv + frame_slots > self->stack.end) {
            py_exception(tp_RecursionError, "value stack overflow");
            return RES_ERROR;
        }

        /* min/max of two exact numbers need neither a varargs tuple nor the
         * keyword/default binder. Use the same primitive comparison as the
         * builtin, including first-operand ties and unordered NaNs. All other
         * call shapes and operand types retain the ordinary dispatch below. */
        if(kwargc == 0 && p1 - argv == 2 &&
           (fn->cfunc == tinypy_builtins_min || fn->cfunc == tinypy_builtins_max) &&
           tinypy_builtins_minmax2(argv, argv + 1, fn->cfunc == tinypy_builtins_max)) {
            self->stack.sp = p0;
            return RES_RETURN;
        }

        FuncType call_type = fn->decl->type;
        if(call_type == FuncType_SIMPLE && kwargc) call_type = FuncType_NORMAL;
        switch(call_type) {
            case FuncType_NORMAL: {
                bool ok = prepare_py_call(self->vectorcall_buffer, argv, p1, kwargc, fn->decl, function_defaults(fn));
                if(!ok) return RES_ERROR;
                // copy buffer back to stack
                self->stack.sp = argv + frame_slots;
                memcpy(argv, self->vectorcall_buffer, co->nlocals * sizeof(py_TValue));
                if(frame_slots > co->nlocals) {
                    memset(argv + co->nlocals,
                           0,
                           (size_t)(frame_slots - co->nlocals) * sizeof(py_TValue));
                }
                // submit the call
                if(!fn->cfunc) {
                    if(fn->decl->memo_state != MEMO_OFF) return vm_run_memoized(self, fn, p0, argv);
                    /* Run to completion here: the frame can live on the C stack. */
                    py_Frame frame;
                    Frame__init_native(&frame, co, p0, fn->module, &fn->globals, argv);
                    VM__push_frame(self, &frame);
                    return VM__run_top_frame(self);
                } else {
                    // decl-based binding
                    bool ok = py_callcfunc(fn->cfunc, co->nlocals, argv);
                    self->stack.sp = p0;
                    return ok ? RES_RETURN : RES_ERROR;
                }
            }
            case FuncType_SIMPLE:
                if(p1 - argv != fn->decl->args.length) {
                    const char* fmt = "%s() takes %d positional arguments but %d were given";
                    TypeError(fmt, co->name->data, fn->decl->args.length, (int)(p1 - argv));
                    return RES_ERROR;
                }
                // [callable, <self>, args..., local_vars...]
                //      ^p0                    ^p1      ^_sp
                self->stack.sp = argv + frame_slots;
                // initialize local variables to py_NIL
                memset(p1, 0, (char*)self->stack.sp - (char*)p1);
                // submit the call
                if(!fn->cfunc) {
                    if(fn->decl->memo_state != MEMO_OFF) return vm_run_memoized(self, fn, p0, argv);
                    /* Run to completion here: the frame can live on the C stack. */
                    py_Frame frame;
                    Frame__init_native(&frame, co, p0, fn->module, &fn->globals, argv);
                    VM__push_frame(self, &frame);
                    return VM__run_top_frame(self);
                } else {
                    // decl-based binding
                    bool ok = py_callcfunc(fn->cfunc, co->nlocals, argv);
                    self->stack.sp = p0;
                    return ok ? RES_RETURN : RES_ERROR;
                }
            case FuncType_GENERATOR:
            case FuncType_COROUTINE:
            case FuncType_ASYNC_GENERATOR: {
                const FuncDecl* decl = fn->decl;
                /* The frame and its registers are the generator object's. */
                if(kwargc == 0 && decl->kwargs.length == 0 && decl->starred_arg < 0 && decl->starred_kwarg < 0 &&
                   p1 - argv == decl->args.length) {
                    /* Plain parameters, all given: they are bound where they stand. */
                    tinypy_newgenerator(py_retval(), fn, p0, argv, p1, frame_slots);
                } else {
                    bool ok = prepare_py_call(self->vectorcall_buffer, argv, p1, kwargc, decl, function_defaults(fn));
                    if(!ok) return RES_ERROR;
                    self->stack.sp = argv + co->nlocals;
                    memcpy(argv, self->vectorcall_buffer, co->nlocals * sizeof(py_TValue));
                    tinypy_newgenerator(py_retval(), fn, p0, argv, self->stack.sp, frame_slots);
                }
                self->stack.sp = p0;  // reset the stack
                return RES_RETURN;
            }
            default: c11__unreachable();
        };

        c11__unreachable();
        /*****************_py_call*****************/
    }

    if(p0->type == tp_nativefunc) {
        if(kwargc && p0->_cfunc != tinypy__object_new) {
            /* dict(m, a=1), d.update(a=1): each keyword is one more item,
             * set after the positional source. */
            if((p0->_cfunc == tinypy_dict__init__ || p0->_cfunc == tinypy_dict_update) && p1 > argv &&
               py_isinstance(argv, tp_dict)) {
                if(!py_callcfunc(p0->_cfunc, p1 - argv, argv)) return RES_ERROR;
                for(int j = 0; j < kwargc; j++) {
                    py_Name key = (py_Name)py_toint(&p1[2 * j]);
                    if(!py_dict_setitem(argv, py_name2ref(key), &p1[2 * j + 1])) return RES_ERROR;
                }
                py_newnone(py_retval());
                self->stack.sp = p0;
                return RES_RETURN;
            }
            TypeError("nativefunc does not accept keyword arguments");
            return RES_ERROR;
        }
        bool ok = py_callcfunc(p0->_cfunc, p1 - argv, argv);
        self->stack.sp = p0;
        return ok ? RES_RETURN : RES_ERROR;
    }

    if(p0->type == tp_type) {
        py_Type p0_type = py_totype(p0);
        py_TypeInfo* p0_ti = tinypy_typeinfo(p0_type);
        if(p0_ti->magics_version != self->type_version) tinypy_tpresolvemagics(p0_ti);
        // [cls, NULL, args..., kwargs...]
        py_Ref new_f = &p0_ti->cached_new;
        assert(py_isnil(p0 + 1));
        bool is_default_new = new_f->type == tp_nativefunc && new_f->_cfunc == tinypy__object_new;
#if TINYPY_ENABLE_JIT
        if(kwargc == 0 && is_default_new && RegJit__construct(self, p0_type, argc, argv)) {
            self->stack.sp = p0;
            return RES_RETURN;
        }
#endif

        py_Ref init_f = py_isnil(&p0_ti->cached_init) ? NULL : &p0_ti->cached_init;
        /* A native __new__ takes no keywords. With an __init__ to bind them
         * (the Python __init__ of a class derived from a native type, dict's
         * own) it only gets the positional arguments. */
        const bool new_skips_kw =
            kwargc != 0 && init_f != NULL && new_f->type == tp_nativefunc && !is_default_new;

        // prepare a copy of args and kwargs
        int span = new_skips_kw ? argc : self->stack.sp - argv;
        *self->stack.sp++ = *new_f;  // push __new__
        *self->stack.sp++ = *p0;     // push cls
        memcpy(self->stack.sp, argv, span * sizeof(py_TValue));
        self->stack.sp += span;
        // [new_f, cls, args..., kwargs...]
        if(VM__vectorcall(self, argc, new_skips_kw ? 0 : kwargc) == RES_ERROR) return RES_ERROR;
        // by recursively using vectorcall, args and kwargs are consumed

        // try __init__
        // NOTE: previously we use `get_unbound_method` but here we just use `tpfindmagic`
        // >> [cls, NULL, args..., kwargs...]
        // >> py_retval() is the new instance
        if(init_f) {
            if(py_isinstance(py_retval(), p0_type)) {
                // do an inplace patch
                *p0 = *init_f;              // __init__
                p0[1] = self->last_retval;  // self
                // [__init__, self, args..., kwargs...]
                if(VM__vectorcall(self, argc, kwargc) == RES_ERROR) return RES_ERROR;
                *py_retval() = p0[1];  // restore the new instance
            }
        } else {
            if(is_default_new) {
                if(argc != 0 || kwargc != 0) {
                    TypeError("%t() takes no arguments", py_totype(p0));
                    return RES_ERROR;
                }
            }
        }
        // reset the stack
        self->stack.sp = p0;
        return RES_RETURN;
    }

    // handle `__call__` overload
    if(tinypy_loadmethod(p0, __call__)) {
        // [__call__, self, args..., kwargs...]
        return VM__vectorcall(self, argc, kwargc);
    }

    TypeError("'%t' object is not callable", p0->type);
    return RES_ERROR;
}

/****************************************/
void FuncDecl__gc_mark(const FuncDecl* self, c11_vector* p_stack) {
    CodeObject__gc_mark(&self->code, p_stack);
    for(int j = 0; j < self->kwargs.length; j++) {
        FuncDeclKwArg* kw = c11__at(FuncDeclKwArg, &self->kwargs, j);
        tinypy__mark_value(&kw->value);
    }
}

void CodeObject__gc_mark(const CodeObject* self, c11_vector* p_stack) {
    for(int i = 0; i < self->consts.length; i++) {
        py_TValue* p = c11__at(py_TValue, &self->consts, i);
        tinypy__mark_value(p);
    }
    for(int i = 0; i < self->func_decls.length; i++) {
        FuncDecl_ decl = c11__getitem(FuncDecl_, &self->func_decls, i);
        FuncDecl__gc_mark(decl, p_stack);
    }
}

void CodeObject__pin_constants(const CodeObject* self) {
    for(int i = 0; i < self->consts.length; i++) {
        py_TValue* p = c11__at(py_TValue, &self->consts, i);
        if(p->is_ptr) PyObject__pin(p->_obj);
    }
    for(int i = 0; i < self->func_decls.length; i++) {
        FuncDecl_ decl = c11__getitem(FuncDecl_, &self->func_decls, i);
        c11__foreach(FuncDeclKwArg, &decl->kwargs, kv) {
            if(kv->value.is_ptr) PyObject__pin(kv->value._obj);
        }
        CodeObject__pin_constants(&decl->code);
    }
}

static void tinypy__mark_value_func(py_Ref val, void* ctx) {
    c11_vector* p_stack = ctx;
    tinypy__mark_value(val);
}

/* Lists often hold many small Python instances. Trace those fields while the
 * object's header is hot, rather than queueing every instance and visiting its
 * header again later. This is deliberately one level deep: children use the
 * ordinary worklist, so arbitrary graph depth and cycles cannot recurse in C.
 * Native subclasses still need the payload dispatch in the main marker. */
static inline size_t mark_list_value(VM* vm, py_Ref val, c11_vector* p_stack) {
    if(!val->is_ptr) return 0;
    if(((PkGcMarker*)p_stack)->special) {
        tinypy__mark_value(val); /* may move the item: the generic path updates al */
        return 0;
    }
    PyObject* obj = val->_obj;
    if(!PyObject__gc_mark(obj, p_stack)) return 0;
    if((obj->gc_marked & TINYPY_GC_UNTRACKED) || !PyObject__gc_has_children(obj)) return 0;
    assert(obj->type > 0 && obj->type < vm->types.length);
    if(PyObject__is_shaped(obj) && c11__getitem(TypePointer, &vm->types, obj->type).ti->is_python) {
        ShapeStorage* storage = ShapeObject__fields(obj); /* the object, or the block its fields moved to */
        const uint16_t count = storage->shape->slot_count;
        for(uint16_t i = 0; i < count; i++) {
            tinypy__mark_value(&storage->values[i]);
        }
        if(tinypy_shape_verify) tinypy_shape_verify_object(obj, storage);
        return 1 + (size_t)count;
    }
    c11_vector__push(PyObject*, p_stack, obj);
    return 0;
}

/* The references in [start, end) of an array: slots, or a range of them. */
static size_t scan_values(PkGcMarker* marker, py_TValue* p, int start, int end) {
    c11_vector* p_stack = &marker->stack;
    for(int i = start; i < end; i++) {
        if(i + TINYPY_GC_PREFETCH_DISTANCE < end) tinypy__gc_prefetch_value(p + i + TINYPY_GC_PREFETCH_DISTANCE);
        tinypy__mark_value(p + i);
    }
    return (size_t)(end - start);
}

static size_t scan_list_items(VM* vm, PkGcMarker* marker, py_TValue* items, int start, int end) {
    c11_vector* p_stack = &marker->stack;
    size_t work = (size_t)(end - start);
    for(int i = start; i < end; i++) {
        if(i + TINYPY_GC_PREFETCH_DISTANCE < end) tinypy__gc_prefetch_value(items + i + TINYPY_GC_PREFETCH_DISTANCE);
        work += mark_list_value(vm, items + i, p_stack);
    }
    return work;
}

static size_t scan_dict_entries(PkGcMarker* marker, DictEntry* entries, int start, int end) {
    c11_vector* p_stack = &marker->stack;
    for(int i = start; i < end; i++) {
        if(i + TINYPY_GC_PREFETCH_DISTANCE / 2 < end) {
            DictEntry* ahead = entries + i + TINYPY_GC_PREFETCH_DISTANCE / 2;
            tinypy__gc_prefetch_value(&ahead->key);
            tinypy__gc_prefetch_value(&ahead->val);
        }
        DictEntry* entry = entries + i;
        if(py_isnil(&entry->key)) continue;
        tinypy__mark_value(&entry->key);
        tinypy__mark_value(&entry->val);
    }
    return (size_t)(end - start) * 2;
}

void tinypy__gc_scan_range(PkGcMarker* marker, const PkGcRange* range) {
    PyObject* obj = range->owner;
    marker->scanning = obj;
    switch(range->kind) {
        case TINYPY_GC_RANGE_SLOTS:
            marker->work += scan_values(marker, (py_TValue*)obj->flex, range->start, range->end);
            break;
        case TINYPY_GC_RANGE_LIST: {
            List* list = PyObject__userdata(obj);
            marker->work += scan_list_items(tinypy_current_vm, marker, list->data, range->start, range->end);
            break;
        }
        case TINYPY_GC_RANGE_DICT: {
            Dict* dict = PyObject__userdata(obj);
            marker->work += scan_dict_entries(marker, dict->entries, range->start, range->end);
            break;
        }
        default: c11__unreachable();
    }
}

/* Parallel marking: scan the first chunk of a big container now and offer
 * the rest to the other markers. Returns where scanning stops. */
static int split_container(PkGcMarker* marker, bool parallel, PyObject* obj, int kind, int n) {
    if(!parallel || n <= 2 * TINYPY_GC_RANGE_CHUNK) return n;
    tinypy__gc_publish_range(marker, obj, kind, TINYPY_GC_RANGE_CHUNK, n);
    return TINYPY_GC_RANGE_CHUNK;
}

/*
 * When tracing alone, continue in parallel only for a big pass: waking the
 * workers costs tens of microseconds, and the objects of a small pass are hot
 * in this core's cache (young ones just allocated), cold in theirs. A pass
 * goes parallel after TINYPY_GC_PARALLEL_MIN_WORK values with work still queued,
 * or at a container with more than TINYPY_GC_PARALLEL_BIG references.
 */
#ifndef TINYPY_GC_PARALLEL_MIN_WORK
#define TINYPY_GC_PARALLEL_MIN_WORK (128u * 1024u)
#endif
#define TINYPY_GC_PARALLEL_BIG (128 * TINYPY_GC_RANGE_CHUNK)

void tinypy__gc_drain(PkGcMarker* marker) {
    VM* vm = tinypy_current_vm;
    c11_vector* p_stack = &marker->stack;
    const bool parallel = marker->parallel;
    size_t work = 0;
    size_t external = 0;
    /* Seeds sit below everything marking pushes, and are never pushed again:
     * an object popped from at or below the floor is one. */
    int seed_floor = marker->seeds;
    unsigned tick = 0;
    if(!parallel && (tinypy__gc_parallel_eager || marker->parallel_hint) && p_stack->length > 0 &&
       tinypy__gc_parallel_ready(marker)) {
        tinypy__gc_go_parallel(marker);
        seed_floor = marker->seeds;
    }
    while(p_stack->length > 0) {
        if((++tick & 31u) == 0) {
            if(parallel) {
                marker->seeds = seed_floor;
                tinypy__gc_share(marker);
                seed_floor = marker->seeds;
            } else if((tick & 4095u) == 0 && p_stack->length >= 64 && marker->work + work >= TINYPY_GC_PARALLEL_MIN_WORK &&
                      tinypy__gc_parallel_ready(marker)) {
                goto go_parallel;
            }
        }
        const bool seed = p_stack->length <= seed_floor;
        if(seed) seed_floor = p_stack->length - 1;
        PyObject* obj = c11_vector__back(PyObject*, p_stack);
        c11_vector__pop(p_stack);

        assert(marker->special >= TINYPY_GC_SPECIAL_CENSUS || PyObject__gc_is_marked(obj, marker->mark_state));
        marker->scanning = obj;
        work++;

        if(obj->slots > 0) {
            const int n = obj->slots;
            if(!parallel && n > TINYPY_GC_PARALLEL_BIG && tinypy__gc_parallel_ready(marker)) goto requeue;
            const int m = split_container(marker, parallel, obj, TINYPY_GC_RANGE_SLOTS, n);
            work += scan_values(marker, (py_TValue*)obj->flex, 0, m);
        } else if(obj->slots == -1) {
            NameDict* dict = (NameDict*)obj->flex;
            work += (size_t)dict->capacity;
            for(int i = 0; i < dict->capacity; i++) {
                NameDict_KV* kv = &dict->items[i];
                if(kv->key == NULL) continue;
                tinypy__mark_value(&kv->value);
            }
        } else if(PyObject__is_shaped(obj)) {
            ShapeStorage* storage = ShapeObject__fields(obj); /* the object, or the block its fields moved to */
            uint16_t count = storage->shape->slot_count;
            work += count;
            for(uint16_t i = 0; i < count; i++) {
                py_Ref value = &storage->values[i];
                tinypy__mark_value(value);
            }
        }

        if(obj->type > tp_object) {
            // NOTE: `defaultdict` -> `dict` -> `object`
            // NOTE: native types must extend from `object`.
            assert(obj->type < vm->types.length);
            py_TypeInfo* ti = c11__getitem(TypePointer, &vm->types, obj->type).ti;
            /* Pure Python classes (including their subclasses) have no native
             * payload references. Their fields/slots were scanned above.
             * Python subclasses of C types inherit is_python == false. */
            if(ti->is_python) continue;
            while(ti->base != tp_object) {
                ti = ti->base_ti;
            }

            void* ud = PyObject__userdata(obj);
            switch(ti->index) {
                case tp_list: {
                    List* self = ud;
                    const int n = self->length;
                    if(self->item_type != 0) {
                        if(!seed && !List__is_inline(self))
                            external += (size_t)self->capacity * (size_t)self->elem_size;
                        break; /* Unboxed primitives have no GC edges. */
                    }
                    if(!parallel && n > TINYPY_GC_PARALLEL_BIG && tinypy__gc_parallel_ready(marker)) goto requeue;
                    if(!seed && !List__is_inline(self)) external += (size_t)self->capacity * sizeof(py_TValue);
                    const int m = split_container(marker, parallel, obj, TINYPY_GC_RANGE_LIST, n);
                    work += scan_list_items(vm, marker, self->data, 0, m);
                    break;
                }
                case tp_set:
                case tp_frozenset: /* the keys of the same payload */
                case tp_dict: {
                    Dict* self = ud;
                    const int n = self->used;
                    if(!parallel && n > TINYPY_GC_PARALLEL_BIG && tinypy__gc_parallel_ready(marker)) goto requeue;
                    /* The entries (and the hashes some dicts keep after them),
                     * and the index unless it is a shared table, which goes
                     * with an entries buffer for one key (PyDict.c). */
                    if(!seed && self->room != 0)
                        external += (size_t)self->room * (sizeof(DictEntry) + (self->hashed ? sizeof(uint32_t) : 0u)) +
                                    (self->room > 1
                                         ? (self->index_bits < 16 ? sizeof(uint16_t) : sizeof(uint32_t)) << self->index_bits
                                         : 0u);
                    const int m = split_container(marker, parallel, obj, TINYPY_GC_RANGE_DICT, n);
                    work += scan_dict_entries(marker, self->entries, 0, m);
                    break;
                }
                case tp_generator:
                case tp_coroutine:
                case tp_async_generator: {
                    Generator* self = ud;
                    if(self->frame) Frame__gc_mark(self->frame, p_stack);
                    break;
                }
                case tp_function: {
                    function__gc_mark(ud, p_stack);
                    break;
                }
                /* Raw pointers into the container in slot 0, which the slot scan above
                 * may just have moved: recompute them. */
                case tp_list_iterator: {
                    list_iterator* it = ud;
                    it->vec = py_touserdata(PyObject__slots(obj));
                    break;
                }
                case tp_tuple_iterator: {
                    tuple_iterator* it = ud;
                    it->p = PyObject__slots(PyObject__slots(obj)[0]._obj);
                    break;
                }
                case tp_dict_iterator: {
                    DictIterator* it = ud;
                    it->dict = py_touserdata(PyObject__slots(obj));
                    break;
                }
                case tp_BaseException: {
                    BaseException* self = ud;
                    tinypy__mark_value(&self->args);
                    tinypy__mark_value(&self->inner_exc);
                    tinypy__mark_value(&self->cause);
                    tinypy__mark_value(&self->attrs);
                    c11__foreach(BaseExceptionFrame, &self->stacktrace, frame) {
                        tinypy__mark_value(&frame->locals);
                        tinypy__mark_value(&frame->globals);
                    }
                    break;
                }
                case tp_code: {
                    CodeObject* self = ud;
                    CodeObject__gc_mark(self, p_stack);
                    break;
                }
                case tp_chunked_array2d: {
                    c11_chunked_array2d__mark(ud, p_stack);
                    break;
                }
            }
        }
        continue;
    requeue:
        /* A big container while tracing alone: continue in parallel, where
         * it is scanned in ranges (its namespace, if any, again: harmless). */
        c11_vector__push(PyObject*, p_stack, obj);
        if(seed) seed_floor++;
        work--;
    go_parallel:
        marker->seeds = seed_floor;
        marker->work += work;
        marker->external_bytes += external;
        work = external = 0;
        tinypy__gc_go_parallel(marker);
        seed_floor = marker->seeds;
    }
    marker->work += work;
    marker->external_bytes += external;
    marker->seeds = 0;
    marker->scanning = NULL;
}

/* Trace every object reachable from the roots, with the heap's current mark
 * state and line epoch (set by the caller). */
/*
 * The collector traces the value stack up to the stack pointer, and what lies
 * above it is nobody's: values some call left behind, which nothing traces and
 * nothing updates when their objects are freed or moved. They must not come
 * back below the stack pointer as they are. A call pushes its window and sets
 * its frame's other registers to nil, so the stack pointer only ever rises
 * over what was just written - except where it comes back to a frame's limit
 * that it had been below: a frame of the interpreter lends its call window to
 * the callee (reg_call_simple_prepare), whose registers then begin inside the
 * caller's, and a callee with fewer of them runs with the stack pointer below
 * the caller's limit. What the callee calls in turn (a generator it resumes,
 * a call whose window is copied to its own limit, the operands an operator
 * pushes) writes on the caller's dead registers above; a collection meanwhile
 * does not see them, and the return gives them back to the caller as roots.
 *
 * So every collection sets to nil what lies between the stack pointer and
 * the highest limit of a live frame: the only slots that can be roots again
 * without having been written first. Whatever is written there afterwards
 * refers to objects that exist, and still does at the next collection unless
 * it is above the stack pointer again, where this runs again.
 */
/*
 * TINYPY_GC_STACK=poison: what the rule above takes for granted, checked.
 * Every collection leaves a mark that is no value in the slots above the ones
 * it clears; a mark found below the stack pointer by a later one is a slot
 * that became a root without having been written (a frame that does not set
 * all of its registers, a stack pointer raised over a gap), and code that
 * reads a mark took a slot above the stack pointer to survive a collection.
 */
#define VM_STACK_POISON_TYPE ((py_Type)0x7ADE)
#define VM_STACK_POISON_WORD ((int64_t)0x5EAD5107DEAD5107)
#define VM_STACK_POISON_SLOTS 4096

static TINYPY_REGVM_COLD void VM__poison_dead_stack(VM* vm, py_TValue* from, py_TValue* mapped) {
    for(const py_TValue* p = vm->stack.begin; p < vm->stack.sp; p++) {
        if(p->type != VM_STACK_POISON_TYPE || p->_i64 != VM_STACK_POISON_WORD) continue;
        fprintf(stderr, "TINYPY_GC_STACK=poison: slot %ld of the value stack is below the stack pointer (%ld) and was never written\n",
                (long)(p - vm->stack.begin), (long)(vm->stack.sp - vm->stack.begin));
        for(const py_Frame* frame = vm->top_frame; frame; frame = frame->f_back) {
            const py_TValue* end = RegVM__frame_limit(frame);
            fprintf(stderr, "  frame %s: registers from slot %ld to %ld\n", frame->co->name->data,
                    frame->p0 != NULL ? (long)((frame->is_locals_special ? frame->p0 : frame->locals) - vm->stack.begin) : -1L,
                    end != NULL ? (long)(end - vm->stack.begin) : -1L);
        }
        abort();
    }
    py_TValue* to = from + VM_STACK_POISON_SLOTS;
    if(to > mapped) to = mapped;
    for(py_TValue* p = from; p < to; p++) {
        p->type = VM_STACK_POISON_TYPE;
        p->is_ptr = false;
        p->extra = 0;
        p->_i64 = VM_STACK_POISON_WORD;
    }
}

static void VM__clear_dead_stack(VM* vm) {
    py_TValue* const sp = vm->stack.sp;
    py_TValue* const mapped = vm->stack.begin + TINYPY_VM_STACK_SIZE + TINYPY_MAX_CO_VARNAMES;
    py_TValue* limit = sp;
    for(const py_Frame* frame = vm->top_frame; frame; frame = frame->f_back) {
        py_TValue* const end = RegVM__frame_limit(frame);
        if(end > limit && end <= mapped) limit = end;
    }
    if(limit > sp) memset(sp, 0, (size_t)((char*)limit - (char*)sp));
    if(TINYPY_REGVM_UNLIKELY(tinypy__gc_stack_poison)) VM__poison_dead_stack(vm, limit, mapped);
}

void ManagedHeap__mark(ManagedHeap* self) {
    VM* vm = tinypy_current_vm;
    c11_vector* p_stack = &self->marker.stack;
    /* A minor collection has already queued its remembered and rescanned objects. */
    self->marker.scanning = NULL;
    self->marker.work = 0;

    VM__clear_dead_stack(vm);
    // mark value stack
    for(py_TValue* p = vm->stack.begin; p < vm->stack.sp; p++) {
        // assert(p->type != tp_nil);
        tinypy__mark_value(p);
    }
    // mark modules
    BinTree__apply_mark(&vm->modules, p_stack);
    // mark cached names
    for(int i = 0; i < vm->cached_names.entries.length; i++) {
        CachedNames_KV* kv = c11_chunkedvector__at(&vm->cached_names.entries, i);
        tinypy__mark_value(&kv->val);
    }
    // mark types
    int types_length = vm->types.length;
    // 0-th type is placeholder
    for(py_Type i = 1; i < types_length; i++) {
        py_TypeInfo* ti = c11__getitem(TypePointer, &vm->types, i).ti;
        tinypy__mark_value(&ti->self);
        tinypy__mark_value(&ti->cached_new);
        tinypy__mark_value(&ti->cached_init);
        tinypy__mark_value(&ti->annotations);
    }
    // mark frame
    for(py_Frame* frame = vm->top_frame; frame; frame = frame->f_back) {
        Frame__gc_mark(frame, p_stack);
    }
    // mark values held by active native code (JIT save areas)
    for(py_JitRoots* roots = vm->jit_roots; roots; roots = roots->prev) {
        for(int i = 0; i < roots->count; i++) tinypy__mark_value(&roots->values[i]);
    }
    /* Code being compiled: its constants live only in the compiler's vectors
     * until a function or frame refers to the code object. */
    for(py_CompileRoot* root = vm->compile_roots; root; root = root->prev) {
        CodeObject__gc_mark(root->co, p_stack);
    }
    // mark vm's registers
    tinypy__mark_value(&vm->last_retval);
    tinypy__mark_value(&vm->unhandled_exc);
    for(int i = 0; i < c11__count_array(vm->reg); i++) {
        tinypy__mark_value(&vm->reg[i]);
    }
    // mark gc debug callback
    tinypy__mark_value(&vm->heap.debug_callback);
    // mark user func
    if(vm->callbacks.gc_mark) vm->callbacks.gc_mark(tinypy__mark_value_func, p_stack);
    /*****************************/
    tinypy__gc_drain(&self->marker);
    self->last_mark_work = self->marker.work;
    /* Side-table traversals leave the marks alone: nothing to check. */
    if(self->marker.special < TINYPY_GC_SPECIAL_CENSUS) Memo__after_mark(vm);
}

