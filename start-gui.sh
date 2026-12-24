#!/usr/bin/env bash
# 仅启动首发麒麟 x86_64 图形程序，不执行安装或修改系统。
set -eu
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
fail() { printf '启动失败：%s\n' "$*" >&2; exit 1; }
[[ $EUID != 0 ]] || fail '请使用普通桌面用户启动。'
[[ $(/usr/bin/uname -m) == x86_64 ]] || fail '本候选仅支持 x86_64 架构。'
[[ -x /usr/bin/dpkg && $(/usr/bin/dpkg --print-architecture) == amd64 ]] || fail '需要 amd64 DEB 系统。'
[[ -r /etc/os-release ]] || fail '无法识别操作系统。'
os=$(/usr/bin/awk -F= '$1=="ID" {gsub(/^["\047]|["\047]$/, "", $2); print tolower($2)}' /etc/os-release)
version=$(/usr/bin/awk -F= '$1=="VERSION_ID" {gsub(/^["\047]|["\047]$/, "", $2); print tolower($2)}' /etc/os-release)
[[ $os == kylin || $os == kylin-desktop ]] || fail '本候选仅验证银河麒麟 V10。'
[[ $version == v10 || $version == v10.* || $version == 10 || $version == 10.* ]] || fail '需要银河麒麟 V10。'
app="$root/gpu-maintenance-tool"
[[ -f $app && -x $app ]] || fail '找不到可执行程序，请重新解压或恢复执行权限。'
[[ -x /usr/bin/ldd ]] || fail '缺少运行库检查工具 ldd。'
deps=$(/usr/bin/ldd "$app" 2>&1) || fail "无法加载程序：$deps"
[[ $deps != *'not found'* ]] || fail "缺少系统运行库：$deps"
exec "$app" "$@"
