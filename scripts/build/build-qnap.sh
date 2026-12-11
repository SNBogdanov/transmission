#!/usr/bin/env bash
# Cross-builds transmission-daemon for the QNAP (ARMv5) on the build host.
#
#   ./build-qnap.sh                 # verify prerequisites, configure if needed, build
#   ./build-qnap.sh --check         # only verify the cross toolchain
#
# Expected layout on the build host (created once, not by this script):
#   /root/jammy-cross            cross gcc-12 (arm-linux-gnueabi)
#   /root/qnap-sysroot           target sysroot (glibc/uclibc headers + libs)
#   /root/qnap-deps              static libcurl + OpenSSL for the target
#   /root/qnap-toolchain.cmake   CMake toolchain file
#   /root/glibc_compat.o         glibc compatibility object used by the linker flags
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BUILD_DIR="$ROOT/build-qnap"
TOOLCHAIN=${QNAP_TOOLCHAIN:-/root/qnap-toolchain.cmake}
DEPS=${QNAP_DEPS:-/root/qnap-deps}
SYSROOT=${QNAP_SYSROOT:-/root/qnap-sysroot}
CROSS=${QNAP_CROSS:-/root/jammy-cross}
COMPAT=${QNAP_COMPAT:-/root/glibc_compat.o}
JOBS=${JOBS:-1}
CHECK_ONLY=0

while [ $# -gt 0 ]; do
    case "$1" in
        --check)     CHECK_ONLY=1; shift ;;
        --build-dir) BUILD_DIR=$2; shift 2 ;;
        -h|--help)
            sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

say_section() { printf '\n== %s ==\n' "$1"; }
say_ok()      { printf '   [ok]   %s\n' "$1"; }
say_missing() { printf '   [miss] %s\n' "$1"; }
FAILED=()

check_file() { if [ -e "$1" ]; then say_ok "$1"; else say_missing "$1"; FAILED+=("$1"); fi; }
check_exec() { if [ -x "$1" ]; then say_ok "$1"; else say_missing "$1 (not executable)"; FAILED+=("$1"); fi; }

echo "Transmission QNAP (ARMv5) cross-build"
echo "repository: $ROOT"

say_section 'cross toolchain'
check_exec "$CROSS/usr/bin/arm-linux-gnueabi-gcc-12"
check_exec "$CROSS/usr/bin/arm-linux-gnueabi-g++-12"

say_section 'toolchain file and sysroot'
check_file "$TOOLCHAIN"
check_file "$SYSROOT"
check_file "$COMPAT"

say_section 'QNAP dependencies (static curl + OpenSSL)'
check_file "$DEPS/lib/libcurl.a"
check_file "$DEPS/lib/libssl.a"
check_file "$DEPS/lib/libcrypto.a"
check_file "$DEPS/include/curl/curl.h"
check_file "$DEPS/include/openssl/ssl.h"

say_section 'build tools'
if command -v cmake >/dev/null 2>&1; then say_ok "$(cmake --version | head -n1)"; else say_missing 'cmake'; FAILED+=('cmake'); fi
if command -v make >/dev/null 2>&1; then say_ok 'make'; else say_missing 'make'; FAILED+=('make'); fi

if [ ${#FAILED[@]} -gt 0 ]; then
    printf '\nmissing: %s\n' "$(IFS=', '; echo "${FAILED[*]}")"
    cat <<'EOF'

The QNAP cross toolchain is provisioned once on the build host and is not created
by this script. On a Debian/Ubuntu host the cross compiler comes from:

    apt-get install gcc-12-arm-linux-gnueabi g++-12-arm-linux-gnueabi

The target sysroot, static libcurl/OpenSSL and /root/glibc_compat.o must be copied
from an existing build host (or rebuilt for the QNAP's glibc). Point the script at
another location with QNAP_TOOLCHAIN / QNAP_DEPS / QNAP_SYSROOT / QNAP_CROSS /
QNAP_COMPAT environment variables.
EOF
    exit 1
fi

if [ "$CHECK_ONLY" -eq 1 ]; then
    echo
    echo 'cross toolchain looks complete'
    exit 0
fi

say_section 'configure'
if [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
    cmake -S "$ROOT" -B "$BUILD_DIR" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
        -DCMAKE_BUILD_TYPE=Release \
        -DOPENSSL_ROOT_DIR="$DEPS" \
        -DCURL_LIBRARY="$DEPS/lib/libcurl.a" \
        -DENABLE_QT=OFF \
        -DENABLE_GTK=OFF \
        -DENABLE_MAC=OFF \
        -DENABLE_TESTS=OFF \
        -DENABLE_CLI=OFF \
        -DENABLE_UTILS=OFF \
        -DINSTALL_WEB=ON \
        -DENABLE_NLS=OFF
else
    echo 'existing build-qnap directory, skipping configure'
fi

say_section 'build daemon'
cmake --build "$BUILD_DIR" --target transmission-daemon -j "$JOBS"

say_section 'artifacts'
ARTIFACT="$BUILD_DIR/daemon/transmission-daemon"
if [ -f "$ARTIFACT" ]; then
    printf '   %s\n' "$ARTIFACT"
    printf '     size   %s bytes\n' "$(stat -c %s "$ARTIFACT")"
    printf '     mtime  %s\n' "$(date -r "$ARTIFACT" '+%Y-%m-%d %H:%M:%S')"
    printf '     md5    %s\n' "$(md5sum "$ARTIFACT" | awk '{print $1}')"
    printf '     sha256 %s\n' "$(sha256sum "$ARTIFACT" | awk '{print $1}')"
    file "$ARTIFACT" 2>/dev/null || true
else
    printf '   [miss] %s\n' "$ARTIFACT"
    exit 1
fi

say_section 'done'
echo 'cross-build finished'

