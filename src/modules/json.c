/*
 * JSON module: `JSON.parse(text)` and `JSON.stringify(value, indent=None)`,
 * the JavaScript API, built on yyjson (lib/yyjson).
 *
 * Each call works in its own bump arena (an 8 KB stack chunk, then
 * geometrically growing chunks; the newest allocation grows in place, and
 * everything is released in one operation at the end). `parse` reads the
 * document into the arena and converts it to Python values; `stringify`
 * builds a mutable yyjson tree and the output text there and copies the text
 * into a Python string. Strings are referenced, not copied, while the tree is
 * built: nothing allocates on the Python heap until the text exists, so the
 * garbage collector cannot move them meanwhile.
 *
 * Output is compact (`{"a":1,"b":[1,2]}`) like JavaScript. Non-finite floats
 * become `null`, as in JavaScript. ints beyond int64 are written exactly and
 * read back as bigints. `parse` also accepts `NaN`, `Infinity` and
 * `-Infinity`, like Python.
 */
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/intops.h"

#include "tinypy/common/utils.h"
#include "tinypy/common/dmath.h"
#include "tinypy/objects/object.h"
#include "tinypy/common/sstream.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/common/floatconv.h"
#include "tinypy/common/str.h"

#include "yyjson.h"

#include <stdalign.h>
#include <stdio.h>
#include <string.h>

/* Nesting the converters follow before giving up (they recurse on the C stack). */
#define JSON_MAX_DEPTH 512

/*============================================================================
 * Arena: bump allocation in chunks, released in one operation.
 *==========================================================================*/

#define JSON_ARENA_STACK (8 * 1024)
#define JSON_ARENA_MIN_CHUNK (64 * 1024)

typedef struct JsonArenaChunk {
    struct JsonArenaChunk* prev;
    size_t used;
    size_t capacity;
    size_t padding_; /* keeps the data that follows 32-byte aligned */
} JsonArenaChunk;

typedef struct JsonArena {
    JsonArenaChunk* chunk; /* the newest chunk; older ones hang from `prev` */
    void* last;            /* newest allocation: the only one that grows in place */
    alignas(16) char stack[JSON_ARENA_STACK];
} JsonArena;

static void json_arena_init(JsonArena* arena) {
    JsonArenaChunk* chunk = (JsonArenaChunk*)arena->stack;
    chunk->prev = NULL;
    chunk->used = 0;
    chunk->capacity = sizeof(arena->stack) - sizeof(JsonArenaChunk);
    arena->chunk = chunk;
    arena->last = NULL;
}

static void json_arena_destroy(JsonArena* arena) {
    JsonArenaChunk* chunk = arena->chunk;
    const JsonArenaChunk* stack_chunk = (const JsonArenaChunk*)arena->stack;
    while(chunk != stack_chunk) {
        JsonArenaChunk* prev = chunk->prev;
        py_free(chunk);
        chunk = prev;
    }
}

static void* json_arena_malloc(void* ctx, size_t size) {
    JsonArena* arena = ctx;
    size = (size + 15) & ~(size_t)15;
    JsonArenaChunk* chunk = arena->chunk;
    if(chunk->capacity - chunk->used < size) {
        size_t capacity = chunk->capacity * 2;
        if(capacity < size) capacity = size;
        if(capacity < JSON_ARENA_MIN_CHUNK) capacity = JSON_ARENA_MIN_CHUNK;
        JsonArenaChunk* next = py_malloc(sizeof(JsonArenaChunk) + capacity);
        if(!next) return NULL;
        next->prev = chunk;
        next->used = 0;
        next->capacity = capacity;
        arena->chunk = chunk = next;
    }
    void* p = (char*)(chunk + 1) + chunk->used;
    chunk->used += size;
    arena->last = p;
    return p;
}

static void* json_arena_realloc(void* ctx, void* ptr, size_t old_size, size_t size) {
    JsonArena* arena = ctx;
    if(ptr == arena->last) {
        /* The newest allocation (yyjson's output buffer) extends in place. */
        JsonArenaChunk* chunk = arena->chunk;
        size_t start = (size_t)((char*)ptr - (char*)(chunk + 1));
        size_t aligned = (size + 15) & ~(size_t)15;
        if(start + aligned <= chunk->capacity) {
            chunk->used = start + aligned;
            return ptr;
        }
    }
    void* p = json_arena_malloc(ctx, size);
    if(p) memcpy(p, ptr, old_size < size ? old_size : size);
    return p;
}

