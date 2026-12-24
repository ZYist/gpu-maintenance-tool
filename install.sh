#!/bin/bash
# MWV207 驱动安装器：固定目录布局，支持麒麟 V10 / UOS 20。
# 使用 apt install 安装本地驱动包，允许从系统已配置的软件源下载依赖。
# 系统检测、软件包检查、APT 模拟及用户确认完成后，才执行安装。
set -Eeuo pipefail

fail() { printf '错误：%s\n' "$*" >&2; exit 1; }

# 事务开始前先持久化文件及目录项；失败时保留记录并禁止开始安装。
mark_install_pending() (
    umask 077
    set -o noclobber
    printf '%s\n' "${before_status%% *}" > "$ROOT/install-pending" &&
        sync -- "$ROOT/install-pending" && sync -- "$ROOT"
)

cleanup() {
    local rc=$?
    [[ -n $TMP_DIR && -z $SNAPSHOT ]] || return "$rc"
    if [[ $MODE == cli ]]; then
        rm -rf -- "$TMP_DIR"
    else
        # 私有解压目录由打开的描述符绑定；未确认清理时保守阻断下一轮。
        [[ -n $TMP_FD && ! -L $TMP_DIR && $(stat -Lc '%d:%i' -- "$TMP_DIR") == "$TMP_ID" ]] || exit 19
        rm -f -- "/proc/self/fd/$TMP_FD/driver.zip" "/proc/self/fd/$TMP_FD/mwv207-dev_1.7.4-0kylin1_amd64.deb" \
            "/proc/self/fd/$TMP_FD/mwv207-dkms_1.7.4-0kylin1_all.deb" "/proc/self/fd/$TMP_FD/mwv207-vaapi_1.6.2-0kylin1_amd64.deb" || exit 19
        if [[ $MODE == gui ]]; then
            rm -f -- "/proc/self/fd/$TMP_FD/confirmed-plan.json" "/proc/self/fd/$TMP_FD/transaction-check" \
                "/proc/self/fd/$TMP_FD/transaction.conf" "/proc/self/fd/$TMP_FD/transaction-verified" || exit 19
        fi
        [[ ! -L $TMP_DIR && $(stat -Lc '%d:%i' -- "$TMP_DIR") == "$TMP_ID" ]] || exit 19
        rmdir -- "$TMP_DIR" || exit 19
    fi
    if [[ $MODE == gui && $INSTALL_VERIFIED == 1 && $rc == 0 ]]; then
        rm -- "$ROOT/install-pending" || exit 19
        if ! sync -- "$ROOT"; then
            # 软件包已核验，但清除记录的持久性未知，尽可能恢复联锁。
            mark_install_pending || printf '无法可靠恢复安装记录。\n' >&2
            printf '安装记录清理未能可靠保存，需管理员核实。\n' >&2
            exit 19
        fi
    fi
    return "$rc"
}

# 根据系统信息选择受支持的发行版；名称和版本都必须匹配。
identify_system() {
    local id='' like='' version='' pretty='' key value token
    local is_kylin=0 is_uos=0
    [[ -r /etc/os-release ]] || fail '无法读取 /etc/os-release。'

    while IFS='=' read -r key value || [[ -n $key ]]; do
        value=${value%$'\r'}
        value=${value#\"}
        value=${value%\"}
        case "$key" in
            ID) id=${value,,} ;;
            ID_LIKE) like=${value,,} ;;
            VERSION_ID) version=$value ;;
            PRETTY_NAME) pretty=${value,,} ;;
        esac
    done < /etc/os-release

    case "$id" in
        kylin|kylin-desktop) is_kylin=1 ;;
        uos|uniontech|uniontechos) is_uos=1 ;;
    esac
    for token in $like; do
        case "$token" in
            kylin|kylin-desktop) is_kylin=1 ;;
            uos|uniontech|uniontechos) is_uos=1 ;;
        esac
    done
    if [[ $pretty == *kylin* || $pretty == *麒麟* ]]; then is_kylin=1; fi
    if [[ $pretty == *uos* || $pretty == *uniontech* ]]; then is_uos=1; fi

    (( is_kylin + is_uos == 1 )) || fail "不支持或无法识别的系统：${id:-未知}"
    if (( is_kylin )); then
        case "${version,,}" in
            v10|v10.*|10|10.*) ;;
            *) fail "仅支持麒麟 V10，检测到：${version:-未知}" ;;
        esac
        SYSTEM=kylin
        SYSTEM_NAME=麒麟
        ZIP_PREFIX='JM9_1.7.4-driver-kos-desktop-release'
        EXPECTED=(mwv207-dkms mwv207-dev mwv207-vaapi)
    else
        case "$version" in
            20|20.*) ;;
            *) fail "仅支持 UOS 20，检测到：${version:-未知}" ;;
        esac
        SYSTEM=uos
        SYSTEM_NAME=UOS
        ZIP_PREFIX='JM9_1.7.4-driver-uos20-desktop-release'
        EXPECTED=(mwv207-dkms com.jingjiamicro.mwv207 com.jingjiamicro.mwv207.vaapi)
    fi
    SYSTEM_VERSION=$version
}

normalize_arch() {
    case "$1" in
        aarch64|arm64) printf 'aarch64\n' ;;
        x86_64|amd64) printf 'x86_64\n' ;;
        loongarch64) printf 'loongarch64\n' ;;
        *) fail "不支持的 CPU 架构：$1" ;;
    esac
}

