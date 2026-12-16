#!/bin/sh
# Build a static musl 1.2.5 libc for BrainixKernel and link the hello program.
#
#   sh scripts/build-musl.sh
#
# Network is required unless MUSL_TARBALL points at a local
# musl-1.2.5.tar.gz. Everything is written under build/musl/ (gitignored).
set -eu

MUSL_VERSION=1.2.5
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build="$root/build/musl"
src="$build/musl-$MUSL_VERSION"
install="$build/install"
tarball="$build/musl-$MUSL_VERSION.tar.gz"

cc=clang
target=--target=aarch64-linux-musl
ar=llvm-ar
ranlib=llvm-ranlib

mkdir -p "$build"

if [ ! -d "$src" ]; then
    if [ ! -f "$tarball" ]; then
        if [ -n "${MUSL_TARBALL:-}" ]; then
            cp "$MUSL_TARBALL" "$tarball"
        else
            url="https://musl.libc.org/releases/musl-$MUSL_VERSION.tar.gz"
            echo "[musl] fetching $url"
            curl -fL --retry 3 -o "$tarball" "$url"
        fi
    fi
    tar -xzf "$tarball" -C "$build"
fi

cp "$root/third_party/musl-brainix/bits/syscall.h.in" \
   "$src/arch/aarch64/bits/syscall.h.in"

if [ ! -f "$src/config.mak" ]; then
    (cd "$src" && CC="$cc $target" ./configure \
        --target=aarch64-linux-musl --prefix="$install" \
        --syslibdir="$install/lib")
fi

# The configure step names the tools from the target triple; use the LLVM
# ones that are actually installed.
(cd "$src" && make -j"$(nproc)" CC="$cc $target" AR="$ar" RANLIB="$ranlib")
(cd "$src" && make install CC="$cc $target" AR="$ar" RANLIB="$ranlib")

"$cc" "$target" --sysroot="$install" -static -O2 -fuse-ld=lld \
    -Wl,-z,max-page-size=4096 -Wl,-T,"$root/user/linker.ld" \
    -Wl,--no-undefined \
    "$root/third_party/musl-brainix/hello.c" \
    -o "$build/hello.elf"

echo "[musl] built $build/hello.elf"
