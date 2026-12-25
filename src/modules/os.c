#include "tinypy/interpreter/bindings.h"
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
#include <sys/stat.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

int platform_chdir(const char* path) { return _chdir(path); }

bool platform_getcwd(char* buf, size_t size) { return _getcwd(buf, size) != NULL; }

bool platform_path_exists(const char* path) { return _access(path, 0) == 0; }

/* Attributes, not _stat(): that one refuses a directory with a trailing separator in msvcrt. */
static bool platform_isdir(const char* path) {
    const DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static bool platform_isfile(const char* path) {
    const DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) == 0;
}

static int platform_getsize(const char* path, py_i64* size) {
    struct __stat64 st;
    if(_stat64(path, &st) != 0) return -1;
    *size = (py_i64)st.st_size;
    return 0;
}

static int platform_mkdir(const char* path) { return _mkdir(path); }

static int platform_rmdir(const char* path) { return _rmdir(path); }

#define TINYPY_OS_FILES 1

#elif PY_SYS_PLATFORM == 3 || PY_SYS_PLATFORM == 5
#include <unistd.h>

int platform_chdir(const char* path) { return chdir(path); }

bool platform_getcwd(char* buf, size_t size) { return getcwd(buf, size) != NULL; }

bool platform_path_exists(const char* path) { return access(path, F_OK) == 0; }

#include <sys/stat.h>
#include <dirent.h>

