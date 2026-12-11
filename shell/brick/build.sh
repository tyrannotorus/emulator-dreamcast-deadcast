#!/bin/sh
# Cross-build Deadcast (Flycast) for NextUI's aarch64 handhelds (tg5040: the TrimUI Brick; h700: the Anbernic H700
# ones; one binary for both) into build-brick/deadcast. Needs:
#  - the toolchain (ui/toolchain/toolchain.sh), in TG5040_ROOT or build-brick/toolchain: its glibc 2.28 runs on
#    both (the H700's is 2.35)
#  - nothing for downloads: curl (core/deps/curl, 8.24.0) and Mbed TLS (core/deps/mbedtls, 4.1.2), vendored, are
#    built here into static libraries and linked in, the same on every device
#  - the host's Vulkan headers (vulkan-headers; the sysroot's are too old) and glslangValidator
#    (glslang), which compiles the shaders to SPIR-V
#  - the submodules ui, asio, freetype, libchdr and tinygettext
# Vulkan only, to the screen through fb0 (core/rend/vulkan/panel.h); SDL2 (the device's) for the pad
# and the audio. Arguments go to ninja.
set -e
cd "$(dirname "$0")/../.."
B=build-brick/deadcast
TC=${TG5040_ROOT:-$PWD/build-brick/toolchain}
[ -d "$TC/aarch64-nextui-linux-gnu/libc" ] || { echo "brick: no toolchain (ui/toolchain/toolchain.sh)"; exit 2; }
for dep in asio freetype libchdr tinygettext; do
    [ -n "$(ls -A "core/deps/$dep" 2>/dev/null)" ] || { echo "brick: core/deps/$dep is empty (git submodule update --init core/deps/$dep)"; exit 2; }
done
mkdir -p build-brick/include
rm -rf build-brick/include/curl build-brick/include/vulkan build-brick/include/vk_video
cp -r /usr/include/vulkan /usr/include/vk_video build-brick/include/
# pkg-config sees the sysroot's packages only, never the host's
SYSROOT="$TC/aarch64-nextui-linux-gnu/libc"
export PKG_CONFIG_LIBDIR="$SYSROOT/usr/lib/pkgconfig:$SYSROOT/usr/share/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
unset PKG_CONFIG_PATH
# Release flags: no stack protector (the host's clang puts a canary check in every function with an array or an
# address-taken local); line tables only, for the profiler's samples (the shipped binary is stripped). The compiler
# optimizes with shell/brick/deadcast.prof, a sample profile of the emulator's own code on the Brick: branches laid
# out, inlined and registers allocated for the paths the samples show hot, the code meaning the same. Code changed
# since the profile was taken is optimized as without one, until the profile is taken again.
# Downloads (the Recomp Store): curl over Mbed TLS, both static, installed into $NET for the build below. HTTP and
# HTTPS only; no CA certificates (a module's SHA-256 from the store list is what is trusted: ui/src/download.h).
# Vendored files are the releases' own, trimmed to what the build reads: curl's signed tag curl-8_24_0
# (e84766b, key 27EDEAF22F3ABCEB50DB9A125CC908FDB71E12C2), Mbed TLS's mbedtls-4.1.2.tar.bz2 (SHA-256
# 392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126).
NET=$PWD/build-brick/net
DEPFLAGS="-DCMAKE_TOOLCHAIN_FILE=$PWD/ui/toolchain/tg5040.cmake -DTG5040_ROOT=$TC -DTG5040_GC_SECTIONS=ON
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$NET"
# their source paths mapped to . like the emulator's (no path of this machine in the binary)
DEPCFLAGS="-O2 -DNDEBUG -ffile-prefix-map=$PWD=."
# shellcheck disable=SC2086
cmake -S core/deps/mbedtls -B build-brick/mbedtls -G Ninja $DEPFLAGS -DCMAKE_C_FLAGS_RELEASE="$DEPCFLAGS" \
    -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF > build-brick/mbedtls.configure.log
ninja -C build-brick/mbedtls install > build-brick/mbedtls.build.log
CURL_OFF=""
for feature in ALTSVC AWS COOKIES DICT DOH FILE FTP GOPHER HSTS IMAP IPFS LDAP LDAPS MQTT NETRC POP3 RTSP SMTP \
        TELNET TFTP WEBSOCKETS KERBEROS_AUTH NEGOTIATE_AUTH; do
    CURL_OFF="$CURL_OFF -DCURL_DISABLE_$feature=ON"
done
# shellcheck disable=SC2086
cmake -S core/deps/curl -B build-brick/curl -G Ninja $DEPFLAGS -DCMAKE_C_FLAGS_RELEASE="$DEPCFLAGS" $CURL_OFF \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF \
    -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF -DBUILD_EXAMPLES=OFF \
    -DCURL_USE_PKGCONFIG=OFF -DCURL_ENABLE_SSL=ON -DCURL_USE_MBEDTLS=ON -DCURL_USE_OPENSSL=OFF \
    -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DCURL_USE_LIBSSH=OFF -DCURL_USE_GSSAPI=OFF -DUSE_NGHTTP2=OFF \
    -DUSE_LIBIDN2=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DCURL_ZLIB=OFF -DENABLE_ARES=OFF -DUSE_HTTPSRR=OFF \
    -DUSE_ECH=OFF -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none -DCURL_DISABLE_CA_SEARCH=ON \
    -DMBEDTLS_INCLUDE_DIR="$NET/include" -DMBEDTLS_LIBRARY="$NET/lib/libmbedtls.a" \
    -DMBEDX509_LIBRARY="$NET/lib/libmbedx509.a" -DMBEDCRYPTO_LIBRARY="$NET/lib/libtfpsacrypto.a" \
    > build-brick/curl.configure.log
ninja -C build-brick/curl install > build-brick/curl.build.log
PROFILE=$PWD/shell/brick/deadcast.prof
[ -f "$PROFILE" ] || { echo "brick: no sample profile $PROFILE"; exit 2; }
FLAGS="-O3 -DNDEBUG -fno-stack-protector -gline-tables-only -fdebug-info-for-profiling -fprofile-sample-use=$PROFILE"
mkdir -p "$B"
cmake -S . -B "$B" -G Ninja \
    -DCMAKE_C_FLAGS_RELEASE="$FLAGS" \
    -DCMAKE_CXX_FLAGS_RELEASE="$FLAGS" \
    -DCMAKE_TOOLCHAIN_FILE="$PWD/ui/toolchain/tg5040.cmake" \
    -DTG5040_ROOT="$TC" \
    -DTG5040_GC_SECTIONS=ON \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SKIP_RPATH=ON \
    -DDEADCAST_VULKAN_INCLUDE="$PWD/build-brick/include" \
    -DUSE_HOST_SDL=ON \
    -DSDL2_DIR="$PWD/shell/brick/cmake" \
    -Dtinycmmc_DIR="$PWD/shell/brick/cmake/tinycmmc" \
    -DUSE_HOST_LIBZIP=OFF \
    -DFT_DISABLE_PNG=ON \
    -DWITH_SYSTEM_ZSTD=OFF \
    -DUSE_BREAKPAD=OFF \
    -DUSE_PULSEAUDIO=OFF \
    -DUSE_LIBAO=OFF \
    -DUSE_OPENMP=OFF \
    -DUSE_DREAMLINK=OFF \
    -DUSE_ICE=OFF \
    -DDEADCAST_NET_PREFIX="$NET" > "$B.configure.log"
ninja -C "$B" "$@" deadcast
echo "brick: built $B/deadcast"
