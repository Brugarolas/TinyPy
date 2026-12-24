#include "tinypy/objects/base.h"
#include "tinypy/tinypy.h"
#include "tinypy/interpreter/types.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/objects/exception.h"

#if TINYPY_ENABLE_OS

#include <errno.h>

#if PY_SYS_PLATFORM == 0
#include <direct.h>
#include <io.h>

int platform_chdir(const char* path) { return _chdir(path); }

bool platform_getcwd(char* buf, size_t size) { return _getcwd(buf, size) != NULL; }

bool platform_path_exists(const char* path) { return _access(path, 0) == 0; }

#elif PY_SYS_PLATFORM == 3 || PY_SYS_PLATFORM == 5
#include <unistd.h>

int platform_chdir(const char* path) { return chdir(path); }

bool platform_getcwd(char* buf, size_t size) { return getcwd(buf, size) != NULL; }

bool platform_path_exists(const char* path) { return access(path, F_OK) == 0; }
#else

int platform_chdir(const char* path) { return -1; }

bool platform_getcwd(char* buf, size_t size) { return false; }

bool platform_path_exists(const char* path) { return false; }
#endif

static bool os_chdir(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* path = py_tostr(py_arg(0));
    int code = platform_chdir(path);
    if(code != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, path);
    }
    py_newnone(py_retval());
    return true;
}

static bool os_getcwd(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    char buf[1024];
    if(!platform_getcwd(buf, sizeof(buf))) return OSError("getcwd() failed");
    py_newstr(py_retval(), buf);
    return true;
}

static bool os_system(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
#if TINYPY_IS_DESKTOP_PLATFORM
    const char* cmd = py_tostr(py_arg(0));
    int code = system(cmd);
    py_newint(py_retval(), code);
    return true;
#else
    return OSError("system() is not supported on this platform");
#endif
}

static bool os_remove(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* path = py_tostr(py_arg(0));
    int code = remove(path);
    if(code != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, path);
    }
    py_newnone(py_retval());
    return true;
}

static bool os_path_exists(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* path = py_tostr(py_arg(0));
    py_newbool(py_retval(), platform_path_exists(path));
    return true;
}

void tinypy__add_module_os() {
    py_Ref mod = py_newmodule("os");
    py_bindfunc(mod, "chdir", os_chdir);
    py_bindfunc(mod, "getcwd", os_getcwd);
    py_bindfunc(mod, "system", os_system);
    py_bindfunc(mod, "remove", os_remove);

    py_ItemRef path_object = py_emplacedict(mod, py_name("path"));
    py_newobject(path_object, tp_object, -1, 0);
    py_bindfunc(path_object, "exists", os_path_exists);

    py_newdict(py_emplacedict(mod, py_name("environ")));
}

static void io_FileIO__dtor(void* ud_) {
    io_FileIO* ud = ud_;
    if(ud->file != NULL) fclose(ud->file);
    if(ud->path != NULL) py_free(ud->path);
}

/* The file object for `path` opened with a Python mode string (text unless it
 * has a `b`; text is UTF-8, whatever `encoding` says). */
