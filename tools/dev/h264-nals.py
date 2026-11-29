#!/usr/bin/env python3
"""按 NAL 单元拆解来自手机的裸 H.264 流，打印每个 NAL 的类型和大小。

ffmpeg 在流有结构性问题时只会给「non-existing PPS 0 referenced」这类笼统报错，
问不出「SPS/PPS 到底有没有来、来了几次、IDR 有没有带前缀」。这个脚本直接看字节。

用法：
    python tools/dev/h264-nals.py [host:port] [秒数]

输出里的 NAL 类型（H.264 规范 Table 7-1）：
    1  = 非 IDR 切片（P/B 帧）
    5  = IDR 切片（关键帧）
    7  = SPS
    8  = PPS
    9  = 访问单元分隔符
"""

import socket
import sys
import time

# Windows 控制台默认是 GBK，下面判读部分的 ✓/✗ 会直接抛 UnicodeEncodeError
# 把工具打断在最后一步（前面的数据都白采了）。显式切到 UTF-8，
# 并且 errors="replace" 兜底 —— 这个工具的意义就是「不许它自己挂掉」。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, OSError):
        pass

START3 = b"\x00\x00\x01"
START4 = b"\x00\x00\x00\x01"

# 只看前若干帧，够判断结构就行
MAX_NALS = 200


def split_annex_b(buf: bytes):
    """把 Annex-B 字节流切成 (nal_type, size) 列表。末尾不完整的 NAL 直接丢掉。"""
    # 统一按 3 字节起始码找。4 字节起始码 `00 00 00 01` 里也含 `00 00 01`，
    # 所以 find 会落在它的第 2 个字节上，得到的 start 正好就是 NAL 头字节 ——
    # 不需要任何偏移修正。（之前在这里多减了一个字节，把起始码里的 0x01 当成了
    # NAL 头，0x01 & 0x1F == 1，于是所有 NAL 都被误报成 type=1。）
    positions = []
    i = buf.find(START3)
    while i != -1:
        positions.append(i + len(START3))
        i = buf.find(START3, i + len(START3))

    nals = []
    for idx, start in enumerate(positions):
        nend = positions[idx + 1] - len(START3) if idx + 1 < len(positions) else len(buf)
        # 4 字节起始码会让上一个 NAL 的末尾多带一个 0x00，无害，不修正
        if nend <= start:
            continue
        nal_type = buf[start] & 0x1F
        nals.append((nal_type, nend - start))
    return nals


def main():
    target = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1:27183"
    seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 3.0

    host, _, port = target.rpartition(":")
    host, port = host or "127.0.0.1", int(port)

    sock = socket.create_connection((host, port), timeout=5)
    sock.settimeout(0.5)
    print(f"已连接 {host}:{port}，采集 {seconds} 秒…\n")

    buf = bytearray()
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            chunk = sock.recv(1 << 16)
        except socket.timeout:
            continue
        if not chunk:
            print("!! 连接被对端关闭")
            break
        buf.extend(chunk)
    sock.close()

    print(f"收到 {len(buf)} 字节\n")

    nals = split_annex_b(bytes(buf))[:MAX_NALS]
    if not nals:
        print("没有解析出任何 NAL —— 流可能是空的，或者根本不是 Annex-B")
        return

    counts: dict[int, int] = {}
    for nal_type, size in nals:
        counts[nal_type] = counts.get(nal_type, 0) + 1
        name = {1: "非IDR切片", 5: "IDR切片", 7: "SPS", 8: "PPS", 9: "分隔符"}.get(
            nal_type, f"其它({nal_type})"
        )
        marker = "  <-- 关键帧" if nal_type == 5 else ""
        print(f"  type={nal_type:<2} {name:<10} {size:>7} 字节{marker}")

    print("\n统计：")
    for nal_type in sorted(counts):
        name = {1: "非IDR切片", 5: "IDR切片", 7: "SPS", 8: "PPS", 9: "分隔符"}.get(
            nal_type, f"其它({nal_type})"
        )
        print(f"  type={nal_type:<2} {name:<10} × {counts[nal_type]}")

    print("\n判读：")
    if 7 not in counts or 8 not in counts:
        print("  ✗ 整个采样窗口里没有 SPS 和/或 PPS —— 解码器无从初始化。")
        print("    说明 IDR 前没有插入配置数据，PC 端会一直报 non-existing PPS 0 referenced。")
    elif counts.get(5, 0) == 0:
        print("  ✗ 有 SPS/PPS 但一个 IDR 都没有 —— 码流结构不对。")
    else:
        print(f"  ✓ SPS×{counts[7]} PPS×{counts[8]} IDR×{counts[5]}，结构正常。")


if __name__ == "__main__":
    main()