# GUI 只接受原生明确的状态与身份；查询失败不等于未安装。
query_gui_state() {
    local name=$1 pkg_arch=$2 query query_rc=0 installed_name installed_arch abbrev
    current='' state='' held=0 row_state=unknown
    query=$(LC_ALL=C dpkg-query -W -f='${Package}\t${Architecture}\t${db:Status-Abbrev}\t${Status}\t${Version}' "$name" 2>&1) || query_rc=$?
    if [[ $query_rc == 1 && $query == "dpkg-query: no packages found matching $name" ]]; then
        row_state=absent
        return 0
    fi
    [[ $query_rc == 0 && $query != *$'\n'* ]] || return 1
    IFS=$'\t' read -r installed_name installed_arch abbrev state current <<< "$query"
    [[ $query == "$installed_name"$'\t'"$installed_arch"$'\t'"$abbrev"$'\t'"$state"$'\t'"$current" &&
        $installed_name == "$name" && $installed_arch == "$pkg_arch" ]] || return 1
    case "$abbrev:$state" in
        'ii :install ok installed') row_state=installed ;;
        'hi :hold ok installed') row_state=installed held=1 ;;
        'rc :deinstall ok config-files') row_state=residual ;;
        'un :unknown ok not-installed') row_state=absent ;;
        'iU :install ok unpacked'|'iF :install ok half-configured'|'iW :install ok triggers-awaited'|'it :install ok triggers-pending'|'iH :install ok half-installed'|'iHR:install reinstreq half-installed') row_state=partial ;;
        *) return 1 ;;
    esac
    if [[ $row_state == absent && -z $current ]]; then return 0; fi
    [[ $current =~ ^[0-9][A-Za-z0-9.+:~-]{0,127}$ ]] && dpkg --validate-version "$current" || return 1
    if [[ $row_state == absent ]]; then current=''; fi
}

# 同一原生 Debian 比较决定 CLI / GUI 组件动作。
classify_component() {
    local rc=0
    requires_reinstall=0
    if [[ $state == 'install ok installed' || ( $MODE != cli && $state == 'hold ok installed' ) ]]; then
        shown_version=$current
        dpkg --compare-versions "$current" gt "$version" || rc=$?
        if (( rc == 0 )); then
            action=降级
        else
            [[ $MODE == cli || $rc == 1 ]] || return 1
            rc=0
            dpkg --compare-versions "$current" eq "$version" || rc=$?
            [[ $MODE == cli || $rc == 0 || $rc == 1 ]] || return 1
            if (( rc == 0 )); then action=跳过; else action=升级; fi
        fi
    elif [[ -n $current && $state != *'config-files' && $state != *'not-installed' ]]; then
        shown_version="$current（未配置完成）"
        action=修复
        case "$state" in
            *' reinstreq '*|*' half-installed') requires_reinstall=1 ;;
        esac
        dpkg --compare-versions "$current" gt "$version" || rc=$?
        [[ $MODE == cli || $rc == 0 || $rc == 1 ]] || return 1
        if (( rc == 0 )); then action=降级; fi
    else
        shown_version=未安装
        action=新装
    fi
}

gui_component_action() {
    if query_gui_state "$name" "$pkg_arch"; then
        if ! classify_component; then
            action=未知 shown_version=${current:-未知}
            GUI_BLOCKED=1
        fi
        if (( held )); then
            printf '错误：%s 存在保留状态。\n' "$name" >&2
            GUI_BLOCKED=1
            if [[ $action != 跳过 && $action != 未知 ]]; then action=冲突; fi
        fi
        if [[ $action == 降级 ]]; then
            printf '错误：%s 当前版本高于目标，禁止降级。\n' "$name" >&2
            GUI_BLOCKED=1
        fi
    else
        printf '错误：%s 状态读取异常。\n' "$name" >&2
        current='' row_state=unknown held=0 requires_reinstall=0 action=未知 shown_version=未知
        GUI_BLOCKED=1
    fi
}

