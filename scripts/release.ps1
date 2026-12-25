param(
    [string] $Exe = 'build\win7-x64-dist-release\src\app\Release\sutty.exe',
    [string] $OutDir = 'build\release',
    [string] $ExpectedVersion = '',
    [switch] $Verify
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
Push-Location $repoRoot
try {
    function Resolve-RepoPath {
        param([string] $Path)
        if ([IO.Path]::IsPathRooted($Path)) { return $Path }
        return Join-Path $repoRoot $Path
    }

    function Get-ExpectedVersion {
        if ($ExpectedVersion) { return $ExpectedVersion }
        $header = Join-Path $repoRoot 'build\win7-x64-dist-release\src\core\generated\sutty\version.h'
        if (Test-Path -LiteralPath $header) {
            $match = Select-String -LiteralPath $header -Pattern 'SUTTY_VERSION_STRING\s+"([^"]+)"' |
                Select-Object -First 1
            if ($match) { return $match.Matches[0].Groups[1].Value }
        }
        throw '无法确定版本：请传 -ExpectedVersion，或先完成 win7-x64-dist-release 配置。'
    }

    # AUD-80: the gate build (win7-x64-release) keeps BUILD_TESTING=ON, which
    # compiles test hooks into sutty_app/sutty_render. Refuse to publish an exe
    # that came from such a tree.
    function Assert-NoTestHooksBuild {
        param([string] $Path)
        $dir = Split-Path -Parent $Path
        for ($depth = 0; $depth -lt 6 -and $dir; $depth++) {
            $cache = Join-Path $dir 'CMakeCache.txt'
            if (Test-Path -LiteralPath $cache) {
                $entry = Select-String -LiteralPath $cache -Pattern '^BUILD_TESTING:BOOL=' |
                    Select-Object -First 1
                if (-not $entry) {
                    throw "无法确认发布构建树是否含测试钩子（CMakeCache.txt 缺少 BUILD_TESTING）: $cache；请改用 win7-x64-dist-release"
                }
                if ($entry.Line -match '=(ON|TRUE|1)\s*$') {
                    throw "发布件来自 BUILD_TESTING=ON 的构建树（含测试钩子）: $cache；请改用 win7-x64-dist-release"
                }
                Write-Host 'build: BUILD_TESTING=OFF (dist preset)'
                return
            }
            $parent = Split-Path -Parent $dir
            if (-not $parent -or $parent -eq $dir) { break }
            $dir = $parent
        }
        throw "无法确认发布构建树是否含测试钩子（未找到 CMakeCache.txt）: $Path；请改用 win7-x64-dist-release"
    }

    function Get-Sha256 {
        param([string] $Path)
        return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
    }

    function Assert-ExeIdentity {
        param([string] $Path, [string] $Version)
        $info = (Get-Item -LiteralPath $Path).VersionInfo
        if ($info.ProductName -ne 'sutty') { throw "ProductName 异常: $($info.ProductName)" }
        if ($info.FileVersion -ne $Version) { throw "FileVersion 异常: $($info.FileVersion) != $Version" }
        if ($info.ProductVersion -ne $Version) { throw "ProductVersion 异常: $($info.ProductVersion) != $Version" }
        Write-Host "version: $Version (FileVersion/ProductVersion/ProductName 一致)"
    }

    function Assert-SmokeVersion {
        param([string] $BuildDir, [string] $Version)
        $smoke = Join-Path $BuildDir 'sutty_smoke.exe'
        if (-not (Test-Path -LiteralPath $smoke)) {
            Write-Host 'smoke: 跳过（构建目录缺 sutty_smoke.exe）'
            return
        }
        $output = & $smoke --version
        if ($LASTEXITCODE -ne 0) { throw "sutty_smoke --version 退出码 $LASTEXITCODE" }
        if (($output -join "`n").Trim() -ne "sutty $Version") {
            throw "sutty_smoke --version 输出异常: $output"
        }
        Write-Host "smoke: $($output -join ' ')"
    }

    function Read-Sums {
        param([string] $Path)
        $lines = @(Get-Content -LiteralPath $Path | Where-Object { $_ -ne '' })
        if ($lines.Count -ne 1) { throw "SHA256SUMS.txt 行数异常: $($lines.Count)" }
        $m = [regex]::Match($lines[0], '^([0-9a-f]{64})  (.+)$')
        if (-not $m.Success) { throw "SHA256SUMS.txt 格式异常: $($lines[0])" }
        return @{ Hash = $m.Groups[1].Value; Name = $m.Groups[2].Value }
    }

    $exePath = Resolve-RepoPath $Exe
    if (-not (Test-Path -LiteralPath $exePath)) { throw "找不到发布件: $exePath" }
    if (-not $Verify) { Assert-NoTestHooksBuild $exePath }
    $version = Get-ExpectedVersion
    $outDirPath = Resolve-RepoPath $OutDir
    $sumPath = Join-Path $outDirPath 'SHA256SUMS.txt'
    $destExe = Join-Path $outDirPath 'sutty.exe'

    if ($Verify) {
        if (-not (Test-Path -LiteralPath $sumPath)) { throw "找不到校验文件: $sumPath" }
        if (-not (Test-Path -LiteralPath $destExe)) { throw "找不到待校验文件: $destExe" }
        $entry = Read-Sums $sumPath
        if ($entry.Name -ne 'sutty.exe') { throw "条目文件名异常: $($entry.Name)" }
        $actual = Get-Sha256 $destExe
        if ($actual -ne $entry.Hash) { throw "校验失败: 记录 $($entry.Hash)，实际 $actual" }
        Assert-ExeIdentity $destExe $version
        Write-Host "verify: PASS $($entry.Hash)  sutty.exe"
        exit 0
    }

    if (-not (Test-Path -LiteralPath $outDirPath)) {
        New-Item -ItemType Directory -Path $outDirPath | Out-Null
    }

    Copy-Item -LiteralPath $exePath -Destination $destExe -Force
    Assert-ExeIdentity $destExe $version
    Assert-SmokeVersion (Split-Path -Parent $exePath) $version

    $hash = Get-Sha256 $destExe
    $text = "$hash  sutty.exe`n"
    [IO.File]::WriteAllText($sumPath, $text, (New-Object Text.UTF8Encoding($false)))

    $entry = Read-Sums $sumPath
    $actual = Get-Sha256 $destExe
    if ($entry.Hash -ne $actual) { throw "回读校验失败: 记录 $($entry.Hash)，实际 $actual" }
    $size = (Get-Item -LiteralPath $destExe).Length
    Write-Host "release: $destExe ($size bytes)"
    Write-Host "sums:    $sumPath"
    Write-Host "sha256:  $hash  sutty.exe"
    Write-Host 'result: PASS'
}
finally {
    Pop-Location
}