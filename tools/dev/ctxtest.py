#!/usr/bin/env python3
"""CamTransmitter 线路协议（v1）的测试客户端。

`ffplay -f h264` 只能验裸流那半边，协议这半边在那条路上完全没有覆盖 ——
握手、帧头、控制通道、`evt:state` 回灌，全靠这个脚本。

用法：
    py -3 -X utf8 tools/dev/ctxtest.py 192.168.1.64:27183
    py -3 -X utf8 tools/dev/ctxtest.py 192.168.1.64:27183 --set fps=24 --set bitrate=4000000
    py -3 -X utf8 tools/dev/ctxtest.py 192.168.1.64:27183 --dump /tmp/proto.h264 --keyframe

它做四件事：
  1. 走一遍握手，把手机回的 JSON（设备名 / 当前设置 / 能力表）摊开
  2. 按帧包格式收流，统计各类型的包数、关键帧数、pts 跨度
  3. 发控制命令，把手机回的 `evt:state` / `evt:error` 原样打印
  4. 判读三件最容易出错的事，见文件末尾的「判读」

`--dump` 写出来的是**重建的 Annex-B 裸流**（按收到的顺序把 type=1 配置包和 type=0 视频包
依次倒进去），所以 `ffprobe` 应该能直接解 —— 这是「协议路径搬的字节和裸流路径一模一样」的证据。
"""

import argparse
import json
import socket
import struct
import sys
import time

# Windows 控制台默认是 GBK，判读部分的 ✓/✗ 会直接抛 UnicodeEncodeError，
# 把工具打断在最后一步（前面的数据都白采了）。和 h264-nals.py 一样显式切 UTF-8。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, OSError):
        pass

PROTOCOL_VERSION = 1
MAGIC_REQUEST = b"CTXP"
MAGIC_RESPONSE = b"CTXV"

TYPE_VIDEO = 0
TYPE_CONFIG = 1
TYPE_CONTROL = 2
TYPE_PING = 3
TYPE_PONG = 4

FLAG_KEY_FRAME = 0x01

# 只对 type=1 配置包有意义：置位表示这段配置是 HEVC，清位是 H.264。
# **解码器初始化只认这个位**，不认握手里的 codec，也不认 `evt:state.settings.hdr` ——
# 两边是独立的消息，配置包完全可能先到（见 docs/protocol.md）。
FLAG_CODEC_HEVC = 0x02

# type(1) + flags(1) + reserved(2) + ptsUs(8) + size(4)，小端
HEADER = struct.Struct("<BBHQi")
# magic(4) + version(1) + codec(1) + reserved(2) + jsonLength(4)
HANDSHAKE_HEAD = struct.Struct("<4sBBBBI")

CODEC_NAMES = {0: "h264", 1: "h265"}

TYPE_NAMES = {
    TYPE_VIDEO: "视频",
    TYPE_CONFIG: "配置",
    TYPE_CONTROL: "控制",
    TYPE_PING: "ping",
    TYPE_PONG: "pong",
}


def recv_exact(sock, n):
    """读满 n 字节。对端关闭返回 None。"""
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def handshake(sock, flags):
    sock.sendall(MAGIC_REQUEST + bytes([PROTOCOL_VERSION, flags]))

    head = recv_exact(sock, HANDSHAKE_HEAD.size)
    if head is None:
        return None
    magic, version, codec, _r1, _r2, json_len = HANDSHAKE_HEAD.unpack(head)

    if magic != MAGIC_RESPONSE:
        raise SystemExit(f"握手响应魔数不对：{magic!r}，期望 {MAGIC_RESPONSE!r}")
    if version != PROTOCOL_VERSION:
        raise SystemExit(f"协议版本不一致：手机 {version}，脚本 {PROTOCOL_VERSION}")

    payload = recv_exact(sock, json_len) if json_len else b""
    if payload is None:
        return None

    return {
        "version": version,
        "codec": CODEC_NAMES.get(codec, f"未知({codec})"),
        "json": json.loads(payload.decode("utf-8")),
    }


def send_control(sock, obj):
    body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    sock.sendall(HEADER.pack(TYPE_CONTROL, 0, 0, 0, len(body)) + body)


def send_ping(sock):
    sock.sendall(HEADER.pack(TYPE_PING, 0, 0, 0, 0))


def parse_set(pairs):
    """`--set fps=24` → {"fps": 24}。值按字面量猜类型。"""
    out = {}
    for pair in pairs:
        key, sep, raw = pair.partition("=")
        if not sep:
            raise SystemExit(f"--set 要写成 key=value，收到：{pair}")
        out[key] = coerce(raw)
    return out


