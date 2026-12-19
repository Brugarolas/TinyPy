/* Include the implementation so internal adaptive helpers are testable. It
 * runs on the real VM: link the library (whose regvm.o this unit replaces),
 * compiled with the library's own flags (NDEBUG decides some inline APIs). */
#include "../src/interpreter/regvm.c"

/* The test's own checks always run. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void execute(const char* source) {
    if(!py_exec(source, "adaptive_smoke.py", EXEC_MODE, NULL)) {
        py_printexc();
        assert(false);
    }
}

static py_TValue integer(py_i64 value) {
    py_TValue v;
    py_newint(&v, value);
    return v;
}

static void init_single_site(RegCode* code, RegOpcode op) {
    RegCode__ctor(code);
    c11_vector__push(RegBytecode, &code->code, RBC_ABC(op, 0, 1, 2));
    c11_vector__push(int32_t, &code->source_ip, 0);
    RegRuntimeSite site;
    memset(&site, 0, sizeof(site));
    site.cache_index = REG_IC_NONE;
    c11_vector__push(RegRuntimeSite, &code->runtime_sites, site);
}

static void test_int_quickening_and_dequickening(void) {
    RegCode code;
    init_single_site(&code, RBC_ADD);

    reg_maybe_quicken_binary(&code, 0, RBC_ADD, tp_int, tp_int);
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_ADD);
    reg_maybe_quicken_binary(&code, 0, RBC_ADD, tp_int, tp_int);
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_ADD);
    reg_maybe_quicken_binary(&code, 0, RBC_ADD, tp_int, tp_int);
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_ADD_INT);
    assert(code.quickened_count == 1);

    assert(!reg_specialization_miss(&code, 0, RBC_ADD));
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_ADD_INT);
    assert(reg_specialization_miss(&code, 0, RBC_ADD));
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_ADD);
    assert(code.quickened_count == 0);

    RegCode__dtor(&code);
}

static void test_numeric_specialization(void) {
    RegCode code;
    init_single_site(&code, RBC_MUL);
    for(int i = 0; i < 3; i++) reg_maybe_quicken_binary(&code, 0, RBC_MUL, tp_float, tp_int);
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_MUL_NUM);
    RegCode__dtor(&code);
}

static void test_runtime_reset(void) {
    RegCode code;
    init_single_site(&code, RBC_ADD);
    for(int i = 0; i < 3; i++) reg_maybe_quicken_binary(&code, 0, RBC_ADD, tp_int, tp_int);
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_ADD_INT);
    assert(code.quickened_count == 1);

    RegInlineCache cache;
    memset(&cache, 0, sizeof(cache));
    cache.kind = REG_IC_KIND_CALL;
    c11_vector__push(RegInlineCache, &code.inline_caches, cache);
    reg_runtime_site(&code, 0)->cache_index = 0;

    RegCode__reset_runtime(&code);
    assert(RBC_OP(c11__getitem(RegBytecode, &code.code, 0)) == RBC_ADD);
    assert(code.quickened_count == 0);
    assert(code.inline_caches.length == 0);
    assert(code.runtime_sites.length == code.code.length);
    assert(reg_runtime_site(&code, 0)->cache_index == REG_IC_NONE);

    RegCode__dtor(&code);
}

static void test_iterator_selection(void) {
    assert(reg_iterator_specialization(tp_range_iterator) == RBC_FOR_RANGE);
    assert(reg_iterator_specialization(tp_list_iterator) == RBC_FOR_LIST);
    assert(reg_iterator_specialization(tp_tuple_iterator) == RBC_FOR_TUPLE);
    assert(reg_iterator_specialization(tp_str_iterator) == RBC_FOR_STR);
    assert(reg_iterator_specialization(tp_int) == RBC_NOP);
}

/* Module globals, then builtins. Caches read the value live: rebinding a
 * name keeps them valid; adding or removing one (the dict's version) does not. */
