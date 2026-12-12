#!/bin/sh
set -eu
INTERNAL="$PWD/build/internal"
run_jsc() {
    MODULE=$1; SCRIPT=$2; shift 2
    printf 'var moduleBytes = readFile(%s, "binary"); var report = s => print(s); var readText = p => readFile(p);\n' \
        "\"$MODULE\"" > "$INTERNAL/tmp/prelude.js"
    "$JSC" --useSharedArrayBuffer=true "$INTERNAL/tmp/prelude.js" "$SCRIPT" \
        -e 'if (!globalThis.testDone) throw new Error("check did not finish")' -- "$@"
}
# Native core: Hashlife against a naive reference, threads, GC, formats.
"$CC" -O2 -std=c11 -Wall -Wextra -Werror -isysroot "$SDK" --ld-path="$LD" \
    tests/core-check.c -o "$INTERNAL/tests/core-check"
# The megacell check takes its template from the vendored archive.
/usr/bin/unzip -p vendor/patterns/conwaylife-all.zip p1megacell.rle > "$INTERNAL/tmp/p1megacell.rle"
# The display deltas are the ones the build derived and ships.
GOL_MEGACELL="$INTERNAL/tmp/p1megacell.rle" GOL_MEGACELL_DISPLAY="$INTERNAL/megacell/megacell-display.rle" \
    "$INTERNAL/tests/core-check"
# WASM engines.
for VARIANT in simd simd-threads; do
    run_jsc "$INTERNAL/wasm/engine-$VARIANT.wasm" tests/wasm-check.js "$INTERNAL/tmp/p1megacell.rle" \
        "$INTERNAL/megacell/megacell-display.rle"
done
# JS modules: syntax, i18n completeness, no hard-coded UI strings, units.
for SOURCE in web/*.js; do
    printf 'checkModuleSyntax(readFile(%s)); var testDone = true;\n' "\"$SOURCE\"" > "$INTERNAL/tmp/syntax.js"
    "$JSC" "$INTERNAL/tmp/syntax.js" -e 'if (!globalThis.testDone) throw 0' || { echo "Syntax error in $SOURCE" >&2; exit 1; }
done
for CHECK in tests/*-check.js; do
    case "$CHECK" in tests/wasm-check.js|tests/spike-check.js) continue;; esac
    run_jsc "$INTERNAL/wasm/engine-simd.wasm" "$CHECK"
done
printf 'Checks passed.\n'