static void json_arena_free(void* ctx, void* ptr) {
    (void)ctx;
    (void)ptr; /* everything goes with json_arena_destroy */
}

/*============================================================================
 * stringify: Python values -> yyjson mutable tree -> text
 *==========================================================================*/

static yyjson_mut_val* json__to_mut(yyjson_mut_doc* doc, py_Ref obj, int depth);

static yyjson_mut_val* json__out_of_memory(void) {
    MemoryError("JSON.stringify: out of memory");
    return NULL;
}

static yyjson_mut_val* json__mut_str(yyjson_mut_doc* doc, py_Ref s) {
    c11_sv sv = py_tosv(s);
    /* Heap strings are referenced; inline strings live in a value that may be
     * a temporary of the caller, so they are copied into the arena. */
    if(s->is_ptr) return yyjson_mut_strn(doc, sv.data, (size_t)sv.size);
    return yyjson_mut_strncpy(doc, sv.data, (size_t)sv.size);
}

typedef struct {
    yyjson_mut_doc* doc;
    yyjson_mut_val* obj;
    int depth;
} json__obj_ctx;

static bool json__dict_kv(py_Ref k, py_Ref v, void* ctx_) {
    json__obj_ctx* ctx = ctx_;
    if(!py_isstr(k)) return TypeError("JSON.stringify: keys must be str, not '%t'", k->type);
    yyjson_mut_val* key = json__mut_str(ctx->doc, k);
    if(!key) return json__out_of_memory() != NULL;
    yyjson_mut_val* val = json__to_mut(ctx->doc, v, ctx->depth);
    if(!val) return false;
    return yyjson_mut_obj_add(ctx->obj, key, val);
}

static bool json__namedict_kv(py_Name k, py_Ref v, void* ctx_) {
    json__obj_ctx* ctx = ctx_;
    c11_sv sv = py_name2sv(k); /* interned: referenced, never moves */
    yyjson_mut_val* key = yyjson_mut_strn(ctx->doc, sv.data, (size_t)sv.size);
    if(!key) return json__out_of_memory() != NULL;
    yyjson_mut_val* val = json__to_mut(ctx->doc, v, ctx->depth);
    if(!val) return false;
    return yyjson_mut_obj_add(ctx->obj, key, val);
}

static yyjson_mut_val*
    json__mut_array(yyjson_mut_doc* doc, py_TValue* items, int count, int depth) {
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    if(!arr) return json__out_of_memory();
    for(int i = 0; i < count; i++) {
        yyjson_mut_val* item = json__to_mut(doc, &items[i], depth);
        if(!item) return NULL;
        yyjson_mut_arr_append(arr, item);
    }
    return arr;
}

static yyjson_mut_val* json__to_mut(yyjson_mut_doc* doc, py_Ref obj, int depth) {
    if(depth > JSON_MAX_DEPTH) {
        ValueError("JSON.stringify: nesting deeper than %d levels (circular reference?)",
                   JSON_MAX_DEPTH);
        return NULL;
    }
    yyjson_mut_val* v;
    switch(obj->type) {
        case tp_NoneType: v = yyjson_mut_null(doc); break;
        case tp_bool: v = yyjson_mut_bool(doc, py_tobool(obj)); break;
        case tp_int: v = yyjson_mut_sint(doc, obj->_i64); break;
        case tp_bigint: {
            c11_sbuf buf;
            c11_sbuf__ctor(&buf);
            if(!tinypy_int_write(&buf, obj, 10, false)) {
                c11_sbuf__dtor(&buf);
                return NULL;
            }
            /* the stream keeps room for a c11_string header in front of the text */
            v = yyjson_mut_rawncpy(doc,
                                   (const char*)buf.data.data + sizeof(c11_string),
                                   (size_t)(buf.data.length - (int)sizeof(c11_string)));
            c11_sbuf__dtor(&buf);
            break;
        }
        /* non-finite values become null when written (INF_AND_NAN_AS_NULL) */
        case tp_float: v = yyjson_mut_real(doc, obj->_f64); break;
        case tp_str: v = json__mut_str(doc, obj); break;
        case tp_list: {
            List* list = py_touserdata(obj);
            size_t n = (size_t)list->length;
            switch(list->item_type) {
                /* compact storage: raw payloads, converted in one pass */
                case tp_int: v = yyjson_mut_arr_with_sint(doc, (const int64_t*)list->data, n); break;
                case tp_float: v = yyjson_mut_arr_with_real(doc, (const double*)list->data, n); break;
                case tp_bool: v = yyjson_mut_arr_with_bool(doc, (const bool*)list->data, n); break;
                default: return json__mut_array(doc, (py_TValue*)list->data, list->length, depth + 1);
            }
            break;
        }
        case tp_tuple:
            return json__mut_array(doc, py_tuple_data(obj), py_tuple_len(obj), depth + 1);
        case tp_dict: {
            v = yyjson_mut_obj(doc);
            if(!v) return json__out_of_memory();
            json__obj_ctx ctx = {doc, v, depth + 1};
            if(!py_dict_apply(obj, json__dict_kv, &ctx)) return NULL;
            return v;
        }
        case tp_namedict: {
            py_Ref original = py_getslot(obj, 0);
            v = yyjson_mut_obj(doc);
            if(!v) return json__out_of_memory();
            json__obj_ctx ctx = {doc, v, depth + 1};
            if(!py_applydict(original, json__namedict_kv, &ctx)) return NULL;
            return v;
        }
        default: TypeError("'%t' object is not JSON serializable", obj->type); return NULL;
    }
    if(!v) return json__out_of_memory();
    return v;
}