static bool io_file_open(py_Type cls, py_Ref path, py_Ref mode) {
    if(!py_checkstr(path)) return false;
    const char* given = "r";
    if(mode != NULL && !py_isnone(mode)) {
        if(!py_checkstr(mode)) return false;
        given = py_tostr(mode);
    }
    /* r/w/a/x, then `+`, `b`, `t` in any order: C wants the kind first and no `t`. */
    char native[8];
    int n = 0, kinds = 0;
    bool binary = false, update = false, text = false;
    char kind = 0;
    const size_t length = strlen(given);
    for(size_t i = 0; i < length; i++) {
        const char c = given[i];
        if(c == 'r' || c == 'w' || c == 'a' || c == 'x') { kind = c; kinds++; }
        else if(c == 'b' && !binary) binary = true;
        else if(c == 't' && !text) text = true;
        else if(c == '+' && !update) update = true;
        else return ValueError("invalid mode: '%s'", given);
    }
    if(kinds > 1 || (binary && text) || length >= sizeof(native))
        return ValueError(kinds > 1 ? "must have exactly one of create/read/write/append mode"
                                    : "can't have text and binary mode at once");
    if(kinds == 0) {
        if(length != 0 && !binary && !text && !update) return ValueError("invalid mode: '%s'", given);
        kind = 'r';
    }
    native[n++] = kind == 'x' ? 'w' : kind;
    if(update) native[n++] = '+';
    if(binary) native[n++] = 'b';
    if(kind == 'x') native[n++] = 'x';
    native[n] = '\0';
    c11_sv path_sv = py_tosv(path);
    io_FileIO* ud = py_newobject(py_retval(), cls, 0, sizeof(io_FileIO));
    ud->file = NULL;
    ud->binary = binary;
    ud->path = py_malloc((size_t)path_sv.size + 1);
    memcpy(ud->path, path_sv.data, (size_t)path_sv.size);
    ud->path[path_sv.size] = '\0';
    memcpy(ud->mode, given, length + 1);
    ud->file = fopen(ud->path, native);
    if(ud->file == NULL) {
        const int code = errno;
        const char* msg = strerror(code);
        py_Ref missing = code == ENOENT ? py_getbuiltin(py_name("FileNotFoundError")) : NULL;
        return py_exception(missing != NULL && missing->type == tp_type ? py_totype(missing) : tp_OSError,
                            "[Errno %d] %s: '%s'", code, msg, ud->path);
    }
    return true;
}

static bool io_FileIO__new__(int argc, py_Ref argv) {
    // __new__(cls, file, mode='r')
    if(argc != 2 && argc != 3) return TypeError("FileIO() takes 1 or 2 arguments (%d given)", argc - 1);
    return io_file_open(py_totype(argv), py_arg(1), argc == 3 ? py_arg(2) : NULL);
}

static bool io_open(int argc, py_Ref argv) {
    // open(file, mode='r', buffering=-1, encoding=None, errors=None, newline=None)
    py_Ref type = py_getdict(py_getmodule("io"), py_name("FileIO"));
    return io_file_open(py_totype(type), py_arg(0), py_arg(1));
}

static bool io_FileIO__enter__(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    py_assign(py_retval(), py_arg(0));
    return true;
}

static bool io_FileIO__exit__(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file != NULL) {
        fclose(ud->file);
        ud->file = NULL;
    }
    py_newnone(py_retval());
    return true;
}

static void io_file_result(py_OutRef out, const io_FileIO* ud, const char* data, int size) {
    if(ud->binary) {
        unsigned char* dst = py_newbytes(out, size);
        if(size > 0) memcpy(dst, data, (size_t)size);
    } else py_newstrv(out, (c11_sv){data, size});
}

static bool io_FileIO_read(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    long size = -1;
    if(argc == 2 && !py_isnone(py_arg(1))) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        size = (long)py_toint(py_arg(1));
    } else if(argc > 2) {
        return TypeError("read() takes at most 2 arguments (%d given)", argc);
    }
    if(size < 0) {
        long current = ftell(ud->file);
        fseek(ud->file, 0, SEEK_END);
        size = ftell(ud->file) - current;
        fseek(ud->file, current, SEEK_SET);
        if(size < 0) size = 0;
    }
    char* dst = py_malloc((size_t)size + 1);
    int actual_size = size > 0 ? (int)fread(dst, 1, (size_t)size, ud->file) : 0;
    io_file_result(py_retval(), ud, dst, actual_size);
    py_free(dst);
    return true;
}

/* The next line, with its newline; empty at the end of the file. */
static void io_file_readline(io_FileIO* ud, py_OutRef out) {
    char small[256];
    char* line = small;
    size_t length = 0, capacity = sizeof(small);
    for(int c; (c = fgetc(ud->file)) != EOF;) {
        if(length == capacity) {
            char* grown = py_malloc(capacity * 2);
            memcpy(grown, line, length);
            if(line != small) py_free(line);
            line = grown;
            capacity *= 2;
        }
        line[length++] = (char)c;
        if(c == '\n') break;
    }
    io_file_result(out, ud, line, (int)length);
    if(line != small) py_free(line);
}

