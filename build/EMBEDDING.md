# TinyPy shared library SDK

This package contains the complete release runtime with full LTO, PGO, the native
JIT, mimalloc, xxHash and yyjson. Its native dependencies are linked into the
library; any required non-system Windows runtime DLLs are included beside it.

The public headers are `include/tinypy.h` and
`include/tinypy/{tinypy,vmath,export,config}.h`. Add `include/` to your compiler's
include path and use `#include <tinypy.h>` from C or C++. On Windows, define
`TINYPY_USE_SHARED=1` before including the header (or as a compiler definition)
to import TinyPy's API. The included example already does this.

From this directory, compile the example without rebuilding TinyPy or requiring
LTO/PGO support in your own application:

```sh
# Linux
cc examples/embed.c -Iinclude -L. -ltinypy -Wl,-rpath,'$ORIGIN' -o embed
./embed

# macOS
cc examples/embed.c -Iinclude -L. -ltinypy -Wl,-rpath,@loader_path -o embed
./embed

# Windows, MinGW / LLVM-MinGW (use the bundled import library)
gcc examples/embed.c -Iinclude tinypy.dll.a -o embed.exe
.\embed.exe
```

Keep the shared library and its runtime DLLs beside the executable, or configure
your application's library search path. macOS uses `libtinypy.dylib`, Linux uses
`libtinypy.so`, and Windows uses `tinypy.dll` plus the `tinypy.dll.a` import
library produced by MinGW / LLVM-MinGW. Each SDK targets the operating system and CPU architecture
recorded in `build-info.json`; it is not a cross-platform binary.

Call `py_initialize()` before using the runtime and `py_finalize()` after all
TinyPy operations finish. Allocate and free API-owned memory through
`py_malloc`, `py_realloc` and `py_free`, including when the host uses another
allocator. Custom allocator callbacks must be installed before initialization.

The ZIP is validated by compiling and running this example as both C and C++
against only the staged SDK headers and library. Its checks exercise the C API,
memory allocation, Python execution, JSON, math and native JIT execution.