def coerce(raw):
    low = raw.lower()
    if low in ("true", "false"):
        return low == "true"
    if low == "null":
        return None
    try:
        return int(raw)
    except ValueError:
        pass
    try:
        return float(raw)
    except ValueError:
        return raw


def describe_evt(evt):
    """把一条控制事件压成一行，供最后的时间线用。

    「手机端改了设置 → PC 这边收不收得到」是双向同步的验收点，
    而 `--quiet` 会把逐条打印关掉 —— 所以时间线**无条件**输出。
    """
    name = evt.get("evt", "?")
    parts = [name]
    if evt.get("seq") is not None:
        parts.append(f"seq={evt['seq']}")
    else:
        parts.append("seq=null")  # 手机端自己改的，或接入时的初始状态
    if name == "state":
        parts.append("ok" if evt.get("ok") else f"REJECT({evt.get('reason')})")
        s = evt.get("settings") or {}
        if s:
            parts.append(f"{s.get('width')}x{s.get('height')}@{s.get('fps')}")
            parts.append(f"{s.get('bitrate', 0) // 1000}kbps")
            parts.append(f"zoom={s.get('zoom'):.2f}")
            if s.get("hdr"):
                parts.append("HDR")
    elif name == "error":
        parts.append(f"{evt.get('code')}: {evt.get('msg')}")
    return "  ".join(parts)


