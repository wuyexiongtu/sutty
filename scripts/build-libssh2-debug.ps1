# Rebuild the frozen libssh2 Debug static library with /Z7, so its CodeView
# symbols live inside libssh2.lib instead of a missing external PDB.
#
# Upstream libssh2 src/CMakeLists.txt appends /Zi in MSVC Debug, overriding
# vcpkg's /Z7. vcpkg_copy_pdbs() only handles DLLs, so the static library's PDB
# is never installed. The overlay patch removes only /Zi.

[CmdletBinding()]
param(
    [string]$DepsRoot = $env:SUTTY_DEPS_ROOT,
    [string]$SourceArchive = '',
    [string]$CMake = '',
    [string]$InstallDir = ''
)

$ErrorActionPreference = 'Stop'

if (-not $CMake) {
    $command = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($null -eq $command) {
        throw 'cmake.exe not found; pass -CMake or add CMake to PATH.'
    }
    $CMake = $command.Source
}

if ([string]::IsNullOrWhiteSpace($DepsRoot)) {
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $defaultDepsRoot = [IO.Path]::GetFullPath((Join-Path $repoRoot '..\deps'))
    if (-not (Test-Path -LiteralPath $defaultDepsRoot -PathType Container)) {
        throw "dependency root not specified: pass -DepsRoot or set SUTTY_DEPS_ROOT; default '$defaultDepsRoot' does not exist"
    }
    $DepsRoot = $defaultDepsRoot
}

if (-not $SourceArchive) {
    $SourceArchive = Join-Path $DepsRoot 'libssh2-1.11.1.tar.gz'
}
if (-not $InstallDir) {
    $InstallDir = Join-Path $DepsRoot 'vcpkg\installed\x64-windows-static'
}
if (-not (Test-Path -LiteralPath $SourceArchive)) {
    throw "libssh2 source archive not found: $SourceArchive"
}
if (-not (Test-Path -LiteralPath $CMake)) {
    throw "CMake not found: $CMake"
}

$expectedSha512 = '616efcd7f5c1fb1046104ebce70549e4756e2a55150efa2df5bb7123051d3bf336023cedcbfe932cd7c690a0b4d1f1a93c760ea39f1dba50c2b06d0945dca958'
$actualSha512 = (Get-FileHash -LiteralPath $SourceArchive -Algorithm SHA512).Hash.ToLowerInvariant()
if ($actualSha512 -ne $expectedSha512) {
    throw "libssh2 source SHA-512 mismatch: $actualSha512"
}

$workRoot = Join-Path $DepsRoot 'libssh2-debug-build'
$src = Join-Path $workRoot 'src'
$build = Join-Path $workRoot 'build'
if (Test-Path -LiteralPath $workRoot) {
    Remove-Item -LiteralPath $workRoot -Recurse -Force
}
New-Item -ItemType Directory -Path $src -Force | Out-Null

tar -xzf $SourceArchive -C $src --strip-components=1
if ($LASTEXITCODE -ne 0) {
    throw "failed to extract libssh2 source"
}

$patch = Join-Path (Split-Path $PSScriptRoot -Parent) 'third_party\overlays\libssh2\fix-debug-pdb.diff'
git -C $src apply $patch
if ($LASTEXITCODE -ne 0) {
    throw "failed to apply $patch"
}

$zlibLib = Join-Path $InstallDir 'debug\lib\libzsd.lib'
if (-not (Test-Path -LiteralPath $zlibLib)) {
    throw "zlib Debug library not found: $zlibLib"
}

$configureArgs = @(
    '-S', $src,
    '-B', $build,
    '-G', 'Visual Studio 16 2019',
    '-A', 'x64',
    '-T', 'host=x64',
    "-DCMAKE_PREFIX_PATH=$InstallDir",
    "-DOPENSSL_ROOT_DIR=$InstallDir",
    '-DOPENSSL_USE_STATIC_LIBS=TRUE',
    "-DZLIB_INCLUDE_DIR=$(Join-Path $InstallDir 'include')",
    "-DZLIB_LIBRARY=$zlibLib",
    '-DCRYPTO_BACKEND=OpenSSL',
    '-DENABLE_ZLIB_COMPRESSION=ON',
    '-DBUILD_STATIC_LIBS=ON',
    '-DBUILD_SHARED_LIBS=OFF',
    '-DBUILD_EXAMPLES=OFF',
    '-DBUILD_TESTING=OFF',
    '-DENABLE_DEBUG_LOGGING=OFF',
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDebug',
    '-DCMAKE_C_FLAGS_DEBUG=/MTd /Z7 /Ob0 /Od /RTC1'
)

& $CMake @configureArgs
if ($LASTEXITCODE -ne 0) {
    throw "libssh2 configure failed"
}

& $CMake --build $build --config Debug --target libssh2_static -- /m
if ($LASTEXITCODE -ne 0) {
    throw "libssh2 Debug build failed"
}

$built = Join-Path $build 'src\Debug\libssh2.lib'
if (-not (Test-Path -LiteralPath $built)) {
    throw "libssh2 Debug output not found: $built"
}

$target = Join-Path $InstallDir 'debug\lib\libssh2.lib'
if (Test-Path -LiteralPath $target) {
    Copy-Item -LiteralPath $target -Destination "$target.bak-aud08" -Force
}
Copy-Item -LiteralPath $built -Destination $target -Force

$hash = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
$size = (Get-Item -LiteralPath $target).Length
Write-Host "installed $target"
Write-Host "bytes=$size sha256=$hash"
