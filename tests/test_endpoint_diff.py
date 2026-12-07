#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc — 端点语义差分测试（C 侧 ↔ Python 侧）

这个测试存在的理由
----------------------------------------------------------------------
帧解析器对齐了（P0 的 tests/test_frame_diff.py），但**端点语义**没对齐过：
方法号怎么路由、req_id 怎么配对、错误码怎么给、超时怎么回收 ——
这些才是跨语言调用真正依赖的行为。两侧各写各的，很容易悄悄分叉。

做法
----------------------------------------------------------------------
1. 同一组场景（basic / unknown_method / decode_fail / impl_fail /
   req_mismatch / timeout）分别跑在：
     - C 侧：tests/endpoint_diff_harness.c 编译出的 harness
     - Python 侧：本文件里的同构实现（真实使用 RpcClient + RpcServer）
2. 比对两侧的**逐条事件序列**：
     tx/rx method=<m> req=<r> type=<t> flags=<f> payload=<hex>
     cb       method=<m> req=<r> status=<s> payload=<hex> decoded=<d>
3. 任一场景两侧不一致 → 打印差异并判失败。

为什么比「逐条事件」而不只比「最终结果」
----------------------------------------------------------------------
只比最终结果会漏掉三类分叉：
   - 缓冲态：帧的收/发顺序不同（先收哪一帧）
   - 回收时机：超时回收发生在收帧之前还是之后
   - 配对过程：错配的 req_id 有没有被归档、有没有误配
逐条事件把这三类都盯住了。

用法
----------------------------------------------------------------------
    python tests/test_endpoint_diff.py [--harness build/endpoint_diff_harness]

另外还跑两个跨语言端到端用例：
    A2  C 客户端 → Python 服务端
    A3  Python 客户端 → C 服务端
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
from typing import Any, Callable, Dict, List, Optional, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "python"))

from minirpc.client import RpcClient, RpcError, RpcTimeout  # noqa: E402
from minirpc.errors import MRPC_ERR_IMPL, MRPC_ERR_UNKNOWN_METHOD  # noqa: E402
from minirpc.frame import (  # noqa: E402
    FRAME_HEADER_SIZE,
    MsgType,
    build_frame,
    frame_payload,
    parse_header,
)
from minirpc.server import RpcServer  # noqa: E402

# ---------------------------------------------------------------- 方法号
MID_ECHO = 1
MID_WIDE = 2
MID_DECODE_FAIL = 3
MID_IMPL_FAIL = 4
MID_ASYNC = 5
MID_UNKNOWN = 99


# ---------------------------------------------------------------- 测试 codec


class DiffCodec:
    """测试用编解码器（不依赖任何 IDL 生成物）。

    WIRE 编码只带第一个 uint32，与 C 侧 harness 的方法表一致 ——
    这样两侧的线上字节逐字节相同，比对才有意义。
    """

    method_ids = {
        "Echo": MID_ECHO,
        "Wide": MID_WIDE,
        "DecodeFail": MID_DECODE_FAIL,
        "ImplFail": MID_IMPL_FAIL,
        "Async": MID_ASYNC,
        "Unknown": MID_UNKNOWN,
    }

    def pack_args(self, method: str, args: Dict[str, Any]) -> bytes:
        if method == "Unknown":
            return b""
        value = int(args.get("value", 0))
        return struct.pack("<I", value & 0xFFFFFFFF)

    def unpack_ret(self, method: str, data: bytes) -> Any:
        if len(data) < 4:
            return 0
        return struct.unpack_from("<I", data)[0]

    def unpack_args(self, method: str, data: bytes) -> Dict[str, Any]:
        if method == "DecodeFail":
            raise ValueError("解码失败（测试用例）")
        if len(data) < 4:
            return {"value": 0}
        return {"value": struct.unpack_from("<I", data)[0]}

    def pack_ret(self, method: str, result: Any) -> bytes:
        return struct.pack("<I", int(result) & 0xFFFFFFFF)


# ---------------------------------------------------------------- 事件日志


def frame_line(kind: str, frame: bytes) -> str:
    """把一帧规范化成事件行（必须与 C 侧逐字节一致）。"""
    parsed = parse_header(frame)
    if parsed is None:
        return f"{kind} bad-frame len={len(frame)}"
    msg_type, method_id, req_id, _payload_len, flags = parsed
    payload = frame_payload(frame)
    return (
        f"{kind} method={method_id} req={req_id} "
        f"type={int(msg_type) & 0x7F} flags={flags} payload={payload.hex()}"
    )