def main():
    ap = argparse.ArgumentParser(
        description="线路协议 v1 测试客户端",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("target", nargs="?", default="127.0.0.1:27183", help="host:port")
    ap.add_argument("--seconds", type=float, default=5.0, help="收流时长（默认 5 秒）")
    ap.add_argument("--set", action="append", default=[], metavar="K=V",
                    help="发一条 set 命令，可重复：--set fps=24 --set zoom=2.0")
    ap.add_argument("--keyframe", action="store_true", help="发一条 requestKeyframe")
    ap.add_argument("--ping", action="store_true", help="发一个心跳包，等 pong")
    ap.add_argument("--seq", type=int, default=1, help="起始 seq（默认 1）")
    ap.add_argument("--dump", metavar="PATH", help="把重建的 Annex-B 裸流写到文件")
    ap.add_argument("--quiet", action="store_true", help="不逐条打印控制消息")
    args = ap.parse_args()

    host, _, port = args.target.rpartition(":")
    host, port = host or "127.0.0.1", int(port)

    flags = 0b11  # bit0 支持控制通道，bit1 支持统计回传
    sock = socket.create_connection((host, port), timeout=5)
    sock.settimeout(2.0)
    print(f"已连接 {host}:{port}\n")

    hs = handshake(sock, flags)
    if hs is None:
        raise SystemExit("握手中途断了")
    print(f"== 握手成功 ==  协议版本 {hs['version']}  codec={hs['codec']}")
    print(json.dumps(hs["json"], ensure_ascii=False, indent=2, sort_keys=True))
    print()

    # 控制命令在开始收流之后就发，这样能同时验「改动不断流」
    seq = args.seq
    if args.set:
        patch = parse_set(args.set)
        print(f"→ 发送 set seq={seq} {json.dumps(patch, ensure_ascii=False)}")
        send_control(sock, {"cmd": "set", "seq": seq, "settings": patch})
        seq += 1
    if args.keyframe:
        print(f"→ 发送 requestKeyframe seq={seq}")
        send_control(sock, {"cmd": "requestKeyframe", "seq": seq})
        seq += 1
    if args.ping:
        print("→ 发送 ping")
        send_ping(sock)
    if args.set or args.keyframe or args.ping:
        print()

    dump = open(args.dump, "wb") if args.dump else None

    counts = {}
    key_frames = 0
    video_bytes = 0
    first_pts = last_pts = None
    # 协议不变式：PC 端在收到配置包之前不该看到任何视频帧
    saw_config = False
    first_video_ok = None
    # 配置包上带的编码格式，按到达顺序记。连接中途换 HDR 时会从 h264 变 h265 ——
    # 这是**合法**的（协议允许），但它意味着 --dump 出来的裸流前后是两种编码。
    config_codecs = []
    states = []
    got_pong = False

    deadline = time.time() + args.seconds
    while time.time() < deadline:
        try:
            head = recv_exact(sock, HEADER.size)
        except socket.timeout:
            continue
        if head is None:
            print("!! 连接被对端关闭")
            break

        ptype, pflags, _reserved, pts_us, size = HEADER.unpack(head)
        payload = recv_exact(sock, size) if size else b""
        if payload is None:
            print("!! 读 payload 时连接断了")
            break

        counts[ptype] = counts.get(ptype, 0) + 1

        if ptype == TYPE_CONFIG:
            saw_config = True
            codec_here = "h265" if (pflags & FLAG_CODEC_HEVC) else "h264"
            if not config_codecs or config_codecs[-1] != codec_here:
                config_codecs.append(codec_here)
            if dump:
                dump.write(payload)
            if not args.quiet:
                print(f"  [配置] {size} 字节 SPS/PPS（{codec_here}）")

        elif ptype == TYPE_VIDEO:
            if first_video_ok is None:
                first_video_ok = saw_config and (pflags & FLAG_KEY_FRAME) != 0
            if pflags & FLAG_KEY_FRAME:
                key_frames += 1
            video_bytes += size
            if dump:
                dump.write(payload)
            # pts 是微秒，但可能从 0 起，所以只看跨度和差
            if first_pts is None:
                first_pts = pts_us
            last_pts = pts_us

        elif ptype == TYPE_CONTROL:
            text = payload.decode("utf-8", errors="replace")
            try:
                evt = json.loads(text)
            except ValueError:
                print(f"  [控制] 不是合法 JSON：{text!r}")
                continue
            states.append(evt)
            if not args.quiet:
                tag = evt.get("evt", "?")
                seq_note = f" seq={evt['seq']}" if evt.get("seq") is not None else ""
                print(f"  [控制] {tag}{seq_note}  {text}")

        elif ptype == TYPE_PONG:
            got_pong = True
            if not args.quiet:
                print("  [pong]")

        else:
            if not args.quiet:
                print(f"  [其它] 类型 {ptype} {size} 字节")

    if dump:
        dump.close()
        print(f"\n已写出 Annex-B 到 {args.dump}（{video_bytes} 字节视频 + 配置）")

    # ---- 判读 ----

    print("\n== 统计 ==")
    for ptype in sorted(counts):
        print(f"  {TYPE_NAMES.get(ptype, f'类型{ptype}'):<6} × {counts[ptype]}")
    if first_pts is not None and last_pts is not None:
        span = (last_pts - first_pts) / 1e6
        print(f"  pts 跨度 {span:.2f} 秒，视频 {video_bytes} 字节")

    print("\n== 判读 ==")
    problems = []

    if states:
        print(f"  evt 时间线（共 {len(states)} 条）：")
        for evt in states:
            print(f"    {describe_evt(evt)}")

    if counts.get(TYPE_VIDEO, 0) == 0:
        problems.append("一个视频包都没收到 —— 手机端可能没在推流")
    if counts.get(TYPE_CONFIG, 0) == 0:
        problems.append("没收到配置包（type=1）—— PC 端无从初始化解码器")
    elif config_codecs:
        chain = " → ".join(config_codecs)
        print(f"  配置包上的编码格式：{chain}")
        if len(config_codecs) > 1:
            print("    （连接中途换过编码 —— 合法，HDR 开关就是这么走的；"
                  "但下面的 --dump 里前后是两种编码，ffprobe 只能解到切换点为止）")
    if first_video_ok is False:
        problems.append(
            "第一个视频包不是「配置包之后的关键帧」—— 违反协议不变式，"
            "PC 中途接入会先看到解不了的 P 帧"
        )
    if args.ping and not got_pong:
        problems.append("发了 ping 但没收到 pong —— 心跳没接上")
    if (args.set or args.keyframe) and not states:
        problems.append("发了控制命令但一条 evt:state 都没回来 —— 控制通道没接上")

    for evt in states:
        if evt.get("evt") == "state" and evt.get("ok") is False:
            print(f"  ⚠ 手机拒绝了 seq={evt.get('seq')} 的改动：{evt.get('reason')}")
        if evt.get("evt") == "error":
            print(f"  ⚠ 手机报错 seq={evt.get('seq')} {evt.get('code')}：{evt.get('msg')}")

    if problems:
        for p in problems:
            print(f"  ✗ {p}")
    else:
        detail = f"{counts.get(TYPE_VIDEO, 0)} 个视频包，其中 {key_frames} 个关键帧"
        if states:
            detail += f"，{len(states)} 条 evt"
        print(f"  ✓ 协议正常：{detail}")
        if first_video_ok:
            print("  ✓ 首个视频包前面有配置包且是关键帧 —— 协议不变式成立")

    sock.close()
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
