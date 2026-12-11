# Build scripts

Scripts that provision a build environment and build `transmission-daemon`
(plus the CLI tools and the Windows installer) from a clean machine.

| Script | Platform | Purpose |
|---|---|---|
| `check-env.ps1` | Windows | Checks Git, CMake, Visual Studio (C++), vcpkg + ports and Inno Setup; with `-Install` installs what is missing and writes `CMakeUserPresets.json`. |
| `build-windows.ps1` | Windows | `cmake --preset` + build the daemon; optional CLI tools and installer. |
| `check-env.sh` | Linux | Checks compiler, CMake, make/pkg-config and libcurl/OpenSSL/zlib; with `--install` installs the packages (apt/dnf/apk). |
| `build-linux.sh` | Linux | Builds the daemon (and optionally the CLI tools) for the local machine. |
| `build-qnap.sh` | Linux (build host) | Verifies the ARMv5 cross toolchain and cross-builds the QNAP binary. |

## Windows, from a fresh installation

```powershell
cd C:\path\to\Transmission
.\scripts\build\check-env.ps1 -Install      # installs VS Build Tools, CMake, Git, vcpkg, Inno Setup
.\scripts\build\build-windows.ps1           # daemon only
.\scripts\build\build-windows.ps1 -WithUtils -Installer
```

`check-env.ps1 -Install` uses `winget` when it is available and falls back to
direct downloads (GitHub releases, `aka.ms` bootstrapper, jrsoftware.org) when
it is not. Visual Studio installation is large; the script reports progress and
continues with the remaining components afterwards.

Generated files:

* `CMakeUserPresets.json` — machine specific (git-ignored): the detected Visual
  Studio generator plus the absolute vcpkg toolchain path.
* `..\vcpkg` (sibling of the repository by default) — vcpkg checkout with the
  `curl`, `openssl` and `zlib` ports (`-VcpkgRoot` changes the location).

Artifacts:

```
build\Release\daemon\Release\transmission-daemon.exe
build\Release\utils\Release\transmission-{create,edit,remote,show}.exe
dist\inno\output\TransmissionDaemon-*-setup.exe
```

## Linux

```bash
./scripts/build/check-env.sh --install   # one-time, installs distro packages
./scripts/build/build-linux.sh           # daemon
./scripts/build/build-linux.sh --with-utils -j 8
```

The configuration matches the build used on the `transmission` server:
GTK/Qt/Mac clients and tests off, daemon + utils + web assets on.
Use `--no-nls` when gettext is unavailable.

Artifacts:

```
build/daemon/transmission-daemon
build/utils/transmission-{create,edit,remote,show}
```

## QNAP (ARMv5 cross-build)

Runs on a Linux build host that already has the cross toolchain:

```
/root/jammy-cross            arm-linux-gnueabi gcc-12
/root/qnap-sysroot           target sysroot
/root/qnap-deps              static libcurl + OpenSSL
/root/qnap-toolchain.cmake   CMake toolchain file
/root/glibc_compat.o         glibc compatibility object
```

```bash
./scripts/build/build-qnap.sh --check   # verify the toolchain only
./scripts/build/build-qnap.sh           # configure (once) and cross-build
```

The paths can be overridden with `QNAP_TOOLCHAIN`, `QNAP_DEPS`, `QNAP_SYSROOT`,
`QNAP_CROSS` and `QNAP_COMPAT`. The script does not create the sysroot or the
static libraries — those are provisioned once and copied between hosts.

Artifact:

```
build-qnap/daemon/transmission-daemon     (ELF 32-bit ARM, ARMv5)
```

## Notes

* The Windows build uses vcpkg for CURL/OpenSSL/zlib; everything else is
  vendored under `third-party/`.
* `CMakeUserPresets.json` is not committed: every machine generates its own,
  so the Visual Studio version and vcpkg path follow the local installation.
* `build-windows.ps1 -Installer` requires Inno Setup 6 and uses
  `dist/inno/TransmissionDaemon.iss`.
