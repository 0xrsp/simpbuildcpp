#!/bin/sh
# Builds simpbuild on Linux or macOS from nothing but clang, for when there is no simpbuild yet (Windows: see README.md).
#   tools/bootstrap.sh            compile everything in one go into build/bootstrap/simpbuild, then let that build the
#                                 release simpbuild from simpbuild.sb: build/sb-release/simpbuild
#   tools/bootstrap.sh --check    then also build it once more with itself, without the cache: both must be identical
# CXX: the compiler of the first step (default: clang++).
set -eu
cd "$(dirname "$0")/.."

CXX=${CXX:-clang++}
OUT=build/bootstrap
ZC=third_party/libzcomms
check=
case "${1:-}" in
    '') ;;
    --check) check=1 ;;
    *) sed -n '2,7s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac

if [ ! -f $ZC/include/zc/str.h ]; then
    echo "bootstrap: $ZC is empty: git submodule update --init" >&2
    exit 1
fi
if ! command -v "$CXX" >/dev/null; then
    echo "bootstrap: no $CXX on PATH" >&2
    exit 1
fi

flags="-std=c++20 -O1 -fno-exceptions -fno-rtti -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter"
if [ "$(uname -m)" = x86_64 ]; then flags="$flags -march=x86-64-v2"; fi

jobs=$(nproc 2>/dev/null || sysctl -n hw.ncpu)            # Linux, macOS
# One compiler per CPU; every source has its own folder on the include path, as in simpbuild.sb's libraries.
rm -rf $OUT
mkdir -p $OUT/obj
export CXX OUT ZC flags
echo "bootstrap: compiling with $CXX"
printf '%s\n' src/*/*.cpp $ZC/src/core/*.cpp $ZC/src/text/*.cpp $ZC/src/fs/*.cpp $ZC/src/os/*.cpp |
    xargs -P "$jobs" -n 1 sh -c \
        '"$CXX" $flags -Isrc -Ithird_party/zstd -I$ZC/include -I"${1%/*}" -c "$1" -o "$OUT/obj/$(echo "$1" | tr / _).o"' sh
"$CXX" -x c -O1 -w -DZSTD_DISABLE_ASM -c third_party/zstd/zstd.c -o $OUT/obj/zstd.o
"$CXX" $OUT/obj/*.o -o $OUT/simpbuild -lpthread -ldl

# From here on simpbuild.sb says how. (Run from its own copy: a build replaces build/sb-release/simpbuild.)
$OUT/simpbuild build -c release simpbuild
if [ -n "$check" ]; then
    cp build/sb-release/simpbuild $OUT/simpbuild-1
    $OUT/simpbuild-1 build -c release --clean
    $OUT/simpbuild-1 build -c release --no-cache simpbuild
    if ! cmp $OUT/simpbuild-1 build/sb-release/simpbuild; then
        echo "bootstrap: simpbuild built by itself differs" >&2
        exit 1
    fi
    echo "bootstrap: built itself twice, identical"
fi
echo "bootstrap: build/sb-release/simpbuild"
