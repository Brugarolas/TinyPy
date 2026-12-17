#!/usr/bin/env sh
# Compile the same probe against this tree or a previous TinyPy HIR checkout.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
SOURCE="${1:-$ROOT}"
CC="${CC:-cc}"
CFLAGS="${CFLAGS:--std=c11 -O2 -Wall -Wextra -Werror}"
OUT="$(mktemp -d "${TMPDIR:-/tmp}/tinypy_layout.XXXXXXXX")"
trap 'rm -rf "$OUT"' EXIT HUP INT TERM
"$CC" $CFLAGS -I"$SOURCE/include" \
    "$SOURCE/src/compiler/arena.c" "$SOURCE/src/compiler/hir_cfg.c" \
    "$SOURCE/src/compiler/hir_ssa.c" "$SOURCE/src/compiler/hir_opt.c" \
    "$SOURCE/src/compiler/hir_parser.c" "$SOURCE/src/compiler/hir_source.c" \
    "$SOURCE/src/common/vector.c" "$SOURCE/src/compiler/hir_locals.c" \
    "$SOURCE/src/compiler/hir_gvn.c" "$SOURCE/src/compiler/hir_ea.c" \
    "$SOURCE/src/compiler/hir_control.c" "$ROOT/tests_c/hir_layout_smoke.c" -o "$OUT/layout"
"$OUT/layout"