static bool io_FileIO_readline(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    io_file_readline(ud, py_retval());
    return true;
}

static bool io_FileIO_readlines(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    py_StackRef lines = py_pushtmp();
    py_newlist(lines);
    py_StackRef line = py_pushtmp();
    while(true) {
        ud = py_touserdata(py_arg(0));
        io_file_readline(ud, line);
        if(ud->binary ? py_tobytes(line, &argc) == NULL || argc == 0 : py_tosv(line).size == 0) break;
        py_list_append(lines, line);
    }
    py_assign(py_retval(), lines);
    py_shrink(2);
    return true;
}

static bool io_FileIO__iter__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), py_arg(0));
    return true;
}

static bool io_FileIO__next__(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    io_file_readline(ud, py_retval());
    int size = 0;
    if(ud->binary) py_tobytes(py_retval(), &size);
    else size = py_tosv(py_retval()).size;
    if(size == 0) return StopIteration();
    return true;
}

static bool io_FileIO_tell(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    py_newint(py_retval(), ftell(ud->file));
    return true;
}

static bool io_FileIO_seek(int argc, py_Ref argv) {
    if(argc != 2 && argc != 3) return TypeError("seek() takes 1 or 2 arguments (%d given)", argc - 1);
    PY_CHECK_ARG_TYPE(1, tp_int);
    int whence = SEEK_SET;
    if(argc == 3) {
        PY_CHECK_ARG_TYPE(2, tp_int);
        whence = (int)py_toint(py_arg(2));
    }
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    if(fseek(ud->file, (long)py_toint(py_arg(1)), whence) != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s", errno, msg);
    }
    py_newint(py_retval(), ftell(ud->file));
    return true;
}

static bool io_FileIO_close(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file != NULL) {
        fclose(ud->file);
        ud->file = NULL;
    }
    py_newnone(py_retval());
    return true;
}

static bool io_file_write(io_FileIO* ud, py_Ref data, size_t* written) {
    if(ud->binary) {
        if(!py_checktype(data, tp_bytes)) return false;
        int size;
        unsigned char* bytes = py_tobytes(data, &size);
        *written = fwrite(bytes, 1, (size_t)size, ud->file);
    } else {
        if(!py_checkstr(data)) return false;
        c11_sv sv = py_tosv(data);
        *written = fwrite(sv.data, 1, (size_t)sv.size, ud->file);
    }
    return true;
}

static bool io_FileIO_write(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    size_t written_size;
    if(!io_file_write(ud, py_arg(1), &written_size)) return false;
    py_newint(py_retval(), (py_i64)written_size);
    return true;
}

static bool io_FileIO_writelines(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    if(!py_iter(py_arg(1))) return false;
    py_StackRef iterator = py_pushtmp();
    *iterator = *py_retval();
    while(true) {
        int status = py_next(iterator);
        if(status < 0) return false;
        if(status == 0) break;
        ud = py_touserdata(py_arg(0));
        if(ud->file == NULL) return ValueError("I/O operation on closed file.");
        size_t written_size;
        if(!io_file_write(ud, py_retval(), &written_size)) return false;
    }
    py_pop();
    py_newnone(py_retval());
    return true;
}

static bool io_FileIO_flush(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    fflush(ud->file);
    py_newnone(py_retval());
    return true;
}

static bool io_FileIO_closed(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    py_newbool(py_retval(), ud->file == NULL);
    return true;
}

static bool io_FileIO_name(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    py_newstr(py_retval(), ud->path);
    return true;
}

static bool io_FileIO_mode(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    py_newstr(py_retval(), ud->mode);
    return true;
}

