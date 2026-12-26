#!/usr/bin/env sh
# The JIT's MIR -> LIR -> register allocation tests (examples/), built against
# a real JIT build of the library (its flags from compile_commands.json):
#
#   tests/run_mir_tests.sh [JIT_BUILD_DIR]
#
# JIT_BUILD_DIR defaults to build-mimalloc-jit/release-clang-arm64.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
BUILD="${1:-$ROOT/build-mimalloc-jit/release-clang-arm64}"
CC="${CC:-cc}"
if [ ! -f "$BUILD/lib/libtinypy.a" ] || [ ! -f "$BUILD/lib/libsljit.a" ] || [ ! -f "$BUILD/compile_commands.json" ]; then
    echo "error: $BUILD is not a JIT library build (lib/libtinypy.a, lib/libsljit.a, compile_commands.json)" >&2
    exit 2
fi
OUT="$(mktemp -d "${TMPDIR:-/tmp}/tinypy_mir.XXXXXXXX")"
trap 'rm -rf "$OUT"' EXIT HUP INT TERM

FLAGS="$(python3 - "$BUILD/compile_commands.json" <<'EOF'
import json, shlex, sys
entries = json.load(open(sys.argv[1]))
entry = next(e for e in entries if e['file'].endswith('src/jit/ir.c'))
args = entry.get('arguments') or shlex.split(entry['command'])
print(' '.join(shlex.quote(a) for a in args if a.startswith(('-D', '-I', '-std'))))
EOF
)"
LIBS="$BUILD/lib/libtinypy.a $BUILD/lib/libmimalloc.a $BUILD/lib/libxxhash.a $BUILD/lib/libsljit.a"
# The JSON module is yyjson's (a library of its own since the build links it).
[ -f "$BUILD/lib/libyyjson.a" ] && LIBS="$LIBS $BUILD/lib/libyyjson.a"
SYSLIBS="-lm"
[ "$(uname)" = Linux ] && SYSLIBS="$SYSLIBS -pthread -ldl"

for name in mir_smoke backend_phi_smoke regalloc_stress parallel_copy_cycle; do
    eval "$CC $FLAGS -UNDEBUG -O2 -Wall -Wextra -Werror \"$ROOT/examples/$name.c\" $LIBS $SYSLIBS -o \"$OUT/$name\""
    "$OUT/$name"
done

echo "MIR/LIR C tests: ok"
