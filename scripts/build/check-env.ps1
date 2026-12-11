<#
.SYNOPSIS
    Checks (and optionally installs) everything needed to build Transmission on Windows.

.DESCRIPTION
    Verifies the local toolchain used by the Windows build:
      * Git, CMake (>= 3.25), Visual Studio with the C++ workload
      * vcpkg + the CURL/OpenSSL/zlib ports
      * Inno Setup (only needed to build the installer)
    With -Install every missing component is installed through winget (or a direct
    download when winget is unavailable), so the script also works on a machine
    that has nothing but a fresh Windows installation.

    On success it (re)generates CMakeUserPresets.json (git-ignored, machine specific)
    with the detected Visual Studio generator and the vcpkg toolchain path.

.PARAMETER Install
    Install missing components instead of only reporting them.

.PARAMETER VcpkgRoot
    Directory to hold the vcpkg checkout. Default: <repo parent>\vcpkg.

.PARAMETER Triplet
    vcpkg triplet to use. Default: x64-windows.

.PARAMETER SkipVcpkgPorts
    Do not check/install the CURL, OpenSSL and zlib ports.

.PARAMETER SkipInnoSetup
    Do not check/install Inno Setup (needed only for the installer).

.PARAMETER SkipPresets
    Do not write CMakeUserPresets.json.

.EXAMPLE
    .\check-env.ps1
    Report the current state without changing anything.

.EXAMPLE
    .\check-env.ps1 -Install
    Install everything that is missing.

.NOTES
    Requires Windows 10 1809+ / Windows Server 2019+.
#>
#Requires -Version 5.1
[CmdletBinding()]
param(
    [switch]$Install,
    [string]$VcpkgRoot,
    [string]$Triplet = 'x64-windows',
    [switch]$SkipVcpkgPorts,
    [switch]$SkipInnoSetup,
    [switch]$SkipPresets
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot '..\..')
if (-not $VcpkgRoot) {
    $VcpkgRoot = Join-Path (Split-Path -Parent $RepoRoot) 'vcpkg'
}

$script:Failed = @()
$script:Installed = @()

# ---------------------------------------------------------------- helpers ----

function Write-Section([string]$Text) {
    Write-Host ''
    Write-Host "== $Text ==" -ForegroundColor Cyan
}

