#include "tinypy/objects/codeobject.h"
#include "tinypy/common/utils.h"
#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/memo.h"
#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/tinypy.h"
#include <stdint.h>
#include <assert.h>

void FuncDecl__dtor(void* p) {
    FuncDecl* self = p;
    if(self->regcode != NULL) {
        RegJit__release_code(tinypy_current_vm, self->regcode);
        RegCode__delete(self->regcode);
        self->regcode = NULL;
    }
    Memo__release(self);
    CodeObject__dtor(&self->code);
    c11_vector__dtor(&self->args);
    c11_vector__dtor(&self->kwargs);
    c11_vector__dtor(&self->captures);
    c11_smallmap_n2d__dtor(&self->kw_to_index);
    if(self->docstring) py_free(self->docstring);
}

uint64_t FuncDecl__next_serial(void) {
    static uint64_t next = 1;
    return next++;
}

FuncDecl_ FuncDecl__rcnew(SourceData_ src, c11_sv name) {
    FuncDecl* self = py_malloc(sizeof(FuncDecl));
    self->serial = FuncDecl__next_serial();
    self->rc.count = 1;
    self->rc.dtor = FuncDecl__dtor;
    CodeObject__ctor(&self->code, src, name);

    c11_vector__ctor(&self->args, sizeof(int32_t));
    c11_vector__ctor(&self->kwargs, sizeof(FuncDeclKwArg));

    self->kw_positional = 0;
    self->posonly = 0;
    self->starred_arg = -1;
    self->starred_kwarg = -1;
    self->nested = false;
    c11_vector__ctor(&self->captures, sizeof(FuncCapture));

    self->docstring = NULL;
    self->type = FuncType_UNSET;
    self->regcode = NULL;
    self->regcode_state = 0;
    self->memo_pure = 0;
    self->memo_state = 0;
    self->memo_analyzed = 0;
    self->memo_global_count = 0;
    memset(&self->memo_globals, 0, sizeof(self->memo_globals));
    self->memo_key_count = 0;
    memset(self->memo_key, 0, sizeof(self->memo_key));
    self->memo_receiver = 0;
    self->memo_loops = 0;
    self->memo_method_count = 0;
    self->memo_gmethod_count = 0;
    memset(self->memo_methods, 0, sizeof(self->memo_methods));
    memset(self->memo_gmethods, 0, sizeof(self->memo_gmethods));
    self->memo = NULL;

    c11_smallmap_n2d__ctor(&self->kw_to_index);
    return self;
}

bool FuncDecl__is_duplicated_arg(const FuncDecl* decl, py_Name name) {
    py_Name tmp_name;
    c11__foreach(int, &decl->args, j) {
        tmp_name = c11__getitem(py_Name, &decl->code.varnames, *j);
        if(tmp_name == name) return true;
    }
    c11__foreach(FuncDeclKwArg, &decl->kwargs, kv) {
        tmp_name = c11__getitem(py_Name, &decl->code.varnames, kv->index);
        if(tmp_name == name) return true;
    }
    if(decl->starred_arg != -1) {
        tmp_name = c11__getitem(py_Name, &decl->code.varnames, decl->starred_arg);
        if(tmp_name == name) return true;
    }
    if(decl->starred_kwarg != -1) {
        tmp_name = c11__getitem(py_Name, &decl->code.varnames, decl->starred_kwarg);
        if(tmp_name == name) return true;
    }
    return false;
}

void FuncDecl__add_arg(FuncDecl* self, py_Name name) {
    int32_t index = CodeObject__add_varname(&self->code, name);
    c11_vector__push(int32_t, &self->args, index);
}

void FuncDecl__add_kwarg(FuncDecl* self, py_Name name, const py_TValue* value, bool dynamic,
                         bool kwonly, bool required) {
    int index = CodeObject__add_varname(&self->code, name);
    c11_smallmap_n2d__set(&self->kw_to_index, name, index);
    FuncDeclKwArg* item = c11_vector__emplace(&self->kwargs);
    item->index = index;
    item->key = name;
    item->value = *value;
    item->dynamic = dynamic;
    item->required = required;
    /* The positional ones all come first: `*` closes them. */
    if(!kwonly) self->kw_positional++;
}

void FuncDecl__seal_positional_only(FuncDecl* self) {
    self->posonly = self->args.length + self->kwargs.length;
    /* Only parameters with a default are in the map so far, all before `/`. */
    c11_smallmap_n2d__clear(&self->kw_to_index);
}

int FuncDecl__dynamic_defaults(const FuncDecl* self) {
    int n = 0;
    c11__foreach(FuncDeclKwArg, &self->kwargs, kv) n += kv->dynamic;
    return n;
}

