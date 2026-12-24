#Requires -Version 7.4
# P0：运行本轮 CTest 与真实桌面探针，收回独立的证据目录。
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('\A[a-zA-Z0-9][a-zA-Z0-9_-]{0,63}\z')]
    [string]$RunId,
    [ValidatePattern('\A[a-zA-Z0-9][a-zA-Z0-9_.-]*\z')]
    [string]$SshHost = $env:GPU_SSH_HOST,
    [ValidateSet('QtOnly', 'Real', 'Full', IgnoreCase = $false)]
    [string]$DesktopMode = 'Real',
    [string]$AssetSha256,
    [string]$FastSuite = ''
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$PSNativeCommandArgumentPassing = 'Standard'
$remote = "work/gpu-maintenance-tool/runs/$RunId"
$local = Join-Path (Split-Path -Parent $PSScriptRoot) "artifacts/$RunId"
. "$PSScriptRoot/phase02-common.ps1"
Assert-SshHost $SshHost
$marker = Join-Path $local 'build.ok'
$record = if (Test-Path -LiteralPath $marker) { @(Get-Content -LiteralPath $marker) }
if (@($record).Count -ne 2 -or $record[0] -cne $SshHost -or $record[1] -cnotmatch '\A[0-9a-f]{64}\z') {
    throw '请先使用相同 RunId 和 SshHost 成功执行 build.ps1。'
}
if (Test-Path -LiteralPath (Join-Path $local 'test')) {
    throw '本轮已有测试证据，请使用新 RunId 构建。'
}
$manifest = Join-Path $local 'build-inputs.sha256'
$buildHash = $record[1]
if ((Get-FileHash -LiteralPath $manifest).Hash.ToLowerInvariant() -cne $buildHash -or
    (Get-Content -LiteralPath $manifest -TotalCount 1) -cne "$((Get-FileHash -LiteralPath "$local/source/source.sha256").Hash.ToLowerInvariant())  source/source.sha256") {
    throw '本地构建或源码清单摘要不一致。'
}
$sourceHash = Get-SourceHash "$local/source/source.sha256"
$scriptHashes = @(Get-ManagementHashes)
if (Compare-Object -CaseSensitive $scriptHashes @(Get-Content -LiteralPath "$local/management.sha256")) { throw '本地管理脚本已变更，请使用新 RunId 构建。' }
if ($AssetSha256 -cnotmatch '\A[0-9a-f]{64}\z') { throw 'ASSET_HASH_INVALID' }
if ($FastSuite -cne '' -and $FastSuite -cnotin @('phase1-gui','phase1-system','phase1-backend','phase1-log','phase2-archive','phase2-backend','phase2-plan')) { throw 'FAST_SUITE_UNKNOWN' }
if ($FastSuite -cne '' -and $DesktopMode -cne 'QtOnly') { throw 'FAST_MODE_QTONLY' }
if ($AssetSha256 -cne '69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13') { throw 'ASSET_NOT_APPROVED' }
Assert-CurrentSource
Assert-BuildRecord
$assetRecord = @(Get-AssetRecord)
$localAssetHash = Get-SourceHash "$local/asset-local-build.txt"
if (Compare-Object -CaseSensitive $assetRecord @(Get-Content -LiteralPath "$local/asset-local-build.txt")) { throw 'ASSET_CHANGED' }
$login = Get-RemoteLogin
$remoteEnvironment = Get-RemoteEnvironment
$tested = $false
try {
    $verify = "printf '%s  build-inputs.sha256\n' '$buildHash' | sha256sum -c -; sha256sum -c build-inputs.sha256; (cd source && sha256sum -c source.sha256)"
    $remoteOutput = @(& ssh -o BatchMode=yes -o StrictHostKeyChecking=yes $SshHost "$login set -eo pipefail; cd $remote; $verify; mkdir test; rc=0; $remoteEnvironment /bin/bash --noprofile --norc source/tools/test-probe.sh $DesktopMode '$AssetSha256' '$FastSuite' 2>&1 | tee test/run.log || rc=`$?; $verify; if test `$rc -eq 0; then sha256sum baseline-test-before.json baseline-test-after.json test/run.log test/ctest.log test/ctest-console.log test/ctest-list.log test/asset-source.txt test/asset-source-after.txt test/asset-before.txt test/asset-after.txt test/binary.sha256 test/environment.txt test/system-before.txt test/system-after.txt test/source-verify.log test/build-verify.log >test-evidence.sha256; if test -n '$FastSuite'; then sha256sum test/FAST_ONLY test/ctest-fast-list.log >>test-evidence.sha256; fi; printf 'TEST_EVIDENCE '; sha256sum test-evidence.sha256; fi; exit `$rc")
    $remoteOutput | Write-Host
    $anchor = @($remoteOutput | Where-Object { $_ -cmatch '^TEST_EVIDENCE [0-9a-f]{64}  test-evidence.sha256$' })
    if ($anchor.Count -ne 1) { throw 'TEST_EVIDENCE_ANCHOR' }
    $evidenceHash = $anchor[0].Split(' ')[1]
    $tested = $true
} finally {
    try {
        & scp -o BatchMode=yes -o StrictHostKeyChecking=yes -r "${SshHost}:${remote}/test" "$local/"
    } catch {
        if ($tested) { throw }
        Write-Warning "测试失败且无法取回日志：$_"
    }
    foreach ($name in @('baseline-test-before.json', 'baseline-test-after.json')) {
        try { & scp -o BatchMode=yes -o StrictHostKeyChecking=yes "${SshHost}:${remote}/$name" "$local/" }
        catch { if ($tested) { throw }; Write-Warning "未取回 $name" }
    }
}