static bool json__stringify(py_Ref val, yyjson_write_flag flags) {
    JsonArena arena;
    json_arena_init(&arena);
    yyjson_alc alc = {json_arena_malloc, json_arena_realloc, json_arena_free, &arena};
    bool ok = false;
    yyjson_mut_doc* doc = yyjson_mut_doc_new(&alc);
    if(!doc) {
        MemoryError("JSON.stringify: out of memory");
        goto done;
    }
    yyjson_mut_val* root = json__to_mut(doc, val, 0);
    if(!root) goto done;
    yyjson_mut_doc_set_root(doc, root);
    flags |= YYJSON_WRITE_INF_AND_NAN_AS_NULL | YYJSON_WRITE_ALLOW_INVALID_UNICODE;
    size_t len;
    yyjson_write_err err;
    char* text = yyjson_mut_write_opts(doc, flags, &alc, &len, &err);
    if(!text) {
        if(err.code == YYJSON_WRITE_ERROR_MEMORY_ALLOCATION) {
            MemoryError("JSON.stringify: out of memory");
        } else {
            ValueError("JSON.stringify: %s", err.msg);
        }
        goto done;
    }
    if(len > (size_t)INT32_MAX) {
        ValueError("JSON.stringify: output too large");
        goto done;
    }
    /* The tree only references Python strings; they are no longer needed once
     * the text exists, so this allocation may collect. */
    char* dst = py_newstrn(py_retval(), (int)len);
    memcpy(dst, text, len);
    ok = true;
done:
    json_arena_destroy(&arena); /* doc, tree and text live in the arena */
    return ok;
}

bool py_json_dumps(py_Ref val, int indent) {
    yyjson_write_flag flags = YYJSON_WRITE_NOFLAG;
    if(indent == 2) flags = YYJSON_WRITE_PRETTY_TWO_SPACES;
    else if(indent > 0) flags = YYJSON_WRITE_PRETTY;
    return json__stringify(val, flags);
}

/*============================================================================
 * parse: text -> yyjson document in the arena -> Python values
 *==========================================================================*/

/*
 * Keys longer than an inline string are heap strings. Documents repeat a
 * small set of keys over many objects, so the reader keeps the str it made
 * for each key text in a direct-mapped cache and the dicts share it (fewer
 * allocations, less marking, one copy of each key). The cached values live
 * in slots on the value stack, which the moving collector updates; the C
 * side only remembers the key text (inside yyjson's copy of the input) and
 * its hash. Short keys are built inline in the TValue, which costs nothing.
 */
#define JSON_KEY_CACHE 128

typedef struct {
    uint64_t hash;
    const char* text;
    uint32_t length;
} JsonKeyEntry;

typedef struct JsonReader {
    py_StackRef slots; /* JSON_KEY_CACHE values on the value stack */
    JsonKeyEntry keys[JSON_KEY_CACHE];
} JsonReader;

