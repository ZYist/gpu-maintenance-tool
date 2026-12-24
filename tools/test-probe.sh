#!/usr/bin/env bash
# 本轮普通用户只读测试，入口 cwd 为 run 目录。
capture_baseline() {
    timeout -k 2s 60s /usr/bin/python3 -I -B source/tools/phase02-baseline.py
}

with_baseline() {
    set -eo pipefail
    # These are process-local (entry shell), not function locals: EXIT from a
    # signal trap may unwind the function before the EXIT trap runs.
    phase=$1; rc=0; child=''
    shift
    if [[ $OSTYPE == linux* && ( -e ../.phase02-worker-pending || -L ../.phase02-worker-pending ) ]]; then
        echo OWNED_CHILDREN_PREVIOUS_RUN_UNCONFIRMED
        echo 'VM exclusive ownership UNKNOWN; stop subsequent runs and confirm all owned workers are gone.'
        exit 125
    fi
    before="baseline-$phase-before.json"; after="baseline-$phase-after.json"
    capture_baseline >"$before" || { echo BASELINE_UNREADABLE; exit 1; }
    if [[ $phase == test ]]; then
        [[ -s baseline-build-after.json && -s baseline-build-before.json ]] || { echo BASELINE_MISSING; exit 1; }
        cmp -s baseline-build-before.json baseline-build-after.json && cmp -s baseline-build-after.json "$before" || { echo BASELINE_CHANGED; exit 1; }
    fi
    confirmed=no; pending=''; interrupted=no; wait_interrupted=no
    finish_baseline() {
        rc=$?
        trap - EXIT
        trap '' TERM INT HUP
        # A supervisor exit code alone never proves the worker was reaped.
        if [[ $confirmed != yes ]]; then
            echo OWNED_CHILDREN_UNKNOWN_POST_UNAVAILABLE
            echo 'VM exclusive ownership UNKNOWN; stop subsequent runs and confirm all owned workers are gone.'
            exit 125
        fi
        # Post checks have their own budget, after worker descendants are gone.
        if [[ -n ${asset_hash:-} ]]; then post_work "$rc" || rc=1; fi
        if ! capture_baseline >"$after"; then
            echo BASELINE_AFTER_UNAVAILABLE; rc=1
        elif ! cmp -s "$before" "$after"; then
            echo BASELINE_CHANGED; rc=1
        fi
        sha256sum "$before" "$after" || rc=1
        if [[ -n $pending ]] && ! rmdir -- "$pending"; then
            echo OWNED_CHILDREN_GUARD_NOT_RELEASED
            rc=125
        fi
        exit "$rc"
    }
    interrupt_baseline() {
        interrupted=yes; wait_interrupted=yes
        if [[ -n $child ]]; then
            if [[ $OSTYPE == msys* || $OSTYPE == cygwin* ]]; then
                trap '' TERM INT HUP
                kill -TERM -- "-$child" 2>/dev/null || true
                sleep .5
                kill -KILL -- "-$child" 2>/dev/null || true
            else
                kill -TERM "$child" 2>/dev/null || true
            fi
        fi
    }
    trap finish_baseline EXIT
    trap interrupt_baseline TERM INT HUP
    if [[ $OSTYPE == msys* || $OSTYPE == cygwin* ]]; then
        timeout() { command timeout --foreground "$@"; }
        export -f timeout
        # Git Bash local fixtures only: all nested timeouts share the job group.
        set -m
        (set +m; set -eo pipefail; "$@") &
    else
        # The runs directory guard survives supervisor/entry crashes. Never
        # automatically remove an unknown predecessor's guard or start work.
        pending=../.phase02-worker-pending
        if ! mkdir -m 700 -- "$pending"; then
            echo OWNED_CHILDREN_PREVIOUS_RUN_UNCONFIRMED
            exit 125
        fi
        printf 'Pending run: %s phase=%s\n' "$PWD" "$phase"
        status_file="worker-$phase.status"
        export -f $(declare -F | awk '{print $3}')
        local limit=1100  # Full reserves bounded time for additional real paths; no desktop in QtOnly
        [[ $phase != build ]] || limit=300
        if [[ $phase == test && ${2:-} == QtOnly ]]; then limit=420; fi
        # Exclusive status file, FD 3 passed only to supervisor, not to worker.
        (set -C; exec /usr/bin/python3 -I -B source/tools/phase02-process.py "$limit" /bin/bash --noprofile --norc -c 'set -eo pipefail; "$@"' worker "$@" 3>"$status_file") &
    fi
    child=$!
    if [[ $interrupted == yes ]]; then interrupt_baseline; fi
    while :; do
        wait_interrupted=no; rc=0
        wait "$child" || rc=$?
        [[ $wait_interrupted == yes ]] || break
    done
    child=''
    trap '' TERM INT HUP
    if [[ $OSTYPE == msys* || $OSTYPE == cygwin* ]]; then
        # This is solely the existing local fixture path, not a Linux proof.
        if [[ $rc != 125 ]]; then confirmed=yes; fi
    elif [[ $rc == 0 && -f $status_file && ! -L $status_file ]]; then
        record=$(cat -- "$status_file")
        if [[ $record =~ ^REAPED\ (0|[1-9][0-9]{0,2})$ ]] && (( 10#${BASH_REMATCH[1]} <= 255 )) && printf '%s\n' "$record" | cmp -s - "$status_file"; then
            rc=${BASH_REMATCH[1]}
            confirmed=yes
            printf 'SUPERVISOR_CONFIRMED worker_rc=%s\n' "$rc"
        fi
    fi
    if [[ $interrupted == yes && $confirmed == yes ]]; then rc=124; fi
    exit "$rc"
}

# Real assets remain outside test/ (only evidence is collected by SCP).
asset_source_path() {
    if [[ ${GPU_DRIVER_ASSET:-} != /* || $GPU_DRIVER_ASSET == */ || $GPU_DRIVER_ASSET == *//* ||
          $GPU_DRIVER_ASSET == *[[:cntrl:]]* || $GPU_DRIVER_ASSET == */./* || $GPU_DRIVER_ASSET == */../* ]]; then
        echo ASSET_PATH_REQUIRED >&2
        return 1
    fi
    if [[ ${GPU_DRIVER_ASSET##*/} != JM9_1.7.4-driver-kos-desktop-release-x86_64.zip ]]; then
        echo ASSET_NOT_APPROVED >&2
        return 1
    fi
    printf '%s\n' "$GPU_DRIVER_ASSET"
}

asset_identity() {
    local file=$1 parent=$1 next
    [[ -f $file && ! -L $file ]] || return 1
    while [[ $parent != / && $parent != . ]]; do
        [[ ! -L $parent ]] || return 1
        next=$(dirname -- "$parent")
        [[ $next != "$parent" ]] || break
        parent=$next
    done
    stat -c '%d:%i:%s:%y:%z' -- "$file"
}

asset_matches() {
    if [[ $OSTYPE == linux* ]]; then
        local configured
        configured=$(asset_source_path) || return 1
        [[ $1 == "$configured" ]] || return 1
        timeout -k 2s 15s /usr/bin/python3 -I -B source/tools/phase02-assets.py source "$2"
        return
    fi
    local file=$1 expected=$2 before after digest
    before=$(asset_identity "$file") || return 1
    # Hash through stdin so unusual path characters cannot alter digest parsing.
    digest=$(sha256sum < "$file") || return 1
    after=$(asset_identity "$file") || return 1
    [[ ${digest%% *} == "$expected" && $before == "$after" ]] || return 1
    printf '%s\n' "$before"
}

prepare_test_assets() (
    set -eo pipefail
    local source=$1 expected=$2 dest=$3 parent size identity bytes inodes bundle copy
    if [[ $OSTYPE == linux* ]]; then
        local configured
        configured=$(asset_source_path) || exit 1
        [[ $source == "$configured" && $dest == assets/real ]] || exit 1
        /usr/bin/python3 -I -B source/tools/phase02-assets.py prepare "$expected"
        exit
    fi
    [[ $expected =~ ^[0-9a-f]{64}$ ]] || { echo ASSET_HASH_INVALID; exit 1; }
    identity=$(asset_matches "$source" "$expected") || { echo ASSET_MISMATCH; exit 1; }
    parent=$(dirname -- "$dest")
    [[ -d $parent && ! -L $parent && ! -e $dest && ! -L $dest ]] || exit 1
    size=$(stat -c '%s' -- "$source")
    [[ $size =~ ^[0-9]{1,10}$ && $size -gt 0 && $size -le 134217728 ]] || exit 1
    bytes=$(LC_ALL=C df -Pk "$parent" | awk 'NR==2 {print $4}') || { echo ASSET_SPACE_UNKNOWN; exit 1; }
    inodes=$(LC_ALL=C df -Pi "$parent" | awk 'NR==2 {print $4}') || { echo ASSET_SPACE_UNKNOWN; exit 1; }
    [[ $bytes =~ ^[0-9]{1,15}$ && $inodes =~ ^[0-9]{1,15}$ ]] || { echo ASSET_SPACE_UNKNOWN; exit 1; }
    # Two bounded ZIPs plus 16 MiB safety margin, and all directories on the destination FS.
    (( bytes >= (2 * size + 16777216 + 1023) / 1024 )) || { echo ASSET_SPACE; exit 1; }
    (( inodes >= 16 )) || { echo ASSET_INODES; exit 1; }
    printf 'ASSET_BUDGET available_kib=%s available_inodes=%s copy_bytes=%s\n' "$bytes" "$inodes" "$((2 * size))"
    umask 077
    mkdir -- "$dest"
    trap 'rc=$?; if (( rc != 0 )); then rm -rf -- "$dest"; fi; exit "$rc"' EXIT
    trap 'exit 124' TERM INT
    for bundle in default '中文 空格'; do
        mkdir -p -- "$dest/$bundle/kylin"
        copy="$dest/$bundle/kylin/$(basename -- "$source")"
        (ulimit -f "$(((size + 1023) / 1024))"; cp -P -- "$source" "$copy") || { echo ASSET_SHORT_WRITE; exit 1; }
        [[ $(stat -c '%s' -- "$copy") == "$size" ]] && asset_matches "$copy" "$expected" >/dev/null || { echo ASSET_SHORT_WRITE; exit 1; }
    done
    mkdir -- "$dest/no-package"
    [[ $(asset_matches "$source" "$expected") == "$identity" ]] || { echo ASSET_MISMATCH; exit 1; }
)

asset_evidence() {
    if [[ $OSTYPE == linux* ]]; then
        local configured
        configured=$(asset_source_path) || return 1
        [[ $1 == "$configured" && $3 == assets/real ]] || return 1
        timeout -k 2s 20s /usr/bin/python3 -I -B source/tools/phase02-assets.py evidence "$2"
        return
    fi
    local source=$1 expected=$2 root=$3 bundle file
    printf 'asset_sha256=%s\n' "$expected"
    asset_matches "$source" "$expected" || return 1
    for bundle in default '中文 空格'; do
        file="$root/$bundle/kylin/$(basename -- "$source")"
        asset_matches "$file" "$expected" || return 1
    done
    local entries
    [[ -d $root/no-package && ! -L $root/no-package && -d $root/../fake && ! -L $root/../fake ]] || return 1
    entries=$(find "$root/no-package" -mindepth 1 -print -quit) || return 1
    [[ -z $entries ]]
}

validate_ctest_log() {
    /usr/bin/python3 -I -B source/tools/phase02-ctest.py log "$1" test/ctest.log
}

run_ctest_checked() {
    local suite=${1:-} rc=0 case_name required_result=PASS row entry fixture_dir sample
    local i
    local -a names=(phase1-gui phase1-system phase1-backend phase1-log phase2-archive phase2-backend phase2-plan)
    if [[ $OSTYPE == linux* ]]; then /usr/bin/python3 -I -B source/tools/phase02-ctest.py registration; fi
    (cd build && ctest -N) | tee test/ctest-list.log
    [[ $(grep -Ec 'Test +#[0-9]+:' test/ctest-list.log) == ${#names[@]} ]] || return 1
    for i in "${!names[@]}"; do
        grep -Eq "Test +#$((i+1)): ${names[i]}$" test/ctest-list.log || return 1
    done
    local -a selection=()
    unset GPU_PHASE2_FAST
    if [[ -n $suite ]]; then
        case "$suite" in phase1-gui|phase1-system|phase1-backend|phase1-log|phase2-archive|phase2-backend|phase2-plan) ;; *) echo FAST_SUITE_UNKNOWN; return 1;; esac
        (cd build && ctest -N -R "^$suite$") | tee test/ctest-fast-list.log
        local matched
        matched=$(grep -Ec 'Test +#[0-9]+:' test/ctest-fast-list.log || true)
        [[ $matched != 0 ]] || { echo FAST_SUITE_EMPTY; return 1; }
        [[ $matched == 1 ]] && grep -Eq "Test +#[0-9]+: $suite$" test/ctest-fast-list.log || { echo FAST_SUITE_NOT_UNIQUE; return 1; }
        selection=(-R "^$suite$")
        export GPU_PHASE2_FAST=1
        printf 'FAST_ONLY=%s\n' "$suite" | tee test/FAST_ONLY
    fi
    (cd build && ctest --output-on-failure -V "${selection[@]}") 2>&1 | tee test/ctest-console.log || rc=$?
    cp build/Testing/Temporary/LastTest.log test/ctest.log
    if grep -Fq 'No tests were found' test/ctest-console.log; then echo FAST_SUITE_EMPTY; return 1; fi
    printf 'CTest exit=%s\n' "$rc"
    [[ $rc == 0 ]] || exit "$rc"
    validate_ctest_log "$suite" || return 1
    if [[ $OSTYPE == linux* ]]; then /usr/bin/python3 -I -B source/tools/phase02-ctest.py registration || return 1; fi

if [[ -z $suite || $suite == phase1-log ]]; then
# Select only this invocation's uniquely created evidence directory, never an old sample.
mapfile -t fixture_dirs < <(sed -n 's/^QINFO *: LogTest::initTestCase() LOG_FIXTURE_DIR=\(attempt-[A-Za-z0-9]\{6\}\)$/\1/p' test/ctest.log)
[[ ${#fixture_dirs[@]} == 1 ]]
fixture_dir="test/log-fixtures/${fixture_dirs[0]}"
[[ -d $fixture_dir && ! -L $fixture_dir ]]
for sample in pressure.txt pressure-during.txt snapshot.txt; do
    [[ -f "$fixture_dir/$sample" && ! -L "$fixture_dir/$sample" && -s "$fixture_dir/$sample" ]]
    grep -Fq "日志已达到保留上限，较早记录已丢弃。" "$fixture_dir/$sample"
    grep -Fq "模拟数据／非实测" "$fixture_dir/$sample"
    if grep -Eq "FAKE-(PASS|TOKEN|PEM|OVERSIZE)|fixture-not-a-secret" "$fixture_dir/$sample"; then exit 1; fi
done
sha256sum "$fixture_dir/pressure.txt" "$fixture_dir/pressure-during.txt" "$fixture_dir/snapshot.txt" | tee test/log-fixtures.sha256
fi
if grep -Fq 'QProcess: Destroyed while process' test/ctest.log; then
    printf 'QProcess destroyed while running\n'
    exit 1
fi
    local count=${#names[@]}
    [[ -z $suite ]] || count=1
    [[ $(grep -Ec '^Test Passed\.$' test/ctest.log) == $count ]]
    grep -Eq "100% tests passed, 0 tests failed out of $count$" test/ctest-console.log
}

baseline() {
    local audit
    audit=$(timeout -k 2s 15s /usr/bin/dpkg --audit) || return 1
    printf 'dpkg audit: %s\n' "$audit"
    timeout -k 2s 10s /usr/bin/dpkg-query -W libqt5core5a libqt5widgets5 || return 1
    [[ -z $audit ]]
}
post_work() {
    local rc=$1
    if [[ $phase == build ]]; then
        { printf '%s\n' "$asset_hash"; asset_matches "$(asset_source_path)" "$asset_hash"; } >asset-build-after.txt || return 1
        cmp -s asset-build-before.txt asset-build-after.txt || return 1
        return 0
    fi
    asset_source=$(asset_source_path) || return 1
    if ! baseline >test/system-after.txt || ! cmp test/system-before.txt test/system-after.txt; then
        printf '系统 Qt 或 dpkg audit 前后不一致\n'
        rc=1
    fi
    { printf '%s\n' "$asset_hash"; asset_matches "$asset_source" "$asset_hash"; } >test/asset-source-after.txt || rc=1
    if ! cmp -s asset-build-after.txt test/asset-source-after.txt; then rc=1; fi
    if ! asset_evidence "$asset_source" "$asset_hash" assets/real >test/asset-after.txt || ! cmp -s test/asset-before.txt test/asset-after.txt; then
        echo ASSET_CHANGED
        rc=1
    fi
    if [[ ! -s test/asset-before.txt && ( -e assets || -L assets ) ]]; then
        # A killed prepare may not have registered a root identity. Never guess
        # ownership or delete it by path. The unique private run is quarantined.
        printf '%s\n' 'ASSET_INCOMPLETE_ISOLATED: preserve this run; inspect owned identity before any manual cleanup.' | tee test/ASSET_INCOMPLETE_ISOLATED
        rc=1
    fi
    printf 'test elapsed=%ss exit=%s\n' "$SECONDS" "$rc"
    printf 'test exit=%s\n' "$rc"
    [[ $rc == "$1" ]]
}

sdk_activate() {
    local activation digest
    # Preserve trailing newlines and execute the exact bytes checked, not a reopened path.
    activation=$(cat source/tools/activate-qt-sdk.sh && printf '.') || return 1
    activation=${activation%.}
    digest=$(printf '%s' "$activation" | sha256sum) || return 1
    [[ ${digest%% *} == d1d9eff5f2ea94ff171e25d635c241339c3cbdb93dc0fbe3ffbca59701205b81 ]] || { echo SDK_ACTIVATION_MISMATCH; return 1; }
    eval "$activation"
}

compile_run() {
    local asset_hash=$1
    local asset_source
    asset_source=$(asset_source_path) || return 1
    { printf '%s\n' "$asset_hash"; asset_matches "$asset_source" "$asset_hash"; } >asset-build-before.txt || return 1
    sdk_activate
    uname -a; g++ --version; cmake --version; qmake -v
    cmake -S source -B build -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=/usr/bin/c++
    cmake --build build -j2
    /usr/bin/python3 -I -B source/tools/phase02-ctest.py registration
}

run_tests() {
mode=${1:-Real}
asset_hash=$2
fast_suite=${3:-}
case "$mode" in QtOnly|Real|Full) ;; *) exit 2 ;; esac
if [[ $mode != QtOnly ]]; then
    timeout -k 2s 60s /usr/bin/python3 -I -B source/tools/phase02-baseline.py --desktop >test/desktop-baseline.json
    export DISPLAY="${GPU_TEST_DISPLAY:-:0}" XAUTHORITY="${GPU_TEST_XAUTHORITY:-$HOME/.Xauthority}"
    export DBUS_SESSION_BUS_ADDRESS="${GPU_TEST_DBUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}"
fi
sdk_activate
ulimit -c 0
pid=''
asset_source=$(asset_source_path) || return 1
cleanup() {
    rc=$?
    trap - EXIT
    # jobs 仅包含当前脚本启动且仍未结束的子进程。
    if [[ -n $pid ]] && jobs -pr | grep -Fxq "$pid"; then
        kill "$pid" 2>/dev/null || true
        for i in {1..10}; do
            jobs -pr | grep -Fxq "$pid" || break
            sleep .1
        done
        if jobs -pr | grep -Fxq "$pid"; then kill -KILL "$pid" 2>/dev/null || true; fi
        wait "$pid" 2>/dev/null || true
    fi
    exit "$rc"
}
baseline >test/system-before.txt
trap cleanup EXIT
trap 'exit 124' TERM INT
{ printf '%s\n' "$asset_hash"; asset_matches "$asset_source" "$asset_hash"; } >test/asset-source.txt
cmp -s asset-build-before.txt asset-build-after.txt && cmp -s asset-build-after.txt test/asset-source.txt || { echo ASSET_CHANGED; exit 1; }
mkdir -m 700 assets
mkdir -m 700 assets/fake
prepare_test_assets "$asset_source" "$asset_hash" assets/real
asset_evidence "$asset_source" "$asset_hash" assets/real >test/asset-before.pending
mv -- test/asset-before.pending test/asset-before.txt
export GPU_PHASE2_REAL_ASSETS="$PWD/assets/real" GPU_PHASE2_FAKE_ASSETS="$PWD/assets/fake" GPU_PHASE2_ASSET_SHA256="$asset_hash"
printf 'DesktopMode=%s\n' "$mode"
(cd source && sha256sum -c source.sha256) | tee test/source-verify.log
sha256sum -c build-inputs.sha256 | tee test/build-verify.log
sha256sum build/gpu-maintenance-tool >test/binary.sha256
{
    printf 'UID='; id -u
    [[ $(id -u) != 0 && $(id -u) == "$(id -ru)" ]]
    qmake -v
    [[ $(qmake -query QT_VERSION) == 5.12.12 ]]
    g++ --version
    cmake --version
    for tool in qmake g++ cmake ctest uname dpkg; do command -v "$tool"; done
    printf 'CPU='; /usr/bin/uname -m
    printf 'DEB='; /usr/bin/dpkg --print-architecture
    grep -E '^(ID|ID_LIKE|NAME|PRETTY_NAME|VERSION_ID)=' /etc/os-release
    if [[ $mode != QtOnly ]]; then
        for tool in xdotool import identify xdpyinfo xwininfo wmctrl /usr/bin/python3; do command -v "$tool"; done
        timeout 5s xdpyinfo | grep -E 'dimensions:|resolution:'
    else
        printf 'SKIP desktop environment (QtOnly)\n'
    fi
} >test/environment.txt
run_ctest_checked "$fast_suite"
if [[ $mode == QtOnly ]]; then
    sha256sum -c test/binary.sha256
    sha256sum -c build-inputs.sha256
    (cd source && sha256sum -c source.sha256)
    exit 0
fi

# CTest 后重新确认会话仍活跃且未锁定，再运行桌面探针。
timeout -k 2s 60s /usr/bin/python3 -I -B source/tools/phase02-baseline.py --desktop >test/desktop-pre-input.json
/usr/bin/python3 -E source/tests/test_atspi.py --self-test | tee test/input-guard-self-test.log

# X11 的中文窗口标题需要 UTF-8 locale；原生包查询仍使用其固定 locale。
export LC_ALL=C.UTF-8
# One deadline per operation: search/PID and capture/geometry/identify are
# bounded together, not merely the first command in each sequence.
locate() {
    timeout "$1" bash -ec '
        window=$(xdotool search --sync --onlyvisible --all --pid "$1" --name "$2")
        [[ $window =~ ^[0-9]+$ ]]
        owner=$(xdotool getwindowpid "$window")
        [[ $owner == "$1" ]]
        printf "%s\n" "$window"
    ' bash "$pid" "$2"
}
guard() {
    jobs -pr | grep -Fxq "$pid" || return 1
    timeout -k 1s 5s bash -ec '
        pid=$1; window=$2; title=$3; key=$4
        candidate=$(xdotool search --onlyvisible --all --pid "$pid" --name "$title")
        owner=$(xdotool getwindowpid "$window")
        [[ $candidate == "$window" && $owner == "$pid" ]]
        xdotool windowactivate --sync "$window"
        active=$(xdotool getactivewindow)
        # getwindowfocus (without -f) resolves the actual X input focus to its
        # top-level window. Active alone is not enough, e.g. a screen locker.
        focus=$(xdotool getwindowfocus)
        raw=$(xdotool getwindowfocus -f)
        printf "focus observation target=%s active=%s focus=%s raw=%s pid=%s\n" "$window" "$active" "$focus" "$raw" "$pid"
        active_owner=$(xdotool getwindowpid "$active")
        focus_owner=$(xdotool getwindowpid "$focus")
        [[ $active == "$window" && $active_owner == "$pid" ]]
        [[ $focus == "$window" && $focus_owner == "$pid" ]]
        # Recheck both identities immediately before issuing any key.
        active=$(xdotool getactivewindow)
        focus=$(xdotool getwindowfocus)
        [[ $active == "$window" && $focus == "$window" ]]
        case "$key" in
            "") ;;
            WM_DELETE_WINDOW) wmctrl -ic "$(printf "0x%x" "$window")" ;;
            Tab|Shift+Tab|Escape) /usr/bin/python3 -E source/tests/test_atspi.py --window-key "$pid" "$window" "$key" ;;
            *) exit 1 ;;
        esac
        printf "focus guard passed unique window=%s active=%s focus=%s pid=%s key=%s\n" "$window" "$active" "$focus" "$pid" "$key"
    ' bash "$pid" "$1" "$2" "${3:-}"
}
capture() {
    guard "$1" "$2"
    timeout 5s bash -eo pipefail -c '
        pid=$1; window=$2; title=$3; output=$4; expected=$5
        candidate=$(xdotool search --onlyvisible --all --pid "$pid" --name "$title")
        owner=$(xdotool getwindowpid "$window")
        [[ $candidate == "$window" && $owner == "$pid" ]]
        import -window "$window" "$output"
        [[ -s $output ]]
        image=$(identify -format "%wx%h" "$output")
        actual=$(xdotool getwindowgeometry --shell "$window" | awk -F= '\''$1=="WIDTH"{w=$2}$1=="HEIGHT"{h=$2}END{print w "x" h}'\'')
        printf "screenshot=%s window=%s logical=%s image=%s actual=%s\n" "$output" "$window" "$expected" "$image" "$actual"
        [[ $image == "$actual" && $actual == "$expected" ]]
    ' bash "$pid" "$1" "$2" "$3" "$4"
}

marker() {
    timeout "$1" bash -ec 'until grep -Fxq -- "$1" "$2"; do kill -0 "$3"; sleep .05; done' bash "$2" "$log" "$pid"
}
normal_close() {
    guard "$window" "$1" "$2"
    for i in {1..50}; do
        kill -0 "$pid" 2>/dev/null || break
        sleep .1
    done
    if kill -0 "$pid" 2>/dev/null; then
        printf 'normal close timeout: %s pid=%s still alive after 5 seconds\n' "$3" "$pid"
        ps -p "$pid" -o pid,stat,comm || true
        timeout 2s xdotool getactivewindow || true
        timeout 2s xdotool getwindowfocus getwindowname || true
        timeout 2s xwininfo -id "$window" || true
        exit 1
    fi
    local close_rc=0
    wait "$pid" || close_rc=$?
    printf '%s normal close rc=%s pid=%s\n' "$3" "$close_rc" "$pid"
    pid=''
    [[ $close_rc == 0 ]]
}

# 独立现场只读查询，不 source 文件，不使用应用平台规则。
os_field() {
    awk -v key="$1" 'index($0,"=") && substr($0,1,index($0,"=")-1)==key {v=substr($0,index($0,"=")+1); sub(/\r$/,"",v); if (substr(v,1,1)=="\"" && substr(v,length(v),1)=="\"") v=substr(v,2,length(v)-2); else if(substr(v,1,1)==sprintf("%c",39) && substr(v,length(v),1)==sprintf("%c",39)) v=substr(v,2,length(v)-2)} END{print v}' /etc/os-release
}
export QT_QPA_PLATFORM=xcb
title='^显卡维护工具 v0\.1\.0$'
real_window() {
    local size=$1 image=$2 close_key=$3
    log=$4
    shift 4
    build/gpu-maintenance-tool --desktop-test "$@" >"$log" 2>&1 &
    pid=$!
    printf 'real size=%s app pid=%s\n' "$size" "$pid"
    window=$(locate 8s "$title")
    marker 15s DESKTOP_STATE
    [[ $(grep -Fxc DESKTOP_STATE "$log") == 1 ]]
    local name version cpu deb
    name=$(os_field PRETTY_NAME)
    version=$(os_field VERSION_ID)
    cpu=$(/usr/bin/uname -m)
    deb=$(/usr/bin/dpkg --print-architecture)
    [[ -n $name && -n $version && -n $cpu && -n $deb ]]
    printf 'independent live comparison size=%s os_name=%s os_version=%s cpu=%s deb=%s\n' "$size" "$name" "$version" "$cpu" "$deb"
    for expected in 'platform=xcb' "size=$size" "os_name=$name" "os_version=$version" "cpu=$cpu" "deb=$deb" 'status=无法安装' 'install=0' 'refresh=1' 'details=1' 'mode=real' 'task_id=1' 'current=待预检' 'target=待预检' 'package=待预检' 'gpu=未知（本阶段不验证真实 GPU）' 'reason=驱动包缺失、不唯一或不可读；期望文件：kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip。请核对发布目录后重新检测。 '; do
        grep -Fx -- "$expected" "$log"
    done
    for field in style logical_dpi device_pixel_ratio; do
        grep -E "^$field=.+$" "$log" | tee -a test/environment.txt
    done
    capture "$window" "$title" "$image" "$size"
    normal_close "$title" "$close_key" "real size=$size"
}
# WM 快捷键 Alt+F4 无定向等价物；正常关闭用指定窗口的 WM_DELETE_WINDOW，
# 与 Qt 控件定向 Escape/Tab 的键盘测试分开记录。
real_window 1000x680 test/real-default.png WM_DELETE_WINDOW test/real-detection.log
if [[ $mode == Full ]]; then
    real_window 800x560 test/real-min.png WM_DELETE_WINDOW test/real-min-detection.log --test-size 800x560
fi
printf 'SKIP other DPI/theme: only current desktop measured; no system configuration changed\n' | tee -a test/environment.txt

# 独立 PyAT-SPI 流程不使用 Debug stdout；必要按键经自产窗口及语义焦点守卫。
{
    test -r "$XAUTHORITY"
    test -S "${DBUS_SESSION_BUS_ADDRESS#unix:path=}"
    test -O "${DBUS_SESSION_BUS_ADDRESS#unix:path=}"
    command -v wmctrl gdbus /usr/bin/python3
    /usr/bin/python3 --version
    /usr/bin/python3 -c 'import ctypes, gi, pyatspi; gi.require_version("Gtk", "3.0"); gi.require_version("Gdk", "3.0"); from gi.repository import Gtk, Gdk; ctypes.CDLL("libX11.so.6"); ctypes.CDLL("libXRes.so.1"); print(pyatspi.__file__, "Gtk/Gdk and X11/XRes available")'
    /usr/bin/dpkg-query -W at-spi2-core python3-pyatspi
    timeout 5s gdbus call --session --dest org.a11y.Bus --object-path /org/a11y/bus --method org.a11y.Bus.GetAddress
    timeout 5s wmctrl -d
} | tee test/atspi-environment.txt
timeout -k 1s 12s /usr/bin/python3 -E source/tests/test_atspi.py --grab-timeout-test | tee test/x11-grab-timeout.log
mkdir test/atspi
for size in 1000x680 800x560 1200x760; do
    printf 'AT-SPI real size=%s\n' "$size"
    timeout -k 5s 90s /usr/bin/python3 -E source/tests/test_atspi.py build/gpu-maintenance-tool "test/atspi/$size" "$size" \
        2>&1 | tee "test/atspi/$size.console.log"
    test -s "test/atspi/$size/results.json"
done
# Full adds independently launched, explicitly simulated windows; Real coverage above is unchanged.
if [[ $mode == Full ]]; then
    mark='（模拟数据／非实测）'
    fake_title='^显卡维护工具 v0\.1\.0（模拟数据／非实测）$'
    detail_title='^逐包计划（模拟数据／非实测）$'
    for scenario in ready blocked mixed; do
        log="test/fake-$scenario.log"
        args=(--fake-scenario "$scenario" --desktop-test)
        if [[ $scenario == mixed ]]; then args+=(--test-open-details); fi
        build/gpu-maintenance-tool "${args[@]}" >"$log" 2>&1 &
        pid=$!
        printf 'fake scenario=%s app pid=%s\n' "$scenario" "$pid"
        window=$(locate 8s "$fake_title")
        marker 15s DESKTOP_STATE
        status='无法安装'; details=1; current='混合版本'; target='1.1'; package='模拟计划有效'; reason='模拟降级阻断'
        case "$scenario" in
            ready) status='模拟计划就绪（不可安装）'; current='1.0'; reason='模拟计划有效，本阶段未开放安装' ;;
            blocked) details=1; current='未知'; target='未知'; package='无有效计划'; reason='模拟阻断：无有效计划' ;;
        esac
        for expected in 'platform=xcb' 'size=1000x680' 'mode=fake' 'task_id=1' 'install=0' 'refresh=1' "details=$details" \
            "status=$status$mark" "os_name=模拟银河麒麟$mark" "os_version=V10$mark" "cpu=x86_64$mark" "deb=amd64$mark" \
            "current=$current$mark" "target=$target$mark" "package=$package$mark" "gpu=未知（本阶段不验证真实 GPU）$mark" "reason=$reason $mark"; do
            grep -Fx -- "$expected" "$log"
        done
        [[ $(grep -c '^log_line=' "$log") == 2 ]]
        [[ $(grep '^log_line=' "$log" | grep -Fc '[模拟数据／非实测]') == 2 ]]
        if grep '^log_line=' "$log" | grep -Fq '[真实]'; then exit 1; fi
        [[ $(grep -Fxc DESKTOP_STATE "$log") == 1 ]]
        if [[ $scenario == mixed ]]; then
            marker 5s DESKTOP_DETAILS
            detail=$(locate 5s "$detail_title")
            [[ $detail != "$window" ]]
            for expected in "details_title=逐包计划$mark" 'details_rows=3' 'details_columns=5' \
                'details_headers=包名|当前版本|目标版本|DEB 架构|动作' \
                'details_row=fake-dkms|1.0|1.1|amd64|升级' 'details_row=fake-user|1.1|1.1|amd64|无动作' \
                'details_row=fake-tools|1.2|1.1|amd64|降级（阻止）' "details_reason=模拟降级阻断 $mark"; do
                grep -Fx -- "$expected" "$log"
            done
            [[ $(grep -c '^details_row=' "$log") == 3 && $(grep -Fxc DESKTOP_DETAILS "$log") == 1 ]]
            capture "$detail" "$detail_title" test/fake-mixed-details.png 760x420
            marker 5s DETAILS_FOCUS=packageTable
            [[ $(grep "^DETAILS_FOCUS=" "$log" | tail -1) == DETAILS_FOCUS=packageTable ]]
            guard "$detail" "$detail_title" Tab
            marker 5s DETAILS_FOCUS=closeDetailsButton
            [[ $(grep "^DETAILS_FOCUS=" "$log" | tail -1) == DETAILS_FOCUS=closeDetailsButton ]]
            guard "$detail" "$detail_title" Shift+Tab
            timeout 5s bash -ec 'until [[ $(grep "^DETAILS_FOCUS=" "$1" | tail -1) == DETAILS_FOCUS=packageTable ]]; do sleep .05; done' bash "$log"
            return_count=$(grep -c '^DETAILS_FOCUS_RETURN=planDetailsButton$' "$log" || true)
            guard "$detail" "$detail_title" Escape
            # Observe the actual WM focus return, without activating the main window to fake it.
            timeout 5s bash -ec '
                until ! xdotool search --onlyvisible --all --pid "$1" --name "$3" >/dev/null 2>&1 \
                    && [[ $(xdotool getactivewindow) == "$2" ]] \
                    && [[ $(xdotool getwindowpid "$2") == "$1" ]] \
                    && [[ $(xdotool getwindowfocus) == "$2" ]] \
                    && [[ $(grep -c "^DETAILS_FOCUS_RETURN=planDetailsButton$" "$4" || true) -gt $5 ]]; do sleep .05; done
                printf "details closed; focus returned window=%s pid=%s\n" "$2" "$1"
            ' bash "$pid" "$window" "$detail_title" "$log" "$return_count"
        fi
        capture "$window" "$fake_title" "test/fake-$scenario.png" 1000x680
        normal_close "$fake_title" WM_DELETE_WINDOW "fake scenario=$scenario"
    done

    log=test/fake-log-stress.log
    build/gpu-maintenance-tool --desktop-test --fake-scenario mixed --test-log-stress >"$log" 2>&1 &
    pid=$!
    printf 'fake synthetic log stress app pid=%s\n' "$pid"
    window=$(locate 8s "$fake_title")
    marker 15s DESKTOP_STATE
    for expected in 'platform=xcb' 'size=1000x680' 'mode=fake' 'task_id=1' 'install=0' 'refresh=1' 'details=1' \
        "status=无法安装$mark" "os_name=模拟银河麒麟$mark" "os_version=V10$mark" "cpu=x86_64$mark" "deb=amd64$mark" \
        "current=混合版本$mark" "target=1.1$mark" "package=模拟计划有效$mark" "gpu=未知（本阶段不验证真实 GPU）$mark" "reason=模拟降级阻断 $mark"; do
        grep -Fx -- "$expected" "$log"
    done
    marker 30s DESKTOP_LOG_STATE
    [[ $(grep -Fxc DESKTOP_STATE "$log") == 1 && $(grep -Fxc DESKTOP_LOG_STATE "$log") == 1 ]]
    for expected in 'stress_source=synthetic (non-measured)' 'stress_task_id=1' 'stress_oversized_chunks=132' \
        'stress_heartbeat_interval_ms=20' 'stress_pending_units=0' 'stress_unfinished_units=0' \
        'stress_truncated=1' 'stress_visible=1' 'stress_readonly=1' 'stress_export=1' \
        'stress_drained=1' 'stress_bounds=1' 'stress_source_marked=1'; do
        grep -Fx -- "$expected" "$log"
    done
    # Numeric values must be actual, unique and within their bounds.
    numeric() {
        local value
        value=$(sed -n "s/^$1=//p" "$log")
        [[ $value =~ ^[0-9]{1,8}$ ]]
        (( 10#$value >= $2 && 10#$value <= $3 ))
        printf '%s=%s\n' "$1" "$value"
    }
    numeric stress_bytes 2097152 4000000
    numeric stress_lines 6000 6400
    numeric stress_heartbeat_ticks 5 2000
    numeric stress_heartbeat_max_gap_ms 1 999
    numeric stress_elapsed_ms 1 29999
    numeric stress_retained_units 1 524288
    numeric stress_blocks 1 5000
    numeric stress_largest_batch 1 16384
    if grep -Eq 'FAKE-(TOKEN|OVERSIZE)|DESKTOP_LOG_CHECK_FAILED|DESKTOP_DETAILS' "$log"; then exit 1; fi
    capture "$window" "$fake_title" test/fake-log-stress.png 1000x680
    normal_close "$fake_title" WM_DELETE_WINDOW 'fake synthetic log stress'
fi
sha256sum -c test/binary.sha256
sha256sum -c build-inputs.sha256
(cd source && sha256sum -c source.sha256)

}

main() {
    set -eo pipefail
    mode=${1:-Real}; asset_hash=${2:-}; fast_suite=${3:-}
    [[ $# -ge 2 && $# -le 3 && $asset_hash =~ ^[0-9a-f]{64}$ ]] || exit 2
    case "$mode" in QtOnly|Real|Full) ;; *) exit 2 ;; esac
    [[ -z $fast_suite || $mode == QtOnly ]] || exit 2
    with_baseline test run_tests "$mode" "$asset_hash" "$fast_suite"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then main "$@"; fi
