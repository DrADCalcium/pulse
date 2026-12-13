#requires -Version 7.2
param(
    [string]$Repository = $(if ($env:GITHUB_REPOSITORY) { $env:GITHUB_REPOSITORY } else { 'DrADCalcium/pulse' }),
    [string]$UpstreamRepository = 'jimmgreen/pulse',
    [string]$UpstreamTag = '',
    [string]$TargetCommit = '',
    [switch]$AllowOverwrite
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo

$version = (Get-Content -LiteralPath 'version.txt' -Raw).Trim()
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw "Invalid release version in version.txt: $version" }

$tag = "custom-v$version"
$base = "https://github.com/$Repository/releases/download/$tag"
$installerName = "PulseSetup-$version.exe"
$installerPath = "dist/$installerName"
if (-not (Test-Path -LiteralPath $installerPath)) {
    throw "Missing installer: $installerPath"
}

if (-not $TargetCommit) {
    $TargetCommit = (& git rev-parse HEAD).Trim()
}

if (-not $env:FORK_UPDATE_PRIVATE_KEY) {
    throw 'Configure the FORK_UPDATE_PRIVATE_KEY Actions secret first'
}
$publicKeyPath = 'cmake/fork-update-public-key.txt'
if (-not (Test-Path -LiteralPath $publicKeyPath)) {
    throw "Missing fork update public key: $publicKeyPath"
}
$publicKey = (Get-Content -LiteralPath $publicKeyPath -Raw).Trim()

$manifestPath = 'dist/update-manifest.json'
$keyPath = Join-Path ([IO.Path]::GetTempPath()) ("pulse-fork-sign-" + [guid]::NewGuid().ToString('N') + '.pem')
try {
    [IO.File]::WriteAllText($keyPath, $env:FORK_UPDATE_PRIVATE_KEY)
    & "$PSScriptRoot/create_update_manifest.ps1" -Installer $installerPath `
        -DownloadPage "$base/$installerName" `
        -PrivateKey $keyPath -ExpectedPublicKey $publicKey `
        -MinimumWindowsBuild 10240 -Output $manifestPath
} finally {
    Remove-Item -LiteralPath $keyPath -ErrorAction SilentlyContinue
}

$installerSha = (Get-FileHash -LiteralPath $installerPath -Algorithm SHA256).Hash.ToLowerInvariant()
$upstreamDisplay = if ($UpstreamTag) { $UpstreamTag } else { "v$version" }
$changesPath = "docs/releases/$version.md"
$upstreamChanges = if (Test-Path -LiteralPath $changesPath) {
    (Get-Content -LiteralPath $changesPath -Raw).Trim()
} else {
    '同步上游最新版本变更。'
}

$customSummary = "- Commit: ``$TargetCommit``"
$upstreamRef = ''
& git rev-parse --verify 'refs/remotes/origin/main' 2>$null | Out-Null
if ($LASTEXITCODE -eq 0) {
    $upstreamRef = 'refs/remotes/origin/main'
} else {
    & git rev-parse --verify "refs/tags/$upstreamDisplay" 2>$null | Out-Null
    if ($LASTEXITCODE -eq 0) { $upstreamRef = "refs/tags/$upstreamDisplay" }
}
if ($upstreamRef) {
    $customCommits = @(& git log --no-merges --format='- %h %s' "$upstreamRef..HEAD" -n 20 2>$null)
    if ($LASTEXITCODE -eq 0 -and $customCommits.Count -gt 0) {
        $customSummary = ($customCommits -join "`n")
    }
}

$notesPath = 'dist/release-notes.md'
@"
# Pulse $version (Custom Fork Build)

基于上游 [$UpstreamRepository $upstreamDisplay](https://github.com/$UpstreamRepository/releases/tag/$upstreamDisplay) 自动同步并保留自定义功能修改构建。

## 下载安装

| 系统 | 安装包 | SHA-256 |
| --- | --- | --- |
| **Windows 10 / Windows 11 (x64)** | [$installerName]($base/$installerName) | ``$installerSha`` |

## 客户端自动更新

本构建已绑定到本仓库（``$Repository``）的专属更新签名密钥与更新清单，软件内自动更新仅接收本仓库发布的二改版本，**不会被上游官方版本覆盖**。

## 相对上游的自定义提交

$customSummary

## 上游 $version 更新说明

$upstreamChanges
"@ | Set-Content -LiteralPath $notesPath -Encoding utf8

$existingRaw = & gh release view $tag --repo $Repository --json isDraft 2>$null
$releaseExists = ($LASTEXITCODE -eq 0)
if ($releaseExists) {
    $isDraft = ($existingRaw | ConvertFrom-Json).isDraft
    if (-not $isDraft -and -not $AllowOverwrite) {
        throw "Release $tag is already published; pass -AllowOverwrite to update it."
    }
    if ($isDraft) {
        & gh release edit $tag --repo $Repository --target $TargetCommit --title "Pulse $version (Custom)" --notes-file $notesPath
    } else {
        & gh api -X PATCH "repos/$Repository/git/refs/tags/$tag" -f "sha=$TargetCommit" -F force=true | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "Could not move tag $tag to $TargetCommit" }
        & gh release edit $tag --repo $Repository --title "Pulse $version (Custom)" --notes-file $notesPath
    }
    if ($LASTEXITCODE -ne 0) { throw "Could not update release metadata for $tag" }
} else {
    & gh release create $tag --repo $Repository --target $TargetCommit --draft --title "Pulse $version (Custom)" --notes-file $notesPath
    if ($LASTEXITCODE -ne 0) { throw "Could not create release draft $tag" }
}

$releaseAssets = @($installerPath, $manifestPath)
& gh release upload $tag --repo $Repository @releaseAssets --clobber
if ($LASTEXITCODE -ne 0) { throw "Could not upload release assets for $tag" }

$uploaded = (& gh release view $tag --repo $Repository --json assets | ConvertFrom-Json).assets
foreach ($path in $releaseAssets) {
    $item = Get-Item -LiteralPath $path
    $match = @($uploaded | Where-Object { $_.name -eq $item.Name -and $_.size -eq $item.Length })
    if ($match.Count -ne 1) { throw "Release asset missing or size mismatch after upload: $($item.Name)" }
}

& gh release edit $tag --repo $Repository --draft=false --latest
if ($LASTEXITCODE -ne 0) { throw "Could not publish release $tag" }

Write-Output "Published fork release $tag to $Repository (commit $TargetCommit)."
