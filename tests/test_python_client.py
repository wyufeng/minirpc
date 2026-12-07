#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc — Python 客户端回归测试（M-1 / M-2）

覆盖的缺陷
----------------------------------------------------------------------
M-1  解析器里的**滞留帧挤占响应位**，导致响应错配或丢失。
     早期实现的等待循环只在「收到新数据」时才调用 feed()：

         frame = self._link.recv_frame(timeout=min(remaining, 0.05))
         if frame is None:
             continue
         result, out = self._parser.feed(frame)
         ...
         if rid != req_id:
             continue          # ← 不匹配就**丢弃**

     两个问题：
       1) 缓冲里**已经到达**的完整帧永远取不出来 —— 循环只在收到新数据时
          才 feed()，缓冲里躺着的帧没人取。滞留帧因此占住响应位，
          后面真正要等的响应被连带丢弃。
       2) 不匹配的帧被直接**丢弃**，既不继续等、也不留档。

     复核实测（verification-report §4）：
         call#1 -> b'\\xaa'（正确）    解析器缓冲残留 = 13 字节（完整帧滞留）
         call#2 -> b'\\xbb'（居然成功，但取到的是上一轮滞留帧的下一帧）
     准确描述是「滞留帧挤占响应位导致 req_id 错配/丢弃」，不是「必然超时」。

     修法：每轮循环先排空解析器缓冲（feed(b"") 只取缓冲里已有的帧），
           严格按 req_id 匹配；不匹配的帧**归档**（按 req_id 存下）而不是丢弃。

M-2  错误码符号丢失：无符号解析把 -1 变成 65535。
     C 侧写的是 int16 小端（-1 → ff ff），Python 侧必须按有符号解析。

用法：
    python tests/test_python_client.py