# Final check after all evidence has been collected, not before SCP.
& scp -o BatchMode=yes -o StrictHostKeyChecking=yes "${SshHost}:${remote}/test-evidence.sha256" "$local/"
if ((Get-SourceHash "$local/test-evidence.sha256") -cne $evidenceHash) { throw 'TEST_EVIDENCE_MISMATCH' }
$names=@('baseline-test-before.json','baseline-test-after.json','test/run.log','test/ctest.log','test/ctest-console.log','test/ctest-list.log','test/asset-source.txt','test/asset-source-after.txt','test/asset-before.txt','test/asset-after.txt','test/binary.sha256','test/environment.txt','test/system-before.txt','test/system-after.txt','test/source-verify.log','test/build-verify.log')
if ($FastSuite) { $names+=@('test/FAST_ONLY','test/ctest-fast-list.log') }
$lines=@(Get-Content -LiteralPath "$local/test-evidence.sha256")
if ($lines.Count -ne $names.Count) { throw 'TEST_EVIDENCE_MEMBERS' }
for ($i=0; $i -lt $names.Count; $i++) {
    $name=$names[$i]
    if ($lines[$i] -cnotmatch ('\A([0-9a-f]{64})  '+[regex]::Escape($name)+'\z')) { throw 'TEST_EVIDENCE_MEMBERS' }
    $expected=$Matches[1]
    if ((Get-SourceHash "$local/$name") -cne $expected) { throw 'TEST_EVIDENCE_MISMATCH' }
}

Assert-CurrentSource
Assert-BuildRecord
if ((Compare-Object -CaseSensitive $scriptHashes @(Get-ManagementHashes)) -or (Compare-Object -CaseSensitive $scriptHashes @(Get-Content -LiteralPath "$local/management.sha256")) -or (Compare-Object -CaseSensitive $record @(Get-Content -LiteralPath $marker))) { throw '管理脚本或构建锚已变更。' }
if ((Get-SourceHash "$local/asset-local-build.txt") -cne $localAssetHash -or (Compare-Object -CaseSensitive $assetRecord @(Get-AssetRecord))) { throw 'ASSET_CHANGED' }
foreach ($name in @('baseline-test-before.json','baseline-test-after.json')) {
    if ((Get-SourceHash "$local/$name") -cne (Get-SourceHash "$local/baseline-build-before.json")) { throw 'BASELINE_EVIDENCE_MISMATCH' }
}
foreach ($name in @('asset-source.txt','asset-source-after.txt')) {
    if ((Get-SourceHash "$local/test/$name") -cne (Get-SourceHash "$local/asset-build-before.txt")) { throw 'ASSET_EVIDENCE_MISMATCH' }
}
if ((Get-SourceHash "$local/test/asset-before.txt") -cne (Get-SourceHash "$local/test/asset-after.txt")) { throw 'ASSET_EVIDENCE_MISMATCH' }
$assets=@(Get-Content -LiteralPath "$local/test/asset-before.txt")
$original=@(Get-Content -LiteralPath "$local/asset-build-before.txt")
if ($assets.Count -ne 4 -or $assets[0] -cne "asset_sha256=$AssetSha256" -or $assets[1] -cne $original[1]) { throw 'ASSET_EVIDENCE_MISMATCH' }
$ids=@($assets[1..3] | ForEach-Object { if ($_ -cnotmatch '\A([0-9]+:[0-9]+):7188231:[0-9]+:[0-9]+\z') { throw 'ASSET_EVIDENCE_MISMATCH' }; $Matches[1] })
if (@($ids | Select-Object -Unique).Count -ne 3) { throw 'ASSET_EVIDENCE_MISMATCH' }
if ((Get-Content -Raw "$local/test/binary.sha256").Trim() -cne (Get-Content "$local/build-inputs.sha256")[1]) { throw 'TEST_BINARY_MISMATCH' }
$fastMarker = "$local/test/FAST_ONLY"
if ($FastSuite) {
    if ((Get-Content -LiteralPath $fastMarker -Raw).Trim() -cne "FAST_ONLY=$FastSuite") { throw 'FAST_EVIDENCE_MISMATCH' }
} elseif (Test-Path -LiteralPath $fastMarker) { throw 'FAST_EVIDENCE_MISMATCH' }
if ((Get-Content -LiteralPath "$local/test/run.log" -Raw) -cnotmatch '(?m)^test exit=0\r?$') { throw 'TEST_EVIDENCE_MISMATCH' }
