param(
    [string]$DepsRoot = $env:SUTTY_DEPS_ROOT,
    [switch]$SourceOnly
)

$ErrorActionPreference = "Stop"

$manifestPath = Join-Path $PSScriptRoot "versions.json"
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
$failures = @()

if ($SourceOnly) {
    # CI rebuilds the vcpkg products from source; MSVC static libraries are
    # not byte-deterministic, so only the vendored source archive and the
    # vcpkg baseline pin are verified. The frozen local tree keeps using the
    # installed-product hash check below.
    Write-Host "deps check mode=source-only"

    $configPath = Join-Path $PSScriptRoot "vcpkg-configuration.json"
    if (-not (Test-Path -LiteralPath $configPath)) {
        $failures += "vcpkg: missing $configPath"
    } else {
        $config = Get-Content -LiteralPath $configPath -Raw | ConvertFrom-Json
        $registry = $config.'default-registry'
        if ($null -eq $registry -or $registry.kind -ne "builtin") {
            $failures += "vcpkg: default-registry must be builtin"
        }
        if ($registry.baseline -notmatch "^[0-9a-f]{40}$") {
            $failures += "vcpkg: invalid baseline pin '$($registry.baseline)'"
        } else {
            Write-Host "ok vcpkg-baseline $($registry.baseline)"
        }
        foreach ($overlay in $config.'overlay-ports') {
            $overlayPath = Join-Path $PSScriptRoot $overlay
            if (-not (Test-Path -LiteralPath $overlayPath)) {
                $failures += "vcpkg: missing overlay $overlayPath"
            }
        }
    }

    $vcpkgManifestPath = Join-Path $PSScriptRoot "vcpkg.json"
    if (-not (Test-Path -LiteralPath $vcpkgManifestPath)) {
        $failures += "vcpkg: missing $vcpkgManifestPath"
    }
} else {
    if ([string]::IsNullOrWhiteSpace($DepsRoot)) {
        $repoRoot = Split-Path -Parent $PSScriptRoot
        $defaultDepsRoot = [IO.Path]::GetFullPath((Join-Path $repoRoot '..\deps'))
        if (-not (Test-Path -LiteralPath $defaultDepsRoot -PathType Container)) {
            throw "dependency root not specified: pass -DepsRoot or set SUTTY_DEPS_ROOT; default '$defaultDepsRoot' does not exist"
        }
        $DepsRoot = $defaultDepsRoot
    }

    $installed = Join-Path $DepsRoot ("vcpkg\installed\" + $manifest.triplet)

    Write-Host "deps_root=$DepsRoot"
    Write-Host "installed=$installed"

    if (-not (Test-Path -LiteralPath $installed)) {
        throw "vcpkg installed tree not found: $installed"
    }

    foreach ($entry in $manifest.runtime) {
        $path = Join-Path $installed $entry.file
        if (-not (Test-Path -LiteralPath $path)) {
            $failures += "$($entry.name): missing $path"
            continue
        }

        $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToUpperInvariant()
        $expected = $entry.sha256.ToUpperInvariant()
        if ($actual -ne $expected) {
            $failures += "$($entry.name): hash mismatch $actual != $expected"
        } else {
            Write-Host "ok $($entry.name) $($entry.version) $actual"
        }
    }

    $header = Join-Path $installed "include\libssh2.h"
    if (-not (Test-Path -LiteralPath $header)) {
        $failures += "libssh2: missing $header"
    }
}

$sourcePath = Join-Path $PSScriptRoot $manifest.source.file
if (-not (Test-Path -LiteralPath $sourcePath)) {
    $failures += "libvterm: missing $sourcePath"
} else {
    $actual = (Get-FileHash -LiteralPath $sourcePath -Algorithm SHA256).Hash.ToUpperInvariant()
    $expected = $manifest.source.sha256.ToUpperInvariant()
    if ($actual -ne $expected) {
        $failures += "libvterm: hash mismatch $actual != $expected"
    } else {
        Write-Host "ok libvterm $($manifest.source.version) $actual"
    }
}

if ($failures.Count -gt 0) {
    Write-Host "sutty dependencies: FAILED ($($failures.Count) failure(s))"
    $failures | ForEach-Object { Write-Host "fail $_" }
    exit 1
}

Write-Host "sutty dependencies: OK"
exit 0
