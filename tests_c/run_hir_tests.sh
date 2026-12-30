#!/usr/bin/env sh
set -eu
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CC="${CC:-cc}"
CFLAGS="${CFLAGS:--std=c11 -O2 -Wall -Wextra -Werror}"
OUT="$(mktemp -d "${TMPDIR:-/tmp}/tinypy_hir.XXXXXXXX")"
trap 'rm -rf "$OUT"' EXIT HUP INT TERM

"$CC" $CFLAGS -I"$ROOT/include" \
    "$ROOT/src/compiler/hir.c" "$ROOT/tests_c/hir_smoke.c" \
    -o "$OUT/hir_smoke"
"$OUT/hir_smoke"

"$CC" $CFLAGS -I"$ROOT/include" \
    "$ROOT/src/compiler/arena.c" "$ROOT/src/compiler/hir_cfg.c" \
    "$ROOT/src/compiler/hir_source.c" "$ROOT/src/common/vector.c" "$ROOT/tests_c/hir_cfg_smoke.c" -o "$OUT/hir_cfg_smoke"
"$OUT/hir_cfg_smoke"

"$CC" $CFLAGS -I"$ROOT/include" \
    "$ROOT/src/compiler/arena.c" "$ROOT/src/compiler/hir_cfg.c" \
    "$ROOT/src/compiler/hir_ssa.c" "$ROOT/src/compiler/hir_opt.c" \
    "$ROOT/src/compiler/hir_parser.c" "$ROOT/src/compiler/hir_source.c" "$ROOT/src/common/vector.c" \
    "$ROOT/src/compiler/hir_locals.c" "$ROOT/src/compiler/hir_gvn.c" "$ROOT/src/compiler/hir_ea.c" "$ROOT/src/compiler/hir_control.c" "$ROOT/src/compiler/hir_dominance.c" "$ROOT/src/compiler/hir_class.c" "$ROOT/tests_c/hir_ssa_smoke.c" -o "$OUT/hir_ssa_smoke"
"$OUT/hir_ssa_smoke"

"$CC" $CFLAGS -I"$ROOT/include" \
    "$ROOT/src/compiler/arena.c" "$ROOT/src/compiler/hir_regalloc.c" \
    "$ROOT/tests_c/hir_regalloc_smoke.c" -o "$OUT/hir_regalloc_smoke"
"$OUT/hir_regalloc_smoke"

if [ "$#" -gt 0 ]; then
    case "${2:-}" in
        --phase5-disabled)
            python3 "$ROOT/tools/hir_verify.py" "$1"
            python3 "$ROOT/tools/hir_ssa_verify.py" "$1"
            python3 "$ROOT/tools/hir_opt_verify.py" "$1"
            python3 "$ROOT/tools/hir_ea_verify.py" "$1" --disabled
            ;;
        --phase4-disabled)
            python3 "$ROOT/tools/hir_verify.py" "$1"
            python3 "$ROOT/tools/hir_ssa_verify.py" "$1"
            python3 "$ROOT/tools/hir_opt_verify.py" "$1" --disabled
            ;;
        --disabled)
            python3 "$ROOT/tools/hir_verify.py" "$1" --disabled
            python3 "$ROOT/tools/hir_ssa_verify.py" "$1" --disabled
            ;;
        *)
            python3 "$ROOT/tools/hir_verify.py" "$@"
            python3 "$ROOT/tools/hir_ssa_verify.py" "$1"
            python3 "$ROOT/tools/hir_opt_verify.py" "$1"
            python3 "$ROOT/tools/hir_ea_verify.py" "$1"
            python3 "$ROOT/tools/hir_version_verify.py" "$1"
            ;;
    esac
fi
