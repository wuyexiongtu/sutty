param(
    [ValidateSet('Release', 'Debug', 'Both')]
    [string] $Configuration = 'Release',
    [switch] $Clean,
    [switch] $Test,
    [switch] $CheckPe,
    [switch] $IncrementalLink,
    [string] $DepsRoot = $env:SUTTY_DEPS_ROOT,
    [string] $PresetPrefix = 'win7-x64'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path

function Find-CMake {
    $command = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($null -eq $command -and (Test-Path -LiteralPath 'D:\Program Files\CMake\bin\cmake.exe')) {
        return 'D:\Program Files\CMake\bin\cmake.exe'
    }
    if ($null -eq $command) {
        throw 'cmake.exe not found; add CMake to PATH or install it at D:\Program Files\CMake.'
    }
    return $command.Source
}

function Find-CTest {
    param([string] $CMakePath)

    $candidate = Join-Path (Split-Path -Parent $CMakePath) 'ctest.exe'
    if (Test-Path -LiteralPath $candidate) {
        return $candidate
    }

    $command = Get-Command ctest.exe -ErrorAction SilentlyContinue
    if ($null -eq $command) {
        throw 'ctest.exe not found next to cmake.exe or in PATH.'
    }
    return $command.Source
}

function Find-PowerShell {
    $command = Get-Command pwsh.exe -ErrorAction SilentlyContinue
    if ($null -eq $command) {
        $command = Get-Command powershell.exe -ErrorAction SilentlyContinue
    }
    if ($null -eq $command) {
        throw 'PowerShell not found; PE checks require pwsh or powershell.'
    }
    return $command.Source
}

$cmake = Find-CMake
$ctest = Find-CTest -CMakePath $cmake
$powerShell = Find-PowerShell
$configurations = if ($Configuration -eq 'Both') {
    @('Release', 'Debug')
} else {
    @($Configuration)
}
$peScript = Join-Path $repoRoot 'scripts\check-pe.ps1'

Push-Location -LiteralPath $repoRoot
try {
    foreach ($config in $configurations) {
        $preset = "$PresetPrefix-$($config.ToLowerInvariant())"
        $buildDirectory = Join-Path $repoRoot "build\$preset"

        if ($Clean -and (Test-Path -LiteralPath $buildDirectory)) {
            Write-Host "clean $buildDirectory"
            Remove-Item -LiteralPath $buildDirectory -Recurse -Force
        }

        $configureArguments = @('--preset', $preset)
        if (-not [string]::IsNullOrWhiteSpace($DepsRoot)) {
            $configureArguments += "-DSUTTY_DEPS_ROOT:PATH=$DepsRoot"
        }

        Write-Host "configure $config"
        & $cmake @configureArguments
        if ($LASTEXITCODE -ne 0) {
            throw "configure failed for $config"
        }

        Write-Host "build $config"
        $buildArguments = @('--build', '--preset', $preset)
        if ($config -eq 'Debug') {
            # Serialize Debug builds to avoid parallel PDB contention, bypass
            # VS2019 FileTracker (Tracker.exe wrapping link.exe makes
            # Debug/PDB-heavy links hundreds of times slower), and disable
            # incremental linking (.ilk), which can stall indefinitely on some
            # machines. Pass -IncrementalLink to opt back in when a faster
            # relink outweighs the hang risk.
            $buildArguments += @('--', '/m:1', '/p:TrackFileAccess=false')
            if (-not $IncrementalLink) {
                $buildArguments += '/p:LinkIncremental=false'
            }
        }
        & $cmake @buildArguments
        if ($LASTEXITCODE -ne 0) {
            throw "build failed for $config"
        }

        if ($Test) {
            Write-Host "test $config"
            & $ctest --preset $preset
            if ($LASTEXITCODE -ne 0) {
                throw "tests failed for $config"
            }
        }

        if ($CheckPe) {
            Write-Host "PE check $config"
            $appDirectory = Join-Path $buildDirectory "src\app\$config"
            $app = Join-Path $appDirectory 'sutty.exe'
            $smoke = Join-Path $appDirectory 'sutty_smoke.exe'
            $probe = Join-Path $appDirectory 'sutty_deps_probe.exe'
            $authContract = Join-Path $buildDirectory "tests\$config\sutty_libssh2_session_contract_test.exe"
            $terminalContract = Join-Path $buildDirectory "tests\$config\sutty_terminal_contract_test.exe"
            $sessionWorkerContract = Join-Path $buildDirectory "tests\$config\sutty_session_worker_contract_test.exe"
            $sessionFrameGate = Join-Path $buildDirectory "tests\$config\sutty_session_frame_gate_test.exe"
            $appWindowSession = Join-Path $buildDirectory "tests\$config\sutty_app_window_session_test.exe"
            $appWindowIme = Join-Path $buildDirectory "tests\$config\sutty_app_window_ime_test.exe"
            $appWindowImeVisibility = Join-Path $buildDirectory "tests\$config\sutty_window_ime_composition_visibility_test.exe"
            $appWindowViewSelection = Join-Path $buildDirectory "tests\$config\sutty_app_window_view_selection_test.exe"
            $appWindowRealSession = Join-Path $buildDirectory "tests\$config\sutty_app_window_real_session_test.exe"
            $appWindowMultiSession = Join-Path $buildDirectory "tests\$config\sutty_app_window_multi_session_test.exe"
            $terminalMemory = Join-Path $buildDirectory "tests\$config\sutty_terminal_memory_test.exe"

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $app -ExpectedSubsystem GUI `
                -AllowedImports 'KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll,SHELL32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $app"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $smoke -AllowedImports 'KERNEL32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $smoke"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $probe -AllowedImports 'KERNEL32.dll,CRYPT32.dll,WS2_32.dll,USER32.dll,ADVAPI32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $probe"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $authContract -AllowedImports 'KERNEL32.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,USER32.dll,ADVAPI32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $authContract"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $terminalContract -AllowedImports 'KERNEL32.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,USER32.dll,ADVAPI32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $terminalContract"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $sessionWorkerContract -AllowedImports 'KERNEL32.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,USER32.dll,ADVAPI32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $sessionWorkerContract"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $sessionFrameGate -AllowedImports 'KERNEL32.dll,CRYPT32.dll,WS2_32.dll,USER32.dll,ADVAPI32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $sessionFrameGate"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $appWindowSession -AllowedImports 'KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $appWindowSession"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $appWindowIme -AllowedImports 'KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll,SHELL32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $appWindowIme"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $appWindowImeVisibility -AllowedImports 'KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $appWindowImeVisibility"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $appWindowViewSelection -AllowedImports 'KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $appWindowViewSelection"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $appWindowRealSession -AllowedImports 'KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $appWindowRealSession"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $appWindowMultiSession -AllowedImports 'KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $appWindowMultiSession"
            }

            & $powerShell -NoProfile -ExecutionPolicy Bypass -File $peScript `
                -Exe $terminalMemory -AllowedImports 'KERNEL32.dll'
            if ($LASTEXITCODE -ne 0) {
                throw "PE check failed for $terminalMemory"
            }
        }
    }
} finally {
    Pop-Location
}

Write-Host "sutty build: OK ($Configuration)"