# 原 CLI 可全组重装；GUI 保持正常同版本组件不变，两种策略冲突时不继续。
apply_reinstall_policy() {
    APT_OPTIONS=(--no-remove)
    if (( NEEDS_REINSTALL )); then
        if [[ $MODE != cli && ${#TO_INSTALL[@]} != ${#FILES[@]} ]]; then
            fail '修复需要全组重装，与保持正常同版本组件不变冲突；请先修复未配置的软件包。'
        fi
        APT_OPTIONS+=(--reinstall)
        TO_INSTALL=("${FILES[@]}")
        for i in "${!ACTIONS[@]}"; do
            [[ ${ACTIONS[$i]} != 跳过 ]] || ACTIONS[$i]=重装
        done
    fi
}

# 只核对 native APT 的实际动作记录，不做第二套依赖求解。
validate_gui_simulation() {
    local text=$1 i line operation package old target origin architecture key order
    local -A seen_inst=() seen_conf=()
    local summary_count=0 summary_up=0 summary_new=0 summary_reinstall=0
    local upgraded=0 newly_installed=0 reinstalled=0
    local summary_re='^([0-9]{1,6}) upgraded, ([0-9]{1,6}) newly installed, (([0-9]{1,6}) reinstalled, )?(([0-9]{1,6}) downgraded, )?([0-9]{1,6}) to remove and [0-9]+ not upgraded\.$'
    local action_re='^(Inst|Conf) ([a-z0-9][a-z0-9+.-]*)(:amd64)?( \[([^] ]+)\])? \(([^ )]+) (.+) \[(amd64|all)\]\)$'
    [[ ${#text} -le 131072 && $text != *'will be DOWNGRADED'* && $text != *'will be REMOVED'* ]] || return 1
    while IFS= read -r line; do
        if [[ $line =~ $summary_re ]]; then
            summary_count=$((summary_count + 1))
            [[ ${BASH_REMATCH[6]:-0} == 0 && ${BASH_REMATCH[7]} == 0 ]] || return 1
            summary_up=$((10#${BASH_REMATCH[1]}))
            summary_new=$((10#${BASH_REMATCH[2]}))
            summary_reinstall=$((10#${BASH_REMATCH[4]:-0}))
            continue
        fi
        case "$line" in
            'WARNING: apt does not have a stable CLI interface. Use with caution in scripts.') continue ;;
            'WARNING:'*|'Warning:'*|'W:'*|'E:'*|Remv\ *|Purg\ *) return 1 ;;
            Inst\ *|Conf\ *) ;;
            *) continue ;;
        esac
        [[ $line =~ $action_re ]] || return 1
        operation=${BASH_REMATCH[1]} package=${BASH_REMATCH[2]} old=${BASH_REMATCH[5]} target=${BASH_REMATCH[6]} origin=${BASH_REMATCH[7]} architecture=${BASH_REMATCH[8]}
        if [[ $operation == Inst ]]; then
            [[ ! -v seen_inst[$package] ]] || return 1
            seen_inst[$package]="$target $architecture $origin"
            dpkg --validate-version "$target" || return 1
            if [[ -z $old ]]; then
                newly_installed=$((newly_installed + 1))
            else
                dpkg --validate-version "$old" || return 1
                dpkg --compare-versions "$old" le "$target" || return 1
                order=0
                dpkg --compare-versions "$old" eq "$target" || order=$?
                case $order in
                    0) reinstalled=$((reinstalled + 1)) ;;
                    1) upgraded=$((upgraded + 1)) ;;
                    *) return 1 ;;
                esac
            fi
        else
            [[ ! -v seen_conf[$package] && -z $old ]] || return 1
            if [[ -v seen_inst[$package] ]]; then
                [[ ${seen_inst[$package]} == "$target $architecture $origin" ]] || return 1
            else
                # 只配置而不重新解包，仅接受已知的目标修复动作。
                local repair=0
                for i in "${!NAMES[@]}"; do
                    if [[ $package == "${NAMES[$i]}" && ${ACTIONS[$i]} == 修复 && -n ${APT_CURRENT[$i]} ]] &&
                        dpkg --compare-versions "${APT_CURRENT[$i]}" eq "$target"; then repair=1; fi
                done
                (( repair )) || return 1
            fi
            seen_conf[$package]=1
        fi
        local matched=0
        for i in "${!NAMES[@]}"; do
            [[ $package == "${NAMES[$i]}" ]] || continue
            matched=1
            [[ ${ACTIONS[$i]} != 跳过 && $target == "${VERSIONS[$i]}" && $architecture == "${ARCHITECTURES[$i]}" && $origin == local-deb ]] || return 1
            if [[ $operation == Inst ]]; then
                [[ $old == "${APT_CURRENT[$i]}" ]] || return 1
            fi
            break
        done
        # 本地 DEB 仅允许来自已核实的三个显式组件。
        if [[ $origin == local-deb && $matched == 0 ]]; then return 1; fi
    done <<< "$text"
    [[ $summary_count == 1 && $summary_up == "$upgraded" && $summary_new == "$newly_installed" && $summary_reinstall == "$reinstalled" ]] || return 1
    for key in "${!seen_inst[@]}"; do
        [[ -v seen_conf[$key] ]] || return 1
    done
    for i in "${!NAMES[@]}"; do
        [[ ${ACTIONS[$i]} == 跳过 ]] && continue
        key=${NAMES[$i]}
        [[ -v seen_conf[$key] && ( ${ACTIONS[$i]} == 修复 || -v seen_inst[$key] ) ]] || return 1
        if (( NEEDS_REINSTALL )); then [[ -v seen_inst[$key] ]] || return 1; fi
    done
}

# 仅生成本次 APT 调用使用的配置，保留系统已有 hook 及认证策略。
prepare_transaction_hook() {
    local hook="$TMP_DIR/transaction-check"
    [[ $TMP_DIR =~ ^/[A-Za-z0-9._/-]+$ && $ROOT =~ ^/[A-Za-z0-9._/-]+$ ]] || return 1
    (
        umask 077
        set -o noclobber
        printf '#!/bin/sh\n/usr/bin/python3 -I -B "%s/preflight.py" --check-local-transaction "%s/confirmed-plan.json"\nrc=$?\nif [ "$rc" -eq 0 ]; then\n    (umask 077; set -C; printf "verified\\n" > "%s/transaction-verified") || rc=19\nfi\nprintf "GPU_TRANSACTION_CHECK_RC=%%s\\n" "$rc" >&2\nexit "$rc"\n' "$ROOT" "$TMP_DIR" "$TMP_DIR" > "$hook" &&
            chmod 0700 -- "$hook" &&
            printf 'DPkg::Pre-Install-Pkgs { "%s"; };\nDPkg::Tools::Options::%s::Version "3";\n' "$hook" "$hook" > "$TMP_DIR/transaction.conf"
    )
}

# 管理员部署的批准记录绑定当前三项文件；未独立验收的构建保持关闭。
trusted_gui_deployment() (
    local path mode
    for path in /usr /usr/local /usr/local/share "$ROOT" "$ROOT/kylin"; do
        [[ -d $path && ! -L $path && $(stat -c '%u:%g:%a' -- "$path") == 0:0:755 ]] || return 1
    done
    cd -- "$ROOT" || return 1
    for path in install.sh preflight.py kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip install-approved.sha256; do
        mode=644
        [[ $path != install.sh ]] || mode=755
        [[ -f $path && ! -L $path && $(stat -c '%u:%g:%a:%h' -- "$path") == "0:0:$mode:1" ]] || return 1
    done
    [[ $(stat -c %s -- install-approved.sha256) -le 1024 ]] || return 1
    cmp -s install-approved.sha256 <(sha256sum -- install.sh preflight.py kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip)
)

main() {
ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]:-$0}")" && pwd -P) || exit 1
KERNEL=$(uname -r)
TMP_DIR='' TMP_ID='' TMP_FD='' MODE=cli INSTALL_VERIFIED=0
trap cleanup EXIT
# GUI 预览只读；实际安装仅允许已批准的固定部署。
SNAPSHOT='' CHECK_PARENT=/tmp STAGED=()
case "$#:${1:-}" in
    0:) ;;
    1:--gui-check) MODE=check ;;
    6:--gui-check)
        # 内嵌只读适配器持有快照、私有任务目录及三个预建普通文件的描述符。
        MODE=check SNAPSHOT=$2 CHECK_PARENT=$3 STAGED=("$4" "$5" "$6")
        for descriptor in "$SNAPSHOT" "$CHECK_PARENT" "${STAGED[@]}"; do
            [[ $descriptor =~ ^/proc/self/fd/[0-9]+$ ]] || fail '只读快照参数无效。'
        done
        ;;
    1:--gui) MODE=gui ;;
    *) fail '用法：./install.sh [--gui-check|--gui]' ;;