function Write-Ok([string]$Text) { Write-Host "   [ok]   $Text" -ForegroundColor Green }
function Write-Missing([string]$Text) { Write-Host "   [miss] $Text" -ForegroundColor Yellow }
function Write-Note([string]$Text) { Write-Host "   [info] $Text" -ForegroundColor DarkGray }

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-CommandPath([string]$Name) {
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

function Get-ToolVersion([string]$Exe, [string]$Arguments = '--version') {
    try {
        $out = & $Exe $Arguments 2>&1 | Out-String
        return $out.Trim().Split("`n")[0].Trim()
    } catch {
        return $null
    }
}

function Refresh-Path {
    $machine = [Environment]::GetEnvironmentVariable('Path', 'Machine')
    $user = [Environment]::GetEnvironmentVariable('Path', 'User')
    $env:Path = ($machine, $user | Where-Object { $_ }) -join ';'
}

function Invoke-Winget([string]$Id, [string]$Override) {
    $winget = Get-CommandPath 'winget'
    if (-not $winget) { return $false }
    $args = @('install', '--id', $Id, '-e', '--silent',
        '--accept-source-agreements', '--accept-package-agreements', '--disable-interactivity')
    if ($Override) { $args += @('--override', $Override) }
    Write-Note "winget $($args -join ' ')"
    & $winget @args
    Refresh-Path
    return ($LASTEXITCODE -eq 0)
}

function Get-GitHubAsset([string]$Repo, [string]$Pattern) {
    $api = "https://api.github.com/repos/$Repo/releases/latest"
    $release = Invoke-RestMethod -Uri $api -Headers @{ 'User-Agent' = 'transmission-check-env' }
    foreach ($asset in $release.assets) {
        if ($asset.name -match $Pattern) { return $asset.browser_download_url }
    }
    return $null
}

function Install-Msi([string]$Url, [string]$Name) {
    $file = Join-Path $env:TEMP ([IO.Path]::GetFileName($Url))
    Write-Note "downloading $Url"
    Invoke-WebRequest -Uri $Url -OutFile $file -UseBasicParsing
    Write-Note "msiexec /i $file /qn /norestart"
    $p = Start-Process msiexec.exe -ArgumentList @('/i', "`"$file`"", '/qn', '/norestart') -Wait -PassThru
    if ($p.ExitCode -ne 0) { throw "$Name MSI install failed with exit code $($p.ExitCode)" }
}

function Install-Exe([string]$Url, [string]$Name, [string[]]$Arguments) {
    $file = Join-Path $env:TEMP ([IO.Path]::GetFileName($Url))
    Write-Note "downloading $Url"
    Invoke-WebRequest -Uri $Url -OutFile $file -UseBasicParsing
    $p = Start-Process $file -ArgumentList $Arguments -Wait -PassThru
    if ($p.ExitCode -ne 0) { throw "$Name installer failed with exit code $($p.ExitCode)" }
}

# ------------------------------------------------------------------ checks ---

Write-Host "Transmission build environment check" -ForegroundColor White
Write-Host "repository: $RepoRoot"
Write-Host "mode      : $(if ($Install) { 'check + install' } else { 'check only' })"

$os = [Environment]::OSVersion.Version
Write-Section 'Windows'
if ($os.Major -ge 10) {
    Write-Ok "Windows $os"
} else {
    Write-Missing "Windows $os is too old (10.0.17763+ required)"
    $script:Failed += 'windows'
}
if (-not (Test-Admin)) {
    Write-Note 'process is not elevated; installers and Visual Studio setup will request UAC'
}

Write-Section 'Git'
$git = Get-CommandPath 'git'
if ($git) {
    Write-Ok (Get-ToolVersion $git)
} else {
    Write-Missing 'git not found'
    if ($Install) {
        $done = Invoke-Winget 'Git.Git'
        if (-not $done) {
            $url = Get-GitHubAsset 'git-for-windows/git' '^Git-[\d.]+-64-bit\.exe$'
            if (-not $url) { throw 'cannot resolve the Git for Windows download URL' }
            Install-Exe $url 'Git' @('/VERYSILENT', '/NORESTART', '/NOCANCEL', '/SP-')
        }
        $script:Installed += 'git'
        Refresh-Path
        if (-not (Get-CommandPath 'git')) { $script:Failed += 'git' }
    } else {
        $script:Failed += 'git'
    }
}

Write-Section 'CMake'
$cmake = Get-CommandPath 'cmake'
$cmakeOk = $false
if ($cmake) {
    $versionLine = Get-ToolVersion $cmake
    if ($versionLine -match '(\d+)\.(\d+)\.(\d+)') {
        $major = [int]$Matches[1]; $minor = [int]$Matches[2]
        if ($major -gt 3 -or ($major -eq 3 -and $minor -ge 25)) {
            $cmakeOk = $true
            Write-Ok $versionLine
        } else {
            Write-Missing "CMake $versionLine is too old (3.25+ required)"
        }
    }
} else {
    Write-Missing 'cmake not found'
}
if (-not $cmakeOk) {
    if ($Install) {
        $done = Invoke-Winget 'Kitware.CMake'
        if (-not $done) {
            $url = Get-GitHubAsset 'Kitware/CMake' '^cmake-[\d.]+-windows-x86_64\.msi$'
            if (-not $url) { throw 'cannot resolve the CMake download URL' }
            Install-Msi $url 'CMake'
        }
        $script:Installed += 'cmake'
        Refresh-Path
        $cmake = Get-CommandPath 'cmake'
        if (-not $cmake) { $script:Failed += 'cmake' }
    } else {
        $script:Failed += 'cmake'
    }
}

Write-Section 'Visual Studio C++ toolchain'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = $null
$vsMajor = 0
if (Test-Path -LiteralPath $vswhere) {
    $vsPath = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
            -property installationPath 2>$null | Select-Object -First 1)
    if ($vsPath) {
        $vsVersion = (& $vswhere -latest -products * -property installationVersion 2>$null | Select-Object -First 1)
        if ($vsVersion -match '^(\d+)\.') { $vsMajor = [int]$Matches[1] }
    }
}
if ($vsPath -and $vsMajor -ge 17) {
    Write-Ok "Visual Studio $vsMajor ($vsPath)"
} else {
    Write-Missing 'Visual Studio with the "Desktop development with C++" workload not found'
    if ($Install) {
        $done = Invoke-Winget 'Microsoft.VisualStudio.2022.BuildTools' `
            '--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --quiet --wait --norestart'
        if (-not $done) {
            Write-Note 'falling back to the Visual Studio Build Tools bootstrapper'
            Install-Exe 'https://aka.ms/vs/17/release/vs_buildtools.exe' 'Visual Studio Build Tools' `
                @('--quiet', '--wait', '--norestart', '--nocache',
                '--add', 'Microsoft.VisualStudio.Workload.VCTools', '--includeRecommended')
        }
        $script:Installed += 'visual-studio'
        Start-Sleep -Seconds 5
        Refresh-Path
        if (Test-Path -LiteralPath $vswhere) {
            $vsPath = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
                    -property installationPath 2>$null | Select-Object -First 1)
            $vsVersion = (& $vswhere -latest -products * -property installationVersion 2>$null | Select-Object -First 1)
            if ($vsVersion -match '^(\d+)\.') { $vsMajor = [int]$Matches[1] }
        }
        if (-not $vsPath) { $script:Failed += 'visual-studio' }
    } else {
        $script:Failed += 'visual-studio'
    }
}

$generator = $null
switch ($vsMajor) {
    18 { $generator = 'Visual Studio 18 2026' }
    17 { $generator = 'Visual Studio 17 2022' }
    16 { $generator = 'Visual Studio 16 2019' }
}
if ($generator) { Write-Note "CMake generator: $generator" }

Write-Section 'vcpkg'
$vcpkgExe = Join-Path $VcpkgRoot 'vcpkg.exe'
$vcpkgToolchain = Join-Path $VcpkgRoot 'scripts\buildsystems\vcpkg.cmake'
if ((Test-Path -LiteralPath $vcpkgExe) -and (Test-Path -LiteralPath $vcpkgToolchain)) {
    Write-Ok "vcpkg at $VcpkgRoot"
} else {
    Write-Missing "vcpkg not found at $VcpkgRoot"
    if ($Install) {
        if (-not (Get-CommandPath 'git')) { throw 'git is required to clone vcpkg' }
        if (-not (Test-Path -LiteralPath $VcpkgRoot)) {
            & git clone --depth 1 https://github.com/microsoft/vcpkg.git $VcpkgRoot
            if ($LASTEXITCODE -ne 0) { throw 'git clone of vcpkg failed' }
        }
        & (Join-Path $VcpkgRoot 'bootstrap-vcpkg.bat')
        if ($LASTEXITCODE -ne 0) { throw 'vcpkg bootstrap-vcpkg.bat failed' }
        $script:Installed += 'vcpkg'
        if (-not (Test-Path -LiteralPath $vcpkgExe)) { $script:Failed += 'vcpkg' }
    } else {
        $script:Failed += 'vcpkg'
    }
}

if (-not $SkipVcpkgPorts) {
    Write-Section "vcpkg ports ($Triplet)"
    if (Test-Path -LiteralPath $vcpkgExe) {
        $listFile = Join-Path $env:TEMP 'vcpkg-list.txt'
        & $vcpkgExe list *> $listFile
        $vcpkgListText = (Get-Content -LiteralPath $listFile -Raw -ErrorAction SilentlyContinue)
        if ($null -eq $vcpkgListText) { $vcpkgListText = '' }
        Remove-Item -LiteralPath $listFile -Force -ErrorAction SilentlyContinue
        foreach ($port in @('curl', 'openssl', 'zlib')) {
            if ($vcpkgListText -match "(?m)^$port(:|\[)") {
                Write-Ok "$port installed"
            } else {
                Write-Missing "$port not installed"
                if ($Install) {
                    & $vcpkgExe install $port "--triplet" $Triplet
                    if ($LASTEXITCODE -ne 0) { throw "vcpkg install $port failed" }
                    $script:Installed += "vcpkg:$port"
                } else {
                    $script:Failed += "vcpkg:$port"
                }
            }
        }
        # curl needs the same feature set the project is built with here
        if ($Install -and ($script:Installed -contains 'vcpkg:curl')) {
            & $vcpkgExe install 'curl[schannel,ssl,sspi,non-http]' "--triplet" $Triplet
        }
    } else {
        Write-Note 'skipping port checks: vcpkg is not available'
    }
}

if (-not $SkipInnoSetup) {
    Write-Section 'Inno Setup (installer)'
    $iscc = Get-CommandPath 'ISCC.exe'
    if (-not $iscc) {
        foreach ($candidate in @(
                "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
                "$env:ProgramFiles\Inno Setup 6\ISCC.exe")) {
            if (Test-Path -LiteralPath $candidate) { $iscc = $candidate; break }
        }
    }
    if ($iscc) {
        Write-Ok $iscc
    } else {
        Write-Missing 'Inno Setup 6 not found (needed for dist\inno\TransmissionDaemon.iss)'
        if ($Install) {
            $done = Invoke-Winget 'JRSoftware.InnoSetup'
            if (-not $done) {
                Install-Exe 'https://jrsoftware.org/download.php/is.exe' 'Inno Setup' `
                    @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART')
            }
            $script:Installed += 'inno-setup'
        } else {
            $script:Failed += 'inno-setup'
        }
    }
}

