#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ESP32-C5 TCP server 的并发联调客户端（Windows 侧运行）

为什么需要这个脚本
------------------
框架自带的 tests/test_concurrent_tcp.c 验证的是「PC 上的 C 客户端 ↔ C 服务端」。
但真正要证明的是**芯片上**的行为：

  1. C5 的 TCP server 能不能接住并发请求；
  2. C5 的适配层自唤醒到底有没有生效 ——
     耗时方法（300ms）跑完后，响应必须在「方法耗时 + 小余量」内发出，
     而**不是**等满 recv 超时才发出去；
  3. 单连接多路并发时 req_id 配对是否正确、payload 是否串。

第 2 条是本脚本的核心：C5 上如果唤醒没生效，
300ms 的方法要等到下一次 recv 超时（或者下一帧到来）才回包，
墙钟会明显拉长。本脚本把「方法耗时 + 小余量」作为硬断言。

用法
----
    python bench/esp32-c5/tests/test_c5_concurrent.py --host 192.168.1.50
    python bench/esp32-c5/tests/test_c5_concurrent.py --host 192.168.1.50 --port 7788

依赖：只需标准库 + 仓库里的 python/minirpc（帧格式与解析）。
"""

from __future__ import annotations

import argparse
import os
import socket
import sys
import threading
import time
from typing import Any, Dict, List, Optional, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

sys.path.insert(0, os.path.join(ROOT, "python"))
sys.path.insert(0, os.path.join(ROOT, "bench", "esp32-c5", "gen", "python"))

from minirpc.frame import (  # noqa: E402
    FRAME_HEADER_SIZE,
    FLAG_LAYOUT,
    TYPE_MASK,
    FrameParser,
    MsgType,
    ParseResult,
    build_frame,
    parse_header,
)
from minirpc_gen import mrpc_types  # noqa: E402


# ============================================================ TCP 链路


class TcpLink:
    """一条 TCP 连接，收发整帧。

    帧的组装/拆解复用框架的 minirpc.frame（与 C 侧逐字节对齐的那一套），
    这里只负责搬运字节。
    """

    def __init__(self, host: str, port: int, timeout: float = 10.0):
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self._parser = FrameParser()
        self._send_lock = threading.Lock()

    def send_frame(self, frame: bytes) -> None:
        with self._send_lock:
            self._sock.sendall(frame)

    def recv_frame(self, timeout: float) -> Optional[bytes]:
        """读一帧；超时返回 None。

        注意：一次 recv 可能带回**多帧**（TCP 粘包）或**半包**。
        解析器一次 feed 只吐一帧，剩下的留在缓冲里，
        所以这里必须循环取到 NEED_MORE 为止 —— 否则滞留的帧会被
        挤到下一次 recv 才处理，并发调用就会互相踩。
        """
        deadline = time.monotonic() + timeout
        while True:
            # 缓冲里可能已经有帧了（上次 recv 多带出来的）
            res, frame = self._parser.feed(b"")
            if res == ParseResult.OK and frame:
                return frame

            remain = deadline - time.monotonic()
            if remain <= 0:
                return None
            self._sock.settimeout(min(remain, 0.05))
            try:
                data = self._sock.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                return None
            if not data:
                return None
            res, frame = self._parser.feed(data)
            if res == ParseResult.OK and frame:
                return frame

    def close(self) -> None:
        try:
            self._sock.close()
        except OSError:
            pass


# ============================================================ 并发客户端


class ConcurrentClient:
    """单连接多路并发客户端。

    与框架自带的 RpcClient 的区别：RpcClient 是**同步一问一答**，
    同一时刻只能有一个在途请求。这里要同时挂多个 req_id，
    用来验证服务端「响应可乱序、但每个 req_id 配对正确」。

    读线程只有一个（socket 只能一个人读），按 req_id 分发到各等待者。
    """

    def __init__(self, link: TcpLink, codec: Any):
        self._link = link
        self._codec = codec
        self._next_req_id = 1
        self._id_lock = threading.Lock()
        self._waiters: Dict[int, Dict[str, Any]] = {}
        self._waiters_lock = threading.Lock()
        self._reader_stop = threading.Event()
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def _alloc_req_id(self) -> int:
        with self._id_lock:
            rid = self._next_req_id
            self._next_req_id = (self._next_req_id + 1) & 0xFFFF
            if self._next_req_id == 0:
                self._next_req_id = 1
            return rid

    def _read_loop(self) -> None:
        while not self._reader_stop.is_set():
            frame = self._link.recv_frame(timeout=0.1)
            if frame is None:
                continue
            hdr = parse_header(frame)
            if hdr is None:
                continue
            mtype, _method_id, req_id, payload_len, flags = hdr
            payload = frame[FRAME_HEADER_SIZE : FRAME_HEADER_SIZE + payload_len]
            with self._waiters_lock:
                w = self._waiters.pop(req_id, None)
            if w is None:
                continue
            w["event"].set()
            w["error"] = (mtype == MsgType.ERROR)
            w["payload"] = payload

    def call(
        self,
        method: str,
        timeout: float = 5.0,
        **args: Any,
    ) -> Tuple[float, Any]:
        """发一次请求，返回 (墙钟秒, 解码后的返回值)。"""
        mid = self._codec.method_ids[method]
        payload = self._codec.pack_args(method, args) if args else b""
        req_id = self._alloc_req_id()

        ev = threading.Event()
        slot = {"event": ev, "payload": b"", "error": False}
        with self._waiters_lock:
            self._waiters[req_id] = slot

        t0 = time.monotonic()
        frame = build_frame(mid, req_id, MsgType.REQUEST, payload)
        self._link.send_frame(frame)

        if not ev.wait(timeout):
            with self._waiters_lock:
                self._waiters.pop(req_id, None)
            raise TimeoutError(f"{method} 超时（{timeout}s）")

        elapsed = time.monotonic() - t0
        if slot["error"]:
            raise RuntimeError(f"{method} 返回错误帧")
        try:
            return elapsed, self._codec.unpack_ret(method, slot["payload"])
        except Exception:
            # 解码失败也要能报出来，不吞
            return elapsed, slot["payload"]

    def close(self) -> None:
        self._reader_stop.set()
        self._link.close()


# ============================================================ 测试用例


class Result:
    def __init__(self) -> None:
        self.failures: List[str] = []
        self.checks = 0

    def check(self, ok: bool, label: str, detail: str = "") -> bool:
        self.checks += 1
        if ok:
            print(f"  [ok]   {label}" + (f"  ({detail})" if detail else ""))
        else:
            print(f"  [FAIL] {label}" + (f"  ({detail})" if detail else ""))
            self.failures.append(label + (f": {detail}" if detail else ""))
        return ok


def case_smoke(codec: Any, host: str, port: int) -> None:
    """C1：基本连通 + 同步方法语义。"""
    print("\n-- C1：基本连通 + 同步方法 --")
    link = TcpLink(host, port)
    cli = ConcurrentClient(link, codec)
    try:
        elapsed, info = cli.call("Device.getInfo", timeout=5.0)
        ok = Result()
        ok.check(elapsed < 2.0, "getInfo 正常返回", f"{elapsed*1000:.0f} ms")
        # DeviceInfo 有 model / name / temp 三个字段
        model = getattr(info, "model", None)
        ok.check(model is not None, "DeviceInfo 可解码", f"model={model}")
    finally:
        cli.close()


def case_wake_latency(codec: Any, host: str, port: int, slow_ms: int) -> None:
    """C2：唤醒及时性 —— 耗时方法的响应必须在「方法耗时 + 小余量」内发出。

    这是整个联调的核心断言：如果 C5 上的适配层唤醒没生效，
    响应会等到下一次 recv 超时才发出去，墙钟会明显超过方法耗时。
    """
    print("\n-- C2：唤醒及时性（耗时方法 %d ms）--" % slow_ms)
    link = TcpLink(host, port)
    cli = ConcurrentClient(link, codec)
    try:
        ok = Result()
        elapsed, ret = cli.call("Device.scanStart", timeout=10.0)
        elapsed_ms = elapsed * 1000.0
        # 小余量：单核 C5 上调度 + 网络往返，留 150ms
        budget = slow_ms + 150.0
        ok.check(
            elapsed_ms <= budget,
            "响应在方法耗时 + 小余量内发出",
            f"{elapsed_ms:.0f} ms ≤ {budget:.0f} ms",
        )
        ok.check(elapsed_ms >= slow_ms * 0.5, "耗时方法确实执行了", f"{elapsed_ms:.0f} ms")
    finally:
        cli.close()


def case_parallel_on_one_conn(codec: Any, host: str, port: int, n: int) -> None:
    """C3：单连接多路并发 —— req_id 配对正确、payload 不串。"""
    print(f"\n-- C3：单连接 {n} 路并发（req_id 配对）--")
    link = TcpLink(host, port)
    cli = ConcurrentClient(link, codec)
    ok = Result()
    try:
        results: List[Any] = [None] * n
        errors: List[str] = []

        def worker(idx: int) -> None:
            try:
                # 用不同参数区分每次调用：getSpeed 无参，
                # 改用 setLed（带参数）来验证 payload 不串
                elapsed, ret = cli.call(
                    "Device.setLed", timeout=15.0, on=(idx % 2 == 0), brightness=idx
                )
                results[idx] = (elapsed, ret)
            except Exception as e:  # noqa: BLE001
                errors.append(f"[{idx}] {e}")

        t0 = time.monotonic()
        threads = [threading.Thread(target=worker, args=(i,)) for i in range(n)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=20.0)
        total = time.monotonic() - t0

        ok.check(not errors, "所有并发调用都完成", "; ".join(errors[:3]))
        ok.check(
            all(r is not None for r in results),
            "全部返回",
            f"{sum(1 for r in results if r is not None)}/{n}",
        )
        # payload 不串：setLed 的返回是 brightness（code = brightness）
        bad = []
        for idx, r in enumerate(results):
            if r is None:
                continue
            code = getattr(r, "code", None)
            if code is None and isinstance(r, int):
                code = r
            if code is not None and code != idx:
                bad.append(f"[{idx}] got code={code}")
        ok.check(not bad, "payload 不串（code == 各自的 brightness）", "; ".join(bad[:3]))
        print(f"  墙钟 {total*1000:.0f} ms（{n} 路并发）")
    finally:
        cli.close()


def case_multi_conn(codec: Any, host: str, port: int, n_conn: int, n_call: int) -> None:
    """C4：多连接并发 —— 多条 TCP 连接各自独立工作。"""
    print(f"\n-- C4：{n_conn} 条连接 × {n_call} 次调用 --")
    ok = Result()
    lock = threading.Lock()
    done = [0]
    errors: List[str] = []

    def worker(conn_idx: int) -> None:
        try:
            link = TcpLink(host, port)
            cli = ConcurrentClient(link, codec)
            try:
                for i in range(n_call):
                    cli.call("Device.getInfo", timeout=10.0)
                    with lock:
                        done[0] += 1
            finally:
                cli.close()
        except Exception as e:  # noqa: BLE001
            with lock:
                errors.append(f"[conn{conn_idx}] {e}")

    t0 = time.monotonic()
    threads = [threading.Thread(target=worker, args=(i,)) for i in range(n_conn)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=30.0)
    total = time.monotonic() - t0

    ok.check(not errors, "所有连接都正常完成", "; ".join(errors[:3]))
    ok.check(done[0] == n_conn * n_call, "调用次数正确", f"{done[0]}/{n_conn*n_call}")
    print(f"  墙钟 {total*1000:.0f} ms（{done[0]} 次调用）")


# ============================================================ main


def main() -> int:
    ap = argparse.ArgumentParser(description="ESP32-C5 TCP server 并发联调客户端")
    ap.add_argument("--host", required=True, help="C5 的 IP")
    ap.add_argument("--port", type=int, default=7788)
    ap.add_argument("--slow-ms", type=int, default=300, help="C5 侧耗时方法的 sleep 时长")
    ap.add_argument("--parallel", type=int, default=8, help="单连接并发路数")
    ap.add_argument("--conns", type=int, default=4, help="多连接测试的连接数")
    ap.add_argument("--calls", type=int, default=10, help="每连接的调用次数")
    ap.add_argument("--only", default="", help="只跑某个用例（smoke/wake/parallel/multi）")
    args = ap.parse_args()

    codec = mrpc_types.Codec()

    print("=" * 60)
    print(f" ESP32-C5 并发联调客户端  →  {args.host}:{args.port}")
    print("=" * 60)

    try:
        TcpLink(args.host, args.port, timeout=5.0).close()
    except OSError as e:
        print(f"!! 连不上 {args.host}:{args.port} —— {e}")
        print("   确认 C5 已烧录 tcpsrv 固件、已连上 WiFi、串口上看到「TCP server listening」")
        return 2

    only = args.only.strip()
    try:
        if not only or only == "smoke":
            case_smoke(codec, args.host, args.port)
        if not only or only == "wake":
            case_wake_latency(codec, args.host, args.port, args.slow_ms)
        if not only or only == "parallel":
            case_parallel_on_one_conn(codec, args.host, args.port, args.parallel)
        if not only or only == "multi":
            case_multi_conn(codec, args.host, args.port, args.conns, args.calls)
    except Exception as e:  # noqa: BLE001
        print(f"!! 用例异常：{e}")
        import traceback

        traceback.print_exc()
        return 1

    print("\n全部用例执行完毕（各用例的断言见上方 [ok]/[FAIL] 标记）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
