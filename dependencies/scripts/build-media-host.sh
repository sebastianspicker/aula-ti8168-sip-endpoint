#!/bin/sh
# Build the pinned libsrtp, FAAD2 and SpeexDSP for the host into
# .work/build/media/prefix, for `make sipd-media-test`.
#
# Like the PJSIP host lane, this downloads only when invoked explicitly. The
# archive URLs and SHA-256 come from dependencies/dependency-lock.json and an
# archive is refused unless its digest matches. SpeexDSP's release archive has
# no generated configure script, so the sources of the resampler and the echo
# canceller are compiled directly.
set -eu

script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd -P)
root=$(CDPATH='' cd -- "$script_dir/../.." && pwd -P)
cache_dir=$root/.work/cache/dependencies
build_root=$root/.work/build/media
prefix=$build_root/prefix

fail() {
    echo "build-media-host: $*" >&2
    exit 1
}

for tool in curl tar shasum python3 cc cmake; do
    command -v "$tool" >/dev/null 2>&1 || fail "$tool is required"
done
# GNU binutils' ar writes archives that Apple's linker rejects.
ar='ar'
[ "$(uname -s)" != Darwin ] || ar=/usr/bin/ar

recipe=$(shasum -a 256 "$0" "$root/dependencies/dependency-lock.json" | awk '{print $1}' | tr '\n' ' ')
if [ -f "$build_root/recipe" ] && [ "$(cat "$build_root/recipe")" = "$recipe" ]; then
    echo "build-media-host: libraries in $prefix are up to date"
    exit 0
fi

# An interrupted build must not count as up to date later.
rm -f "$build_root/recipe"
mkdir -p "$cache_dir" "$prefix/include/speex" "$prefix/lib"
sources=$(mktemp -d "${TMPDIR:-/tmp}/aula-media.XXXXXX")
trap 'rm -rf "$sources"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

unpack() {
    pin=$(python3 -B - "$root/dependencies/dependency-lock.json" "$1" <<'EOF'
import json, sys
packages = json.load(open(sys.argv[1], encoding="utf-8"))["packages"]
entry = next(item for item in packages if item["name"] == sys.argv[2])
print(entry["version"], entry["immutable_url"], entry["archive_sha256"])
EOF
    )
    # shellcheck disable=SC2086 # three words without spaces
    set -- "$1" $pin
    archive=$cache_dir/$1-$2.tar.gz
    if [ ! -f "$archive" ]; then
        curl --fail --silent --show-error --location --output "$archive.part" "$3"
        mv -f "$archive.part" "$archive"
    fi
    actual=$(shasum -a 256 "$archive" | awk '{print $1}')
    # Drop a bad cached download so the next run fetches it again.
    [ "$actual" = "$4" ] || { rm -f "$archive"; fail "$1: archive digest $actual does not match the pinned $4"; }
    mkdir "$sources/$1"
    tar -xzf "$archive" -C "$sources/$1" --strip-components 1
}

build_with_cmake() {
    name=$1
    shift
    cmake -S "$sources/$name" -B "$sources/$name-build" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$prefix" -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_AR="$(command -v "$ar")" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "$@" >/dev/null
    cmake --build "$sources/$name-build" --parallel 4 --target install >/dev/null
}

unpack libsrtp
build_with_cmake libsrtp -DLIBSRTP_TEST_APPS=OFF
unpack FAAD2
build_with_cmake FAAD2 -DFAAD_BUILD_CLI=OFF -DFAAD_APPLY_DRC=OFF

unpack SpeexDSP
speex=$sources/SpeexDSP
cat > "$speex/include/speex/speexdsp_config_types.h" <<'EOF'
/* Written by build-media-host.sh for a POSIX host. */
#include <stdint.h>
typedef int16_t spx_int16_t;
typedef uint16_t spx_uint16_t;
typedef int32_t spx_int32_t;
typedef uint32_t spx_uint32_t;
EOF
mkdir "$speex/objects"
# Third-party code: built without the project's -Werror policy.
for unit in resample mdf fftwrap smallft; do
    cc -O2 -w -DFLOATING_POINT -DUSE_SMALLFT -DEXPORT= -I"$speex/include" \
        -c "$speex/libspeexdsp/$unit.c" -o "$speex/objects/$unit.o" || fail "compiling $unit.c failed"
done
"$ar" rcs "$prefix/lib/libspeexdsp.a" "$speex/objects/"*.o
cp "$speex/include/speex/"speex_resampler.h "$speex/include/speex/"speex_echo.h \
    "$speex/include/speex/"speexdsp_types.h "$speex/include/speex/"speexdsp_config_types.h "$prefix/include/speex/"

for file in lib/libsrtp2.a include/srtp2/srtp.h lib/libfaad.a include/neaacdec.h; do
    [ -f "$prefix/$file" ] || fail "$file was not built"
done
cat > "$build_root/aula-sipd-media.cmake" <<EOF
set(AULA_SIPD_ENABLE_SRTP ON CACHE BOOL "")
set(AULA_SIPD_SRTP_INCLUDE_DIR "$prefix/include" CACHE PATH "")
set(AULA_SIPD_SRTP_LIBRARY "$prefix/lib/libsrtp2.a" CACHE FILEPATH "")
set(AULA_SIPD_ENABLE_FAAD2 ON CACHE BOOL "")
set(AULA_SIPD_FAAD2_INCLUDE_DIR "$prefix/include" CACHE PATH "")
set(AULA_SIPD_FAAD2_LIBRARY "$prefix/lib/libfaad.a" CACHE FILEPATH "")
set(AULA_SIPD_ENABLE_SPEEXDSP ON CACHE BOOL "")
set(AULA_SIPD_SPEEXDSP_INCLUDE_DIR "$prefix/include" CACHE PATH "")
set(AULA_SIPD_SPEEXDSP_LIBRARY "$prefix/lib/libspeexdsp.a" CACHE FILEPATH "")
EOF
printf '%s\n' "$recipe" > "$build_root/recipe"
echo "build-media-host: libsrtp, FAAD2 and SpeexDSP in $prefix"