static bool platform_isdir(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool platform_isfile(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int platform_getsize(const char* path, py_i64* size) {
    struct stat st;
    if(stat(path, &st) != 0) return -1;
    *size = (py_i64)st.st_size;
    return 0;
}

static int platform_mkdir(const char* path) { return mkdir(path, 0777); }

static int platform_rmdir(const char* path) { return rmdir(path); }

#define TINYPY_OS_FILES 1
#else

int platform_chdir(const char* path) { return -1; }

bool platform_getcwd(char* buf, size_t size) { return false; }

bool platform_path_exists(const char* path) { return false; }
#endif

/* What a `\n` written to a text file becomes by default (Python's os.linesep). */
#ifndef TINYPY_IO_LINESEP
#ifdef _WIN32
#define TINYPY_IO_LINESEP "\r\n"
#else
#define TINYPY_IO_LINESEP "\n"
#endif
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

/*
 * Windows refuses to delete or rename a file that is open, and a file object
 * nothing refers to any more stays open until it is collected (in CPython it
 * closes at once): `open(p).read(); os.remove(p)` would fail there and only
 * there. So such a refusal collects, and the caller tries once more. The
 * collection may move strings: paths are read again after it.
 */
static bool os_closed_unreachable_files(void) {
#ifdef _WIN32
    if(errno != EACCES) return false;
    py_gc_collect();
    return true;
#else
    return false;
#endif
}

static bool os_remove(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* path = py_tostr(py_arg(0));
    int code = remove(path);
    if(code != 0 && os_closed_unreachable_files()) {
        path = py_tostr(py_arg(0));
        code = remove(path);
    }
    if(code != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, path);
    }
    py_newnone(py_retval());
    return true;
}

/* os.path: paths are text; `/` separates (and `\\` too on Windows). */
static bool os_is_sep(char c) { return c == '/' || (TINYPY_PLATFORM_SEP == '\\' && c == '\\'); }

/* The index where the last component of `path` starts. */
static int os_path_tail(c11_sv path) {
    int i = path.size;
    while(i > 0 && !os_is_sep(path.data[i - 1])) i--;
    return i;
}

/* The head of a split: no trailing separators, unless it is only separators. */
static c11_sv os_path_head(c11_sv path, int tail) {
    int n = tail;
    while(n > 0 && os_is_sep(path.data[n - 1])) n--;
    if(n == 0) n = tail;
    return (c11_sv){path.data, n};
}

static bool os_path_basename(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    c11_sv path = py_tosv(py_arg(0));
    const int tail = os_path_tail(path);
    py_newstrv(py_retval(), (c11_sv){path.data + tail, path.size - tail});
    return true;
}

static bool os_path_dirname(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    c11_sv path = py_tosv(py_arg(0));
    py_newstrv(py_retval(), os_path_head(path, os_path_tail(path)));
    return true;
}

static bool os_path_split(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    py_StackRef out = py_pushtmp();
    py_Ref items = py_newtuple(out, 2);
    c11_sv path = py_tosv(py_arg(0));
    const int tail = os_path_tail(path);
    py_newstrv(&items[0], os_path_head(path, tail));
    path = py_tosv(py_arg(0));
    items = py_tuple_data(out);
    py_newstrv(&items[1], (c11_sv){path.data + tail, path.size - tail});
    py_assign(py_retval(), out);
    py_pop();
    return true;
}

static bool os_path_splitext(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    py_StackRef out = py_pushtmp();
    py_Ref items = py_newtuple(out, 2);
    c11_sv path = py_tosv(py_arg(0));
    const int tail = os_path_tail(path);
    /* The last dot of the last component, leading dots apart (`.bashrc`). */
    int first = tail, dot = -1;
    while(first < path.size && path.data[first] == '.') first++;
    for(int i = path.size - 1; i > first; i--) {
        if(path.data[i] == '.') {
            dot = i;
            break;
        }
    }
    if(dot < 0) dot = path.size;
    py_newstrv(&items[0], (c11_sv){path.data, dot});
    path = py_tosv(py_arg(0));
    items = py_tuple_data(out);
    py_newstrv(&items[1], (c11_sv){path.data + dot, path.size - dot});
    py_assign(py_retval(), out);
    py_pop();
    return true;
}

static bool os_path_isabs(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    c11_sv path = py_tosv(py_arg(0));
    py_newbool(py_retval(), path.size > 0 && os_is_sep(path.data[0]));
    return true;
}

static bool os_path_join(int argc, py_Ref argv) {
    if(argc == 0) return TypeError("join() missing 1 required positional argument");
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    for(int i = 0; i < argc; i++) {
        if(!py_checkstr(py_arg(i))) {
            c11_sbuf__dtor(&buf);
            return false;
        }
        c11_sv part = py_tosv(py_arg(i));
        const int length = buf.data.length - (int)sizeof(c11_string);
        const char* text = (const char*)buf.data.data + sizeof(c11_string);
        if(part.size > 0 && os_is_sep(part.data[0])) buf.data.length = sizeof(c11_string); /* an absolute part restarts */
        else if(length > 0 && !os_is_sep(text[length - 1])) c11_sbuf__write_char(&buf, TINYPY_PLATFORM_SEP);
        c11_sbuf__write_sv(&buf, part);
    }
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

/* Collapse `//`, `.` and `..` components. */
static void os_normpath(c11_sv path, c11_sbuf* out) {
    const bool absolute = path.size > 0 && os_is_sep(path.data[0]);
    const int base = out->data.length;
    if(absolute) c11_sbuf__write_char(out, TINYPY_PLATFORM_SEP);
    const int floor = base + (absolute ? 1 : 0);
    for(int i = 0; i < path.size;) {
        while(i < path.size && os_is_sep(path.data[i])) i++;
        int start = i;
        while(i < path.size && !os_is_sep(path.data[i])) i++;
        c11_sv part = {path.data + start, i - start};
        if(part.size == 0 || (part.size == 1 && part.data[0] == '.')) continue;
        if(part.size == 2 && part.data[0] == '.' && part.data[1] == '.') {
            const char* text = (const char*)out->data.data;
            int last = out->data.length;
            while(last > floor && !os_is_sep(text[last - 1])) last--;
            const int size = out->data.length - last;
            const bool up = size == 2 && text[last] == '.' && text[last + 1] == '.';
            if(size > 0 && !up) {
                /* `name/..` cancels out */
                out->data.length = last > floor ? last - 1 : last;
                continue;
            }
            if(absolute) continue; /* nothing above the root */
        }
        if(out->data.length > floor) c11_sbuf__write_char(out, TINYPY_PLATFORM_SEP);
        c11_sbuf__write_sv(out, part);
    }
    if(out->data.length == base) c11_sbuf__write_char(out, '.');
}

static bool os_path_normpath(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    c11_sbuf buf;
    c11_sbuf__ctor(&buf);
    os_normpath(py_tosv(py_arg(0)), &buf);
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

static bool os_path_abspath(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    c11_sv path = py_tosv(py_arg(0));
    c11_sbuf joined, buf;
    c11_sbuf__ctor(&joined);
    char cwd[4096];
    if(!(path.size > 0 && os_is_sep(path.data[0])) && platform_getcwd(cwd, sizeof(cwd))) {
        c11_sbuf__write_cstr(&joined, cwd);
        c11_sbuf__write_char(&joined, TINYPY_PLATFORM_SEP);
    }
    c11_sbuf__write_sv(&joined, path);
    c11_sbuf__ctor(&buf);
    os_normpath((c11_sv){(const char*)joined.data.data + sizeof(c11_string),
                         joined.data.length - (int)sizeof(c11_string)}, &buf);
    c11_sbuf__dtor(&joined);
    c11_sbuf__py_submit(&buf, py_retval());
    return true;
}

#ifdef TINYPY_OS_FILES
static bool os_path_isfile(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    py_newbool(py_retval(), platform_isfile(py_tostr(py_arg(0))));
    return true;
}

static bool os_path_isdir(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    py_newbool(py_retval(), platform_isdir(py_tostr(py_arg(0))));
    return true;
}

static bool os_path_getsize(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    py_i64 size = 0;
    const char* path = py_tostr(py_arg(0));
    if(platform_getsize(path, &size) != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, path);
    }
    py_newint(py_retval(), size);
    return true;
}

static bool os_listdir(int argc, py_Ref argv) {
    if(argc > 1) return TypeError("listdir() takes at most 1 argument (%d given)", argc);
    const char* path = ".";
    if(argc == 1) {
        PY_CHECK_ARG_TYPE(0, tp_str);
        path = py_tostr(py_arg(0));
    }
#ifdef _WIN32
    /* The pattern is the path and a star: an existing directory always matches at least "." (or, empty root, nothing). */
    c11_sbuf pattern;
    c11_sbuf__ctor(&pattern);
    c11_sbuf__write_cstr(&pattern, path);
    const size_t path_size = strlen(path);
    if(path_size > 0 && !os_is_sep(path[path_size - 1]) && path[path_size - 1] != ':')
        c11_sbuf__write_char(&pattern, TINYPY_PLATFORM_SEP);
    c11_sbuf__write_char(&pattern, '*');
    c11_string* pattern_str = c11_sbuf__submit(&pattern);
    struct __finddata64_t entry;
    const intptr_t dir = _findfirst64(pattern_str->data, &entry);
    const int find_error = errno;
    c11_string__delete(pattern_str);
    const bool empty_root = dir == -1 && find_error == ENOENT && platform_isdir(path);
    if(dir == -1 && !empty_root) {
        const char* msg = strerror(find_error);
        return OSError("[Errno %d] %s: '%s'", find_error, msg, path);
    }
#else
    DIR* dir = opendir(path);
    if(dir == NULL) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, path);
    }
#endif
    py_StackRef out = py_pushtmp();
    py_newlist(out);
    py_StackRef name = py_pushtmp();
#ifdef _WIN32
    if(!empty_root) {
        do {
            if(strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0) continue;
            py_newstr(name, entry.name);
            py_list_append(out, name);
        } while(_findnext64(dir, &entry) == 0);
        _findclose(dir);
    }
#else
    for(struct dirent* entry; (entry = readdir(dir)) != NULL;) {
        if(strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        py_newstr(name, entry->d_name);
        py_list_append(out, name);
    }
    closedir(dir);
#endif
    py_assign(py_retval(), out);
    py_shrink(2);
    return true;
}

static bool os_mkdir(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* path = py_tostr(py_arg(0));
    if(platform_mkdir(path) != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, path);
    }
    py_newnone(py_retval());
    return true;
}

