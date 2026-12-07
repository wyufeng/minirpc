#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
C5 并发客户端的**协议自测桩**（不需要硬件）

目的
----
test_c5_concurrent.py 的正确性不能只靠「连上真板子」来保证 ——
真板子要烧录、要连 WiFi、反馈慢，调试成本高。
本脚本起一个**模拟 C5 行为**的服务端桩，用同一套 minirpc 帧格式，
把客户端的四个能力逐个验掉：

  1. 帧编解码正确（与服务端桩逐字节对齐）
  2. 单连接多路并发的 req_id 配对正确、payload 不串
  3. 耗时方法的响应延迟测量准确（桩端 sleep 300ms，客户端应测到 ~300ms）
  4. 多连接并发可用

桩端刻意复刻 C5 的关键行为：
  - 耗时方法 sleep（模拟 vTaskDelay）→ 客户端应测到「方法耗时 + 小余量」
  - 响应可乱序（并发处理，按完成顺序回包）→ 验证 req_id 配对

运行：
    python bench/esp32-c5/tests/test_c5_client_selftest.py
"""

from __future__ import annotations

import os
import socket
import sys
import threading
import time
from typing import Dict, Optional, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

sys.path.insert(0, os.path.join(ROOT, "python"))
sys.path.insert(0, os.path.join(ROOT, "bench", "esp32-c5", "gen", "python"))
sys.path.insert(0, HERE)

from minirpc.frame import (  # noqa: E402
    FRAME_HEADER_SIZE,
    FrameParser,
    MsgType,
    ParseResult,
    build_frame,
    parse_header,
)
from minirpc_gen import mrpc_types  # noqa: E402

from test_c5_concurrent import ConcurrentClient, TcpLink  # noqa: E402

#: 方法号 → 方法名（与 bench/esp32-c5/idl/minirpc.proto 里的显式编号一致）
_METHOD_BY_ID: Dict[int, str] = {
    1: "Device.getInfo",
    2: "Device.setLed",
    3: "Device.scanStart",
    4: "Device.scanGet",
    5: "Motor.setSpeed",
    6: "Motor.getSpeed",
    7: "Motor.calibrate",
}


def _unpack_args(method_id: int, payload: bytes) -> dict:
    """解请求负载：调用生成器产出的 unpack_args_X。"""
    name = _METHOD_BY_ID.get(method_id)
    if name is None:
        raise ValueError(f"未知方法 {method_id}")
    svc, meth = name.split(".", 1)
    fn = getattr(mrpc_types, f"unpack_args_{svc}_{meth}")
    return fn(payload)


class StubServer:
    """模拟 C5 的 TCP server 桩。

    - 收到请求 → 若方法耗时则 sleep（模拟 vTaskDelay）→ 回包
    - 每个连接一个线程；同一连接内的请求并发处理（模拟多路复用）
    """

    def __init__(self, slow_ms: int = 300):
        self.slow_ms = slow_ms
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", 0))
        self._sock.listen(8)
        self._sock.settimeout(0.2)
        self.port = self._sock.getsockname()[1]
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()
        self.codec = mrpc_types.Codec()
        # 记录收到的请求（用于验证 payload 不串）
        self.received: list = []
        self._recv_lock = threading.Lock()

    def _accept_loop(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._conn_loop, args=(conn,), daemon=True).start()

    def _conn_loop(self, conn: socket.socket) -> None:
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        parser = FrameParser()
        send_lock = threading.Lock()
        conn.settimeout(0.2)

        while not self._stop.is_set():
            try:
                data = conn.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                break
            # 一次 recv 可能带回多帧或半包 → 循环取到 NEED_MORE
            while True:
                res, frame = parser.feed(b"")
                if res != ParseResult.OK or not frame:
                    break
                self._dispatch(conn, parser, frame, send_lock)
            res, frame = parser.feed(data)
            while res == ParseResult.OK and frame:
                self._dispatch(conn, parser, frame, send_lock)
                res, frame = parser.feed(b"")

        try:
            conn.close()
        except OSError:
            pass

    def _dispatch(self, conn, parser, frame: bytes, send_lock) -> None:
        """处理一帧请求：解析头 → 起线程处理 → 回包。"""
        hdr = parse_header(frame)
        if hdr is None:
            return
        mtype, method_id, req_id, payload_len, _flags = hdr
        if mtype != MsgType.REQUEST:
            return
        payload = frame[FRAME_HEADER_SIZE : FRAME_HEADER_SIZE + payload_len]
        with self._recv_lock:
            self.received.append((method_id, req_id, payload))
        # 异步处理：每个请求一个线程 → 响应可乱序
        threading.Thread(
            target=self._handle, args=(conn, method_id, req_id, payload, send_lock), daemon=True
        ).start()

    def _handle(self, conn, method_id: int, req_id: int, payload: bytes, send_lock) -> None:
        """耗时 → 回包（可乱序）。"""
        slow = method_id in (3, 7)
        if slow:
            time.sleep(self.slow_ms / 1000.0)
        try:
            args = _unpack_args(method_id, payload)
        except Exception:
            args = {}
        try:
            data = self._impl(method_id, args)
            mtype = MsgType.RESPONSE
        except Exception:
            data = b""
            mtype = MsgType.ERROR
        frame = build_frame(method_id, req_id, mtype, data)
        with send_lock:
            try:
                conn.sendall(frame)
            except OSError:
                pass

    def _impl(self, method_id: int, args: dict) -> bytes:
        """按方法号返回桩端结果（响应负载字节）。

        生成器产出的 pack_args_X 是「**请求**方向」的打包
        （入参是请求消息），不能拿来编响应 ——
        响应方向要用 protobuf 消息本身序列化。
        """
        from minirpc_gen import minirpc_pb2 as pb

        if method_id == 1:  # Device.getInfo
            return pb.DeviceInfo(model=0xC50001, name="stub-c5", temp=42.5).SerializeToString()
        if method_id == 2:  # Device.setLed → 回 brightness
            return pb.IntResult(code=int(args.get("brightness", 0))).SerializeToString()
        if method_id == 3:  # Device.scanStart
            return pb.IntResult(code=0).SerializeToString()
        if method_id == 4:  # Device.scanGet
            return pb.ScanResult(count=3, ssid_hash=0x12345678).SerializeToString()
        if method_id == 5:  # Motor.setSpeed
            return pb.IntResult(code=0).SerializeToString()
        if method_id == 6:  # Motor.getSpeed
            return pb.FloatValue(value=1.5).SerializeToString()
        if method_id == 7:  # Motor.calibrate
            return pb.IntResult(code=0).SerializeToString()
        raise ValueError(f"未知方法 {method_id}")

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass


# ---------------------------------------------------------------- 自测用例


def main() -> int:
    failures = []
    checks = 0

    def check(ok: bool, label: str, detail: str = "") -> None:
        nonlocal checks
        checks += 1
        if ok:
            print(f"  [ok]   {label}" + (f"  ({detail})" if detail else ""))
        else:
            print(f"  [FAIL] {label}" + (f"  ({detail})" if detail else ""))
            failures.append(label)

    slow_ms = 300
    srv = StubServer(slow_ms=slow_ms)
    host = "127.0.0.1"
    port = srv.port
    print("=" * 60)
    print(f" C5 客户端协议自测桩  →  {host}:{port}（慢方法 {slow_ms} ms）")
    print("=" * 60)

    try:
        # ---- 1. 基本连通 ----
        print("\n-- 自测 1：基本连通 + 帧编解码 --")
        link = TcpLink(host, port)
        cli = ConcurrentClient(link, srv.codec)
        try:
            elapsed, info = cli.call("Device.getInfo", timeout=5.0)
            check(elapsed < 1.0, "getInfo 返回", f"{elapsed*1000:.0f} ms")
            model = getattr(info, "model", None)
            check(model == 0xC50001, "DeviceInfo 解码正确", f"model={model}")
            name = getattr(info, "name", None)
            check(name == "stub-c5", "DeviceInfo.name 解码正确", f"name={name}")
        finally:
            cli.close()

        # ---- 2. 唤醒及时性（延迟测量准确） ----
        print("\n-- 自测 2：耗时方法的延迟测量 --")
        link = TcpLink(host, port)
        cli = ConcurrentClient(link, srv.codec)
        try:
            elapsed, _ = cli.call("Device.scanStart", timeout=10.0)
            ms = elapsed * 1000.0
            check(ms >= slow_ms * 0.9, "测到的耗时 ≥ 方法耗时", f"{ms:.0f} ms ≥ {slow_ms}")
            check(ms <= slow_ms + 150, "测到的耗时 ≤ 方法耗时 + 小余量", f"{ms:.0f} ms")
        finally:
            cli.close()

        # ---- 3. 单连接多路并发：req_id 配对 + payload 不串 ----
        print("\n-- 自测 3：单连接 8 路并发 --")
        n = 8
        link = TcpLink(host, port)
        cli = ConcurrentClient(link, srv.codec)
        try:
            results: list = [None] * n
            errors: list = []

            def worker(idx: int) -> None:
                try:
                    results[idx] = cli.call(
                        "Device.setLed", timeout=15.0, on=(idx % 2 == 0), brightness=idx
                    )
                except Exception as e:  # noqa: BLE001
                    errors.append(f"[{idx}] {e}")

            ts = [threading.Thread(target=worker, args=(i,)) for i in range(n)]
            t0 = time.monotonic()
            for t in ts:
                t.start()
            for t in ts:
                t.join(timeout=20.0)
            total = time.monotonic() - t0

            check(not errors, "所有并发调用完成", "; ".join(errors[:3]))
            check(
                all(r is not None for r in results),
                "全部返回",
                f"{sum(1 for r in results if r is not None)}/{n}",
            )
            bad = []
            for idx, r in enumerate(results):
                if r is None:
                    continue
                _, ret = r
                code = getattr(ret, "code", None)
                if code is None and isinstance(ret, int):
                    code = ret
                if code != idx:
                    bad.append(f"[{idx}] code={code}")
            check(not bad, "req_id 配对正确、payload 不串", "; ".join(bad[:3]))
            print(f"  墙钟 {total*1000:.0f} ms（{n} 路并发，服务端 sleep {slow_ms}ms）")
        finally:
            cli.close()

        # ---- 4. 多连接并发 ----
        print("\n-- 自测 4：4 条连接 × 5 次调用 --")
        done = [0]
        errors2: list = []
        lock = threading.Lock()

        def conn_worker(idx: int) -> None:
            try:
                lk = TcpLink(host, port)
                cc = ConcurrentClient(lk, srv.codec)
                try:
                    for _ in range(5):
                        cc.call("Device.getInfo", timeout=10.0)
                        with lock:
                            done[0] += 1
                finally:
                    cc.close()
            except Exception as e:  # noqa: BLE001
                with lock:
                    errors2.append(f"[conn{idx}] {e}")

        ts = [threading.Thread(target=conn_worker, args=(i,)) for i in range(4)]
        for t in ts:
            t.start()
        for t in ts:
            t.join(timeout=30.0)
        check(not errors2, "所有连接完成", "; ".join(errors2[:3]))
        check(done[0] == 20, "调用次数正确", f"{done[0]}/20")

    finally:
        srv.stop()

    print("\n" + "=" * 60)
    if failures:
        print(f" 自测失败：{len(failures)}/{checks} 项不通过")
        for f in failures:
            print(f"   - {f}")
        return 1
    print(f" 自测通过：{checks}/{checks} 项")
    return 0


if __name__ == "__main__":
    sys.exit(main())