class LoopLink:
    """一端链路。

    send_frame 把帧投递给对端；recv_frame 从自己的收件箱取一帧。
    pump 是「客户端等不到数据时让服务端先处理一下」的钩子 ——
    Python 客户端是同步的（一问一答），而服务端要在这期间把响应写回来，
    于是由链路在取帧前驱动一次服务端。
    """

    def __init__(self, name: str, log: List[str]):
        self.name = name
        self.log = log
        self.inbox: List[bytes] = []
        self.peer: Optional["LoopLink"] = None
        self.pump: Optional[Callable[[], None]] = None

    def send_frame(self, frame: bytes) -> None:
        self.log.append(frame_line("tx", frame))
        assert self.peer is not None
        self.peer.inbox.append(frame)

    def recv_frame(self, timeout: float = 0.05) -> Optional[bytes]:
        # 先驱动对端（服务端）处理，避免同步客户端与服务端互相等待
        if self.pump is not None:
            self.pump()
        if not self.inbox:
            return None
        frame = self.inbox.pop(0)
        self.log.append(frame_line("rx", frame))
        return frame


# ---------------------------------------------------------------- Python 侧场景


class DiffEnv:
    """一次场景运行的环境：客户端、服务端、两条链路、事件日志。"""

    def __init__(self) -> None:
        self.log: List[str] = []
        self.codec = DiffCodec()
        self.client_link = LoopLink("client", self.log)
        self.server_link = LoopLink("server", self.log)
        self.client_link.peer = self.server_link
        self.server_link.peer = self.client_link

        self.client = RpcClient(self.client_link, self.codec)
        self.server = RpcServer(self.server_link, self.codec)

        self.server.register("Echo", self._echo_impl)
        self.server.register("Wide", self._echo_impl)
        self.server.register("ImplFail", self._impl_fail_impl)
        # Async —— C 侧走异步路径（投递到 OSAL），Python 侧走同步路径。
        # 异步化只改服务端执行时机，不改帧格式与错误码编码，
        # 因此两侧的事件序列必须逐条相同（设计契约 §9.4）。
        self.server.register("Async", self._echo_impl)
        # DecodeFail **要注册**（否则会被当成未知方法 → -1）：
        # 它注册了但 codec.unpack_args 会抛异常 → 回 -2，与 C 侧解码失败的路径对齐。
        self.server.register("DecodeFail", self._echo_impl)
        # Unknown **不注册** → 未知方法 → -1

        # 客户端取帧前先让服务端处理一次（见 LoopLink.recv_frame 的说明）
        self.client_link.pump = self._pump_server
        self.drop = False

    @staticmethod
    def _echo_impl(**kwargs: Any) -> int:
        return int(kwargs.get("value", 0)) + 1

    @staticmethod
    def _impl_fail_impl(**kwargs: Any) -> int:
        raise RuntimeError("实现失败（测试用例）")

    def _pump_server(self) -> None:
        if self.drop:
            # 丢弃模式：取走请求但不处理（不回响应）
            self.server_link.recv_frame(timeout=0)
            return
        self.server.poll()


def cb_line(method_id: int, req_id: int, status: int, payload: bytes, decoded: Optional[int]) -> str:
    dec = "-" if decoded is None else str(decoded)
    return f"cb method={method_id} req={req_id} status={status} payload={payload.hex()} decoded={dec}"


def decode_value(payload: bytes) -> Optional[int]:
    if len(payload) < 4:
        return None
    return struct.unpack_from("<I", payload)[0]


def run_case_basic(env: DiffEnv) -> None:
    env.log.append("case basic")
    try:
        raw = env.client.call("Echo", unpack_result=lambda d: d, value=0x11223344, timeout=1.0)
    except RpcError as exc:
        env.log.append(cb_line(MID_ECHO, 1, exc.code, b"", None))
    else:
        env.log.append(cb_line(MID_ECHO, 1, 0, raw, decode_value(raw)))
    env.log.append("end")


def run_case_unknown_method(env: DiffEnv) -> None:
    env.log.append("case unknown_method")
    try:
        raw = env.client.call("Unknown", unpack_result=lambda d: d, timeout=1.0)
    except RpcError as exc:
        env.log.append(cb_line(MID_UNKNOWN, 1, exc.code, b"", None))
    else:
        env.log.append(cb_line(MID_UNKNOWN, 1, 0, raw, decode_value(raw)))
    env.log.append("end")