static bool os_rmdir(int argc, py_Ref argv) {
    PY_CHECK_ARGC(1);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* path = py_tostr(py_arg(0));
    if(platform_rmdir(path) != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, path);
    }
    py_newnone(py_retval());
    return true;
}
#endif

static bool os_rename(int argc, py_Ref argv) {
    PY_CHECK_ARGC(2);
    PY_CHECK_ARG_TYPE(0, tp_str);
    PY_CHECK_ARG_TYPE(1, tp_str);
    int code = rename(py_tostr(py_arg(0)), py_tostr(py_arg(1)));
    if(code != 0 && os_closed_unreachable_files()) code = rename(py_tostr(py_arg(0)), py_tostr(py_arg(1)));
    if(code != 0) {
        const char* msg = strerror(errno);
        return OSError("[Errno %d] %s: '%s'", errno, msg, py_tostr(py_arg(0)));
    }
    py_newnone(py_retval());
    return true;
}

static bool os_getenv(int argc, py_Ref argv) {
    // getenv(key, default=None)
    if(argc != 1 && argc != 2) return TypeError("getenv() takes 1 or 2 arguments (%d given)", argc);
    PY_CHECK_ARG_TYPE(0, tp_str);
    const char* value = getenv(py_tostr(py_arg(0)));
    if(value != NULL) py_newstr(py_retval(), value);
    else if(argc == 2) py_assign(py_retval(), py_arg(1));
    else py_newnone(py_retval());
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
    py_bindfunc(path_object, "basename", os_path_basename);
    py_bindfunc(path_object, "dirname", os_path_dirname);
    py_bindfunc(path_object, "split", os_path_split);
    py_bindfunc(path_object, "splitext", os_path_splitext);
    py_bindfunc(path_object, "isabs", os_path_isabs);
    py_bindfunc(path_object, "join", os_path_join);
    py_bindfunc(path_object, "normpath", os_path_normpath);
    py_bindfunc(path_object, "abspath", os_path_abspath);
    char sep[2] = {TINYPY_PLATFORM_SEP, 0};
    py_newstr(py_emplacedict(path_object, py_name("sep")), sep);
#ifdef TINYPY_OS_FILES
    py_bindfunc(path_object, "isfile", os_path_isfile);
    py_bindfunc(path_object, "isdir", os_path_isdir);
    py_bindfunc(path_object, "getsize", os_path_getsize);
#endif
    /* `path_object` points into the module's table: nothing above may add to the module. */
    py_newstr(py_emplacedict(mod, py_name("sep")), sep);
    py_newstr(py_emplacedict(mod, py_name("linesep")), TINYPY_IO_LINESEP);
    py_newstr(py_emplacedict(mod, py_name("name")), TINYPY_PLATFORM_SEP == '/' ? "posix" : "nt");
    py_bindfunc(mod, "rename", os_rename);
    py_bindfunc(mod, "getenv", os_getenv);
#ifdef TINYPY_OS_FILES
    py_bindfunc(mod, "listdir", os_listdir);
    py_bindfunc(mod, "mkdir", os_mkdir);
    py_bindfunc(mod, "rmdir", os_rmdir);
#endif

    py_newdict(py_emplacedict(mod, py_name("environ")));
}