esac
if [[ $MODE != cli ]]; then
    export PATH=/usr/sbin:/usr/bin:/sbin:/bin
    # stdout 是脚本状态通道，业务日志走 stderr。
    exec 3>&1 1>&2
    if [[ $MODE == gui ]]; then
        (( EUID == 0 )) || fail '需要管理员授权。'
        [[ $ROOT == /usr/local/share/gpu-maintenance ]] || fail 'GUI 安装需要管理员部署的可信资源目录。'
        trusted_gui_deployment || fail '可信部署或当前构建的安装批准记录不符。'
        [[ ! -e $ROOT/install-pending && ! -L $ROOT/install-pending ]] || fail '存在未确认完成的安装事务，需管理员检查包状态并恢复后才能继续。'
        # 使用固定系统工具和系统原生 APT 配置，不继承调用者的 APT 配置覆盖。
        unset APT_CONFIG
        cd / || fail '无法进入固定工作目录。'
    else
        (( EUID != 0 )) || fail '只读 GUI 预览应以普通用户运行。'
    fi
fi
for tool in apt dpkg dpkg-deb dpkg-query unzip; do
    command -v "$tool" >/dev/null 2>&1 || fail "缺少必要工具：$tool"
done

identify_system
ARCH=$(normalize_arch "$(uname -m)")
DPKG_ARCH=$(dpkg --print-architecture) || fail '无法识别 DPKG 架构。'
case "$ARCH:$DPKG_ARCH" in
    aarch64:arm64|x86_64:amd64|loongarch64:loongarch64) ;;
    *) fail "CPU 与软件包架构不匹配：$ARCH / $DPKG_ARCH" ;;
esac

# 固定结构：发布包/install.sh、发布包/{kylin,uos}/*.zip。
ZIP=${SNAPSHOT:-"$ROOT/$SYSTEM/$ZIP_PREFIX-$ARCH.zip"}
[[ -f $ZIP && -r $ZIP ]] || fail "未找到当前平台的驱动压缩包：$ZIP"
if [[ $MODE == cli ]]; then
    TMP_DIR=$(mktemp -d) || fail '无法创建临时目录。'
    unzip -q -j "$ZIP" '*.deb' -d "$TMP_DIR" || fail "无法提取 DEB 软件包：$ZIP"