def run_case_decode_fail(env: DiffEnv) -> None:
    env.log.append("case decode_fail")
    try:
        raw = env.client.call("DecodeFail", unpack_result=lambda d: d, value=0x01020304, timeout=1.0)
    except RpcError as exc:
        env.log.append(cb_line(MID_DECODE_FAIL, 1, exc.code, b"", None))
    else:
        env.log.append(cb_line(MID_DECODE_FAIL, 1, 0, raw, decode_value(raw)))
    env.log.append("end")


def run_case_impl_fail(env: DiffEnv) -> None:
    env.log.append("case impl_fail")
    try:
        raw = env.client.call("ImplFail", unpack_result=lambda d: d, value=0x01020304, timeout=1.0)
    except RpcError as exc:
        env.log.append(cb_line(MID_IMPL_FAIL, 1, exc.code, b"", None))
    else:
        env.log.append(cb_line(MID_IMPL_FAIL, 1, 0, raw, decode_value(raw)))
    env.log.append("end")


def run_case_req_mismatch(env: DiffEnv) -> None:
    env.log.append("case req_mismatch")
    # 先塞一帧 req_id 对不上的响应（req_id = 101）
    env.client_link.inbox.append(
        build_frame(MID_ECHO, 101, MsgType.RESPONSE, bytes.fromhex("11223344"))
    )
    try:
        raw = env.client.call("Echo", unpack_result=lambda d: d, value=0x0A0B0C0D, timeout=1.0)
    except RpcError as exc:
        env.log.append(cb_line(MID_ECHO, 1, exc.code, b"", None))
    else:
        env.log.append(cb_line(MID_ECHO, 1, 0, raw, decode_value(raw)))
    env.log.append("end")


def run_case_timeout(env: DiffEnv) -> None:
    env.log.append("case timeout")
    env.drop = True  # 服务端收下请求但不回响应
    try:
        env.client.call("Echo", unpack_result=lambda d: d, value=0x55667788, timeout=0.05)
    except RpcTimeout:
        env.log.append(cb_line(MID_ECHO, 1, -5, b"", None))
    except RpcError as exc:
        env.log.append(cb_line(MID_ECHO, 1, exc.code, b"", None))
    env.drop = False

    # 迟到的响应：不许产生幽灵回调
    late = build_frame(MID_ECHO, 1, MsgType.RESPONSE, struct.pack("<I", 0x55667799))
    env.client_link.inbox.append(late)
    frame = env.client_link.recv_frame(timeout=0)
    assert frame is not None
    # 走客户端真实的匹配路径：迟到的响应不会再触发任何回调
    env.client._handle_frame(frame, 1)
    env.log.append("end")


def run_case_async(env: DiffEnv) -> None:
    """异步路径对拍：C 侧投递到 OSAL 后回响应，Python 侧同步回响应。

    两者的事件序列必须逐条相同 —— 异步化只改执行时机。
    """
    env.log.append("case async")
    try:
        raw = env.client.call("Async", unpack_result=lambda d: d, value=0x0A0B0C0D, timeout=1.0)
    except RpcError as exc:
        env.log.append(cb_line(MID_ASYNC, 1, exc.code, b"", None))
    else:
        env.log.append(cb_line(MID_ASYNC, 1, 0, raw, decode_value(raw)))
    env.log.append("end")


CASES: List[Tuple[str, Callable[[DiffEnv], None]]] = [
    ("basic", run_case_basic),
    ("unknown_method", run_case_unknown_method),
    ("decode_fail", run_case_decode_fail),
    ("impl_fail", run_case_impl_fail),
    ("req_mismatch", run_case_req_mismatch),
    ("timeout", run_case_timeout),
    ("async", run_case_async),
]


def run_python_cases() -> List[str]:
    """跑完全部场景，返回事件序列。"""
    lines: List[str] = []
    for _name, fn in CASES:
        env = DiffEnv()
        fn(env)
        lines.extend(env.log)
    return lines


# ---------------------------------------------------------------- harness 驱动


