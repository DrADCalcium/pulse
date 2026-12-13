#requires -Version 7.2
param(
    [string]$Repository = $(if ($env:GITHUB_REPOSITORY) { $env:GITHUB_REPOSITORY } else { 'DrADCalcium/pulse' }),
    [string]$BuildDir = 'build-ci',
    [switch]$RunOpsTests
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo

& python (Join-Path $repo 'scripts/test_release_packs.py')
if ($LASTEXITCODE -ne 0) { throw 'Release pack catalog validation failed before compilation' }
& python (Join-Path $repo 'tools/extensions/check_docs_and_contracts.py')
if ($LASTEXITCODE -ne 0) { throw 'Extension SDK docs and contracts validation failed before compilation' }

$build = [IO.Path]::GetFullPath((Join-Path $repo $BuildDir))
if (-not $build.StartsWith($repo + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'BuildDir must be inside the repository'
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) {
    $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (-not $vs) { throw 'Visual Studio C++ build tools are required' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

$sdkRoot = & (Join-Path $PSScriptRoot 'verify_lumatext_sdk.ps1')

$publicKeyPath = Join-Path $repo 'cmake/fork-update-public-key.txt'
if (-not (Test-Path -LiteralPath $publicKeyPath)) {
    throw "Missing fork update public key: $publicKeyPath"
}
$publicKey = (Get-Content -LiteralPath $publicKeyPath -Raw).Trim()
if ($publicKey.Length -ne 130 -or $publicKey -notmatch '^04[0-9A-Fa-f]{128}$') {
    throw 'cmake/fork-update-public-key.txt must contain a 65-byte uncompressed P-256 hex public key'
}
$manifestUrl = "https://github.com/$Repository/releases/latest/download/update-manifest.json"

New-Item -ItemType Directory -Path $build -Force | Out-Null

$targets = @('pulse')
if ($RunOpsTests) {
    $targets += 'pulse_elevated_transfer_test'
}
$targetArg = $targets -join ' '

$batch = Join-Path $build 'compile-fork-release.bat'
@"
@echo off
call "$vcvars"
if errorlevel 1 exit /b 1
chcp 65001 >nul
set "VSLANG=1033"
cmake -S "$repo" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DCMAKE_EXE_LINKER_FLAGS="/DEFAULTLIB:synchronization.lib" -DPULSE_WIN81_CANDIDATE=OFF -DPULSE_WITH_SELFTEST=OFF -DPULSE_WITH_TEST_HOOKS=OFF -DPULSE_BUILD_PROGRESS_UI_TESTS=OFF -DPULSE_WITH_LUMATEXT=ON -DLUMATEXT_SOURCE_DIR= -DCMAKE_PREFIX_PATH="$sdkRoot" -DPULSE_UPDATE_MANIFEST_URL="$manifestUrl" -DPULSE_UPDATE_PUBLIC_KEY_HEX=$publicKey
if errorlevel 1 exit /b 1
cmake --build "$build" --parallel 4 --target $targetArg
exit /b %errorlevel%
"@ | Set-Content -LiteralPath $batch -Encoding ascii

& $batch
if ($LASTEXITCODE -ne 0) { throw 'Fork release compilation failed' }

if ($RunOpsTests) {
    & (Join-Path $build 'pulse_elevated_transfer_test.exe')
    if ($LASTEXITCODE -ne 0) { throw 'pulse_elevated_transfer_test failed' }
}

& (Join-Path $repo 'scripts/check_release_payload.ps1') -BuildDir $build

$licenses = Join-Path $build 'licenses/LumaText'
New-Item -ItemType Directory -Path $licenses -Force | Out-Null
Copy-Item -Path (Join-Path $sdkRoot 'share/LumaText/licenses/*') -Destination $licenses -Force

& (Join-Path $repo 'scripts/pack_setup.bat') $build windows
if ($LASTEXITCODE -ne 0) { throw 'Installer packaging failed' }