else
    [[ $SYSTEM:$ARCH:$DPKG_ARCH == kylin:x86_64:amd64 ]] || fail 'GUI 仅支持已验证的首发平台。'
    umask 077
    # 内嵌预览的三个必要文件由监督进程持有并负责回收；直接 CLI 预览使用私有临时目录。
    [[ $(stat -Lc %s -- "$ZIP") == 7188231 ]] || fail '发布资源尺寸不符。'
    if [[ -z $SNAPSHOT ]]; then
        TMP_DIR=$(mktemp -d /tmp/tmp.XXXXXXXXXX) || fail '无法创建临时目录。'
        exec {TMP_FD}<"$TMP_DIR" || fail '无法打开私有工作目录。'
        TMP_ID=$(stat -Lc '%d:%i' -- "/proc/self/fd/$TMP_FD") || fail '无法核实临时目录。'
        trap 'exit 15' TERM INT HUP
        head -c 7188232 -- "$ZIP" > "$TMP_DIR/driver.zip" || fail '无法复制驱动资源。'
        ZIP="$TMP_DIR/driver.zip"
    else
        TMP_DIR=$(readlink -f -- "$CHECK_PARENT") || fail '无法解析私有工作目录。'
        [[ -d $TMP_DIR && ! -L $TMP_DIR && $(stat -Lc '%d:%i:%u:%a' -- "$TMP_DIR") == "$(stat -Lc '%d:%i' -- "$CHECK_PARENT"):$EUID:700" ]] || fail '临时目录身份已变化。'
    fi
    # 首发仅接受独立核实的发布 ZIP，未批准内容在 native 解压前拒绝。
    printf '%s  %s\n' '69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13' "$ZIP" | sha256sum -c --status || fail '发布资源校验失败。'
    unzip -tq "$ZIP" >/dev/null || fail '发布 ZIP 完整性检查失败。'
    if [[ $MODE == check ]]; then printf 'GPU_GUI_ZIP_CHECKED_V1\n' >&3; fi
    if [[ -z $SNAPSHOT ]]; then
        unzip -n -q -j "$ZIP" '*.deb' -d "/proc/self/fd/$TMP_FD" || fail '无法提取 DEB 软件包。'
    else
        release_files=(mwv207-dev_1.7.4-0kylin1_amd64.deb mwv207-dkms_1.7.4-0kylin1_all.deb mwv207-vaapi_1.6.2-0kylin1_amd64.deb)
        for i in "${!release_files[@]}"; do
            file="$TMP_DIR/${release_files[$i]}"
            fd=${STAGED[$i]}
            [[ -f $file && ! -L $file && $(stat -Lc '%d:%i:%u:%a:%h:%s' -- "$file") == "$(stat -Lc '%d:%i' -- "$fd"):$EUID:600:1:0" ]] || fail '解压文件身份异常。'
            unzip -p "$ZIP" "$ZIP_PREFIX-$ARCH/${release_files[$i]}" > "$fd" || fail '无法提取 DEB 软件包。'
            [[ ! -L $file && $(stat -Lc '%d:%i:%s' -- "$file") == "$(stat -Lc '%d:%i:%s' -- "$fd")" ]] || fail '解压文件身份已变化。'
        done
    fi
fi
# CLI 与 GUI 均使用原生 unzip / dpkg-deb 业务路径。

shopt -s nullglob
FILES=("$TMP_DIR"/*.deb)
(( ${#FILES[@]} == ${#EXPECTED[@]} )) || fail "驱动包组件数量异常：预期 ${#EXPECTED[@]} 个，实际 ${#FILES[@]} 个。"

if [[ $MODE != cli ]]; then
    before_status=$(sha256sum /var/lib/dpkg/status) || fail '无法查询包状态摘要。'
fi
NAMES=() VERSIONS=() ARCHITECTURES=() INSTALLED=() ACTIONS=() TO_INSTALL=() APT_TARGETS=() APT_CURRENT=()
NEEDS_REINSTALL=0 GUI_BLOCKED=0 GROUP_DATA=0
condition_rows=''
manifest_fields=()
for file in "${FILES[@]}"; do
    [[ -f $file && -r $file ]] || fail "软件包不可读取：$file"
    if [[ $MODE != cli ]]; then
        # 固定发布包的 DEB 内容必须与已核实清单一致，才交给 native 解析工具。
        case "${file##*/}" in
            mwv207-dev_1.7.4-0kylin1_amd64.deb) expected_sha=f213ca2b377986cf297e2041b87bd12db13fc5a7de97cfe6f53c58879f7863ca ;;
            mwv207-dkms_1.7.4-0kylin1_all.deb) expected_sha=9ad86c0ef27ff7265094ce62a788d6bc1bbb2aa38507fa76130d357ae938bb57 ;;
            mwv207-vaapi_1.6.2-0kylin1_amd64.deb) expected_sha=2199579c61d38a379636a57ca62202b9e4fe7c54edb3cf8639b9303d21308f77 ;;
            *) fail '解压得到非预期组件。' ;;
        esac
        [[ ! -L $file ]] || fail 'DEB 文件身份异常。'
        printf '%s  %s\n' "$expected_sha" "$file" | sha256sum -c --status || fail 'DEB 摘要不匹配。'
    fi
    dpkg-deb --info "$file" >/dev/null 2>&1 &&
        dpkg-deb --contents "$file" >/dev/null 2>&1 || fail "软件包格式异常：${file##*/}"

    name=$(dpkg-deb -f "$file" Package) || fail "无法读取包名：${file##*/}"
    version=$(dpkg-deb -f "$file" Version) || fail "无法读取版本：${file##*/}"
    pkg_arch=$(dpkg-deb -f "$file" Architecture) || fail "无法读取软件包架构：${file##*/}"
    [[ -n $name && -n $version ]] || fail "软件包元信息不完整：${file##*/}"
    case "$pkg_arch:$DPKG_ARCH" in
        all:*|arm64:arm64|amd64:amd64|loongarch64:loongarch64) ;;
        *) fail "驱动包架构不匹配：$name ($pkg_arch)" ;;
    esac

    known=0
    for expected in "${EXPECTED[@]}"; do
        [[ $name != "$expected" ]] || known=1
    done
    (( known )) || fail "驱动包包含非预期组件：$name"
    for prior in "${NAMES[@]}"; do
        [[ $prior != "$name" ]] || fail "存在重复组件：$name"
    done

    if [[ $MODE == cli ]]; then
        current=$(dpkg-query -W -f='${Version}' "$name" 2>/dev/null || true)
        state=$(dpkg-query -W -f='${Status}' "$name" 2>/dev/null || true)
        classify_component
        if [[ $action == 降级 ]]; then
            if [[ $state == 'install ok installed' ]]; then
                fail "$name 已安装版本 $current 高于目标 $version，禁止降级。"
            fi
            fail "$name 当前异常状态中的版本 $current 高于目标 $version，禁止降级。"
        fi
    else
        [[ $version =~ ^[0-9][A-Za-z0-9.+:~-]{0,127}$ ]] && dpkg --validate-version "$version" || fail "$name 目标版本异常。"
        gui_component_action
        apt_current=''
        if [[ $row_state == installed || $row_state == partial ]]; then apt_current=$current; fi
        APT_CURRENT+=("$apt_current")
        size=$(stat -Lc %s -- "$file") || fail '无法读取 DEB 大小。'
        digest=$(sha256sum -- "$file") || fail '无法读取 DEB 摘要。'
        [[ ${digest%% *} == "$expected_sha" ]] || fail 'DEB 内容已变化。'
        manifest_fields+=("$name" "$file" "$expected_sha")
        installed_size=$(dpkg-deb -f "$file" Installed-Size) || fail '无法读取安装空间。'
        data_size=$(dpkg-deb --fsys-tarfile "$file" | wc -c) || fail '无法读取 DEB 数据大小。'
        [[ $installed_size =~ ^[0-9]{1,9}$ && $data_size =~ ^[0-9]+$ && $data_size -le 134217728 ]] || fail 'DEB 空间数据异常。'
        GROUP_DATA=$((GROUP_DATA + data_size))
        (( GROUP_DATA <= 268435456 )) || fail 'DEB 累计数据超过限制。'
        printf -v condition_row 'GPU_GUI_ROW_V1\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
            "$name" "$version" "$pkg_arch" "$size" "${digest%% *}" "$installed_size" "$data_size" "$current" "$row_state" "$held" "$action" "$requires_reinstall"
        if [[ $MODE == check ]]; then printf '%s' "$condition_row" >&3; fi
        condition_rows+="$condition_row"
    fi
    if (( requires_reinstall )); then NEEDS_REINSTALL=1; fi

    NAMES+=("$name")
    VERSIONS+=("$version")
    ARCHITECTURES+=("$pkg_arch")
    INSTALLED+=("$shown_version")
    ACTIONS+=("$action")
    [[ $action == 跳过 ]] || TO_INSTALL+=("$file")
    if [[ $MODE != cli && $action == 跳过 ]]; then
        # APT 对同版本本地 DEB 可能误判降级；约束已经核实的已装完整版本。
        APT_TARGETS+=("$name=$current")
    else
        APT_TARGETS+=("$file")
    fi