"""

from __future__ import annotations

import os
import sys
import time
from typing import Any, Dict, List, Mapping, Optional

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "python"))

from minirpc.client import Link, RpcClient, RpcError, RpcTimeout  # noqa: E402
from minirpc.frame import MsgType, build_frame  # noqa: E402

_PASS = 0
_FAIL = 0


def check(cond: bool, msg: str) -> None:
    global _PASS, _FAIL
    if cond:
        _PASS += 1
        print(f"  [ ok ] {msg}")
    else:
        _FAIL += 1
        print(f"  [FAIL] {msg}")


# ---------------------------------------------------------------- 测试用适配层


class _Codec:
    """最小的 ServiceCodec 实现：方法号固定，参数/返回值都是裸字节。"""

    method_ids = {"T.echo": 1}

    def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes:
        return b""

    def unpack_ret(self, method: str, data: bytes) -> Any:
        return data


class _ScriptedLink(Link):
    """按脚本吐出字节块；吐完就返回 None（模拟超时）。"""

    def __init__(self, chunks: Optional[List[bytes]] = None):
        self.chunks: List[bytes] = list(chunks or [])
        self.sent: List[bytes] = []

    def send_frame(self, frame: bytes) -> None:
        self.sent.append(frame)

    def recv_frame(self, timeout: float) -> Optional[bytes]:
        if self.chunks:
            return self.chunks.pop(0)
        time.sleep(min(timeout, 0.01))
        return None


# ---------------------------------------------------------------- 用例


def test_m1_sticky_frame_does_not_block_next_call():
    """两次请求的响应粘在一个数据块里：第二次必须拿到自己的响应。"""
    print("[测试] M-1：滞留帧不得挤占后续请求的响应位")

    resp1 = build_frame(1, 1, MsgType.RESPONSE, b"\xA1")
    resp2 = build_frame(1, 2, MsgType.RESPONSE, b"\xA2")
    # 一次交付两帧（粘包）：第一帧被取走后，第二帧滞留���缓冲里
    link = _ScriptedLink([resp1 + resp2])
    client = RpcClient(link, _Codec())

    got1 = client.call("T.echo", timeout=0.5)
    check(got1 == b"\xA1", f"第一次调用应拿到自己的响应，实际 {got1!r}")

    # 第二次调用：链路上已经没有数据，响应还躺在解析器缓冲里。
    # 早期版本只在收到新数据时才 feed()，因此这一帧永远取不出来 → 超时。
    got2 = client.call("T.echo", timeout=0.5)
    check(got2 == b"\xA2", f"第二次调用应拿到自己的响应（缓冲里的滞留帧），实际 {got2!r}")


def test_m1_unmatched_frame_is_not_taken():
    """不匹配的帧不能被当成本次响应；也不能被丢弃，要留档。"""
    print("[测试] M-1：req_id 不匹配的帧不得被当成本次结果")

    stale = build_frame(1, 77, MsgType.RESPONSE, b"STALE")
    real = build_frame(1, 1, MsgType.RESPONSE, b"REAL")
    link = _ScriptedLink([stale + real])
    client = RpcClient(link, _Codec())

    got = client.call("T.echo", timeout=0.5)
    check(got == b"REAL", f"必须拿到 req_id 匹配的响应，实际 {got!r}")
    check(77 in client._stash, "不匹配的帧应被留档（按 req_id），而不是丢弃")
    if 77 in client._stash:
        check(client._stash[77] == stale, "留档的应是那一帧本身")


def test_m1_waits_for_matching_response():
    """先到的不是本次响应 → 必须继续等，直到匹配的那一帧到达。"""
    print("[测试] M-1：不匹配时继续等，而不是取走")

    stale = build_frame(1, 88, MsgType.RESPONSE, b"STALE")
    real = build_frame(1, 1, MsgType.RESPONSE, b"REAL")
    link = _ScriptedLink([stale, real])
    client = RpcClient(link, _Codec())

    got = client.call("T.echo", timeout=0.5)
    check(got == b"REAL", f"应等到匹配的那一帧，实际 {got!r}")


def test_m1_timeout_still_raises():
    """真的没有响应 → 仍然抛 RpcTimeout（不能因为留档机制而挂死）。"""
    print("[测试] M-1：确实没有响应时仍应超时")

    link = _ScriptedLink([])
    client = RpcClient(link, _Codec())

    t0 = time.monotonic()
    try:
        client.call("T.echo", timeout=0.3)
        check(False, "无响应应抛 RpcTimeout")
    except RpcTimeout:
        check(True, "无响应时抛 RpcTimeout")
    except RpcError as e:
        check(False, f"不应抛 RpcError：{e}")
    elapsed = time.monotonic() - t0
    check(elapsed < 2.0, f"超时时间被遵守（{elapsed:.2f}s）")


def test_m2_signed_error_code():
    """负数错误码必须保持负值。"""
    print("[测试] M-2：错误码必须保持 int16 有符号语义")

    err = build_frame(1, 1, MsgType.ERROR, (0xFFFF).to_bytes(2, "little"))
    link = _ScriptedLink([err])
    client = RpcClient(link, _Codec())

    try:
        client.call("T.echo", timeout=0.5)
        check(False, "错误帧应抛 RpcError")
    except RpcError as e:
        check(e.code == -1, f"错误码应为 -1，实际 {e.code}")
        check(e.code < 0, f"错误码必须保持负值，实际 {e.code}")
    except RpcTimeout:
        check(False, "不应超时")


def test_m2_positive_error_code():
    """正数错误码不受影响。"""
    print("[测试] M-2：正数错误码原样保留")

    err = build_frame(1, 1, MsgType.ERROR, (7).to_bytes(2, "little"))
    link = _ScriptedLink([err])
    client = RpcClient(link, _Codec())

    try:
        client.call("T.echo", timeout=0.5)
        check(False, "错误帧应抛 RpcError")
    except RpcError as e:
        check(e.code == 7, f"错误码应为 7，实际 {e.code}")


def test_m2_error_code_range():
    """遍历负数错误码，确认符号语义完整。"""
    print("[测试] M-2：整段负数错误码都保持负值")

    for code in (-1, -2, -8, -32768):
        raw = (code & 0xFFFF).to_bytes(2, "little")
        err = build_frame(1, 1, MsgType.ERROR, raw)
        link = _ScriptedLink([err])
        client = RpcClient(link, _Codec())
        try:
            client.call("T.echo", timeout=0.5)
            check(False, f"错误码 {code} 应抛 RpcError")
        except RpcError as e:
            check(e.code == code, f"错误码应为 {code}，实际 {e.code}")


def main() -> int:
    print("=== minirpc Python 客户端回归测试（M-1 / M-2） ===")
    test_m1_sticky_frame_does_not_block_next_call()
    test_m1_unmatched_frame_is_not_taken()
    test_m1_waits_for_matching_response()
    test_m1_timeout_still_raises()
    test_m2_signed_error_code()
    test_m2_positive_error_code()
    test_m2_error_code_range()
    print(f"\n通过 {_PASS}，失败 {_FAIL}")
    return 0 if _FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