void tinypy__add_module_io() {
    py_Ref mod = py_newmodule("io");
    py_Type FileIO = py_newtype("FileIO", tp_object, mod, io_FileIO__dtor);
    py_tpsetfinal(FileIO);

    py_bindmagic(FileIO, __new__, io_FileIO__new__);
    py_bindmagic(FileIO, __enter__, io_FileIO__enter__);
    py_bindmagic(FileIO, __exit__, io_FileIO__exit__);
    py_bindmagic(FileIO, __iter__, io_FileIO__iter__);
    py_bindmagic(FileIO, __next__, io_FileIO__next__);
    py_bindmethod(FileIO, "read", io_FileIO_read);
    py_bindmethod(FileIO, "readline", io_FileIO_readline);
    py_bindmethod(FileIO, "readlines", io_FileIO_readlines);
    py_bindmethod(FileIO, "write", io_FileIO_write);
    py_bindmethod(FileIO, "writelines", io_FileIO_writelines);
    py_bindmethod(FileIO, "close", io_FileIO_close);
    py_bindmethod(FileIO, "tell", io_FileIO_tell);
    py_bindmethod(FileIO, "seek", io_FileIO_seek);
    py_bindmethod(FileIO, "flush", io_FileIO_flush);
    py_bindproperty(FileIO, "closed", io_FileIO_closed, NULL);
    py_bindproperty(FileIO, "name", io_FileIO_name, NULL);
    py_bindproperty(FileIO, "mode", io_FileIO_mode, NULL);

    py_newint(py_emplacedict(mod, py_name("SEEK_SET")), SEEK_SET);
    py_newint(py_emplacedict(mod, py_name("SEEK_CUR")), SEEK_CUR);
    py_newint(py_emplacedict(mod, py_name("SEEK_END")), SEEK_END);

    py_bind(tinypy_current_vm->builtins,
            "open(file, mode='r', buffering=-1, encoding=None, errors=None, newline=None)", io_open);
}

#else

void tinypy__add_module_os() {}

void tinypy__add_module_io() {}

#endif

static bool sys_setrecursionlimit(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_int);
    int limit = py_toint(py_arg(0));
    if(limit <= tinypy_current_vm->recursion_depth) return ValueError("the limit is too low");
    tinypy_current_vm->max_recursion_depth = limit;
    py_newnone(py_retval());
    return true;
}

static bool sys_getrecursionlimit(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    py_newint(py_retval(), tinypy_current_vm->max_recursion_depth);
    return true;
}

/* exc_info(): (type, exception, traceback) of the exception being handled. */
static bool sys_exc_info(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    py_StackRef exc = py_pushtmp();
    py_StackRef tb = py_pushtmp();
    py_Ref handled = Frame__handled_exception(tinypy_current_vm->top_frame);
    py_newnone(exc);
    py_newnone(tb);
    if(handled) {
        *exc = *handled;
        if(!tinypy_exception_traceback(1, exc)) return false;
        *tb = *py_retval();
    }
    py_Ref items = py_newtuple(py_retval(), 3);
    items[0] = handled ? *py_tpobject(exc->type) : *py_None();
    items[1] = *exc;
    items[2] = *tb;
    py_shrink(2);
    return true;
}

/* exception(): the exception being handled, or None. */
static bool sys_exception(int argc, py_Ref argv) {
    PY_CHECK_ARGC(0);
    py_Ref handled = Frame__handled_exception(tinypy_current_vm->top_frame);
    if(handled) *py_retval() = *handled;
    else py_newnone(py_retval());
    return true;
}

/* sys.stdin, sys.stdout, sys.stderr: the userdata is the stream's number.
 * stdout goes through the embedder's print callback, like print(). */
static bool sys_stream_write(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(1, tp_str);
    const int which = *(int*)py_touserdata(argv);
    if(which == 0) return py_exception(tp_OSError, "not writable");
    if(which == 1) py_callbacks()->print(py_tostr(py_arg(1)));
    else fputs(py_tostr(py_arg(1)), stderr);
    py_newint(py_retval(), c11_sv__u8_length(py_tosv(py_arg(1))));
    return true;
}