static void io_FileIO__dtor(void* ud_) {
    io_FileIO* ud = ud_;
    if(ud->file != NULL) fclose(ud->file);
    if(ud->path != NULL) py_free(ud->path);
}

/* open()'s `newline` for a text file, as Python defines it. */
typedef enum {
    IO_NEWLINE_UNIVERSAL, /* None: \r\n and \r read as \n; \n written as os.linesep */
    IO_NEWLINE_RAW,       /* '': lines end at \n, \r or \r\n; nothing is translated */
    IO_NEWLINE_LF,        /* '\n': lines end at \n; nothing is translated */
    IO_NEWLINE_CR,        /* '\r': lines end at \r; \n is written as \r */
    IO_NEWLINE_CRLF,      /* '\r\n': lines end at \r\n; \n is written as \r\n */
} io_Newline;

/* The file object for `path` opened with a Python mode string (text unless it
 * has a `b`; text is UTF-8, whatever `encoding` says). The C stream is always
 * binary: the newline rules are Python's, the same on every platform. */
static bool io_file_open(py_Type cls, py_Ref path, py_Ref mode, py_Ref newline) {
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
    io_Newline newline_kind = IO_NEWLINE_UNIVERSAL;
    if(newline != NULL && !py_isnone(newline)) {
        if(!py_isstr(newline))
            return TypeError("open() argument 'newline' must be str or None, not %t", newline->type);
        if(binary) return ValueError("binary mode doesn't take a newline argument");
        const char* text_newline = py_tostr(newline);
        if(text_newline[0] == '\0') newline_kind = IO_NEWLINE_RAW;
        else if(strcmp(text_newline, "\n") == 0) newline_kind = IO_NEWLINE_LF;
        else if(strcmp(text_newline, "\r") == 0) newline_kind = IO_NEWLINE_CR;
        else if(strcmp(text_newline, "\r\n") == 0) newline_kind = IO_NEWLINE_CRLF;
        else return ValueError("illegal newline value: %s", text_newline);
    }
    native[n++] = kind == 'x' ? 'w' : kind;
    if(update) native[n++] = '+';
    native[n++] = 'b';
    if(kind == 'x') native[n++] = 'x';
    native[n] = '\0';
    c11_sv path_sv = py_tosv(path);
    io_FileIO* ud = py_newobject(py_retval(), cls, 0, sizeof(io_FileIO));
    ud->file = NULL;
    ud->binary = binary;
    ud->newline = (uint8_t)newline_kind;
    ud->last_op = 0;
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
    return io_file_open(py_totype(argv), py_arg(1), argc == 3 ? py_arg(2) : NULL, NULL);
}

