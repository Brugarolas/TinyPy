#!/usr/bin/env sh
# The RegVM's C tests, built against a real build of the library (its flags
# come from that build's compile_commands.json, so the VM layout matches):
#
#   tests_c/run_regvm_tests.sh [BUILD_DIR]
#
# BUILD_DIR defaults to build-mimalloc/release-clang-arm64 (a no-JIT
# release); a JIT build (build-mimalloc-jit/...) works too. The standalone
# HIR tests that link only compiler sources are in run_hir_tests.sh.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
BUILD="${1:-$ROOT/build-mimalloc/release-clang-arm64}"
CC="${CC:-cc}"
if [ ! -f "$BUILD/lib/libtinypy.a" ] || [ ! -f "$BUILD/compile_commands.json" ]; then
    echo "error: $BUILD is not a library build (lib/libtinypy.a, compile_commands.json)" >&2
    exit 2
fi
OUT="$(mktemp -d "${TMPDIR:-/tmp}/tinypy_regvm.XXXXXXXX")"
trap 'rm -rf "$OUT"' EXIT HUP INT TERM

# The library's own -D/-I/-std flags (NDEBUG included: some inline APIs depend on it).
FLAGS="$(python3 - "$BUILD/compile_commands.json" <<'EOF'
import json, shlex, sys
entries = json.load(open(sys.argv[1]))
entry = next(e for e in entries if e['file'].endswith('src/interpreter/regvm.c'))
args = entry.get('arguments') or shlex.split(entry['command'])
print(' '.join(shlex.quote(a) for a in args if a.startswith(('-D', '-I', '-std'))))
EOF
)"
LIBS="$BUILD/lib/libtinypy.a $BUILD/lib/libmimalloc.a $BUILD/lib/libxxhash.a"
[ -f "$BUILD/lib/libsljit.a" ] && LIBS="$LIBS $BUILD/lib/libsljit.a"
# The JSON module is yyjson's (a library of its own since the build links it).
[ -f "$BUILD/lib/libyyjson.a" ] && LIBS="$LIBS $BUILD/lib/libyyjson.a"
SYSLIBS="-lm"
[ "$(uname)" = Linux ] && SYSLIBS="$SYSLIBS -pthread -ldl"

# The VM's translation units stay warning-free on their own.
for unit in regvm regvm_slow regprofile jitbridge; do
    eval "$CC $FLAGS -fsyntax-only -Wall -Wextra -Werror \"$ROOT/src/interpreter/$unit.c\""
done

# Every *_smoke.c that runs on the library (run_hir_tests.sh has the others).
# The tests' asserts always run (-UNDEBUG), except in adaptive_smoke, which
# includes regvm.c and must see the library's NDEBUG (it re-enables assert).
for test in "$ROOT"/tests_c/*_smoke.c; do
    name="$(basename "$test" .c)"
    case "$name" in
        hir_smoke|hir_cfg_smoke|hir_ssa_smoke|hir_regalloc_smoke) continue ;;
        adaptive_smoke) undef= ;;
        *) undef=-UNDEBUG ;;
    esac
    eval "$CC $FLAGS $undef -O1 -Wall -Wextra -Werror \"$test\" $LIBS $SYSLIBS -o \"$OUT/$name\""
    (cd "$ROOT/tests_c" && "$OUT/$name")
done

"$CC" -std=c11 -O3 -Wall -Wextra -Werror "$ROOT/tools/dispatch_probe.c" -o "$OUT/dispatch_probe"
"$OUT/dispatch_probe"

python3 "$ROOT/tests_c/hotloop_layout_smoke.py"

echo "regvm C tests: ok"