static void json__key(JsonReader* reader, yyjson_val* key, py_OutRef out) {
    const char* text = yyjson_get_str(key);
    const int length = (int)yyjson_get_len(key);
    if(length <= TINYPY_INLINE_STR_MAX) {
        py_newstrv(out, (c11_sv){text, length});
        return;
    }
    const uint64_t hash = c11__hash_bytes(text, length);
    JsonKeyEntry* entry = &reader->keys[hash & (JSON_KEY_CACHE - 1)];
    py_Ref slot = reader->slots + (entry - reader->keys);
    if(entry->text == NULL || entry->hash != hash || entry->length != (uint32_t)length ||
       memcmp(entry->text, text, (size_t)length) != 0) {
        py_newstrv(slot, (c11_sv){text, length});
        entry->hash = hash;
        entry->text = text;
        entry->length = (uint32_t)length;
    }
    *out = *slot;
}

static bool json__to_object(JsonReader* reader, yyjson_val* val, py_OutRef out, int depth);

/* A number outside int64/uint64, or a float that is not finite (BIGNUM_AS_RAW). */
static bool json__raw_number(yyjson_val* val, py_OutRef out) {
    c11_sv text = {yyjson_get_raw(val), (int)yyjson_get_len(val)};
    for(int i = 0; i < text.size; i++) {
        char c = text.data[i];
        if(c == '.' || c == 'e' || c == 'E') {
            char* end;
            double d = strtod1(text.data, &end);
            if(end != text.data + text.size) return ValueError("JSON.parse: invalid number");
            py_newfloat(out, d);
            return true;
        }
    }
    return tinypy_int_from_text(out, text, 10);
}

static bool json__to_object(JsonReader* reader, yyjson_val* val, py_OutRef out, int depth) {
    switch(yyjson_get_type(val)) {
        case YYJSON_TYPE_NULL: py_newnone(out); return true;
        case YYJSON_TYPE_BOOL: py_newbool(out, yyjson_get_subtype(val) == YYJSON_SUBTYPE_TRUE); return true;
        case YYJSON_TYPE_NUM: {
            switch(yyjson_get_subtype(val)) {
                case YYJSON_SUBTYPE_SINT: py_newint(out, yyjson_get_sint(val)); return true;
                case YYJSON_SUBTYPE_REAL: py_newfloat(out, yyjson_get_real(val)); return true;
                default: {
                    uint64_t u = yyjson_get_uint(val);
                    if(u <= (uint64_t)INT64_MAX) {
                        py_newint(out, (int64_t)u);
                        return true;
                    }
                    char text[24];
                    int n = snprintf(text, sizeof(text), "%llu", (unsigned long long)u);
                    return tinypy_int_from_text(out, (c11_sv){text, n}, 10);
                }
            }
        }
        case YYJSON_TYPE_RAW: return json__raw_number(val, out);
        case YYJSON_TYPE_STR:
            py_newstrv(out, (c11_sv){yyjson_get_str(val), (int)yyjson_get_len(val)});
            return true;
        case YYJSON_TYPE_ARR: {
            if(depth >= JSON_MAX_DEPTH) {
                return ValueError("JSON.parse: nesting deeper than %d levels", JSON_MAX_DEPTH);
            }
            const int count = (int)yyjson_arr_size(val);
            py_StackRef list = py_pushtmp();
            /* Sized for `count` general values: one or two items stay inline. */
            tinypy_newlist_sized(list, count, (int)sizeof(py_TValue));
            if(count > 0) {
                py_StackRef item = py_pushtmp();
                yyjson_arr_iter iter;
                yyjson_arr_iter_init(val, &iter);
                yyjson_val* child;
                bool first = true;
                while((child = yyjson_arr_iter_next(&iter)) != NULL) {
                    if(!json__to_object(reader, child, item, depth + 1)) return false;
                    py_list_append(list, item);
                    if(first) {
                        /* The first append chose the storage kind: room for the rest. */
                        List__reserve(py_touserdata(list), count);
                        first = false;
                    }
                }
                py_shrink(1);
            }
            *out = *list;
            py_shrink(1);
            return true;
        }
        case YYJSON_TYPE_OBJ: {
            if(depth >= JSON_MAX_DEPTH) {
                return ValueError("JSON.parse: nesting deeper than %d levels", JSON_MAX_DEPTH);
            }
            const int count = (int)yyjson_obj_size(val);
            py_StackRef dict = py_pushtmp();
            py_newdict(dict);
            if(count > 0) {
                tinypy_dict_reserve(dict, count); /* exact: no rebuild while filling */
                py_StackRef key = py_pushtmp();
                py_StackRef value = py_pushtmp();
                yyjson_obj_iter iter;
                yyjson_obj_iter_init(val, &iter);
                yyjson_val* k;
                while((k = yyjson_obj_iter_next(&iter)) != NULL) {
                    json__key(reader, k, key);
                    if(!json__to_object(reader, yyjson_obj_iter_get_val(k), value, depth + 1)) return false;
                    if(!py_dict_setitem(dict, key, value)) return false;
                }
                py_shrink(2);
            }
            *out = *dict;
            py_shrink(1);
            return true;
        }
        default: return ValueError("JSON.parse: unsupported value");
    }
}

