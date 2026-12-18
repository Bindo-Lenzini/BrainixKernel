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

# A few aarch64 assembly files hard-code Linux's syscall numbers instead of
# using __NR_*. Brainix reuses the x86_64-style numbers for clone/exit/munmap
# and rt_sigreturn, so rewrite them to match the kernel's table. The sed
# patterns only match the stock constants, so re-running is a no-op.
sed -i 's/mov x8,#220 \/\/ SYS_clone/mov x8,#139 \/\/ SYS_clone/' \
    "$src/src/thread/aarch64/clone.s"
# vfork.s and posix_spawn's __clone path use the same hard-coded number.
sed -i 's/mov x8, 220    \/\/ SYS_clone/mov x8, 139    \/\/ SYS_clone/' \
    "$src/src/process/aarch64/vfork.s"
sed -i 's/mov x8,#93 \/\/ SYS_exit/mov x8,#1 \/\/ SYS_exit/' \
    "$src/src/thread/aarch64/clone.s" \
    "$src/src/thread/aarch64/__unmapself.s"
sed -i 's/mov x8,#215 \/\/ SYS_munmap/mov x8,#100 \/\/ SYS_munmap/' \
    "$src/src/thread/aarch64/__unmapself.s"
sed -i 's/mov x8,#139 \/\/ SYS_rt_sigreturn/mov x8,#105 \/\/ SYS_rt_sigreturn/' \
    "$src/src/signal/aarch64/restore.s"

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
