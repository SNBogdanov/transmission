#!/usr/bin/env bash
# Builds transmission-daemon (and optionally the CLI tools) on Linux.
#
#   ./build-linux.sh                     # build with the current toolchain
#   ./build-linux.sh --install-deps      # install missing packages first
#   ./build-linux.sh --with-utils -j 8   # also build create/edit/remote/show
#
# The configuration mirrors the build used on the transmission server:
# GTK/Qt/Mac clients and tests are off, daemon + utils + web assets are on.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BUILD_DIR="$ROOT/build"
JOBS=$(nproc 2>/dev/null || echo 2)
WITH_UTILS=0
INSTALL_DEPS=0
NLS=ON

while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir)     BUILD_DIR=$2; shift 2 ;;
        --jobs|-j)       JOBS=$2; shift 2 ;;
        --with-utils)    WITH_UTILS=1; shift ;;
        --no-nls)        NLS=OFF; shift ;;
        --install-deps)  INSTALL_DEPS=1; shift ;;
        -h|--help)
            sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

say_section() { printf '\n== %s ==\n' "$1"; }

if [ "$INSTALL_DEPS" -eq 1 ]; then
    say_section 'dependencies'
    "$ROOT/scripts/build/check-env.sh" --install
fi

if ! command -v cmake >/dev/null 2>&1; then
    echo "cmake not found; run ./scripts/build/check-env.sh --install" >&2
    exit 1
fi

echo "building Transmission daemon"
echo "repository: $ROOT"
echo "build dir : $BUILD_DIR"
echo "jobs      : $JOBS"

say_section 'configure'
cmake -S "$ROOT" -B "$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_QT=OFF \
    -DENABLE_GTK=OFF \
    -DENABLE_MAC=OFF \
    -DENABLE_TESTS=OFF \
    -DENABLE_CLI=OFF \
    -DENABLE_UTILS=ON \
    -DINSTALL_WEB=ON \
    -DENABLE_NLS="$NLS"

say_section 'build daemon'
cmake --build "$BUILD_DIR" --target transmission-daemon -j "$JOBS"

if [ "$WITH_UTILS" -eq 1 ]; then
    say_section 'build CLI tools'
    for tool in transmission-create transmission-edit transmission-remote transmission-show; do
        cmake --build "$BUILD_DIR" --target "$tool" -j "$JOBS"
    done
fi

report() {
    local path=$1
    if [ -f "$path" ]; then
        printf '   %s\n' "$path"
        printf '     size   %s bytes\n' "$(stat -c %s "$path")"
        printf '     mtime  %s\n' "$(date -r "$path" '+%Y-%m-%d %H:%M:%S')"
        printf '     md5    %s\n' "$(md5sum "$path" | awk '{print $1}')"
        printf '     sha256 %s\n' "$(sha256sum "$path" | awk '{print $1}')"
    else
        printf '   [miss] %s\n' "$path"
    fi
}

say_section 'artifacts'
report "$BUILD_DIR/daemon/transmission-daemon"
if [ "$WITH_UTILS" -eq 1 ]; then
    for tool in transmission-create transmission-edit transmission-remote transmission-show; do
        report "$BUILD_DIR/utils/$tool"
    done
fi

say_section 'done'
echo 'build finished'

