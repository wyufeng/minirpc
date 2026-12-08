#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc — Python 侧服务端推送回归测试（server → client）

覆盖
----------------------------------------------------------------------
PP1  帧字节级正确：type=ONEWAY、flags 含 PUSH、req_id=0
PP2  客户端收到推送 → 派发给 on_push 回调（方法名 + 载荷）
PP3  推送帧**不执行**任何本地实现（服务端方向）
PP4  客户端 → 服务端的 ONEWAY 行为不变（仍执行本地 impl）
PP5  推送帧不会被当成"滞留响应"归档（req_id=0 不进 _stash）
PP6  没有注册 on_push 时收到推送帧 → 不崩
PP7  空载荷推送（通知型）也能正确派发
PP8  Python 服务端 send_push 与 C 侧 mrpc_send_push 的帧字节一致

用法：
    python tests/test_python_push.py
"""

from __future__ import annotations

import os
import struct
import sys
from typing import Any, Dict, List, Mapping, Optional

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "python"))

from minirpc.client import Link, RpcClient  # noqa: E402
from minirpc.frame import (  # noqa: E402
    FLAG_LAYOUT,
    FLAG_PUSH,
    MsgType,
    build_frame,
    parse_header,
)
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


class _Codec:
    """同时具备客户端方向与服务端方向方法的 codec。"""

    method_ids = {"T.echo": 1, "T.notify": 2}

    def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes:
        return struct.pack("<I", int(args.get("value", 0)))

    def unpack_ret(self, method: str, data: bytes) -> Any:
        if len(data) < 4:
            return 0
        return struct.unpack_from("<I", data)[0]

    def unpack_args(self, method: str, data: bytes) -> Dict[str, Any]:
        if len(data) < 4:
            return {"value": 0}
        return {"value": struct.unpack_from("<I", data)[0]}

    def pack_ret(self, method: str, result: Any) -> bytes:
        if result is None:
            return b""
        return struct.pack("<I", int(result) & 0xFFFFFFFF)


# ---------------------------------------------------------------- 用例


def test_push_frame_bytes() -> None:
    print("[测试] PP1：推送帧字节级正确（type=ONEWAY / flags 含 PUSH / req_id=0）")
    link = _ListLink()
    server = RpcServer(link, _Codec())
    server.send_push("T.notify", 0xAABBCCDD)

    check(len(link.sent) == 1, f"应发出 1 帧，实际 {len(link.sent)}")
    if not link.sent:
        return

    parsed = parse_header(link.sent[0])
    check(parsed is not None, "推送帧头应合法")
    if parsed is None:
        return
    msg_type, method_id, req_id, payload_len, flags = parsed
    check(msg_type == MsgType.ONEWAY, f"帧类型应为 ONEWAY，实际 {msg_type}")
    check((flags & FLAG_PUSH) != 0, "推送帧必须带方向位")
    check(req_id == 0, f"推送帧 req_id 必须为 0，实际 {req_id}")
    check(method_id == 2, f"method_id 应为 2，实际 {method_id}")
    check(payload_len == 4, f"载荷长度应为 4，实际 {payload_len}")
    check(link.sent[0][12:] == struct.pack("<I", 0xAABBCCDD), "载荷应是 pack_ret 的结果")


def test_client_receives_push() -> None:
    print("[测试] PP2：客户端收到推送 → on_push 回调（方法名 + 载荷）")
    push_frame = build_frame(2, 0, MsgType.ONEWAY, struct.pack("<I", 7), flags=FLAG_PUSH)
    link = _ListLink([push_frame])
    received: List[Any] = []
    client = RpcClient(link, _Codec(), on_push=lambda name, data: received.append((name, data)))

    n = client.poll(timeout=0.0)
    check(n == 1, f"poll 应处理 1 帧，实际 {n}")
    check(len(received) == 1, f"on_push 应被调用 1 次，实际 {len(received)}")
    if received:
        name, data = received[0]
        check(name == "T.notify", f"回调方法名应为 T.notify，实际 {name}")
        check(data == struct.pack("<I", 7), f"回调载荷应一致，实际 {data.hex()}")
        check(client._codec.unpack_ret(name, data) == 7, "载荷应能用 unpack_ret 解码")


def test_push_not_executed_as_impl() -> None:
    print("[测试] PP3：推送帧不执行任何本地实现")
    push_frame = build_frame(2, 0, MsgType.ONEWAY, struct.pack("<I", 7), flags=FLAG_PUSH)
    link = _ListLink([push_frame])
    called = {"n": 0}

    def impl(**kwargs: Any) -> int:
        called["n"] += 1
        return 0

    server = RpcServer(link, _Codec())
    server.register("T.notify", impl)
    server.poll()

    check(called["n"] == 0, f"推送帧绝不能执行本地 impl，实际执行 {called['n']} 次")
    check(len(link.sent) == 0, f"服务端收到推送帧不应回任何帧，实际 {len(link.sent)}")


def test_client_oneway_unchanged() -> None:
    print("[测试] PP4：客户端 → 服务端的 ONEWAY 行为不变（仍执行本地 impl）")
    oneway = build_frame(1, 0, MsgType.ONEWAY, struct.pack("<I", 5))
    link = _ListLink([oneway])
    called = {"n": 0}

    def impl(**kwargs: Any) -> int:
        called["n"] += 1
        return 0

    server = RpcServer(link, _Codec())
    server.register("T.echo", impl)
    server.poll()

    check(called["n"] == 1, f"客户端发来的 oneway 必须执行本地 impl，实际 {called['n']} 次")
    check(len(link.sent) == 0, f"oneway 不应回任何帧，实际 {len(link.sent)}")


def test_push_not_stashed() -> None:
    print("[测试] PP5：推送帧不进滞留响应归档（req_id=0 不占 _stash）")
    push_frame = build_frame(2, 0, MsgType.ONEWAY, struct.pack("<I", 7), flags=FLAG_PUSH)
    link = _ListLink([push_frame])
    received: List[Any] = []
    client = RpcClient(link, _Codec(), on_push=lambda name, data: received.append(name))
    client.poll(timeout=0.0)

    check(len(received) == 1, "on_push 应被调用")
    check(len(client._stash) == 0, f"推送帧不得进滞留归档，实际 {len(client._stash)} 项")

    # 后续一次正常请求仍能正常完成（归档未被污染）
    # 客户端的第一个 req_id 就是 1，所以预置 req_id=1 的响应即可对上
    client._link._incoming = [build_frame(1, 1, MsgType.RESPONSE, struct.pack("<I", 99))]
    value = client.call("T.echo", value=1, timeout=0.5)
    check(value == 99, f"后续请求应正常返回，实际 {value}")


def test_push_without_handler() -> None:
    print("[测试] PP6：未注册 on_push 时收到推送帧 → 不崩")
    push_frame = build_frame(2, 0, MsgType.ONEWAY, struct.pack("<I", 7), flags=FLAG_PUSH)
    link = _ListLink([push_frame])
    client = RpcClient(link, _Codec())
    n = client.poll(timeout=0.0)
    check(n == 1, f"poll 应处理 1 帧，实际 {n}")
    check(len(client._stash) == 0, "未注册回调时推送帧也不应进归档")


def test_push_empty_payload() -> None:
    print("[测试] PP7：空载荷推送（通知型）")
    link = _ListLink()
    server = RpcServer(link, _Codec())
    server.send_push("T.notify", None)

    check(len(link.sent) == 1, "应发出 1 帧")
    if link.sent:
        parsed = parse_header(link.sent[0])
        check(parsed is not None, "帧头应合法")
        if parsed is not None:
            _t, _m, _r, payload_len, flags = parsed
            check(payload_len == 0, f"空载荷长度应为 0，实际 {payload_len}")
            check((flags & FLAG_PUSH) != 0, "空载荷推送也必须带方向位")

    # 客户端侧：空载荷也能派发
    client_link = _ListLink([link.sent[0]] if link.sent else [])
    received: List[Any] = []
    client = RpcClient(client_link, _Codec(), on_push=lambda name, data: received.append(data))
    client.poll(timeout=0.0)
    check(len(received) == 1, "空载荷推送也应派发")
    if received:
        check(received[0] == b"", f"载荷应为空，实际 {received[0].hex()}")


def test_push_bytes_match_c() -> None:
    print("[测试] PP8：Python 服务端 send_push 与 C 侧 mrpc_send_push 帧字节一致")
    link = _ListLink()
    server = RpcServer(link, _Codec())
    # 载荷取 0xBEBAFECA：与 tests/vectors.json 的 push_with_payload 向量载荷一致
    server.send_push("T.notify", 0xBEBAFECA)

    # C 侧 mrpc_send_push 的字节构造（方法表 encode 编 4 字节小端）：
    #   type = ONEWAY | FLAG_PUSH，req_id = 0，method_id = 2
    expected = build_frame(2, 0, MsgType.ONEWAY, struct.pack("<I", 0xBEBAFECA), flags=FLAG_PUSH)
    check(link.sent and link.sent[0] == expected,
          "推送帧字节应与 C 侧构造完全一致")

    # 与 C 侧测试向量（tests/vectors.json 中的 push_with_payload）对照
    vectors_path = os.path.join(HERE, "vectors.json")
    if os.path.isfile(vectors_path):
        import json

        with open(vectors_path, "r", encoding="utf-8") as fh:
            vectors = json.load(fh)
        by_name = {c["name"]: c for c in vectors.get("cases", [])}
        case = by_name.get("push_with_payload")
        check(case is not None, "vectors.json 应含 push_with_payload 用例")
        if case is not None:
            check(case["frame_hex"] == expected.hex(),
                  "与 vectors.json 的推送向量字节不一致")


def main() -> int:
    print("=== minirpc Python 服务端推送回归测试 ===")
    test_push_frame_bytes()
    test_client_receives_push()
    test_push_not_executed_as_impl()
    test_client_oneway_unchanged()
    test_push_not_stashed()
    test_push_without_handler()
    test_push_empty_payload()
    test_push_bytes_match_c()
    print(f"\n通过 {_PASS}，失败 {_FAIL}")
    return 0 if _FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
