function Get-SourceFiles {
    return @(
    'CMakeLists.txt', 'install.sh', 'src/main.cpp', 'src/platform/SystemInfo.h',
    'src/backend/driver/DriverBackend.h', 'src/backend/driver/DriverBackend.cpp', 'src/backend/driver/preflight.py', 'src/backend/driver/preflight.qrc',
    'src/core/DriverController.h', 'src/core/DriverController.cpp',
    'src/ui/MainWindow.h', 'src/ui/MainWindow.cpp', 'src/ui/LogView.h', 'src/ui/LogView.cpp',
    'tests/test_gui.cpp', 'tests/test_system.cpp', 'tests/test_log.cpp',
    'tests/test_atspi.py', 'tests/test_backend.cpp', 'tests/fixtures/query_stub.cpp',
    'tools/activate-qt-sdk.sh', 'tools/test-probe.sh',
    'tools/phase02-baseline.py', 'tools/phase02-process.py', 'tools/phase02-assets.py', 'tools/phase02-ctest.py', 'tools/phase02-cases.txt', 'tests/test_phase02_tools.py',
    'tests/test_preflight_archive.py', 'tests/test_preflight_backend.cpp', 'tests/fixtures/preflight_stub.py', 'tests/test_preflight_plan.py'
)
}

function Assert-SshHost([string]$HostName) {
    if ($HostName -cnotmatch '\A[a-zA-Z0-9][a-zA-Z0-9_.-]*\z') { throw 'SSH_HOST_INVALID: set GPU_SSH_HOST or -SshHost to an OpenSSH host or alias.' }
}
function ConvertTo-ShellLiteral([string]$Value) {
    return "'" + $Value.Replace("'", "'\''") + "'"
}
function Assert-RemoteAbsolutePath([string]$Value) {
    if (!$Value.StartsWith('/') -or $Value.EndsWith('/') -or $Value -match '//|(?:^|/)\.{1,2}(?:/|$)|[\x00-\x1f\x7f]') { throw 'REMOTE_PATH_INVALID' }
}
function Get-RemoteLogin {
    $userName = $env:GPU_SSH_USER
    if ($userName -cnotmatch '\A[a-zA-Z_][a-zA-Z0-9_.-]*\z') { throw 'SSH_USER_INVALID: set GPU_SSH_USER to the expected remote login name.' }
    # 从实际普通登录账号解析 HOME，并在远程写入前核对预期用户名。
    $lookup = @'
import os, pwd, sys
uid = os.getuid()
account = pwd.getpwuid(uid)
home = account.pw_dir
if account.pw_name != sys.argv[1] or uid == 0 or uid != os.geteuid() or not home.startswith("/") or home.startswith("//") or home == "/" or os.path.normpath(home) != home or any(ord(c) < 32 or ord(c) == 127 for c in home) or not os.path.isdir(home):
    sys.exit(1)
print(home)
'@
    # Newlines in the constant Python program are intentional, not configuration input.
    $program = ConvertTo-ShellLiteral $lookup.Replace("`r`n", "`n")
    return 'login_home=$(/usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C LANG=C.UTF-8 /usr/bin/python3 -I -B -c ' + $program + ' ' + (ConvertTo-ShellLiteral $userName) + ') || exit 1; unset CDPATH; export PATH=/usr/bin:/bin; cd -- "$login_home" || exit 1;'
}
function Get-RemoteEnvironment {
    $asset = $env:GPU_DRIVER_ASSET
    Assert-RemoteAbsolutePath $asset
    if ($asset -cnotmatch '/JM9_1\.7\.4-driver-kos-desktop-release-x86_64\.zip\z') { throw 'ASSET_PATH_INVALID' }
    $assignments = @('/usr/bin/env -i HOME="$login_home" PATH=/usr/bin:/bin LC_ALL=C LANG=C.UTF-8', "GPU_DRIVER_ASSET=$(ConvertTo-ShellLiteral $asset)")
    foreach ($name in @('GPU_QT_SDK_ROOT','GPU_TEST_DISPLAY','GPU_TEST_XAUTHORITY','GPU_TEST_DBUS_ADDRESS')) {
        $value = [Environment]::GetEnvironmentVariable($name)
        if ([string]::IsNullOrEmpty($value)) { continue }
        switch ($name) {
            'GPU_TEST_DISPLAY' { if ($value -cnotmatch '\A:[0-9]+(?:\.[0-9]+)?\z') { throw 'DISPLAY_INVALID' } }
            'GPU_TEST_DBUS_ADDRESS' {
                if ($value -cnotmatch '\Aunix:path=/[^,;%\x00-\x1f\x7f]+\z') { throw 'DBUS_ADDRESS_INVALID' }
                Assert-RemoteAbsolutePath $value.Substring(10)
            }
            default { Assert-RemoteAbsolutePath $value }
        }
        $assignments += "$name=$(ConvertTo-ShellLiteral $value)"
    }
    return $assignments -join ' '
}
function Get-ManagementHashes {
    foreach ($name in @('sync.ps1','build.ps1','test.ps1','phase02-common.ps1')) {
        "$((Get-FileHash -LiteralPath "$PSScriptRoot/$name").Hash.ToLowerInvariant())  tools/$name"
    }
}
function Get-SourceHash($path) { (Get-FileHash -LiteralPath $path).Hash.ToLowerInvariant() }
function Assert-RegularPath($path, $base) {
    $item = Get-Item -Force -LiteralPath $path
    if ($item.PSIsContainer) { throw '不是普通文件。' }
    $baseName = (Get-Item -Force -LiteralPath $base).FullName
    for ($entry=$item; $null -ne $entry; $entry=Get-Item -Force -LiteralPath (Split-Path -Parent $entry.FullName)) {
        if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw '拒绝源码链接。' }
        if ($entry.FullName -eq $baseName) { return }
    }
    throw 'PATH_OUTSIDE_ROOT'
}
function Assert-CurrentSource {
    $root = Split-Path -Parent $PSScriptRoot
    $path = "$local/source/source.sha256"
    if ((Get-SourceHash $path) -cne $sourceHash) { throw 'SOURCE_MANIFEST_CHANGED' }
    $lines = @(Get-Content -LiteralPath $path)
    $files = @(Get-SourceFiles)
    if ($lines.Count -ne $files.Count) { throw 'SOURCE_MANIFEST_MEMBERS' }
    for ($i=0; $i -lt $files.Count; $i++) {
        $relative=$files[$i]
        if ($lines[$i] -cnotmatch ('\A([0-9a-f]{64})  '+[regex]::Escape($relative)+'\z')) { throw 'SOURCE_MANIFEST_MEMBERS' }
        $expected=$Matches[1]
        foreach ($base in @($root,"$local/source")) {
            $file=Join-Path $base $relative
            Assert-RegularPath $file $base
            if ((Get-SourceHash $file) -cne $expected) { throw '当前源码已变更。' }
        }
    }
    if ((Get-SourceHash $path) -cne $sourceHash) { throw 'SOURCE_MANIFEST_CHANGED' }
}
function Get-FileIdentity([IO.FileStream]$stream) {
    # Windows handle identity, not pathname timestamps. Share mode protects the open file.
    if (-not ('Phase02FileIdentity' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class Phase02FileIdentity {
    [StructLayout(LayoutKind.Sequential)] public struct Info {
        public uint Attributes, CreationLow, CreationHigh, AccessLow, AccessHigh,
            WriteLow, WriteHigh, Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
    }
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle handle, out Info info);
    public static string Read(SafeFileHandle handle) {
        Info i;
        if (!GetFileInformationByHandle(handle, out i) || (i.Attributes & 0x410) != 0)
            throw new System.IO.IOException("ASSET_HANDLE_INVALID");
        return String.Join(":", i.Volume, i.IndexHigh, i.IndexLow, i.SizeHigh, i.SizeLow,
            i.CreationHigh, i.CreationLow, i.WriteHigh, i.WriteLow);
    }
}
'@
    }
    [Phase02FileIdentity]::Read($stream.SafeFileHandle)
}
function Get-AssetRecord {
    $asset=$env:GPU_LOCAL_DRIVER_ASSET
    if ($asset -notmatch '\A[a-z]:[\\/][^:\x00-\x1f\x7f]+\.zip\z' -or $asset -match '(?:^|[\\/])\.{1,2}(?:[\\/]|$)') { throw 'LOCAL_ASSET_PATH_INVALID' }
    $root=[IO.Path]::GetPathRoot($asset)
    Assert-RegularPath $asset $root
    # FileShare.Read disallows concurrent write/delete/replacement while hashing.
    $stream=[IO.File]::Open($asset,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
    try {
        Assert-RegularPath $asset $root
        $identity=Get-FileIdentity $stream
        if ($stream.Length -ne 7188231) { throw 'ASSET_NOT_APPROVED' }
        $digest=(Get-FileHash -InputStream $stream -Algorithm SHA256).Hash.ToLowerInvariant()
        Assert-RegularPath $asset $root
        $again=[IO.File]::Open($asset,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
        try {
            if ((Get-FileIdentity $stream) -cne $identity -or (Get-FileIdentity $again) -cne $identity) { throw 'ASSET_CHANGED' }
        } finally { $again.Dispose() }
        if ($digest -cne '69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13') { throw 'ASSET_NOT_APPROVED' }
        return @($digest,$identity)
    } finally { $stream.Dispose() }
}
function Assert-BuildRecord {
    if ((Get-SourceHash "$local/build-inputs.sha256") -cne $buildHash) { throw 'BUILD_MANIFEST_CHANGED' }
    $names=@('source/source.sha256','build/gpu-maintenance-tool','build/test_gui','build/test_system','build/test_backend','build/test_log','build/phase1-query-stub','build/test_preflight_backend','build/CTestTestfile.cmake','build/CMakeCache.txt','baseline-build-before.json','baseline-build-after.json','asset-build-before.txt','asset-build-after.txt')
    $lines=@(Get-Content -LiteralPath "$local/build-inputs.sha256")
    if ($lines.Count -ne $names.Count) { throw 'BUILD_MANIFEST_MEMBERS' }
    for ($i=0; $i -lt $names.Count; $i++) {
        $name=$names[$i]
        if ($lines[$i] -cnotmatch ('\A([0-9a-f]{64})  '+[regex]::Escape($name)+'\z')) { throw 'BUILD_MANIFEST_MEMBERS' }
        $expected=$Matches[1]
        if ($i -eq 0 -and $expected -cne $sourceHash) { throw 'BUILD_SOURCE_MISMATCH' }
        if ($name -notmatch '^build/(?!CTestTestfile|CMakeCache)') {
            if ((Get-SourceHash "$local/$name") -cne $expected) { throw 'BUILD_EVIDENCE_MISMATCH' }
        }
    }
    if ((Get-SourceHash "$local/baseline-build-before.json") -cne (Get-SourceHash "$local/baseline-build-after.json") -or (Get-SourceHash "$local/asset-build-before.txt") -cne (Get-SourceHash "$local/asset-build-after.txt")) { throw 'BUILD_EVIDENCE_MISMATCH' }
    $baseline=Get-Content -Raw "$local/baseline-build-before.json" | ConvertFrom-Json
    $uid=$baseline.state.host.uid
    if ($null -eq $baseline.blockers -or @($baseline.blockers).Count -ne 0 -or $uid -isnot [long] -or $uid -le 0 -or $uid -ge 4294967295 -or $baseline.state.host.euid -isnot [long] -or $baseline.state.host.euid -ne $uid -or $baseline.state.host.cpu -cne 'x86_64' -or $baseline.state.host.deb -cne 'amd64' -or !$baseline.state.apt.effective_default_paths) { throw 'BASELINE_BLOCKED' }
    $rows=@(Get-Content -LiteralPath "$local/asset-build-before.txt")
    if ($rows.Count -ne 2 -or $rows[0] -cne '69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13' -or $rows[1] -cnotmatch '\A[0-9]+:[0-9]+:7188231:[0-9]+:[0-9]+\z') { throw 'ASSET_EVIDENCE_MISMATCH' }
}
