#Requires -Version 7.4
# P0：同步当前工作树并在独立目录中原生编译。
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('\A[a-zA-Z0-9][a-zA-Z0-9_-]{0,63}\z')]
    [string]$RunId,
    [ValidatePattern('\A[a-zA-Z0-9][a-zA-Z0-9_.-]*\z')]
    [string]$SshHost = $env:GPU_SSH_HOST
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$PSNativeCommandArgumentPassing = 'Standard'
$remote = "work/gpu-maintenance-tool/runs/$RunId"
$local = Join-Path (Split-Path -Parent $PSScriptRoot) "artifacts/$RunId"

# Preserve the original duplicate-run rejection before asset validation.
if (Test-Path -LiteralPath $local) { throw '本轮同步目录已存在，请使用新 RunId。' }
. "$PSScriptRoot/phase02-common.ps1"
Assert-SshHost $SshHost
$scriptHashes = @(Get-ManagementHashes)
$assetRecord = @(Get-AssetRecord)
$assetHash = $assetRecord[0]
$login = Get-RemoteLogin
$remoteEnvironment = Get-RemoteEnvironment
& "$PSScriptRoot/sync.ps1" -RunId $RunId -SshHost $SshHost
$sourceHash = (Get-FileHash -LiteralPath "$local/source/source.sha256").Hash.ToLowerInvariant()
Assert-CurrentSource
$sourceCheck = "printf '%s  source/source.sha256\n' '$sourceHash' | sha256sum -c - && (cd source && sha256sum -c source.sha256)"
$built = $false
try {
    $remoteOutput = @(& ssh -o BatchMode=yes -o StrictHostKeyChecking=yes $SshHost "$login set -eo pipefail; cd $remote; (($sourceCheck) || exit 1; $remoteEnvironment /bin/bash --noprofile --norc -c 'source source/tools/test-probe.sh; asset_hash=$assetHash; with_baseline build compile_run $assetHash'; ($sourceCheck) || exit 1; sha256sum source/source.sha256 build/gpu-maintenance-tool build/test_gui build/test_system build/test_backend build/test_log build/phase1-query-stub build/test_preflight_backend build/CTestTestfile.cmake build/CMakeCache.txt baseline-build-before.json baseline-build-after.json asset-build-before.txt asset-build-after.txt >build-inputs.sha256; printf 'BUILD_EVIDENCE '; sha256sum build-inputs.sha256) 2>&1 | tee build.log")
    $remoteOutput | Write-Host
    $anchor=@($remoteOutput | Where-Object { $_ -cmatch '^BUILD_EVIDENCE [0-9a-f]{64}  build-inputs.sha256$' })
    if ($anchor.Count -ne 1) { throw 'BUILD_EVIDENCE_ANCHOR' }
    $buildHash=$anchor[0].Split(' ')[1]
    $built = $true
} finally {
    try {
        & scp -o BatchMode=yes -o StrictHostKeyChecking=yes "${SshHost}:${remote}/build.log" "$local/"
    } catch {
        if ($built) { throw }
        Write-Warning "编译失败且无法取回日志：$_"
    }
    foreach ($name in @('baseline-build-before.json', 'baseline-build-after.json', 'asset-build-before.txt', 'asset-build-after.txt')) {
        try { & scp -o BatchMode=yes -o StrictHostKeyChecking=yes "${SshHost}:${remote}/$name" "$local/" }
        catch { if ($built) { throw }; Write-Warning "未取回 $name" }
    }
}
& scp -o BatchMode=yes -o StrictHostKeyChecking=yes "${SshHost}:${remote}/build-inputs.sha256" "$local/"
New-Item -ItemType Directory -Path "$local/build" | Out-Null
foreach ($name in @('CTestTestfile.cmake','CMakeCache.txt')) {
    & scp -o BatchMode=yes -o StrictHostKeyChecking=yes "${SshHost}:${remote}/build/$name" "$local/build/"
}
if ((Get-Content -LiteralPath "$local/build-inputs.sha256" -TotalCount 1) -cne "$sourceHash  source/source.sha256") {
    throw '构建记录与本地源码清单不一致。'
}
if (Compare-Object -CaseSensitive $assetRecord @(Get-AssetRecord)) { throw 'ASSET_CHANGED' }
Set-Content -LiteralPath "$local/asset-local-build.txt" -Value $assetRecord

Assert-BuildRecord
Assert-CurrentSource
if (Compare-Object -CaseSensitive $scriptHashes @(Get-ManagementHashes)) { throw '管理脚本已变更。' }
Set-Content -LiteralPath "$local/management.sha256" -Value $scriptHashes
Set-Content -LiteralPath (Join-Path $local 'build.ok') -Value @($SshHost, $buildHash)
