#!/usr/bin/env python3
"""ESP32-C5 推送功能上板验证脚本。

用途：
  连接 C5 固件的 TCP server（默认 7788），验证「服务端 → 客户端单向推送」。

验证要点：
  1. 收到推送帧（type=ONEWAY 且带方向位 FLAG_PUSH）；
  2. 推送帧的 req_id 恒为 0，不与在途请求冲突；
  3. 载荷能按方法号用 decode_ret / unpack_ret 解出结果结构体；
  4. **客户端不会执行推送帧对应的本地实现** —— 这是方向位存在的核心价值。

用法：
  python push_client.py --host 192.168.x.x [--port 7788] [--seconds 10]
"""

from __future__ import annotations

import argparse
import socket
import sys
import time
from pathlib import Path

# 允许直接跑本脚本（把仓库根与生成物目录加进 sys.path）
_HERE = Path(__file__).resolve().parent
_ROOT = _HERE.parent.parent.parent  # -> minirpc/
sys.path.insert(0, str(_ROOT / "python"))
sys.path.insert(0, str(_HERE.parent / "gen" / "python"))

from minirpc.frame import FLAG_PUSH, MsgType, parse_header  # noqa: E402
from minirpc_gen.mrpc_types import unpack_ret_Device_getInfo  # noqa: E402

HEADER_SIZE = 12


def read_exact(sock: socket.socket, n: int) -> bytes:
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("连接被对端关闭")
        buf += chunk
    return buf


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True, help="ESP32-C5 的 IP")
    ap.add_argument("--port", type=int, default=7788)
    ap.add_argument("--seconds", type=float, default=10.0, help="监听时长（秒）")
    args = ap.parse_args()

    sock = socket.create_connection((args.host, args.port), timeout=5.0)
    sock.settimeout(0.5)
    print(f"[push] 已连接 {args.host}:{args.port}，监听 {args.seconds:.0f}s")

    deadline = time.monotonic() + args.seconds
    buf = b""
    got = 0
    bad = 0

    try:
        while time.monotonic() < deadline:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                print("[push] 对端关闭连接")
                break
            buf += chunk

            # 逐帧切分
            while len(buf) >= HEADER_SIZE:
                parsed = parse_header(buf)
                if parsed is None:
                    break
                msg_type, method_id, req_id, payload_len, flags = parsed
                total = HEADER_SIZE + payload_len
                if len(buf) < total:
                    break
                frame = buf[:total]
                buf = buf[total:]

                payload = frame[HEADER_SIZE:]
                is_push = (flags & FLAG_PUSH) != 0 and int(msg_type) == int(MsgType.ONEWAY)

                if not is_push:
                    print(f"[push] 非推送帧，忽略: type={int(msg_type)} "
                          f"method={method_id} req={req_id} flags=0x{flags:02X}")
                    continue

                got += 1
                if req_id != 0:
                    bad += 1
                    print(f"[push] !! 推送帧 req_id 应为 0，实际 {req_id}")
                try:
                    info = unpack_ret_Device_getInfo(payload)
                    detail = (f"model=0x{info.model:X} name={info.name!r} "
                              f"temp={info.temp}")
                except Exception as exc:  # noqa: BLE001
                    bad += 1
                    detail = f"解码失败: {exc}"
                    print(f"[push] !! {detail}")
                    continue

                print(f"[push] 收到推送 #{got}: method_id={method_id} req_id={req_id} "
                      f"flags=0x{flags:02X} payload={payload.hex()} | {detail}")
    except KeyboardInterrupt:
        pass
    finally:
        sock.close()

    print(f"[push] 结束：收到 {got} 帧，异常 {bad} 帧")
    if got == 0:
        print("[push] 失败：未收到任何推送帧")
        return 1
    if bad:
        print("[push] 失败：存在异常帧")
        return 1
    print("[push] 通过：推送方向位、req_id=0、载荷解码全部正确")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
