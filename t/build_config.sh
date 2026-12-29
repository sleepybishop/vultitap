#!/bin/sh
set -eu
# Each child make must see only the settings for its own test case.
unset MAKEFLAGS MFLAGS MAKEOVERRIDES CPPFLAGS CFLAGS LDFLAGS LDLIBS SANITIZE \
    CODECS CODEC_CPPFLAGS CODEC_CFLAGS CODEC_LDLIBS \
    ZSTD ZSTD_CFLAGS ZSTD_LDLIBS
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT HUP INT TERM
cat > "$scratch/cc" <<'CC'
#!/bin/sh
printf '%s\n' "$*" >> "$BUILD_TEST_LOG"
while [ "$#" -gt 0 ]; do
    if [ "$1" = -o ]; then
        shift
        touch "$1"
        exit
    fi
    shift
done
exit 1
CC
cat > "$scratch/ar" <<'AR'
#!/bin/sh
printf '%s\n' "$*" >> "$BUILD_TEST_LOG"
touch "$2"
AR
chmod +x "$scratch/cc" "$scratch/ar"
export BUILD_TEST_LOG="$scratch/commands"
build() {
    make --no-print-directory -j4 BUILD_DIR="$scratch/build" \
        CC="$scratch/cc" AR="$scratch/ar" SDL_CFLAGS= SDL_LIBS= \
        QLINQ_LIB=/dev/null "$@" all sdk > "$scratch/output"
}
# Exercise bare make: its first target must produce the normal native build.
make --no-print-directory -j4 BUILD_DIR="$scratch/build" \
    CC="$scratch/cc" AR="$scratch/ar" CODECS=0 SDL_CFLAGS= SDL_LIBS= \
    QLINQ_LIB=/dev/null > "$scratch/output"
[ -f "$scratch/build/vultitap-test-app" ]
[ -f "$scratch/build/session-switch" ]
build CODECS=0
before=$(wc -l < "$BUILD_TEST_LOG")
build CODECS=0
[ "$before" = "$(wc -l < "$BUILD_TEST_LOG")" ]
[ -f "$scratch/build/vultitap-test-app" ]
[ "$(cat "$scratch/build/vultitap-client.libs")" = '' ]
[ ! -f "$scratch/build/.sdl-config" ]
[ ! -f "$scratch/build/.vtap-config" ]
if grep -Ei 'sdl_common|sdl3|zstd' "$BUILD_TEST_LOG"; then
    echo 'Unexpected SDL or Zstd dependency in the default build' >&2
    exit 1
fi

# Changing standalone VTAP Zstandard flags must rebuild/relink make pack.
pack_build() {
    make --no-print-directory -j4 BUILD_DIR="$scratch/build" \
        CC="$scratch/cc" AR="$scratch/ar" CODECS=0 SDL_CFLAGS= SDL_LIBS= \
        QLINQ_LIB=/dev/null "$@" pack > "$scratch/output"
}
pack_build ZSTD_CFLAGS=-Itest-vtap-1 ZSTD_LDLIBS=-ltest-vtap-1
grep -q -- '-Itest-vtap-1 .*src/vtap/pack_main.c' "$BUILD_TEST_LOG"
grep -q -- '-ltest-vtap-1' "$BUILD_TEST_LOG"
pack_before=$(wc -l < "$BUILD_TEST_LOG")
pack_build ZSTD_CFLAGS=-Itest-vtap-1 ZSTD_LDLIBS=-ltest-vtap-1
[ "$pack_before" = "$(wc -l < "$BUILD_TEST_LOG")" ]
pack_build ZSTD_CFLAGS=-Itest-vtap-2 ZSTD_LDLIBS=-ltest-vtap-1
[ "$pack_before" -lt "$(wc -l < "$BUILD_TEST_LOG")" ]
grep -q -- '-Itest-vtap-2 .*src/vtap/pack_main.c' "$BUILD_TEST_LOG"
pack_before=$(wc -l < "$BUILD_TEST_LOG")
pack_build ZSTD_CFLAGS=-Itest-vtap-2 ZSTD_LDLIBS=-ltest-vtap-2
[ "$pack_before" -lt "$(wc -l < "$BUILD_TEST_LOG")" ]
grep -q -- '-ltest-vtap-2' "$BUILD_TEST_LOG"
rm -f "$scratch/build/vultitap-pack" "$scratch/build/.vtap-config"
before=$(wc -l < "$BUILD_TEST_LOG")

# Changing SDL flags must affect only the graphical client.
build CODECS=0 SDL_CFLAGS=-Itest-sdl SDL_LIBS=-ltest-sdl
[ "$before" = "$(wc -l < "$BUILD_TEST_LOG")" ]
build CODECS=0 SDL_CFLAGS=-Itest-sdl SDL_LIBS=-ltest-sdl client
grep -q -- '-Itest-sdl .*src/client/sdl_common.c' "$BUILD_TEST_LOG"
grep -q -- '-ltest-sdl' "$BUILD_TEST_LOG"

