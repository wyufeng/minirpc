#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
C5 上板双向验证脚本（步骤5 反向验证）。

目的
----
在**同一条 TCP 连接**上同时验证：
  1. 客户端 → 服务端的普通 REQUEST（Device.getInfo）能拿到正确响应；
  2. 服务端 → 客户端的推送帧（FLAG_PUSH）被 on_push 回调正常接收，
     且**不干扰**请求/响应的配对（req_id=0 的推送帧不会被当成滞留响应
     挤占响应位）。

用法：
    python bidirectional_check.py --host 192.168.199.25 --port 7788 --seconds 12
"""

from __future__ import annotations

import argparse
import socket
import sys
import time
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_ROOT = _HERE.parent.parent.parent  # -> minirpc/
sys.path.insert(0, str(_ROOT / "python"))
sys.path.insert(0, str(_ROOT / "bench" / "esp32-c5" / "gen" / "python"))

from minirpc.client import RpcClient, Link  # noqa: E402
from minirpc.frame import FrameParser, ParseResult  # noqa: E402
from minirpc_gen import mrpc_types  # noqa: E402


class SocketLink(Link):
    """把 TCP socket 包成框架的 Link 接口。"""

    def __init__(self, host: str, port: int, timeout: float = 5.0):
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.settimeout(timeout)
        self._parser = FrameParser()
        self._buf = b""

    def send_frame(self, frame: bytes) -> None:
        self._sock.sendall(frame)

    def recv_frame(self, timeout: float = 0.05) -> bytes | None:
        self._sock.settimeout(timeout)
        try:
            data = self._sock.recv(4096)
        except socket.timeout:
            return None
        if not data:
            return None
        self._buf += data
        while True:
            result, frame = self._parser.feed(self._buf)
            if result != ParseResult.OK or frame is None:
                return None
            self._buf = self._buf[len(frame):]
            return frame

    def close(self) -> None:
        self._sock.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, default=7788)
    ap.add_argument("--seconds", type=float, default=12.0)
    args = ap.parse_args()

    pushes: list[tuple[str, bytes]] = []

    def on_push(method: str, payload: bytes) -> None:
        pushes.append((method, payload))
        print(f"[both] 收到推送: method={method} payload={payload.hex()}")

    link = SocketLink(args.host, args.port)
    client = RpcClient(link, mrpc_types.codec, on_push=on_push)
    print(f"[both] 已连接 {args.host}:{args.port}")

    errors = 0
    try:
        # 1) 客户端 → 服务端：普通 REQUEST
        info = client.call("Device.getInfo", timeout=5.0)
        print(f"[both] REQUEST Device.getInfo 响应: model=0x{info.model:X} "
              f"name={info.name!r} temp={info.temp}")
        if info.name != "esp32-c5-minirpc":
            print("[both] !! 响应内容异常")
            errors += 1

        # 2) 等待推送帧累积（服务端每 2 秒推一次）
        deadline = time.monotonic() + args.seconds
        while time.monotonic() < deadline:
            client.poll(timeout=0.2)

        # 3) 推送期间再发一次 REQUEST，确认响应配对没被 req_id=0 的推送挤占
        info2 = client.call("Device.getInfo", timeout=5.0)
        print(f"[both] 推送期间再次 REQUEST Device.getInfo 响应: "
              f"model=0x{info2.model:X} name={info2.name!r} temp={info2.temp}")
    finally:
        link.close()

    print(f"[both] 结束：收到推送 {len(pushes)} 帧，异常 {errors} 项")
    if not pushes:
        print("[both] 失败：未收到任何推送帧")
        return 1
    if errors:
        print("[both] 失败：存在异常")
        return 1
    print("[both] 通过：双向链路正常，推送帧不干扰请求响应配对")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
