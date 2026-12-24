#Requires -Version 7.4
# P0：仅同步显式列出的源码，不传输原驱动资源或凭据。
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
$root = Split-Path -Parent $PSScriptRoot
$remote = "work/gpu-maintenance-tool/runs/$RunId"
$local = Join-Path $root "artifacts/$RunId"
. "$PSScriptRoot/phase02-common.ps1"
Assert-SshHost $SshHost
$login = Get-RemoteLogin
$files = Get-SourceFiles

Push-Location $root
try {
    # 明确的新文件也从工作树读取，而不是 git archive HEAD。
    $revision = git rev-parse HEAD
    $dirty = @(git status --porcelain).Count -gt 0
    if (Test-Path -LiteralPath $local) { throw '本轮同步目录已存在，请使用新 RunId。' }
    New-Item -ItemType Directory -Path $local | Out-Null
    $stage = Join-Path $local 'source'
    $manifest = foreach ($file in $files) {
        $item = Get-Item -LiteralPath $file
        if ($item.PSIsContainer) { throw "不是普通源码文件：$file" }
        for ($entry = $item; $null -ne $entry; $entry = Get-Item -LiteralPath (Split-Path -Parent $entry.FullName)) {
            if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) {
                throw "拒绝同步链接或目录联接：$($entry.FullName)"
            }
            if ($entry.FullName -eq $root) { break }
        }
        $dest = Join-Path $stage $file
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dest) | Out-Null
        Copy-Item -LiteralPath $file -Destination $dest
        "$((Get-FileHash -Algorithm SHA256 -LiteralPath $dest).Hash.ToLowerInvariant())  $file"
    }
    [IO.File]::WriteAllText((Join-Path $stage 'source.sha256'), ($manifest -join "`n") + "`n")
    $metadata = "revision=$revision`ndirty=$dirty`nrun_id=$RunId`nssh_host=$SshHost"
    Set-Content -LiteralPath (Join-Path $local 'revision.txt') -Value $metadata
    Write-Host $metadata
    $manifest | Write-Host

    # 每次运行独占新目录；不覆盖或清理远端已有文件。
    & tar -cf "artifacts/$RunId/source.tar" -C $stage .
    & ssh -o BatchMode=yes -o StrictHostKeyChecking=yes $SshHost "$login umask 077; mkdir -p work/gpu-maintenance-tool/runs && mkdir $remote"
    & scp -o BatchMode=yes -o StrictHostKeyChecking=yes "artifacts/$RunId/source.tar" "${SshHost}:${remote}/source.tar"
    & ssh -o BatchMode=yes -o StrictHostKeyChecking=yes $SshHost "$login set -e; cd $remote; mkdir source; tar -xf source.tar -C source; cd source; sha256sum -c source.sha256"
} finally {
    Pop-Location
}
