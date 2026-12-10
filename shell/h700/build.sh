#!/bin/sh
# Cross-build malisx2 (core/deps/malisx2, with Mesa's sources at core/deps/mesa), the Vulkan driver Deadcast
# opens on NextUI's H700 handhelds (Mali-G31 on Arm's kbase kernel driver; the system's own driver is
# OpenGL ES only), into build-h700/libvulkan_malisx2.so. shell/brick/package.sh puts it in the pak.
# Built from a copy of malisx2's tracked files (build-h700/malisx2-src) with shell/h700/malisx2.patch and
# shell/h700/mali_wsi_headless.c: no GBM or libdrm (the H700's system has neither) and no display.
# Needs:
#  - the tg5040 toolchain (ui/toolchain/toolchain.sh), in TG5040_ROOT or build-brick/toolchain
#  - clang, lld, llvm-ar, rustc >= 1.85 with the aarch64-unknown-linux-gnu target (Arch: rust-aarch64-gnu),
#    bindgen (>= 0.71.1, not 0.72.0, 0.73.0 or 0.73.1) with libclang 22 (Arch: clang22; LIBCLANG22): bindgen 0.73.2
#    on libclang 23 makes glibc's size_t an opaque array in kraid's bindings and kraid does not compile),
#    meson >= 1.7, ninja, Python 3 with mako and PyYAML
#  - the submodules core/deps/malisx2 and core/deps/mesa (the commit malisx2's meson.build names)
# meson fetches the eight Rust crates kraid needs (malisx2's subprojects/*.wrap, each checked against its
# SHA-256) once, into build-h700/packagecache. Arguments go to ninja.
set -e
cd "$(dirname "$0")/../.."
TC=${TG5040_ROOT:-$PWD/build-brick/toolchain}
[ -d "$TC/aarch64-nextui-linux-gnu/libc" ] || { echo "h700: no toolchain (ui/toolchain/toolchain.sh)"; exit 2; }
[ -f core/deps/malisx2/meson.build ] || { echo "h700: core/deps/malisx2 is empty (git submodule update --init core/deps/malisx2)"; exit 2; }
[ -d core/deps/mesa/src/panfrost ] || { echo "h700: core/deps/mesa is empty (git submodule update --init core/deps/mesa)"; exit 2; }
rustc --print target-libdir --target aarch64-unknown-linux-gnu > /dev/null 2>&1 &&
    [ -d "$(rustc --print target-libdir --target aarch64-unknown-linux-gnu)" ] ||
    { echo "h700: rustc has no aarch64-unknown-linux-gnu target (Arch: rust-aarch64-gnu)"; exit 2; }
LIBCLANG22=${LIBCLANG22:-/usr/lib/llvm22/lib}
[ -f "$LIBCLANG22/libclang.so" ] || { echo "h700: no libclang 22 at $LIBCLANG22 (Arch: clang22)"; exit 2; }
export LIBCLANG_PATH="$LIBCLANG22"
O=build-h700
SRC=$O/malisx2-src
B=$O/malisx2
mkdir -p "$O/packagecache"
# the copy again when malisx2's commit, the patch or the headless file changed
STAMP="$(git -C core/deps/malisx2 rev-parse HEAD) $LIBCLANG22 $(cat shell/h700/malisx2.patch shell/h700/mali_wsi_headless.c shell/h700/nextui-aarch64.ini shell/h700/glibc-compat.h | sha256sum | cut -d' ' -f1)"
if [ "$(cat "$SRC/.deadcast-stamp" 2>/dev/null)" != "$STAMP" ]; then
    rm -rf "$SRC" "$B"
    mkdir -p "$SRC"
    git -C core/deps/malisx2 archive HEAD | tar -x -C "$SRC"
    ln -s "$PWD/core/deps/mesa" "$SRC/mesa"
    ln -s "$PWD/$O/packagecache" "$SRC/subprojects/packagecache"
    cp shell/h700/mali_wsi_headless.c "$SRC/src/vk/"
    patch -s -d "$SRC" -p1 --forward < shell/h700/malisx2.patch || { echo "h700: shell/h700/malisx2.patch does not apply to malisx2 $(git -C core/deps/malisx2 rev-parse --short HEAD)"; rm -rf "$SRC"; exit 2; }
    echo "$STAMP" > "$SRC/.deadcast-stamp"
fi
printf "[constants]\ntoolchain = '%s'\ncompat = '%s'\nroot = '%s'\n" "$TC" "$PWD/shell/h700/glibc-compat.h" "$PWD" > "$O/toolchain.ini"
if [ ! -f "$B/build.ninja" ]; then
    meson setup "$B" "$SRC" --cross-file "$O/toolchain.ini" --cross-file shell/h700/nextui-aarch64.ini \
        --buildtype=release -Db_ndebug=true -Dpoly=disabled > "$O/malisx2.configure.log" 2>&1 ||
        { tail -30 "$O/malisx2.configure.log"; echo "h700: meson setup failed ($O/malisx2.configure.log)"; exit 2; }
fi
ninja -C "$B" "$@"
llvm-strip -o "$O/libvulkan_malisx2.so" "$B/src/libvulkan_malisx2.so"
echo "h700: built $O/libvulkan_malisx2.so ($(du -h "$O/libvulkan_malisx2.so" | cut -f1))"