static void test_global_inline_cache(void) {
    VM* vm = tinypy_current_vm;
    py_GlobalRef module = py_newmodule("adaptive_globals");
    py_Frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.globals = module;
    py_TValue out, value;
    RegInlineCache cache;

    const py_Name global = py_name("adaptive_global");
    value = integer(41);
    py_setdict(module, global, &value);
    assert(reg_global_cache_fill(vm, &frame, global, &cache));
    assert(cache.variant == REG_GLOBAL_CACHE_GLOBAL);
    assert(reg_global_cache_apply(vm, &frame, global, &cache, &out));
    assert(out.type == tp_int && out._i64 == 41);
    value = integer(42);
    py_setdict(module, global, &value);
    assert(reg_global_cache_apply(vm, &frame, global, &cache, &out));
    assert(out._i64 == 42);
    assert(py_deldict(module, global));
    assert(!reg_global_cache_apply(vm, &frame, global, &cache, &out));

    const py_Name builtin = py_name("adaptive_builtin");
    value = integer(99);
    py_setdict(vm->builtins, builtin, &value);
    assert(reg_global_cache_fill(vm, &frame, builtin, &cache));
    assert(cache.variant == REG_GLOBAL_CACHE_BUILTIN);
    assert(reg_global_cache_apply(vm, &frame, builtin, &cache, &out));
    assert(out._i64 == 99);

    /* A new global must invalidate a builtins cache before it can shadow it. */
    value = integer(7);
    py_setdict(module, builtin, &value);
    assert(!reg_global_cache_apply(vm, &frame, builtin, &cache, &out));
    assert(py_deldict(vm->builtins, builtin));
}

static void test_attr_and_method_inline_cache(void) {
    VM* vm = tinypy_current_vm;
    execute("class AdaptiveCached:\n"
            "    def method(self):\n"
            "        return 1\n"
            "adaptive_instance = AdaptiveCached()\n");
    py_TValue object = *py_getglobal(py_name("adaptive_instance"));
    const py_Name name = py_name("method");
    py_TValue out, callable, self_value, value;
    RegInlineCache cache;

    assert(reg_attr_cache_fill(vm, &object, name, &cache));
    assert(cache.variant == REG_ATTR_CACHE_FUNCTION);
    assert(reg_attr_cache_apply(vm, &object, name, &cache, &out) == 1);
    assert(out.type == tp_boundmethod);

    /* Instance attributes shadow non-data descriptors such as functions. */
    value = integer(123);
    assert(py_setattr(&object, name, &value));
    assert(reg_attr_cache_apply(vm, &object, name, &cache, &out) == 1);
    assert(out.type == tp_int && out._i64 == 123);
    assert(py_delattr(&object, name));
    assert(reg_attr_cache_apply(vm, &object, name, &cache, &out) == 1);
    assert(out.type == tp_boundmethod);

    assert(reg_method_cache_fill(vm, &object, name, &cache));
    assert(cache.variant == REG_METHOD_CACHE_BIND_SELF);
    assert(reg_method_cache_apply(vm, &object, name, &cache, &callable, &self_value));
    assert(callable.type == tp_function);
    assert(self_value._obj == object._obj);

    /* Any class change bumps type_version, which every cache checks. */
    execute("AdaptiveCached.other = 2\n");
    assert(!reg_method_cache_apply(vm, &object, name, &cache, &callable, &self_value));
}

static void test_native_call_cache_shape(void) {
    py_TValue callable = *py_getbuiltin(py_name("abs"));
    assert(callable.type == tp_nativefunc);

    RegInlineCache cache;
    assert(reg_call_cache_fill(&callable, 2, 0, &cache));
    assert(cache.kind == REG_IC_KIND_CALL);
    assert(cache.variant == REG_CALL_CACHE_NATIVE);
    assert(cache.argc == 2);
    assert(cache.guard0 == (uintptr_t)callable._cfunc);
    assert(!reg_call_cache_fill(&callable, 2, 1, &cache));
}

int main(void) {
    py_initialize();
    test_int_quickening_and_dequickening();
    test_numeric_specialization();
    test_runtime_reset();
    test_iterator_selection();
    test_native_call_cache_shape();
    test_global_inline_cache();
    test_attr_and_method_inline_cache();
    py_finalize();
    puts("adaptive smoke: ok");
    return 0;
}