static bool json__parse(const char* source, int length) {
    const yyjson_read_flag flags = YYJSON_READ_ALLOW_INF_AND_NAN | YYJSON_READ_BIGNUM_AS_RAW;
    JsonArena arena;
    json_arena_init(&arena);
    yyjson_alc alc = {json_arena_malloc, json_arena_realloc, json_arena_free, &arena};
    yyjson_read_err err;
    /* Without INSITU the reader copies the input into the arena: `source` stays
     * intact. Its value pool is the newest allocation, so it grows in place. */
    yyjson_doc* doc = yyjson_read_opts((char*)source, (size_t)length, flags, &alc, &err);
    bool ok;
    if(!doc) {
        if(err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) {
            ok = MemoryError("JSON.parse: out of memory");
        } else {
            ok = ValueError("JSON.parse: %s at position %d", err.msg, (int)err.pos);
        }
    } else {
        VM* vm = tinypy_current_vm;
        py_StackRef saved_sp = vm->stack.sp;
        py_StackRef result = py_pushtmp();
        JsonReader reader;
        reader.slots = py_pushtmp();
        for(int i = 1; i < JSON_KEY_CACHE; i++)
            py_pushtmp();
        for(int i = 0; i < JSON_KEY_CACHE; i++) {
            py_newnone(reader.slots + i);
            reader.keys[i].text = NULL;
        }
        ok = json__to_object(&reader, yyjson_doc_get_root(doc), result, 0);
        if(ok) vm->last_retval = *result;
        vm->stack.sp = saved_sp;
    }
    json_arena_destroy(&arena); /* the document and its copy of the text */
    return ok;
}

bool py_json_loads(const char* source) { return json__parse(source, (int)strlen(source)); }

/*============================================================================
 * module
 *==========================================================================*/

static bool JSON_parse(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    c11_sv text = py_tosv(argv);
    return json__parse(text.data, text.size);
}

static bool JSON_stringify(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    py_Ref indent = &argv[1];
    yyjson_write_flag flags = YYJSON_WRITE_NOFLAG;
    if(py_isnone(indent)) {
        flags = YYJSON_WRITE_NOFLAG;
    } else if(py_isint(indent)) {
        py_i64 n = py_toint(indent);
        if(n == 0) flags = YYJSON_WRITE_NOFLAG;
        else if(n == 2) flags = YYJSON_WRITE_PRETTY_TWO_SPACES;
        else if(n == 4) flags = YYJSON_WRITE_PRETTY;
        else return ValueError("JSON.stringify: indent must be None, 0, 2, 4 or '\\t'");
    } else if(py_isstr(indent)) {
        c11_sv sv = py_tosv(indent);
        if(sv.size == 0) flags = YYJSON_WRITE_NOFLAG;
        else if(sv.size == 1 && sv.data[0] == '\t') flags = YYJSON_WRITE_PRETTY_TABS;
        else return ValueError("JSON.stringify: indent must be None, 0, 2, 4 or '\\t'");
    } else {
        return TypeError("JSON.stringify: indent must be int or str, not '%t'", indent->type);
    }
    return json__stringify(argv, flags);
}

void tinypy__add_module_json() {
    py_Ref mod = py_newmodule("JSON");
    py_bindfunc(mod, "parse", JSON_parse);
    py_bind(mod, "stringify(value, indent=None)", JSON_stringify);
    /* Available without import, as in JavaScript. */
    py_setdict(tinypy_current_vm->builtins, py_name("JSON"), mod);
}
