#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc — Python 服务端回归测试（双向 RPC 能力补齐）

覆盖
----------------------------------------------------------------------
A4  Python 客户端调用 Python 服务端成功
+   服务端行为契约（设计契约 §3.2 逐条）：
      未知 method_id    → ERROR 帧，错误码 -1
      unpack_args 失败  → ERROR 帧，错误码 -2
      impl 抛异常       → ERROR 帧，错误码 -6
      impl 正常返回     → RESPONSE 帧，payload = pack_ret(result)
      无返回值方法      → RESPONSE 帧，payload 长度为 0
+   ERROR 帧载荷是 2 字节小端 int16（与 C 侧 mrpc_send_error 逐字节一致）
+   构造时校验 codec 提供 unpack_args / pack_ret（缺失 → 清晰异常）
+   Python 侧错误码常量与 C 侧 include/minirpc_err.h 逐个对齐
+   框架本体不 import 任何 IDL 生成物

用法：
    python tests/test_python_server.py
"""

from __future__ import annotations

import os
import re
import struct
import sys
from typing import Any, Dict, List, Mapping, Optional

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "python"))

import minirpc  # noqa: E402
from minirpc.client import Link, RpcClient, RpcError  # noqa: E402
from minirpc.errors import (  # noqa: E402
    MRPC_ERR_BAD_FRAME,
    MRPC_ERR_DECODE,
    MRPC_ERR_DISPATCH,
    MRPC_ERR_ENCODE,
    MRPC_ERR_IMPL,
    MRPC_ERR_NO_SPACE,
    MRPC_ERR_TIMEOUT,
    MRPC_ERR_UNKNOWN_METHOD,
    MRPC_OK,
)
from minirpc.frame import MsgType, build_frame, parse_header  # noqa: E402
from minirpc.server import RpcServer  # noqa: E402

_PASS = 0
_FAIL = 0


def check(cond: bool, msg: str) -> None:
    global _PASS, _FAIL
    if cond:
        _PASS += 1
    else:
        _FAIL += 1
        print(f"  [FAIL] {msg}")


# ---------------------------------------------------------------- 测试脚手架


class _ListLink(Link):
    """把发出的帧收集起来，并按脚本吐出预置的帧。"""

    def __init__(self, incoming: Optional[List[bytes]] = None):
        self.sent: List[bytes] = []
        self._incoming = list(incoming or [])

    def send_frame(self, frame: bytes) -> None:
        self.sent.append(frame)

    def recv_frame(self, timeout: float = 0.05) -> Optional[bytes]:
        if not self._incoming:
            return None
        return self._incoming.pop(0)


class _FullCodec:
    """同时具备客户端方向与服务端方向方法的 codec。"""

    method_ids = {"T.echo": 1, "T.void": 2, "T.boom": 3, "T.badargs": 4}

    def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes:
        return struct.pack("<I", int(args.get("value", 0)))

    def unpack_ret(self, method: str, data: bytes) -> Any:
        if len(data) < 4:
            return 0
        return struct.unpack_from("<I", data)[0]

    def unpack_args(self, method: str, data: bytes) -> Dict[str, Any]:
        if method == "T.badargs":
            raise ValueError("解码失败（测试用例）")
        if len(data) < 4:
            return {"value": 0}
        return {"value": struct.unpack_from("<I", data)[0]}

    def pack_ret(self, method: str, result: Any) -> bytes:
        if result is None:
            return b""
        return struct.pack("<I", int(result) & 0xFFFFFFFF)


def _make_server(codec: Any = None) -> RpcServer:
    link = _ListLink()
    server = RpcServer(link, codec if codec is not None else _FullCodec())
    server.register("T.echo", lambda **kw: int(kw.get("value", 0)) + 1)
    server.register("T.void", lambda **kw: None)
    server.register("T.boom", self_raiser)
    return server


def self_raiser(**kwargs: Any) -> int:
    raise RuntimeError("实现失败（测试用例）")


def _sent_frame(server: RpcServer) -> bytes:
    return server._link.sent[-1]


# ---------------------------------------------------------------- 用例


def test_normal_response() -> None:
    print("[测试] 正常调用 → RESPONSE 帧，payload = pack_ret(result)")
    codec = _FullCodec()
    link = _ListLink([build_frame(1, 7, MsgType.REQUEST, struct.pack("<I", 41))])
    server = RpcServer(link, codec)
    server.register("T.echo", lambda **kw: int(kw.get("value", 0)) + 1)
    n = server.poll()
    check(n == 1, f"poll 应处理 1 帧，实际 {n}")
    check(len(link.sent) == 1, f"应回 1 帧，实际 {len(link.sent)}")

    frame = link.sent[0]
    parsed = parse_header(frame)
    check(parsed is not None, "响应帧头应合法")
    if parsed is not None:
        msg_type, method_id, req_id, payload_len, _flags = parsed
        check(msg_type == MsgType.RESPONSE, f"帧类型应为 RESPONSE，实际 {msg_type}")
        check(method_id == 1, f"method_id 应为 1，实际 {method_id}")
        check(req_id == 7, f"req_id 应原样带回，实际 {req_id}")
        check(payload_len == 4, f"载荷长度应为 4，实际 {payload_len}")
        check(frame[12:] == struct.pack("<I", 42), "载荷应是 pack_ret 的结果")


def test_unknown_method() -> None:
    print("[测试] 未知 method_id → ERROR 帧，错误码 -1")
    codec = _FullCodec()
    link = _ListLink([build_frame(77, 3, MsgType.REQUEST, b"")])
    server = RpcServer(link, codec)
    n = server.poll()
    check(n == 1, f"poll 应处理 1 帧，实际 {n}")
    check(len(link.sent) == 1, f"应回 1 帧，实际 {len(link.sent)}")

    frame = link.sent[0]
    parsed = parse_header(frame)
    check(parsed is not None, "错误帧头应合法")
    if parsed is not None:
        msg_type, method_id, req_id, payload_len, _flags = parsed
        check(msg_type == MsgType.ERROR, f"帧类型应为 ERROR，实际 {msg_type}")
        check(method_id == 77, f"method_id 应原样带回，实际 {method_id}")
        check(req_id == 3, f"req_id 应原样带回，实际 {req_id}")
        check(payload_len == 2, f"错误载荷应为 2 字节，实际 {payload_len}")
        check(frame[12:] == struct.pack("<h", MRPC_ERR_UNKNOWN_METHOD),
              f"错误码载荷应为 ff ff，实际 {frame[12:].hex()}")
        check(struct.unpack("<h", frame[12:])[0] == -1, "错误码应解析为 -1")


def test_decode_failure() -> None:
    print("[测试] unpack_args 失败 → ERROR 帧，错误码 -2")
    codec = _FullCodec()
    link = _ListLink([build_frame(4, 5, MsgType.REQUEST, struct.pack("<I", 1))])
    server = RpcServer(link, codec)
    server.register("T.badargs", lambda **kw: 0)
    n = server.poll()
    check(n == 1, f"poll 应处理 1 帧，实际 {n}")
    check(len(link.sent) == 1, f"应回 1 帧，实际 {len(link.sent)}")
    if link.sent:
        frame = link.sent[0]
        parsed = parse_header(frame)
        check(parsed is not None and parsed[0] == MsgType.ERROR, "应是 ERROR 帧")
        check(frame[12:] == struct.pack("<h", MRPC_ERR_DECODE),
              f"错误码载荷应为 fe ff，实际 {frame[12:].hex()}")


def test_impl_failure() -> None:
    print("[测试] impl 抛异常 → ERROR 帧，错误码 -6")
    codec = _FullCodec()
    link = _ListLink([build_frame(3, 6, MsgType.REQUEST, struct.pack("<I", 1))])
    server = RpcServer(link, codec)
    server.register("T.boom", self_raiser)
    n = server.poll()
    check(n == 1, f"poll 应处理 1 帧，实际 {n}")
    check(len(link.sent) == 1, f"应回 1 帧，实际 {len(link.sent)}")
    if link.sent:
        frame = link.sent[0]
        parsed = parse_header(frame)
        check(parsed is not None and parsed[0] == MsgType.ERROR, "应是 ERROR 帧")
        check(frame[12:] == struct.pack("<h", MRPC_ERR_IMPL),
              f"错误码载荷应为 fa ff，实际 {frame[12:].hex()}")


def test_void_method() -> None:
    print("[测试] 无返回值方法 → RESPONSE 帧，payload 长度为 0")
    codec = _FullCodec()
    link = _ListLink([build_frame(2, 8, MsgType.REQUEST, struct.pack("<I", 1))])
    server = RpcServer(link, codec)
    server.register("T.void", lambda **kw: None)
    n = server.poll()
    check(n == 1, f"poll 应处理 1 帧，实际 {n}")
    if link.sent:
        parsed = parse_header(link.sent[0])
        check(parsed is not None and parsed[0] == MsgType.RESPONSE, "应是 RESPONSE 帧")
        check(parsed is not None and parsed[3] == 0, f"载荷长度应为 0，实际 {parsed[3]}")


def test_codec_requirements() -> None:
    print("[测试] codec 缺少 unpack_args / pack_ret → 清晰异常")

    class ClientOnly:
        method_ids = {"a": 1}

        def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes:
            return b""

        def unpack_ret(self, method: str, data: bytes) -> Any:
            return None

    try:
        RpcServer(_ListLink(), ClientOnly())
        check(False, "缺服务端方法时应抛 TypeError")
    except TypeError as e:
        check("unpack_args" in str(e), "异常信息应指出缺 unpack_args")
        check("pack_ret" in str(e), "异常信息应指出缺 pack_ret")

    class MissingPackRet(ClientOnly):
        def unpack_args(self, method: str, data: bytes) -> Dict[str, Any]:
            return {}

    try:
        RpcServer(_ListLink(), MissingPackRet())
        check(False, "缺 pack_ret 时应抛 TypeError")
    except TypeError as e:
        check("pack_ret" in str(e), "异常信息应指出缺 pack_ret")

    # 客户端方向的 codec 不该因为服务端新增而失效
    from minirpc.codec import ServiceCodec

    check(isinstance(ClientOnly(), ServiceCodec), "客户端方向的 codec 仍应满足 ServiceCodec")


def test_register_unknown_name() -> None:
    print("[测试] register 未在 method_ids 里的方法 → KeyError")
    server = _make_server()
    try:
        server.register("T.nope", lambda **kw: None)
        check(False, "未注册的方法名应抛 KeyError")
    except KeyError:
        check(True, "未注册的方法名应抛 KeyError")


def test_a4_python_client_to_python_server() -> None:
    print("[测试] A4：Python 客户端调用 Python 服务端")

    # 一对互连的链路
    class Pair:
        def __init__(self) -> None:
            self.a_in: List[bytes] = []
            self.b_in: List[bytes] = []
            self.a_out: List[bytes] = []
            self.b_out: List[bytes] = []

    pair = Pair()

    class ALink(Link):
        def send_frame(self, frame: bytes) -> None:
            pair.b_in.append(frame)

        def recv_frame(self, timeout: float = 0.05) -> Optional[bytes]:
            if not pair.a_in:
                return None
            return pair.a_in.pop(0)

    class BLink(Link):
        def send_frame(self, frame: bytes) -> None:
            pair.a_in.append(frame)

        def recv_frame(self, timeout: float = 0.05) -> Optional[bytes]:
            if not pair.b_in:
                return None
            return pair.b_in.pop(0)

    codec = _FullCodec()
    server = RpcServer(BLink(), codec)
    server.register("T.echo", lambda **kw: int(kw.get("value", 0)) + 1)

    client = RpcClient(ALink(), codec)

    # Python 客户端是同步的：服务端要在客户端等待期间把响应写回来。
    # 这里用一个后台线程跑服务端的事件循环。
    import threading

    stop = threading.Event()

    def serve() -> None:
        while not stop.is_set():
            server.poll()

    th = threading.Thread(target=serve, daemon=True)
    th.start()
    try:
        result = client.call("T.echo", value=41, timeout=5.0)
    finally:
        stop.set()
        th.join(timeout=2.0)

    check(result == 42, f"客户端应拿到 42，实际 {result}")


def test_error_codes_match_c_header() -> None:
    print("[测试] Python 错误码常量与 C 侧 minirpc_err.h 逐个对齐")
    header = os.path.join(ROOT, "include", "minirpc_err.h")
    with open(header, "r", encoding="utf-8") as f:
        text = f.read()

    # MRPC_OK 写作 0（无括号），其余写作 (-N)
    pattern = re.compile(r"#define\s+(MRPC_[A-Z_]+)\s+\(?(-?\d+)\)?")
    c_codes = {name: int(value) for name, value in pattern.findall(text)}
    check(len(c_codes) >= 9, f"应从 C 头文件解析出 9 个错误码，实际 {len(c_codes)}")

    for name, value in sorted(c_codes.items()):
        py_name = name
        check(hasattr(minirpc, py_name), f"Python 侧应导出 {py_name}")
        if hasattr(minirpc, py_name):
            check(
                getattr(minirpc, py_name) == value,
                f"{py_name} 应为 {value}，实际 {getattr(minirpc, py_name)}",
            )


def test_framework_has_no_generated_dependency() -> None:
    print("[测试] 框架本体不 import 任何 IDL 生成物")
    pkg = os.path.join(ROOT, "python", "minirpc")
    forbidden = ("minirpc_gen", "mrpc_types", "minirpc_pb2")
    offenders: List[str] = []
    for name in sorted(os.listdir(pkg)):
        if not name.endswith(".py"):
            continue
        with open(os.path.join(pkg, name), "r", encoding="utf-8") as f:
            text = f.read()
        for token in forbidden:
            # 只看真正的 import 语句（注释里提到不算）
            for line in text.splitlines():
                stripped = line.strip()
                if stripped.startswith(("import ", "from ")) and token in stripped:
                    offenders.append(f"{name}: {stripped}")
    check(not offenders, f"框架本体不得依赖生成物，发现：{offenders}")


def main() -> int:
    print("=== minirpc Python 服务端回归测试（双向 RPC 能力补齐） ===")
    test_normal_response()
    test_unknown_method()
    test_decode_failure()
    test_impl_failure()
    test_void_method()
    test_codec_requirements()
    test_register_unknown_name()
    test_a4_python_client_to_python_server()
    test_error_codes_match_c_header()
    test_framework_has_no_generated_dependency()
    print(f"\n通过 {_PASS}，失败 {_FAIL}")
    return 0 if _FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
