#!/usr/bin/env bash
# 仅在开发进程内使用本地麒麟 Qt SDK，不替换系统运行库。
qt_sdk_root="${GPU_QT_SDK_ROOT:-$HOME/work/gpu-maintenance-tool/sdk/qt5-5.12.12-update6/root}"
if [[ $qt_sdk_root != /* || $qt_sdk_root == *[:\;]* || $qt_sdk_root == *[[:cntrl:]]* ]]; then
    printf 'Qt SDK 根目录必须是有效的本地绝对路径。\n' >&2
    return 1
fi
qt_sdk_root=$(cd -P -- "$qt_sdk_root" && printf '%s.' "$PWD") || return 1
qt_sdk_root=${qt_sdk_root%.}
if [[ $qt_sdk_root == *[:\;]* || $qt_sdk_root == *[[:cntrl:]]* ]]; then
    printf 'Qt SDK 实际目录不能包含路径列表分隔符或控制字符。\n' >&2
    return 1
fi
qt_sdk_lib="$qt_sdk_root/usr/lib/x86_64-linux-gnu"
if [[ ! -f "$qt_sdk_lib/cmake/Qt5/Qt5Config.cmake" ]]; then
    printf '未找到本地 Qt SDK：%s\n' "$qt_sdk_root" >&2
    return 1
fi
export PATH="$qt_sdk_root/usr/lib/qt5/bin:$PATH"
export LD_LIBRARY_PATH="$qt_sdk_lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LIBRARY_PATH="$qt_sdk_lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
export QT_PLUGIN_PATH="$qt_sdk_lib/qt5/plugins"
export CMAKE_PREFIX_PATH="$qt_sdk_root/usr${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
export PKG_CONFIG_PATH="$qt_sdk_lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export PKG_CONFIG_SYSROOT_DIR="$qt_sdk_root"