# Switch the client SDK to compact video and back in the same build directory.
build CODECS=0 ZSTD=1 ZSTD_CFLAGS=-Itest-zstd ZSTD_LDLIBS=-ltest-zstd
grep -q -- '-Itest-zstd .*src/optional/zstd.c' "$BUILD_TEST_LOG"
[ "$(cat "$scratch/build/vultitap-client.libs")" = '-ltest-zstd' ]
build CODECS=0
[ "$(cat "$scratch/build/vultitap-client.libs")" = '' ]
grep 'rcs .*libvultitap-client.a' "$BUILD_TEST_LOG" | tail -1 | grep -q 'compact_none.o'
before=$(wc -l < "$BUILD_TEST_LOG")
build CODECS=1 CODEC_CPPFLAGS=-DVT_WITH_CODECS CODEC_CFLAGS=-Itest CODEC_LDLIBS=-ltest
[ "$before" -lt "$(wc -l < "$BUILD_TEST_LOG")" ]
[ "$(cat "$scratch/build/vultitap-client.libs")" = '-ltest' ]
before=$(wc -l < "$BUILD_TEST_LOG")
build CODECS=0
[ "$before" -lt "$(wc -l < "$BUILD_TEST_LOG")" ]
[ "$(cat "$scratch/build/vultitap-client.libs")" = '' ]
before=$(wc -l < "$BUILD_TEST_LOG")
build CODECS=0 CPPFLAGS=-DREGRESSION CFLAGS=-O0
[ "$before" -lt "$(wc -l < "$BUILD_TEST_LOG")" ]
rm "$scratch/build/vultitap-client.libs"
build CODECS=0 CPPFLAGS=-DREGRESSION CFLAGS=-O0
[ -f "$scratch/build/vultitap-client.libs" ]

# Staging must never remove a sibling or an unmanaged directory. Exercise a
# destination with spaces, a missing intermediate header, and a stale packer.
stage="$scratch/old sdk"
mkdir "$scratch/old" "$stage.tmp"
touch "$scratch/old/keep" "$stage.tmp/keep" "$scratch/libqlinq.a" "$scratch/build/vultitap-pack"
chmod +x "$scratch/build/vultitap-pack"
stage_sdk() {
    make --no-print-directory BUILD_DIR="$scratch/build" \
        CC="$scratch/cc" AR="$scratch/ar" CODECS=0 VTAP=0 \
        QLINQ_LIB="$scratch/libqlinq.a" SDK_DIR="$stage" "$@" sdk-stage
}
stage_sdk
[ -f "$scratch/old/keep" ]
[ -f "$stage.tmp/keep" ]
[ -f "$stage/include/vultitap/client/runtime.h" ]
[ ! -e "$stage/include/vultitap/client/prefs.h" ]
[ ! -e "$stage/include/vultitap/client/sdl_common.h" ]
[ ! -e "$stage/share/sdl_common.c" ]
[ -f "$stage/lib/pkgconfig/vultitap-app.pc" ]
[ -f "$stage/lib/pkgconfig/vultitap-client.pc" ]
grep -q 'prefix=\${pcfiledir}/\.\./\.\.' "$stage/lib/pkgconfig/vultitap-app.pc"
grep -q 'prefix=\${pcfiledir}/\.\./\.\.' "$stage/lib/pkgconfig/vultitap-client.pc"
if command -v pkg-config >/dev/null 2>&1; then
    PKG_CONFIG_PATH="$stage/lib/pkgconfig" pkg-config --cflags --libs vultitap-app | grep -q -- '-lvultitap-app'
    PKG_CONFIG_PATH="$stage/lib/pkgconfig" pkg-config --cflags --libs vultitap-client | grep -q -- '-lvultitap-client -lqlinq'
fi
[ ! -e "$stage/bin/vultitap-pack" ]
if stage_sdk SDK_PUBLIC_HEADERS='missing.h apps/app.h' 2>/dev/null; then exit 1; fi
[ -f "$stage/include/vultitap/client/runtime.h" ]
stage_sdk
ln -s "$stage" "$scratch/sdk-link"
if stage_sdk SDK_DIR="$scratch/sdk-link/" 2>/dev/null; then exit 1; fi
[ -L "$scratch/sdk-link" ]
[ -f "$stage/include/vultitap/client/runtime.h" ]
if stage_sdk SDK_DIR="$scratch/old" 2>/dev/null; then exit 1; fi
[ -f "$scratch/old/keep" ]
if stage_sdk SDK_DIR= 2>/dev/null; then exit 1; fi
printf '%s\n' 'Build configuration regression passed.'