void FuncDecl__add_starred_arg(FuncDecl* self, py_Name name) {
    int index = CodeObject__add_varname(&self->code, name);
    self->starred_arg = index;
}

void FuncDecl__add_starred_kwarg(FuncDecl* self, py_Name name) {
    int index = CodeObject__add_varname(&self->code, name);
    self->starred_kwarg = index;
}

void CodeObject__ctor(CodeObject* self, SourceData_ src, c11_sv name) {
    self->src = src;
    TINYPY_INCREF(src);
    self->name = c11_string__new2(name.data, name.size);

    c11_vector__ctor(&self->source_words, sizeof(uint32_t));
    c11_vector__ctor(&self->source_locations, sizeof(BytecodeEx));

    c11_vector__ctor(&self->consts, sizeof(py_TValue));
    c11_vector__ctor(&self->varnames, sizeof(py_Name));
    c11_vector__ctor(&self->names, sizeof(py_Name));
    self->nlocals = 0;

    c11_smallmap_n2d__ctor(&self->varnames_inv);
    c11_smallmap_n2d__ctor(&self->names_inv);

    c11_vector__ctor(&self->blocks, sizeof(CodeBlock));
    c11_vector__ctor(&self->func_decls, sizeof(FuncDecl_));

    self->start_line = -1;
    self->end_line = -1;
    self->is_outline = false;
    self->source_packed = true;
    self->has_inline_genexpr = false;
    self->location_hint = 0;
    self->exec_regcode = NULL;

    CodeBlock root_block = {CodeBlockType_NO_BLOCK, -1, 0, -1, -1};
    c11_vector__push(CodeBlock, &self->blocks, root_block);
}

void CodeObject__dtor(CodeObject* self) {
    if(self->exec_regcode != NULL) {
        RegJit__release_code(tinypy_current_vm, self->exec_regcode);
        RegCode__delete(self->exec_regcode);
        self->exec_regcode = NULL;
    }
    TINYPY_DECREF(self->src);
    c11_string__delete(self->name);

    c11_vector__dtor(&self->source_words);
    c11_vector__dtor(&self->source_locations);

    c11_vector__dtor(&self->consts);
    c11_vector__dtor(&self->varnames);
    c11_vector__dtor(&self->names);

    c11_smallmap_n2d__dtor(&self->varnames_inv);
    c11_smallmap_n2d__dtor(&self->names_inv);

    c11_vector__dtor(&self->blocks);

    for(int i = 0; i < self->func_decls.length; i++) {
        FuncDecl_ decl = c11__getitem(FuncDecl_, &self->func_decls, i);
        TINYPY_DECREF(decl);
    }
    c11_vector__dtor(&self->func_decls);
}

void Function__ctor(Function* self, FuncDecl_ decl, py_GlobalRef module, py_Ref globals) {
    TINYPY_INCREF(decl);
    self->decl = decl;
    self->module = module;
    self->globals = globals != NULL ? *globals : *py_NIL();
    self->defaults = *py_NIL();
    self->closure = NULL;
    self->clazz = NULL;
    self->cfunc = NULL;
    self->attrs = NULL;
}

void Function__setattr(py_Ref self, py_Name name, py_Ref value) {
    Function* func = py_touserdata(self);
    if(func->attrs == NULL) func->attrs = NameDict__new(TINYPY_INST_ATTR_LOAD_FACTOR);
    PyObject__write_barrier_value(self->_obj, value);
    NameDict__set(func->attrs, name, value);
}

int CodeObject__add_varname(CodeObject* self, py_Name name) {
    int index = c11_smallmap_n2d__get(&self->varnames_inv, name, -1);
    if(index >= 0) return index;
    c11_vector__push(py_Name, &self->varnames, name);
    self->nlocals++;
    index = self->varnames.length - 1;
    c11_smallmap_n2d__set(&self->varnames_inv, name, index);
    return index;
}

int CodeObject__add_name(CodeObject* self, py_Name name) {
    int index = c11_smallmap_n2d__get(&self->names_inv, name, -1);
    if(index >= 0) return index;
    c11_vector__push(py_Name, &self->names, name);
    index = self->names.length - 1;
    c11_smallmap_n2d__set(&self->names_inv, name, index);
    return index;
}

void Function__dtor(Function* self) {
    // printf("%s() in %s freed!\n", self->decl->code.name->data,
    // self->decl->code.src->filename->data);
    TINYPY_DECREF(self->decl);
    if(self->closure) NameDict__delete(self->closure);
    if(self->attrs) NameDict__delete(self->attrs);
    memset(self, 0, sizeof(Function));
}