def run_harness(harness: str) -> List[str]:
    proc = subprocess.run(
        [harness],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        raise SystemExit(
            f"harness 退出码 {proc.returncode}\n{proc.stderr.decode('utf-8', 'replace')}"
        )
    return proc.stdout.decode("utf-8").splitlines()


# ---------------------------------------------------------------- 跨语言端到端


class PipeLink:
    """把子进程的 stdin/stdout 当成链路（跨语言端到端用例用）。"""

    def __init__(self, proc: subprocess.Popen):
        self.proc = proc

    def send_frame(self, frame: bytes) -> None:
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def _read_exact(self, n: int) -> Optional[bytes]:
        buf = b""
        while len(buf) < n:
            chunk = self.proc.stdout.read(n - len(buf))
            if not chunk:
                return None
            buf += chunk
        return buf

    def recv_frame(self, timeout: float = 5.0) -> Optional[bytes]:
        header = self._read_exact(FRAME_HEADER_SIZE)
        if header is None:
            return None
        parsed = parse_header(header)
        if parsed is None:
            return None
        payload_len = parsed[3]
        payload = b""
        if payload_len:
            payload = self._read_exact(payload_len)
            if payload is None:
                return None
        return header + payload


def test_a2_c_client_to_python_server(harness: str) -> bool:
    """A2：C 客户端调用 Python 服务端。"""
    proc = subprocess.Popen(
        [harness, "client"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        # 命令：call <method_id> <args_hex> <timeout_ms>
        proc.stdin.write(b"call 1 44332211 2000\n")
        proc.stdin.flush()

        link = PipeLink(proc)
        codec = DiffCodec()
        server = RpcServer(link, codec)
        server.register("Echo", lambda **kw: int(kw.get("value", 0)) + 1)

        # 服务端 poll：读 C 客户端发来的请求帧 → 回响应
        handled = server.poll()
        if handled != 1:
            print(f"[FAIL] A2：Python 服务端处理了 {handled} 帧（期望 1）", file=sys.stderr)

        stderr = proc.stderr.readline().decode("utf-8", "replace").strip()
        proc.wait(timeout=5.0)
    finally:
        if proc.poll() is None:
            proc.kill()

    ok = 'status=0' in stderr and 'decoded=287454021' in stderr
    print(f"  A2 C 客户端 → Python 服务端：{stderr}")
    if not ok:
        print("[FAIL] A2：C 客户端调用 Python 服务端未成功", file=sys.stderr)
    return ok


def test_a3_python_client_to_c_server(harness: str) -> bool:
    """A3：Python 客户端调用 C 服务端。"""
    proc = subprocess.Popen(
        [harness, "server"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        link = PipeLink(proc)
        codec = DiffCodec()
        client = RpcClient(link, codec)
        result = client.call("Echo", value=0x11223344, timeout=5.0)
        proc.stdin.close()
        proc.wait(timeout=5.0)
    finally:
        if proc.poll() is None:
            proc.kill()

    ok = result == 0x11223345
    print(f"  A3 Python 客户端 → C 服务端：返回 {result}")
    if not ok:
        print(f"[FAIL] A3：Python 客户端调用 C 服务端结果不对：{result}", file=sys.stderr)
    return ok


# ---------------------------------------------------------------- 主流程


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="minirpc 端点语义差分测试（C ↔ Python）")
    ap.add_argument(
        "--harness",
        default=os.path.join(ROOT, "build", "endpoint_diff_harness"),
        help="C 侧 harness 可执行文件路径",
    )
    args = ap.parse_args(argv)

    if not os.path.isfile(args.harness):
        print(f"[FAIL] 找不到 harness：{args.harness}", file=sys.stderr)
        print(
            "       先编译：gcc -std=c99 -Iinclude tests/endpoint_diff_harness.c "
            "src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c "
            "-o build/endpoint_diff_harness",
            file=sys.stderr,
        )
        return 2

    c_lines = run_harness(args.harness)
    py_lines = run_python_cases()

    failures = 0
    if len(c_lines) != len(py_lines):
        print(
            f"[FAIL] 两侧事件条数不同：C {len(c_lines)} 行，Python {len(py_lines)} 行",
            file=sys.stderr,
        )
        failures += 1
    for idx, (c_line, py_line) in enumerate(zip(c_lines, py_lines)):
        if c_line != py_line:
            failures += 1
            if failures <= 10:
                print(f"[FAIL] 第 {idx + 1} 行不一致：", file=sys.stderr)
                print(f"       C  : {c_line}", file=sys.stderr)
                print(f"       Py : {py_line}", file=sys.stderr)

    print(f"端点语义差分用例 {len(CASES)} 个，事件 {len(c_lines)} 行，不一致 {failures} 处")
    if failures:
        print("[FAIL] C ↔ Python 端点语义存在分叉", file=sys.stderr)
        return 1
    print("[ ok ] C ↔ Python 端点语义行为完全一致（0 分叉）")

    print("跨语言端到端：")
    a2 = test_a2_c_client_to_python_server(args.harness)
    a3 = test_a3_python_client_to_c_server(args.harness)
    if not (a2 and a3):
        return 1
    print("[ ok ] A2 / A3 跨语言端到端均通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