static bool sys_stream_flush(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    const int which = *(int*)py_touserdata(argv);
    if(which == 1) py_callbacks()->flush();
    else if(which == 2) fflush(stderr);
    py_newnone(py_retval());
    return true;
}

static bool sys_stream_readline(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(*(int*)py_touserdata(argv) != 0) return py_exception(tp_OSError, "not readable");
    c11_sbuf line;
    c11_sbuf__ctor(&line);
    for(int c; (c = fgetc(stdin)) != EOF;) {
        c11_sbuf__write_char(&line, (char)c);
        if(c == '\n') break;
    }
    c11_sbuf__py_submit(&line, py_retval());
    return true;
}

static bool sys_stream_read(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    if(*(int*)py_touserdata(argv) != 0) return py_exception(tp_OSError, "not readable");
    c11_sbuf text;
    c11_sbuf__ctor(&text);
    for(int c; (c = fgetc(stdin)) != EOF;) c11_sbuf__write_char(&text, (char)c);
    c11_sbuf__py_submit(&text, py_retval());
    return true;
}

static bool sys_stream_iter(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_assign(py_retval(), py_arg(0));
    return true;
}

static bool sys_stream_next(int argc, py_Ref argv) {
    if(!sys_stream_readline(argc, argv)) return false;
    if(py_tosv(py_retval()).size == 0) return StopIteration();
    return true;
}

static bool sys_stream_isatty(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    py_newbool(py_retval(), false);
    return true;
}

static bool sys_stream_name(int argc, py_Ref argv) {
    static const char* const names[] = {"<stdin>", "<stdout>", "<stderr>"};
    py_newstr(py_retval(), names[*(int*)py_touserdata(argv)]);
    return true;
}

static bool sys_exit(int argc, py_Ref argv) {
    // exit(code=None): raises SystemExit
    if(argc > 1) return TypeError("exit() takes at most 1 argument (%d given)", argc);
    return py_tpcall(tp_SystemExit, argc, argv) && py_raise(py_retval());
}

void tinypy__add_module_sys() {
    py_Ref mod = py_newmodule("sys");
    py_Type stream = py_newtype("TextIOWrapper", tp_object, mod, NULL);
    py_tpsetfinal(stream);
    py_bindmethod(stream, "write", sys_stream_write);
    py_bindmethod(stream, "flush", sys_stream_flush);
    py_bindmethod(stream, "readline", sys_stream_readline);
    py_bindmethod(stream, "read", sys_stream_read);
    py_bindmethod(stream, "isatty", sys_stream_isatty);
    py_bindmagic(stream, __iter__, sys_stream_iter);
    py_bindmagic(stream, __next__, sys_stream_next);
    py_bindproperty(stream, "name", sys_stream_name, NULL);
    static const char* const stream_names[] = {"stdin", "stdout", "stderr"};
    for(int i = 0; i < 3; i++) {
        int* which = py_newobject(py_emplacedict(mod, py_name(stream_names[i])), stream, 0, sizeof(int));
        *which = i;
    }
    if(py_getdict(mod, py_name("exit")) == NULL) py_bindfunc(mod, "exit", sys_exit);
    py_newstr(py_emplacedict(mod, py_name("platform")), PY_SYS_PLATFORM_STRING);
    py_newstr(py_emplacedict(mod, py_name("version")), TINYPY_VERSION);
    py_newlist(py_emplacedict(mod, py_name("argv")));
    /* Empty when embedded, as in CPython; py_sys_setargv fills it in. */
    py_newstr(py_emplacedict(mod, py_name("executable")), "");

    py_bindfunc(mod, "setrecursionlimit", sys_setrecursionlimit);
    py_bindfunc(mod, "getrecursionlimit", sys_getrecursionlimit);
    py_bindfunc(mod, "exc_info", sys_exc_info);
    py_bindfunc(mod, "exception", sys_exception);
}