done

for expected in "${EXPECTED[@]}"; do
    found=0
    for name in "${NAMES[@]}"; do
        [[ $name != "$expected" ]] || found=1
    done
    (( found )) || fail "缺少驱动组件：$expected"
done

if [[ $MODE != cli ]]; then
    if [[ $MODE == check ]]; then printf 'GPU_GUI_DEB_CHECKED_V1\n' >&3; fi
    (( ! GUI_BLOCKED )) || fail '组件状态异常或动作不安全，禁止安装。'
fi
# 模拟与正式安装使用同一组选项；禁止为解决依赖而删除已有软件包。
apply_reinstall_policy

printf '\n========================================\n'
printf '       MWV207 驱动统一安装程序\n'
printf '========================================\n'
printf '\n[1/4] 本机环境\n操作系统：%s %s\nCPU 架构：%s\n软件包架构：%s\n包管理器：APT（apt install）\n内核版本：%s\n' \
    "$SYSTEM_NAME" "$SYSTEM_VERSION" "$ARCH" "$DPKG_ARCH" "$KERNEL"
printf '\n[2/4] 驱动包匹配\n匹配结果：成功\n驱动组件：%s 个\n来源：%s\n' "${#NAMES[@]}" "$ZIP_PREFIX-$ARCH.zip"
printf '\n[3/4] 安装计划\n'
component_plan=$(
    if [[ $MODE == cli ]]; then
        printf '组件名称\t已安装版本\t目标版本\t操作\n'
        for i in "${!NAMES[@]}"; do
            printf '%s\t%s\t%s\t%s\n' "${NAMES[$i]}" "${INSTALLED[$i]}" "${VERSIONS[$i]}" "${ACTIONS[$i]}"
        done
    else
        printf '组件名称\t已安装版本\t目标版本\t架构\t操作\n'
        for i in "${!NAMES[@]}"; do
            printf '%s\t%s\t%s\t%s\t%s\n' "${NAMES[$i]}" "${INSTALLED[$i]}" "${VERSIONS[$i]}" "${ARCHITECTURES[$i]}" "${ACTIONS[$i]}"
        done
    fi
)
printf '%s\n' "$component_plan" | if command -v column >/dev/null 2>&1; then column -t -s $'\t'; else cat; fi
if (( NEEDS_REINSTALL )); then
    if [[ $MODE == cli ]]; then
        printf '\n检测到需要重新解包的驱动组件；本次将对已安装的同版本驱动组件一并重装。\n'
    else
        printf '\n检测到需要重新解包的驱动组件；已核实没有需要保持不变的正常同版本组件。\n'
    fi
fi

