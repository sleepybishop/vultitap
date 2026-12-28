#!/bin/sh
set -eu
# Each child make must see only the settings for its own test case.
unset MAKEFLAGS MFLAGS MAKEOVERRIDES CPPFLAGS CFLAGS LDFLAGS LDLIBS SANITIZE \
    CODECS CODEC_CPPFLAGS CODEC_CFLAGS CODEC_LDLIBS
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
[ -f "$scratch/build/vultitap-pattern" ]
[ -f "$scratch/build/session-switch" ]
build CODECS=0
before=$(wc -l < "$BUILD_TEST_LOG")
build CODECS=0
[ "$before" = "$(wc -l < "$BUILD_TEST_LOG")" ]
[ -f "$scratch/build/vultitap-pattern" ]
[ "$(cat "$scratch/build/vultitap-client.libs")" = '' ]
[ ! -f "$scratch/build/.sdl-config" ]
if grep -Ei 'sdl_common|sdl3' "$BUILD_TEST_LOG"; then
    echo 'Unexpected SDL dependency in the default build' >&2
    exit 1
fi

# Changing SDL flags must affect only the graphical client.
build CODECS=0 SDL_CFLAGS=-Itest-sdl SDL_LIBS=-ltest-sdl
[ "$before" = "$(wc -l < "$BUILD_TEST_LOG")" ]
build CODECS=0 SDL_CFLAGS=-Itest-sdl SDL_LIBS=-ltest-sdl client
grep -q -- '-Itest-sdl .*src/client/sdl_common.c' "$BUILD_TEST_LOG"
grep -q -- '-ltest-sdl' "$BUILD_TEST_LOG"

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
printf '%s\n' 'Build configuration regression passed.'