static bool io_open(int argc, py_Ref argv) {
    // open(file, mode='r', buffering=-1, encoding=None, errors=None, newline=None)
    py_Ref type = py_getdict(py_getmodule("io"), py_name("FileIO"));
    return io_file_open(py_totype(type), py_arg(0), py_arg(1), py_arg(5));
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

/* Before a read ('r') or a write ('w'): a stream opened for update must be
 * repositioned when it changes from one to the other. */
static void io_file_begin(io_FileIO* ud, char op) {
    if(ud->last_op != 0 && ud->last_op != op) fseek(ud->file, 0, SEEK_CUR);
    ud->last_op = op;
}

/* Universal newlines, in place: \r\n and \r become \n. The new length. */
static size_t io_translate_newlines(char* data, size_t length) {
    char* first = memchr(data, '\r', length);
    if(first == NULL) return length;
    size_t out = (size_t)(first - data);
    for(size_t i = out; i < length; i++) {
        char c = data[i];
        if(c == '\r') {
            if(i + 1 < length && data[i + 1] == '\n') i++;
            c = '\n';
        }
        data[out++] = c;
    }
    return out;
}

/* Everything up to the end of the file; the caller frees it. */
static char* io_file_read_all(FILE* file, size_t* length) {
    size_t capacity = 4096;
    const long current = ftell(file);
    if(current >= 0 && fseek(file, 0, SEEK_END) == 0) {
        const long end = ftell(file);
        fseek(file, current, SEEK_SET);
        if(end > current) capacity = (size_t)(end - current) + 1;
    }
    char* data = py_malloc(capacity);
    size_t n = 0;
    while(true) {
        n += fread(data + n, 1, capacity - n, file);
        if(n < capacity) break;
        capacity *= 2;
        data = py_realloc(data, capacity);
    }
    *length = n;
    return data;
}

/* At most `count` characters of a text file (code points, after the newline
 * translation), or bytes of a binary one; the caller frees them. Each round
 * asks for as many bytes as characters are missing, so it never reads past
 * them. */
static char* io_file_read_some(io_FileIO* ud, size_t count, size_t* length) {
    FILE* file = ud->file;
    size_t capacity = count + 8, n = 0, chars = 0;
    char* data = py_malloc(capacity);
    if(ud->binary) {
        *length = count > 0 ? fread(data, 1, count, file) : 0;
        return data;
    }
    const bool universal = ud->newline == IO_NEWLINE_UNIVERSAL;
    while(chars < count) {
        const size_t want = count - chars;
        if(n + want + 8 > capacity) {
            capacity = (n + want + 8) * 2;
            data = py_realloc(data, capacity);
        }
        const size_t got = fread(data + n, 1, want, file);
        if(got == 0) break;
        size_t end = n + got;
        /* A UTF-8 sequence cut by the end of this piece is completed. */
        size_t lead = end;
        while(lead > n && end - lead < 3 && ((unsigned char)data[lead - 1] & 0xC0) == 0x80) lead--;
        if(lead > n) {
            const unsigned char byte = (unsigned char)data[lead - 1];
            const size_t need = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
            const size_t have = end - (lead - 1);
            if(have < need) end += fread(data + end, 1, need - have, file);
        }
        /* A \r at the end takes the \n after it. */
        if(universal && data[end - 1] == '\r') {
            const int next = fgetc(file);
            if(next != '\n' && next != EOF) ungetc(next, file);
        }
        if(universal) end = n + io_translate_newlines(data + n, end - n);
        for(size_t i = n; i < end; i++) chars += ((unsigned char)data[i] & 0xC0) != 0x80;
        n = end;
    }
    *length = n;
    return data;
}

static bool io_FileIO_read(int argc, py_Ref argv) {
    io_FileIO* ud = py_touserdata(py_arg(0));
    if(ud->file == NULL) return ValueError("I/O operation on closed file.");
    py_i64 size = -1;
    if(argc == 2 && !py_isnone(py_arg(1))) {
        PY_CHECK_ARG_TYPE(1, tp_int);
        size = py_toint(py_arg(1));
    } else if(argc > 2) {
        return TypeError("read() takes at most 2 arguments (%d given)", argc);
    }
    io_file_begin(ud, 'r');
    size_t length = 0;
    char* data;
    if(size < 0) {
        data = io_file_read_all(ud->file, &length);
        if(!ud->binary && ud->newline == IO_NEWLINE_UNIVERSAL) length = io_translate_newlines(data, length);
    } else {
        data = io_file_read_some(ud, (size_t)size, &length);
    }
    io_file_result(py_retval(), ud, data, (int)length);
    py_free(data);
    return true;
}

/* The next line, with its newline; empty at the end of the file. A text
 * file's lines end where its `newline` says (io_Newline). */
static void io_file_readline(io_FileIO* ud, py_OutRef out) {
    char small[256];
    char* line = small;
    size_t length = 0, capacity = sizeof(small);
    const io_Newline newline = ud->binary ? IO_NEWLINE_LF : (io_Newline)ud->newline;
    io_file_begin(ud, 'r');
    for(int c; (c = fgetc(ud->file)) != EOF;) {
        if(length + 2 > capacity) {
            char* grown = py_malloc(capacity * 2);
            memcpy(grown, line, length);
            if(line != small) py_free(line);
            line = grown;
            capacity *= 2;
        }
        if(c == '\r' && (newline == IO_NEWLINE_UNIVERSAL || newline == IO_NEWLINE_RAW)) {
            const int next = fgetc(ud->file);
            if(newline == IO_NEWLINE_UNIVERSAL) {
                line[length++] = '\n';
                if(next != '\n' && next != EOF) ungetc(next, ud->file);
            } else {
                line[length++] = '\r';
                if(next == '\n') line[length++] = '\n';
                else if(next != EOF) ungetc(next, ud->file);
            }
            break;
        }
        line[length++] = (char)c;
        if(c == '\n' && (newline != IO_NEWLINE_CR) &&
           (newline != IO_NEWLINE_CRLF || (length >= 2 && line[length - 2] == '\r')))
            break;
        if(c == '\r' && newline == IO_NEWLINE_CR) break;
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
    ud->last_op = 0;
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

/* Writes bytes to a binary file or a string to a text one, whose `\n` become
 * what its `newline` says. `written`: the bytes, or the characters, given. */
static bool io_file_write(io_FileIO* ud, py_Ref data, size_t* written) {
    if(ud->binary) {
        if(!py_checktype(data, tp_bytes)) return false;
        int size;
        unsigned char* bytes = py_tobytes(data, &size);
        io_file_begin(ud, 'w');
        *written = fwrite(bytes, 1, (size_t)size, ud->file);
        return true;
    }
    if(!py_checkstr(data)) return false;
    c11_sv sv = py_tosv(data);
    const char* ending = ud->newline == IO_NEWLINE_UNIVERSAL ? TINYPY_IO_LINESEP
                         : ud->newline == IO_NEWLINE_CR      ? "\r"
                         : ud->newline == IO_NEWLINE_CRLF    ? "\r\n"
                                                             : "\n";
    io_file_begin(ud, 'w');
    const char* at = sv.data;
    const char* end = sv.data + sv.size;
    if(ending[0] != '\n') {
        const size_t ending_size = strlen(ending);
        for(const char* nl; (nl = memchr(at, '\n', (size_t)(end - at))) != NULL; at = nl + 1) {
            fwrite(at, 1, (size_t)(nl - at), ud->file);
            fwrite(ending, 1, ending_size, ud->file);
        }
    }
    fwrite(at, 1, (size_t)(end - at), ud->file);
    *written = (size_t)c11_sv__u8_length(sv);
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
    if(py_getdict(mod, py_name("exit")) == NULL) py_bindfunc(mod, "exit", tinypy_builtins_exit);
    py_newstr(py_emplacedict(mod, py_name("platform")), PY_SYS_PLATFORM_STRING);
    py_newstr(py_emplacedict(mod, py_name("version")), TINYPY_VERSION);
    py_newlist(py_emplacedict(mod, py_name("argv")));
    /* Empty when embedded, as in CPython; py_sys_setargv fills it in. */
    py_newstr(py_emplacedict(mod, py_name("executable")), "");
    /* The Python the language follows; `version` is TinyPy's own. */
    {
        py_Ref info = py_newtuple(py_emplacedict(mod, py_name("version_info")), 5);
        py_newint(&info[0], 3);
        py_newint(&info[1], 12);
        py_newint(&info[2], 0);
        py_newstr(&info[3], "final");
        py_newint(&info[4], 0);
    }
    py_newint(py_emplacedict(mod, py_name("maxsize")), INT64_MAX);
    py_newstr(py_emplacedict(mod, py_name("byteorder")), "little");
    {
        py_Ref path = py_emplacedict(mod, py_name("path"));
        py_newlist(path);
        py_Ref entry = py_pushtmp();
        py_newstr(entry, "");
        py_list_append(py_getdict(mod, py_name("path")), entry);
        py_pop();
    }

    py_bindfunc(mod, "setrecursionlimit", sys_setrecursionlimit);
    py_bindfunc(mod, "getrecursionlimit", sys_getrecursionlimit);
    py_bindfunc(mod, "exc_info", sys_exc_info);
    py_bindfunc(mod, "exception", sys_exception);
}