# 未发生安装时，只说明版本一致，不输出“安装成功”。
if (( ${#TO_INSTALL[@]} == 0 )); then
    printf '\n[4/4] 无需安装\n'
    printf '结果：%s 个驱动软件包均已安装且版本与发布包一致。\n' "${#NAMES[@]}"
    printf '本次没有执行安装、升级或修复操作。\n'
    printf '提示：该结果仅表示软件包状态正常，不代表设备驱动功能已经验证。\n'
    if [[ $MODE != cli ]]; then
        [[ $(sha256sum /var/lib/dpkg/status) == "$before_status" ]] || fail '包状态已变化，请重新检测。'
        exit 21
    fi
    exit 0
fi

if [[ $MODE == cli ]]; then
    [[ -t 0 ]] || fail '非交互终端禁止执行安装。'
    (( EUID == 0 )) || fail '需要管理员权限，请使用 sudo ./install.sh 重新执行。'
fi

# 允许 APT 的 _apt 用户读取已校验的本地驱动包。
if [[ $MODE != check ]]; then
    chmod 0755 -- "$TMP_DIR" || fail '无法设置临时目录权限。'
    chmod 0644 -- "${FILES[@]}" || fail '无法设置驱动包读取权限。'
fi

# CLI 仍提交全部本地包；GUI 用本地变更包及已装同版约束共同锁定目标。
# 正常安装路径不强制重装；需要修复半安装状态时使用上方的 --reinstall。
printf '\n正在进行 APT 依赖检查及模拟安装...\n'
if [[ $MODE != cli ]]; then
    APT_OPTIONS+=(-o APT::Get::allow-downgrades=false -o APT::Get::allow-remove-essential=false -o APT::Get::allow-change-held-packages=false -o APT::Get::force-yes=false -o APT::Get::AllowUnauthenticated=false -o Acquire::AllowInsecureRepositories=false -o Acquire::AllowDowngradeToInsecureRepositories=false)
fi
simulate() {
    local -a preview_options=()
    if [[ $MODE != cli ]]; then preview_options=(--no-download -o Dir::Cache::pkgcache= -o Dir::Cache::srcpkgcache=); fi
    LC_ALL=C apt install --simulate "${APT_OPTIONS[@]}" "${preview_options[@]}" -- "${APT_TARGETS[@]}" 3>&-
}
if ! simulation=$(simulate 2>&1); then
    printf '%s\n' "$simulation" >&2
    fail 'APT 模拟检查失败，尚未执行安装。请检查上面的依赖或软件源错误；如软件源索引过旧，请先运行 sudo apt update 后重试。'
fi
printf '\nAPT 完整安装计划（包含依赖）：\n%s\n' "$simulation"
printf '\n预检查完成：%s 个驱动组件需要处理；新增或升级的依赖详见上方 APT 计划。\n' "${#TO_INSTALL[@]}"
printf '依赖来源：系统已配置的软件源；需要时将联网下载。\n'

if [[ $MODE != cli ]]; then
    [[ $(sha256sum /var/lib/dpkg/status) == "$before_status" ]] || fail '包状态已变化，请重新检测。'
    [[ ${#simulation} -le 131072 ]] || fail 'APT 计划过长，无法完整展示。'
    validate_gui_simulation "$simulation" || fail 'APT 计划含降级或删除、组件身份不符或动作无法核实，禁止 GUI 安装。'
    # 确认数据与模拟结果同源，不从可能截断的日志恢复。
    plan=$(printf '操作系统：%s %s\nCPU / 软件包架构：%s / %s\n内核：%s\n发布资源：%s\n\n%s\n\nAPT 完整安装计划（包含依赖）：\n%s\n\n禁止降级及删除。依赖可能联网，仅允许通过 APT 认证的依赖。\n模拟不能代替实际磁盘空间、锁和事务检查；安装前仍需核实。安装后需手动重启验证。\n' "$SYSTEM_NAME" "$SYSTEM_VERSION" "$ARCH" "$DPKG_ARCH" "$KERNEL" "$ZIP_PREFIX-$ARCH.zip" "$component_plan" "$simulation")
    (( $(printf '%s' "$plan" | wc -c) <= 131072 )) || fail '完整计划过长，禁止确认。'
    if [[ $MODE == gui ]]; then
        # 确认前绑定可信依赖索引中的包摘要；确认后再检查，不以新内容替换确认记录。
        transaction_data=$(printf '%s' "$simulation" | /usr/bin/python3 -I -B "$ROOT/preflight.py" \
            --prepare-transaction-manifest "${before_status%% *}" "${manifest_fields[@]}") || fail '无法核实确认计划的事务或依赖来源。'
    fi
    encoded_plan=$(printf '%s' "$plan" | base64 -w0) || fail '无法编码安装计划。'
    printf 'GPU_GUI_PLAN_V1 %s\n' "$encoded_plan" >&3
    if [[ $MODE == check ]]; then
        printf 'GPU_GUI_PREVIEW_COMPLETE_V1\n' >&3
        exit 0
    fi
    printf 'GPU_GUI_CONFIRM_V1\n' >&3
fi
printf '\n[4/4] 用户确认\n是否按以上 APT 计划安装/更新驱动及所需依赖？[y/N]: '
IFS= read -r answer || answer=''
if [[ $answer != y && $answer != Y ]]; then
    printf '已取消，未执行安装。\n'
    [[ $MODE == cli ]] || exit 15
    exit 0
fi
if [[ $MODE == gui ]]; then
    if ! after_simulation=$(simulate 2>&1) || [[ $after_simulation != "$simulation" || $(sha256sum /var/lib/dpkg/status) != "$before_status" ]]; then
        printf 'APT 计划或包状态已变化，请重新检测并确认。\n' >&2
        exit 18
    fi
    # 确认后先复核实际安装条件，再准备本轮事务检查。
    condition_rc=0
    printf 'GPU_GUI_ZIP_CHECKED_V1\n%sGPU_GUI_DEB_CHECKED_V1\n' "$condition_rows" |
        /usr/bin/python3 -I -B "$ROOT/preflight.py" --check-execution-conditions "${before_status%% *}" || condition_rc=$?
    case "$condition_rc" in
        0) ;;
        12) printf '安装前基本磁盘空间不足。\n' >&2; exit 12 ;;
        13) printf '包管理器正在使用，请稍后重新检测。\n' >&2; exit 13 ;;
        18) printf '包状态已变化，请重新检测并确认。\n' >&2; exit 18 ;;
        *) printf '无法核实安装前基本条件。\n' >&2; exit 19 ;;
    esac
    # 使用确认前保存的目标摘要生成实际事务核对数据，不能由安装时的文件重新定义批准内容。
    if ! after_transaction_data=$(printf '%s' "$simulation" | /usr/bin/python3 -I -B "$ROOT/preflight.py" \
        --prepare-transaction-manifest "${before_status%% *}" "${manifest_fields[@]}") || [[ $after_transaction_data != "$transaction_data" ]]; then
        printf '确认的事务清单已变化。\n' >&2
        exit 18
    fi
    # 只保存本轮事务数据；系统 APT 配置保持不变。
    [[ $TMP_DIR =~ ^/tmp/tmp\.[A-Za-z0-9]+$ && ! -L $TMP_DIR && $(stat -Lc '%d:%i:%u:%g:%a' -- "$TMP_DIR") == "$TMP_ID:0:0:755" ]] || exit 19
    (set -o noclobber; printf '%s' "$transaction_data" > "/proc/self/fd/$TMP_FD/confirmed-plan.json") || exit 19
    prepare_transaction_hook || exit 19
    APT_OPTIONS+=(-c "$TMP_DIR/transaction.conf")
    trusted_gui_deployment || exit 19
    # 持久保留未完成事务，即使 GUI 或系统重启也不能直接重复安装。
    mark_install_pending || { printf '无法可靠保存安装记录，尚未执行安装。\n' >&2; exit 19; }
    printf 'GPU_GUI_INSTALLING_V1\n' >&3
    # 进入 APT 后禁止由 GUI 取消；所有异常只能按可能部分完成处理。
    trap - TERM INT HUP
fi

printf '\n正在通过 APT 安装驱动软件包及所需依赖...\n'
DEBIAN_FRONTEND=noninteractive apt install --assume-yes "${APT_OPTIONS[@]}" -- "${APT_TARGETS[@]}" 3>&- ||
    fail 'APT 安装失败。请检查上面的依赖、下载或驱动配置日志，并使用 dpkg --audit 查看未完成的软件包。'

if [[ $MODE == gui ]]; then
    [[ -f $TMP_DIR/transaction-verified && ! -L $TMP_DIR/transaction-verified && $(<"$TMP_DIR/transaction-verified") == verified ]] || fail '未取得实际事务核对证据。'
    /usr/bin/python3 -I -B "$ROOT/preflight.py" --verify-transaction-result "$TMP_DIR/confirmed-plan.json" || fail '确认计划中的组件或依赖实际状态验证失败。'
    audit=$(LC_ALL=C dpkg --audit 2>&1) || fail '安装后的 DPKG 审计失败。'
    [[ -z $audit ]] || fail '仍有未完成的软件包，请检查 DPKG 审计结果。'
    LC_ALL=C apt-get check -o Dir::Cache::pkgcache= -o Dir::Cache::srcpkgcache= 3>&- || fail '安装后的 APT 依赖检查失败，需管理员处理。'
fi

printf '\n========================================\n              安装结果\n========================================\n'
for i in "${!NAMES[@]}"; do
    actual=$(dpkg-query -W -f='${Version}' "${NAMES[$i]}" 2>/dev/null || true)
    state=$(dpkg-query -W -f='${Status}' "${NAMES[$i]}" 2>/dev/null || true)
    if [[ $MODE != cli ]]; then
        identity=$(LC_ALL=C dpkg-query -W -f='${Package}\t${Architecture}' "${NAMES[$i]}" 2>&1) || fail "${NAMES[$i]} 安装身份验证失败。"
        [[ $identity == "${NAMES[$i]}"$'\t'"${ARCHITECTURES[$i]}" && $state == 'install ok installed' ]] &&
            dpkg --validate-version "$actual" && dpkg --compare-versions "$actual" eq "${VERSIONS[$i]}" || fail "${NAMES[$i]} 安装状态、架构或版本验证失败。"
        printf '%s：版本符合预期（%s）\n' "${NAMES[$i]}" "$actual"
    elif [[ $state == 'install ok installed' && $actual == "${VERSIONS[$i]}" ]]; then
        printf '%s：版本符合预期（%s）\n' "${NAMES[$i]}" "$actual"
    else
        fail "${NAMES[$i]} 验证失败（状态=${state:-未知}，版本=${actual:-未知}）。"
    fi
done

if [[ $MODE == gui ]]; then
    # 清理及持久化成功后才允许向 GUI 和日志报告成功。
    INSTALL_VERIFIED=1
    trap - EXIT
    cleanup
fi
printf '\n========================================\n'
printf 'MWV207 驱动软件包安装成功！\n'
printf '请重启计算机，使新驱动生效。\n'
printf '提示：重启后仍需验证模块加载与设备功能。\n'
printf '========================================\n'
if [[ $MODE == gui ]]; then
    printf 'GPU_GUI_SUCCESS_V1\n' >&3
fi
}

# 被测试加载时只提供上述业务函数；产品以固定脚本字节执行 main。
if [[ -z ${BASH_SOURCE[0]:-} || ${BASH_SOURCE[0]} == "$0" ]]; then
    main "$@"
fi
