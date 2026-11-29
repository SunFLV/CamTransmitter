#!/usr/bin/env bash
#
# M1 的验收脚本：建立 adb 隧道，用 ffplay 播放手机发过来的裸 H.264 流。
#
# 用法：
#   tools/dev/ffplay-tunnel.sh [--usb | --wifi [ip]] [--serial <sn>] [--port <n>]
#
#   --usb            建 `adb forward` 隧道，ffplay 连 127.0.0.1:<port>（默认）
#   --wifi [ip]      不建隧道，直接连手机局域网 IP 的 <port>；不给 ip 就从
#                    adb 里那台无线设备的序列号推
#   --serial <sn>    显式指定设备序列号（多设备时用）
#   --port <n>       端口，默认 27183
#
# 前置：
#   1. 手机打开 USB 调试（或无线调试），连好
#   2. ./gradlew installDebug && adb shell am start -n com.camtransmitter/.MainActivity
#   3. 在 App 里点「开始」
#   4. 跑这个脚本
#
# 通过标准：ffplay 窗口里出现实时画面。
#
# ⚠️ 是 `adb forward`，不是 `adb reverse`。这两个方向相反，很容易搞混：
#
#     adb forward tcp:27183 tcp:27183   PC 上监听 27183  →  转发到手机的 27183  ← 我们要的
#     adb reverse tcp:27183 tcp:27183   手机上监听 27183  →  转发到 PC 的 27183
#
# 我们的 App 是**服务端**（手机监听、PC 连接），所以必须用 forward。
# 用 reverse 的话 adbd 会先占住手机上的 27183，App 再去 bind 同一个端口就会
# EADDRINUSE 启动失败。scrcpy 用的也是 forward。
#
# ⚠️ 所有 adb 调用都必须带 `-s <serial>`。这台机器上除了手机还挂着一个 offline 的
# emulator-5562，不带 -s 的 adb 命令会直接以 "more than one device/emulator" 失败。

set -euo pipefail

PORT="${PORT:-27183}"
TRANSPORT=usb
WIFI_HOST=""
SERIAL=""
ADB="${ADB:-${ANDROID_HOME:-C:\\Android}/platform-tools/adb.exe}"

usage() {
    sed -n '3,20p' "$0" | sed 's/^# \{0,1\}//'
    exit "${1:-0}"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --usb)     TRANSPORT=usb; shift ;;
        --wifi)    TRANSPORT=wifi; shift
                   # 后面那个 host 是可选的，别把下一个选项当成 host 吃掉
                   if [ $# -gt 0 ] && [ "${1#--}" = "$1" ]; then WIFI_HOST="$1"; shift; fi ;;
        --serial)  SERIAL="${2:?--serial 后面要跟序列号}"; shift 2 ;;
        --port)    PORT="${2:?--port 后面要跟端口号}"; shift 2 ;;
        -h|--help) usage 0 ;;
        *) echo "未知参数：$1" >&2; usage 2 ;;
    esac
done

if [ ! -x "$ADB" ] && ! command -v "$ADB" >/dev/null 2>&1; then
    echo "找不到 adb：$ADB" >&2
    echo "先 source tools/env.sh，或用 ADB=/path/to/adb 指定" >&2
    exit 1
fi

# 从 `adb devices` 里挑一个序列号。
#   usb  → 序列号里不含冒号（无线是 ip:port），且不是模拟器
#   wifi → 序列号形如 ip:port；给了 host 就只认匹配的那个
pick_serial() {
    local want="$1" host="${2:-}"
    "$ADB" devices | awk -v want="$want" -v host="$host" '
        NR == 1                    { next }   # 表头 "List of devices attached"
        $2 != "device"             { next }   # 只挑状态正常的，跳过 offline/unauthorized
        $1 ~ /^emulator-/          { next }   # 模拟器不算
        want == "usb"  && $1 ~ /:/ { next }   # USB 序列号里没有冒号
        want == "wifi" && $1 !~ /:/ { next }  # 无线的序列号是 ip:port
        host != "" && index($1, host) != 1 { next }
        { print $1; exit }
    '
}

echo "== 1. 检查设备 =="
"$ADB" devices -l

if [ -z "$SERIAL" ]; then
    SERIAL="$(pick_serial "$TRANSPORT" "$WIFI_HOST")"
fi

if [ -z "$SERIAL" ]; then
    echo "" >&2
    echo "没找到可用的${TRANSPORT}设备。" >&2
    if [ "$TRANSPORT" = "usb" ]; then
        echo "  - 未检测到     -> 换数据线/换个 USB 口，确认手机弹出了「允许 USB 调试吗」" >&2
        echo "  - unauthorized -> 在手机上点「允许」" >&2
        echo "  - offline      -> 拔插一次数据线" >&2
        echo "  - 想走无线     -> 用 --wifi，先 adb connect <手机IP>:<端口>" >&2
    else
        echo "  - 先 adb connect <手机IP>:<端口>，配对用 adb pair（两个端口不一样）" >&2
    fi
    exit 1
fi

state="$("$ADB" -s "$SERIAL" get-state 2>/dev/null || true)"
if [ "$state" != "device" ]; then
    echo "设备 $SERIAL 的状态是 '${state:-未检测到}'，不是 'device'" >&2
    exit 1
fi

echo ""
echo "== 2. 设备：$SERIAL（$TRANSPORT）=="

if [ "$TRANSPORT" = "usb" ]; then
    echo "== 3. 建立隧道 (PC:${PORT} -> 手机:${PORT}) =="
    # 清掉遗留的 reverse 规则：如果之前误建过 reverse，它会占住手机上的这个端口，
    # App 就会以 EADDRINUSE 启动失败。
    "$ADB" -s "$SERIAL" reverse --remove-all 2>/dev/null || true
    "$ADB" -s "$SERIAL" forward "tcp:${PORT}" "tcp:${PORT}"
    "$ADB" -s "$SERIAL" forward --list
    TARGET="tcp://127.0.0.1:${PORT}"
else
    # 无线直连：App 监听 0.0.0.0，不需要隧道。序列号是 ip:port，取冒号前那段。
    [ -n "$WIFI_HOST" ] || WIFI_HOST="${SERIAL%%:*}"
    echo "== 3. 无线直连 ${WIFI_HOST}:${PORT}（不建隧道）=="
    TARGET="tcp://${WIFI_HOST}:${PORT}"
fi

echo ""
echo "== 4. 播放 =="
echo "    （记得先在手机上点 App 里的「开始」）"
echo ""

# 注意这里**不能**加 -probesize 32。H.264 解复用器要靠读 SPS 才能确定分辨率，
# 只给 32 字节的探测预算会让 avformat_find_stream_info 拿不到尺寸，
# 结果就是「dimensions not set」/ 一帧都解不出来。
# 低延迟靠下面的 nobuffer + low_delay 就够了。
exec ffplay \
    -f h264 \
    -fflags nobuffer \
    -flags low_delay \
    -framedrop \
    -window_title "CamTransmitter" \
    "$TARGET"
