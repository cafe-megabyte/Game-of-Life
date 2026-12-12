#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd -P)
cd "$ROOT"
TARGET=${1:-all}
case "$TARGET" in all|web|check|serve|clean|rebuild-toolchain|inspect|bench|spike) ;; *) echo "Unknown build target: $TARGET" >&2; exit 2;; esac
INTERNAL="$ROOT/build/internal"
LOCK="$INTERNAL/build.lock"
CLEAN_ACL='group:everyone deny add_file,add_subdirectory'
seal_tree() {
    [ -d "$1" ] && [ ! -L "$1" ] || return 0
    # Seal before listing children: no new entries can appear behind the
    # traversal. Deleting existing entries is still allowed.
    /bin/chmod +a# 0 "$CLEAN_ACL" "$1" || return 1
    printf '%s\0' "$1" >&4 || { /bin/chmod -a# 0 "$1"; return 1; }
    for SEAL_CHILD in "$1/"* "$1/".[!.]* "$1/"..?*; do
        seal_tree "$SEAL_CHILD" || return 1
    done
}
unseal_tree() {
    [ -d "$1" ] && [ ! -L "$1" ] || return 0
    /usr/bin/xargs -0 /bin/sh -c '
        for SEALED_DIR do
            [ -d "$SEALED_DIR" ] && [ ! -L "$SEALED_DIR" ] || continue
            /bin/chmod -h -a# 0 "$SEALED_DIR" || exit 1
        done
    ' sh <&3
}
remove_tree() (
    # Finder may recreate .DS_Store while rm traverses an open directory.
    # Deny creation temporarily, then delete once. Change directories only;
    # symlink targets and hard-linked files must keep their permissions.
    trap 'exit 130' INT TERM HUP
    if [ -d "$1" ] && [ ! -L "$1" ]; then
        # Track only directories successfully sealed. Keep an unlinked journal
        # open outside the target, including when deleting the lock itself.
        JOURNAL=$(/usr/bin/mktemp "$LOCK/.clean.XXXXXX")
        trap '/bin/rm -f "$JOURNAL"' EXIT
        exec 3< "$JOURNAL" 4> "$JOURNAL"
        /bin/unlink "$JOURNAL"
        # Remove exactly the entry inserted at index 0, even if an identical
        # rule already existed. Skip directories already deleted.
        trap 'unseal_tree "$1"' EXIT
        seal_tree "$1" || exit 1
    fi
    /bin/rm -rf "$1"
)
release_lock() {
    remove_tree "$LOCK"
    if [ "$TARGET" = clean ]; then
        # Only remove empty parents after unlocking. A new build or Finder can
        # already be using them; never recursively delete them at this point.
        /bin/rmdir "$INTERNAL" 2>/dev/null || :
        /bin/rmdir "$ROOT/build" 2>/dev/null || :
    fi
}
if [ "${GOL_BUILD_INNER:-}" != 1 ]; then
    case "$ROOT" in *'"'*|*'\'*) echo 'Unsupported quotation character in project path' >&2; exit 2;; esac
    mkdir -p "$INTERNAL"
    if ! mkdir "$LOCK" 2>/dev/null; then
        if [ -f "$LOCK/pid" ]; then
            OWNER=$(cat "$LOCK/pid")
            if ! kill -0 "$OWNER" 2>/dev/null; then
                echo "Interrupted build lock ($OWNER). Remove build/internal/build.lock after verifying no build is running." >&2; exit 1
            fi
        fi
        echo 'Another build is running. Retry after it finishes; clean never interrupts it.' >&2
        exit 1
    fi
    echo $$ > "$LOCK/pid"
    trap 'release_lock' EXIT
    trap 'exit 130' INT TERM HUP
    # Acquire the lock before creating temporary files or replacing the profile.
    mkdir -p "$INTERNAL/tmp" "$INTERNAL/cache" "$INTERNAL/logs"
    cat > "$INTERNAL/build.sb" <<PROFILE
(version 1)
(allow default)
(deny network*)
(deny file-read* (subpath "/opt/homebrew") (subpath "/usr/local"))
(deny file-write*)
(allow file-write* (subpath "$ROOT/build") (literal "/dev/null"))
PROFILE
    /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin TMPDIR="$INTERNAL/tmp" \
        CLANG_MODULE_CACHE_PATH="$INTERNAL/cache/modules" GOL_BUILD_INNER=1 \
        GOL_DEVELOPER_DIR="${DEVELOPER_DIR:-}" \
        /usr/bin/sandbox-exec -f "$INTERNAL/build.sb" /bin/sh "$0" "$TARGET"
    if [ "$TARGET" = serve ]; then
        release_lock; trap - EXIT INT TERM HUP
        exec "$INTERNAL/host-tools/server" "$ROOT/build" 8080
    fi
    exit 0
fi
if [ "$TARGET" = clean ]; then
    # Keep the lock's directory alive until all generated contents are gone.
    for CLEAN_PARENT in "$ROOT/build" "$INTERNAL"; do
        for CLEAN_PATH in "$CLEAN_PARENT/"* "$CLEAN_PARENT/".[!.]* "$CLEAN_PARENT/"..?*; do
            [ "$CLEAN_PATH" != "$INTERNAL" ] && [ "$CLEAN_PATH" != "$LOCK" ] || continue
            remove_tree "$CLEAN_PATH"
        done
    done
    exit 0
fi
if [ "$TARGET" = rebuild-toolchain ]; then rm -rf "$INTERNAL/toolchain"; TARGET=web; fi
DEVELOPER=${GOL_DEVELOPER_DIR:-$(/usr/bin/xcode-select -p)}
if [ -x "$DEVELOPER/usr/bin/clang" ]; then
    CC="$DEVELOPER/usr/bin/clang"; LD="$DEVELOPER/usr/bin/ld"; SDK="$DEVELOPER/SDKs/MacOSX.sdk"
else
    CC="$DEVELOPER/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang"
    LD="$DEVELOPER/Toolchains/XcodeDefault.xctoolchain/usr/bin/ld"
    SDK="$DEVELOPER/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk"
fi
[ -x "$CC" ] && [ -x "$LD" ] && [ -d "$SDK" ] || { echo 'Install/select the Apple Command Line Tools first.' >&2; exit 1; }
# The system JavaScriptCore shell runs the JS checks (SharedArrayBuffer,
# module syntax checks). It ships with macOS; nothing is downloaded.
JSC=/System/Library/Frameworks/JavaScriptCore.framework/Versions/A/Helpers/jsc
[ -x "$JSC" ] || { echo 'The JavaScriptCore shell (jsc) is missing from this macOS installation.' >&2; exit 1; }
SDKROOT=$SDK
export CC SDK LD SDKROOT JSC
mkdir -p "$INTERNAL/state" "$INTERNAL/host-tools" "$INTERNAL/tests"
DESCRIPTOR="$INTERNAL/tmp/compiler-state"
{ "$CC" --version; printf '%s\n' "$CC" "$SDK"; /usr/bin/stat -f '%z %m' "$CC"; cat "$SDK/SDKSettings.json"; } > "$DESCRIPTOR"
snapshot() {
    SNAP="$INTERNAL/tmp/$1-inputs"
    rm -rf "$SNAP"; mkdir -p "$SNAP"
    cp "$DESCRIPTOR" "$SNAP/compiler"
    cp build-support/scripts/build.sh "$SNAP/recipe"
    shift
    for INPUT in "$@"; do
        mkdir -p "$SNAP/$(dirname "$INPUT")"
        cp -R "$INPUT" "$SNAP/$INPUT"
    done
}
unchanged() { [ -d "$INTERNAL/state/$1" ] && /usr/bin/diff -qr "$SNAP" "$INTERNAL/state/$1" >/dev/null; }
remember() { rm -rf "$INTERNAL/state/$1"; mv "$SNAP" "$INTERNAL/state/$1"; }
host_tool() {
    NAME=$1; shift
    snapshot "host-$NAME" "build-support/tools/$NAME.m"
    if [ ! -x "$INTERNAL/host-tools/$NAME" ] || ! unchanged "host-$NAME"; then
        "$CC" -O2 -fobjc-arc -isysroot "$SDK" --ld-path="$LD" "build-support/tools/$NAME.m" "$@" -o "$INTERNAL/tmp/$NAME"
        mv "$INTERNAL/tmp/$NAME" "$INTERNAL/host-tools/$NAME"
        remember "host-$NAME"
    fi
}
build_linker() {
    ARCHIVE=; COUNT=0
    for FILE in vendor/toolchain/xcc/* vendor/toolchain/xcc/.[!.]*; do
        [ -f "$FILE" ] || continue
        [ "$(basename "$FILE")" != .DS_Store ] || continue
        ARCHIVE=$FILE; COUNT=$((COUNT + 1))
    done
    [ "$COUNT" = 1 ] || { echo 'vendor/toolchain/xcc must contain exactly one original source archive.' >&2; exit 1; }
    snapshot linker build-support/patches/xcc-host-only.patch
    cp "$ARCHIVE" "$SNAP/archive"
    LINKER="$INTERNAL/toolchain/xcc/source/wcc"
    if [ -x "$LINKER" ] && unchanged linker; then return; fi
    echo 'Building the small WASM linker from its original source archive…'
    rm -rf "$INTERNAL/toolchain/xcc"
    mkdir -p "$INTERNAL/toolchain/xcc/unpack"
    /usr/bin/tar -xf "$ARCHIVE" -C "$INTERNAL/toolchain/xcc/unpack"
    set -- "$INTERNAL/toolchain/xcc/unpack/"*
    [ "$#" = 1 ] && [ -d "$1" ] || { echo 'Expected one upstream source root in archive.' >&2; exit 1; }
    mv "$1" "$INTERNAL/toolchain/xcc/source"
    (cd "$INTERNAL/toolchain/xcc/source" && /usr/bin/patch -p1 < "$ROOT/build-support/patches/xcc-host-only.patch" && \
        /usr/bin/make CC="\"$CC\"" OPTIMIZE=-O2 LDFLAGS="--ld-path=\"$LD\"" wcc) > "$INTERNAL/logs/xcc.log" 2>&1 || { cat "$INTERNAL/logs/xcc.log" >&2; exit 1; }
    remember linker
}
# Compiles one WASM variant of a single translation unit.
#   wasm_variant SOURCE OUTPUT VARIANT   (VARIANT: simd | simd-threads)
wasm_variant() {
    SOURCE=$1; OUTPUT=$2; VARIANT=$3
    set -- -msimd128
    if [ "$VARIANT" = simd-threads ]; then set -- "$@" -matomics -mbulk-memory; fi
    OBJECT="$INTERNAL/wasm/objects/$(basename "$OUTPUT" .wasm).o"
    # -O3 in one translation unit: whole-core inlining without LTO, which the
    # small XCC object linker does not consume.
    "$CC" --target=wasm32-unknown-unknown -ffreestanding -fno-builtin -O3 \
        -std=c11 -Wall -Wextra -Werror "$@" -c "$SOURCE" -o "$OBJECT"
    "$CC" --target=wasm32-unknown-unknown -ffreestanding -fno-builtin -O3 \
        -std=c11 "$@" -S "$SOURCE" -o "$INTERNAL/wasm/$(basename "$OUTPUT" .wasm).s"
    # Exported names: every EXPORT(name) in the unit and the core it includes.
    EXPORT_SOURCES=$SOURCE
    case "$SOURCE" in web/native/*) EXPORT_SOURCES="$SOURCE core/*.c";; esac
    EXPORTS=$(/usr/bin/sed -n 's/^[^#]*EXPORT(\([a-z_0-9]*\)).*/\1/p' $EXPORT_SOURCES | /usr/bin/sort -u)
    set --
    for NAME in $EXPORTS; do set -- "$@" -e "$NAME"; done
    if [ "$VARIANT" = simd-threads ]; then
        "$LINKER" -nostdlib --entry-point= --stack-size=65536 "$@" -o "$OUTPUT.unshared" "$OBJECT"
        "$INTERNAL/host-tools/wasm-threads" "$OUTPUT.unshared" "$OUTPUT"
        rm -f "$OUTPUT.unshared"
    else
        "$LINKER" -nostdlib --entry-point= --stack-size=65536 "$@" -o "$OUTPUT" "$OBJECT"
    fi
}
run_jsc() {
    # run_jsc MODULE.wasm SCRIPT [ARGS...]: prelude gives moduleBytes, report
    # and readText; the script must set testDone = true.
    MODULE=$1; SCRIPT=$2; shift 2
    printf 'var moduleBytes = readFile(%s, "binary"); var report = s => print(s); var readText = p => readFile(p);\n' \
        "\"$MODULE\"" > "$INTERNAL/tmp/prelude.js"
    "$JSC" --useSharedArrayBuffer=true "$INTERNAL/tmp/prelude.js" "$SCRIPT" \
        -e 'if (!globalThis.testDone) throw new Error("check did not finish")' -- "$@"
}
WEB_SOURCES='web/*.js web/*.css web/*.html web/native/*.c core/*.c core/*.h'
# Pattern catalog and lexicon (plan 8): packed from the vendored archives;
# every pattern goes through the native engine core.
build_catalog() {
    snapshot catalog build-support/tools/catalog-pack.m build-support/tools/catalog-core.c core \
        vendor/patterns vendor/lifewiki
    CATALOG="$INTERNAL/catalog/out"
    if [ -f "$CATALOG/catalog.json" ] && unchanged catalog; then return; fi
    echo 'Packing the pattern catalog and the lexicon…'
    mkdir -p "$INTERNAL/catalog"
    "$CC" -O2 -fobjc-arc -Wall -Werror -Icore -isysroot "$SDK" --ld-path="$LD" build-support/tools/catalog-pack.m \
        build-support/tools/catalog-core.c -framework Foundation -lz -o "$INTERNAL/tmp/catalog-pack"
    mv "$INTERNAL/tmp/catalog-pack" "$INTERNAL/host-tools/catalog-pack"
    "$INTERNAL/host-tools/catalog-pack" vendor/patterns/conwaylife-all.zip vendor/lifewiki \
        "$INTERNAL/catalog/work" "$CATALOG" "$INTERNAL/logs/catalog-report.txt"
    rm -rf "$INTERNAL/catalog/work"
    remember catalog
}
# The megacell display deltas (plan 7): derived from the template by the
# native engine core, which runs one megatick (build-support/tools/megacell-display.c).
build_megacell_display() {
    snapshot megacell-display build-support/tools/megacell-display.c core vendor/patterns/conwaylife-all.zip
    MEGACELL_DISPLAY="$INTERNAL/megacell/megacell-display.rle"
    if [ -f "$MEGACELL_DISPLAY" ] && unchanged megacell-display; then return; fi
    echo 'Deriving the megacell display…'
    mkdir -p "$INTERNAL/megacell"
    "$CC" -O2 -std=c11 -Wall -Wextra -Werror -isysroot "$SDK" --ld-path="$LD" build-support/tools/megacell-display.c \
        -o "$INTERNAL/tmp/megacell-display"
    /usr/bin/unzip -p vendor/patterns/conwaylife-all.zip p1megacell.rle > "$INTERNAL/tmp/p1megacell.rle"
    "$INTERNAL/tmp/megacell-display" "$INTERNAL/tmp/p1megacell.rle" "$INTERNAL/tmp/megacell-display.rle"
    mv "$INTERNAL/tmp/megacell-display.rle" "$MEGACELL_DISPLAY"
    remember megacell-display
}
build_web() {
    build_linker
    build_catalog
    build_megacell_display
    host_tool package-check -framework Foundation -framework CoreGraphics -framework ImageIO
    host_tool site-assets -framework Foundation -framework CoreGraphics -framework ImageIO
    host_tool wasm-threads -framework Foundation
    snapshot web core web assets build-support/htaccess build-support/patches/xcc-host-only.patch \
        build-support/tools/package-check.m build-support/tools/site-assets.m build-support/tools/wasm-threads.m \
        tests/wasm-smoke.js vendor/SOURCE_ARCHIVES.md vendor/lifewiki/GFDL-1.2.txt vendor/patterns
    cp "$INTERNAL/state/linker/archive" "$SNAP/linker-archive"
    cp "$INTERNAL/catalog/out/catalog.json" "$SNAP/catalog.json"
    cp "$MEGACELL_DISPLAY" "$SNAP/megacell-display.rle"
    if [ ! -d build/web ] && [ -d "$INTERNAL/web/previous" ]; then mv "$INTERNAL/web/previous" build/web; fi
    if [ -f build/web/index.html ] && unchanged web && "$INTERNAL/host-tools/package-check" build/web; then echo 'Web app is current.'; return; fi
    WEB_SNAP=$SNAP
    echo 'Building the SIMD and SIMD+threads WASM engines and the offline website…'
    mkdir -p "$INTERNAL/wasm/objects"
    wasm_variant web/native/wasm-adapter.c "$INTERNAL/wasm/engine-simd.wasm" simd
    wasm_variant web/native/wasm-adapter.c "$INTERNAL/wasm/engine-simd-threads.wasm" simd-threads
    run_jsc "$INTERNAL/wasm/engine-simd.wasm" tests/wasm-smoke.js
    run_jsc "$INTERNAL/wasm/engine-simd-threads.wasm" tests/wasm-smoke.js
    RELEASE=$(/usr/bin/uuidgen | tr '[:upper:]' '[:lower:]')
    STAGE="$INTERNAL/web/staging"
    rm -rf "$STAGE"; mkdir -p "$STAGE/releases/$RELEASE"
    # Older releases stay for clients that have not swapped yet: the newest
    # two previous ones (each client caches its own release offline anyway).
    if [ -d build/web/releases ]; then
        for OLD in $(ls -t build/web/releases | head -n 2); do cp -R "build/web/releases/$OLD" "$STAGE/releases/"; done
    fi
    for FILE in web/*.js web/*.css; do
        [ -f "$FILE" ] || continue
        [ "$(basename "$FILE")" != service-worker.js ] || continue
        cp "$FILE" "$STAGE/releases/$RELEASE/"
    done
    cp "$INTERNAL/wasm/"*.wasm "$STAGE/releases/$RELEASE/"
    cp "$INTERNAL/toolchain/xcc/source/LICENSE" "$STAGE/releases/$RELEASE/XCC-LICENSE.txt"
    cp LICENSE "$STAGE/releases/$RELEASE/LICENSE.txt"
    cp vendor/lifewiki/GFDL-1.2.txt "$STAGE/releases/$RELEASE/GFDL-1.2.txt"
    # The megacell template (plan 7) ships with the release, so megacells work offline.
    /usr/bin/unzip -p vendor/patterns/conwaylife-all.zip p1megacell.rle > "$STAGE/releases/$RELEASE/megacell.rle"
    cp "$MEGACELL_DISPLAY" "$STAGE/releases/$RELEASE/megacell-display.rle"
    # The catalog is not part of the release: the app downloads it after it is
    # offline-ready (plan 8). catalog/<id>/ is immutable; catalog.json points to it.
    CATALOG_ID=$(/usr/bin/sed -n 's/.*"id":"\([0-9a-f]*\)".*/\1/p' "$INTERNAL/catalog/out/catalog.json")
    [ -n "$CATALOG_ID" ] || { echo 'Catalog manifest without id.' >&2; exit 1; }
    mkdir -p "$STAGE/catalog/$CATALOG_ID"
    cp "$INTERNAL/catalog/out/"*.bin "$STAGE/catalog/$CATALOG_ID/"
    cp "$INTERNAL/catalog/out/catalog.json" "$STAGE/catalog/catalog.json"
    printf '%s\n' "$RELEASE" > "$STAGE/release.txt"
    "$INTERNAL/host-tools/site-assets" assets/icon.png "$STAGE" "$RELEASE" web/index.html
    # The service worker requires every file of the release (plan 5.3).
    REQUIRED='['; SEP=
    for FILE in "$STAGE/releases/$RELEASE/"*; do
        REQUIRED="$REQUIRED$SEP'$(basename "$FILE")'"; SEP=', '
    done
    REQUIRED="$REQUIRED]"
    /usr/bin/sed -e "s/__RELEASE__/$RELEASE/g" -e "s|__REQUIRED__|$REQUIRED|" web/service-worker.js > "$STAGE/service-worker.js"
    cp build-support/htaccess "$STAGE/.htaccess"
    INVENTORY="$STAGE/releases/$RELEASE/offline-resources.json"
    printf '{"release":"%s","resources":[\n' "$RELEASE" > "$INVENTORY"
    FIRST=1
    for FILE in "$STAGE/releases/$RELEASE/"*; do
        [ "$FILE" != "$INVENTORY" ] || continue
        REL=${FILE#"$STAGE/"}; SIZE=$(/usr/bin/stat -f '%z' "$FILE")
        [ "$FIRST" = 1 ] || printf ',\n' >> "$INVENTORY"
        FIRST=0; printf ' {"path":"%s","size":%s}' "$REL" "$SIZE" >> "$INVENTORY"
    done
    printf '\n]}\n' >> "$INVENTORY"
    "$INTERNAL/host-tools/package-check" "$STAGE"
    PREVIOUS="$INTERNAL/web/previous"
    rm -rf "$PREVIOUS"
    if [ -d build/web ]; then mv build/web "$PREVIOUS"; fi
    if ! mv "$STAGE" build/web; then [ ! -d "$PREVIOUS" ] || mv "$PREVIOUS" build/web; exit 1; fi
    rm -rf "$PREVIOUS"
    SNAP=$WEB_SNAP; remember web
}
# Milestone 0 thread spike: a standalone site (also for the IONOS header test).
build_spike() {
    build_linker
    host_tool wasm-threads -framework Foundation
    mkdir -p "$INTERNAL/wasm/objects"
    rm -rf build/spike; mkdir -p build/spike
    wasm_variant tests/spike/spike.c build/spike/spike-threads.wasm simd-threads
    run_jsc build/spike/spike-threads.wasm tests/spike-check.js
    cp tests/spike/index.html tests/spike/spike-worker.js build/spike/
    cp build-support/htaccess build/spike/.htaccess
    echo 'Thread spike: build/spike/ (make serve, then http://localhost:8080/spike/)'
}
case "$TARGET" in
    all|web|check|serve|inspect|bench) build_web;;
    spike) build_spike;;
esac
if [ "$TARGET" = serve ]; then host_tool server -framework Foundation; build_spike; fi
if [ "$TARGET" = check ]; then
    host_tool server -framework Foundation
    build_spike
    /bin/sh build-support/scripts/check.sh
fi
if [ "$TARGET" = bench ]; then
    "$CC" -O3 -std=c11 -Wall -Wextra -Werror -isysroot "$SDK" --ld-path="$LD" tests/core-check.c -o "$INTERNAL/tests/core-bench"
    "$INTERNAL/tests/core-bench" --bench
    run_jsc "$INTERNAL/wasm/engine-simd.wasm" tests/wasm-bench.js
fi
if [ "$TARGET" = inspect ]; then
    printf 'Compiler assembly: build/internal/wasm/engine-{simd,simd-threads}.s\n'
    printf 'SIMD instructions in the kernel module: '
    /usr/bin/grep -c 'i32x4\.\|v128\.' "$INTERNAL/wasm/engine-simd.s"
    printf 'Atomic instructions in the threaded module: '
    /usr/bin/grep -c 'atomic' "$INTERNAL/wasm/engine-simd-threads.s"
fi