# ---------------------------------------------------------------- presets ----

if (-not $SkipPresets) {
    Write-Section 'CMakeUserPresets.json'
    if (-not $generator -or -not (Test-Path -LiteralPath $vcpkgToolchain)) {
        Write-Missing 'cannot generate presets: Visual Studio or vcpkg toolchain is missing'
    } else {
        $toolchain = $vcpkgToolchain -replace '\\', '/'
        $presets = [ordered]@{
            version = 6
            configurePresets = @(
                [ordered]@{
                    name = 'Release'; displayName = "Visual Studio $vsMajor Release"
                    generator = $generator; binaryDir = '${sourceDir}/build/Release'
                    cacheVariables = [ordered]@{
                        CMAKE_TOOLCHAIN_FILE = $toolchain
                        CMAKE_BUILD_TYPE = 'Release'
                    }
                },
                [ordered]@{
                    name = 'Debug'; displayName = "Visual Studio $vsMajor Debug"
                    generator = $generator; binaryDir = '${sourceDir}/build/Debug'
                    cacheVariables = [ordered]@{
                        CMAKE_TOOLCHAIN_FILE = $toolchain
                        CMAKE_BUILD_TYPE = 'RelWithDebInfo'
                    }
                }
            )
            buildPresets = @(
                [ordered]@{ name = 'Debug'; configurePreset = 'Debug'; configuration = 'Debug' },
                [ordered]@{ name = 'Release'; configurePreset = 'Release'; configuration = 'Release' }
            )
        }
        $target = Join-Path $RepoRoot 'CMakeUserPresets.json'
        ($presets | ConvertTo-Json -Depth 8) | Set-Content -LiteralPath $target -Encoding UTF8
        Write-Ok "written $target"
    }
}

# ----------------------------------------------------------------- report ----

Write-Section 'Summary'
if (@($script:Installed).Count -gt 0) {
    Write-Host "installed: $(@($script:Installed) -join ', ')" -ForegroundColor Green
}
if (@($script:Failed).Count -eq 0) {
    Write-Host 'environment is ready: cmake --preset Release && cmake --build --preset Release --target transmission-daemon' -ForegroundColor Green
    exit 0
}

Write-Host "missing: $(@($script:Failed) -join ', ')" -ForegroundColor Yellow
if (-not $Install) {
    Write-Host 're-run with -Install to install the missing components' -ForegroundColor Yellow
}
exit 1



