#!/usr/bin/env bash
# Checks (and optionally installs) the packages needed to build Transmission on Linux.
#
#   ./check-env.sh            # report only
#   ./check-env.sh --install  # install what is missing (needs root/sudo)
#
# Supported package managers: apt (Debian/Ubuntu), dnf (Fedora/RHEL), apk (Alpine).
set -euo pipefail

INSTALL=0
for arg in "$@"; do
    case "$arg" in
        --install|-i) INSTALL=1 ;;
        -h|--help)
            sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

FAILED=()
OK=()

say_section() { printf '\n== %s ==\n' "$1"; }
say_ok()      { printf '   [ok]   %s\n' "$1"; }
say_missing() { printf '   [miss] %s\n' "$1"; }
say_note()    { printf '   [info] %s\n' "$1"; }

have() { command -v "$1" >/dev/null 2>&1; }

# ------------------------------------------------------------------ distro ---

detect_manager() {
    if have apt-get; then echo apt
    elif have dnf; then echo dnf
    elif have apk; then echo apk
    else echo unknown
    fi
}

MANAGER=$(detect_manager)

packages_for() {
    case "$MANAGER" in
        apt) echo "build-essential cmake make pkg-config libcurl4-openssl-dev libssl-dev zlib1g-dev gettext" ;;
        dnf) echo "gcc gcc-c++ make cmake pkgconf-pkg-config libcurl-devel openssl-devel zlib-devel gettext" ;;
        apk) echo "build-base cmake make pkgconf curl-dev openssl-dev zlib-dev gettext-dev" ;;
        *)   echo "" ;;
    esac
}

install_packages() {
    local pkgs
    pkgs=$(packages_for)
    if [ -z "$pkgs" ]; then
        echo "cannot detect a supported package manager (apt/dnf/apk)" >&2
        return 1
    fi
    local SUDO=""
    if [ "$(id -u)" -ne 0 ]; then SUDO="sudo"; fi
    case "$MANAGER" in
        apt)
            $SUDO apt-get update
            $SUDO apt-get install -y $pkgs
            ;;
        dnf)
            $SUDO dnf install -y $pkgs
            ;;
        apk)
            $SUDO apk add --no-cache $pkgs
            ;;
    esac
}

# ------------------------------------------------------------------ checks ---

echo "Transmission Linux build environment check"
echo "package manager: $MANAGER"

say_section 'C++ compiler'
if have c++; then
    say_ok "$(c++ --version | head -n1)"
else
    say_missing 'no C++ compiler (g++/clang++)'
    FAILED+=("c++")
fi

say_section 'CMake'
if have cmake; then
    CMakeVersion=$(cmake --version | head -n1)
    if cmake -E capabilities >/dev/null 2>&1; then :; fi
    Version=$(cmake --version | head -n1 | awk '{print $3}')
    Major=${Version%%.*}
    Rest=${Version#*.}
    Minor=${Rest%%.*}
    if [ "$Major" -gt 3 ] || { [ "$Major" -eq 3 ] && [ "$Minor" -ge 25 ]; }; then
        say_ok "$CMakeVersion"
    else
        say_missing "CMake $Version is too old (3.25+ required)"
        FAILED+=("cmake")
    fi
else
    say_missing 'cmake not found'
    FAILED+=("cmake")
fi

say_section 'Build tools'
for tool in make pkg-config; do
    if have "$tool"; then
        say_ok "$tool"
    else
        say_missing "$tool"
        FAILED+=("$tool")
    fi
done

say_section 'Libraries (libcurl, OpenSSL, zlib)'
check_pkg() {
    local name=$1 pc=$2
    if have pkg-config && pkg-config --exists "$pc" 2>/dev/null; then
        say_ok "$name $(pkg-config --modversion "$pc")"
    else
        say_missing "$name development files"
        FAILED+=("$name")
    fi
}
check_pkg 'libcurl' 'libcurl'
check_pkg 'OpenSSL' 'openssl'
check_pkg 'zlib' 'zlib'

say_section 'Gettext (optional, for translations)'
if have msgfmt || have xgettext; then
    say_ok 'gettext tools present'
else
    say_note 'gettext not found; build with --no-nls or -DENABLE_NLS=OFF'
fi

# ----------------------------------------------------------------- install ---

if [ ${#FAILED[@]} -gt 0 ] && [ "$INSTALL" -eq 1 ]; then
    say_section 'Installing missing packages'
    install_packages
    echo
    say_note 're-run without --install to verify'
fi

# ------------------------------------------------------------------ report ---

say_section 'Summary'
if [ ${#FAILED[@]} -eq 0 ]; then
    echo 'environment is ready: ./build-linux.sh'
    exit 0
fi

printf 'missing: %s\n' "$(IFS=', '; echo "${FAILED[*]}")"
if [ "$INSTALL" -eq 0 ]; then
    echo 're-run with --install to install the missing packages'
fi
exit 1

