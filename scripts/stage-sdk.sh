#!/bin/sh
# Build alongside the destination. Only a previous SDK stage may be replaced.
set -eu
dest=$1 build=$2 qlinq=$3 pack=$4
shift 4
while [ "${dest%/}" != "$dest" ]; do dest=${dest%/}; done
case "/$dest" in
    /|*/.|*/..) echo "Invalid SDK destination" >&2; exit 1 ;;
esac
case "$dest" in /*) ;; *) dest=./$dest ;; esac
marker=.vultitap-sdk
check_destination() {
    if [ -L "$dest" ] || [ -L "$dest/$marker" ] ||
       { [ -e "$dest" ] && [ ! -f "$dest/$marker" ]; }; then
        echo "Refusing to replace an unmanaged SDK destination: $dest" >&2
        exit 1
    fi
}
check_destination
parent=$(dirname "$dest")
mkdir -p "$parent"
work=$(mktemp -d "$parent/.vultitap-stage.XXXXXXXX")
stage=$work/new
cleanup() {
    if [ -d "$work/previous" ]; then
        if [ ! -e "$dest" ] && [ ! -L "$dest" ]; then
            mv "$work/previous" "$dest" || return
        else
            echo "Previous SDK preserved at $work/previous" >&2
            return
        fi
    fi
    rm -rf -- "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
mkdir -p "$stage/bin" "$stage/include/vultitap" "$stage/lib/pkgconfig" "$stage/share"
while [ "$1" != -- ]; do
    cp "$1" "$stage/include/"
    shift
done
shift
for h do
    mkdir -p "$stage/include/vultitap/$(dirname "$h")"
    cp "src/$h" "$stage/include/vultitap/$h"
done
cp "$build/libvultitap-app.a" "$build/libvultitap-client.a" \
   "$build/vultitap-client.libs" "$qlinq" "$stage/lib/"
qlinq_ldlibs=${QLINQ_LDLIBS:-"-lpthread -lrt -ldl -lm -lssl -lcrypto"}
client_extra_libs=$(tr '\n' ' ' < "$build/vultitap-client.libs" | sed 's/^ *//;s/ *$//')
client_libs="-lvultitap-client -lqlinq $qlinq_ldlibs"
if [ -n "$client_extra_libs" ]; then
    client_libs="$client_libs $client_extra_libs"
fi
cat > "$stage/lib/pkgconfig/vultitap-app.pc" <<'EOF'
prefix=${pcfiledir}/../..
exec_prefix=${prefix}
libdir=${exec_prefix}/lib
includedir=${prefix}/include

Name: vultitap-app
Description: Vultitap out-of-process application helper SDK
Version: 1
Cflags: -I${includedir}/vultitap -I${includedir}
Libs: -L${libdir} -lvultitap-app -pthread
EOF
cat > "$stage/lib/pkgconfig/vultitap-client.pc" <<EOF
prefix=\${pcfiledir}/../..
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: vultitap-client
Description: Vultitap client runtime SDK
Version: 1
Cflags: -I\${includedir}/vultitap -I\${includedir}
Libs: -L\${libdir} $client_libs
EOF
cp src/client/sdl_common.c "$stage/share/"
if [ "$pack" = 1 ]; then cp "$build/vultitap-pack" "$stage/bin/"; fi
touch "$stage/$marker"
check_destination
if [ -d "$dest" ]; then mv "$dest" "$work/previous"; fi
mv "$stage" "$dest"
trap - EXIT HUP INT TERM
rm -rf -- "$work"
printf 'Staged Vultitap SDK in %s\n' "$dest"
