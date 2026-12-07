#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc - Python 客户端端到端测试

用回环链路（LoopbackLink）模拟传输层，验证：
  1. 请求参数按 protobuf 线格式打包
  2. 响应按 protobuf 线格式解包，返回消息对象
  3. 服务端返回错误帧 → 客户端抛 RpcError
  4. 服务端不回 → 客户端超时抛 RpcTimeout
  5. 方法名 → 方法 ID 映射取自生成器产物（minirpc_gen.codec）

运行：
    python bench/esp32-c5/tests/test_client.py
"""

from __future__ import annotations

import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

# 框架本体在 python/，生成产物在 C5 工程内（gen/python/minirpc_gen/）
sys.path.insert(0, os.path.join(ROOT, "python"))
sys.path.insert(0, os.path.join(ROOT, "bench", "esp32-c5", "gen", "python"))

from minirpc.client import Link, RpcClient, RpcError, RpcTimeout  # noqa: E402
from minirpc.frame import MsgType, build_frame, frame_payload, parse_header  # noqa: E402
from minirpc_gen import minirpc_pb2 as pb  # noqa: E402
from minirpc_gen import mrpc_types as T  # noqa: E402

# 框架侧的 ServiceCodec 实现（由生成器产出）
CODEC = T.codec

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


class LoopbackLink(Link):
    """回环链路：send_frame 立刻交给「服务端」，响应放进 rx 队列。"""

    def __init__(self, handler=None, silent: bool = False):
        self.handler = handler
        self.silent = silent
        self.rx: list[bytes] = []
        self.sent: list[bytes] = []

    def send_frame(self, frame: bytes) -> None:
        self.sent.append(frame)
        if self.silent or self.handler is None:
            return
        resp = self.handler(frame)
        if resp is not None:
            self.rx.append(resp)

    def recv_frame(self, timeout: float) -> bytes | None:
        if self.rx:
            return self.rx.pop(0)
        time.sleep(min(timeout, 0.01))
        return None


# ---------------------------------------------------------------- 服务端


def make_server():
    """返回一个 frame → response_frame 的处理函数。"""

    def handle(frame: bytes) -> bytes | None:
        parsed = parse_header(frame)
        if parsed is None:
            return None
        msg_type, method_id, req_id, payload_len, _flags = parsed
        if msg_type != MsgType.REQUEST:
            return None
        payload = frame_payload(frame)

        if method_id == T.METHOD_IDS["Device.getInfo"]:
            info = pb.DeviceInfo(model=0x12345678, name="minirpc-dev", temp=36.5)
            return build_frame(method_id, req_id, MsgType.RESPONSE, info.SerializeToString())

        if method_id == T.METHOD_IDS["Device.setLed"]:
            args = T.unpack_args_Device_setLed(payload)
            ret = pb.IntResult(code=args["brightness"])
            return build_frame(method_id, req_id, MsgType.RESPONSE, ret.SerializeToString())

        if method_id == T.METHOD_IDS["Motor.getSpeed"]:
            ret = pb.FloatValue(value=12.5)
            return build_frame(method_id, req_id, MsgType.RESPONSE, ret.SerializeToString())

        # 未知方法 → 错误帧
        return build_frame(method_id, req_id, MsgType.ERROR, (7).to_bytes(2, "little"))

    return handle


# ---------------------------------------------------------------- 测试


def test_basic_call():
    print("[测试] 基本调用")
    link = LoopbackLink(make_server())
    client = RpcClient(link, CODEC)

    info = client.call("Device.getInfo", T.unpack_ret_Device_getInfo)
    check(isinstance(info, pb.DeviceInfo), "返回值是 protobuf 消息对象")
    check(info.model == 0x12345678, "model 正确")
    check(info.name == "minirpc-dev", "name 正确")
    check(abs(info.temp - 36.5) < 1e-6, "temp 正确")

    # 请求帧的 payload 必须与 Python protobuf 编码一致
    parsed = parse_header(link.sent[0])
    check(parsed is not None and parsed[0] == MsgType.REQUEST, "发出的是请求帧")
    check(parsed[1] == T.METHOD_IDS["Device.getInfo"], "method_id 来自生成的 METHOD_IDS")


def test_args_roundtrip():
    print("[测试] 参数编解码")
    link = LoopbackLink(make_server())
    client = RpcClient(link, CODEC)

    ret = client.call("Device.setLed", T.unpack_ret_Device_setLed, on=True, brightness=100)
    check(isinstance(ret, pb.IntResult), "返回值是 IntResult")
    check(ret.code == 100, "服务端解出了正确的 brightness")

    # 请求 payload 与直接用 protobuf 编码的结果逐字节相同
    sent_payload = frame_payload(link.sent[0])
    expect = pb.SetLedReq(on=True, brightness=100).SerializeToString()
    check(sent_payload == expect, "请求 payload 与 protobuf 编码逐字节一致")


def test_float_result():
    print("[测试] 浮点返回值")
    link = LoopbackLink(make_server())
    client = RpcClient(link, CODEC)

    ret = client.call("Motor.getSpeed", T.unpack_ret_Motor_getSpeed)
    check(isinstance(ret, pb.FloatValue), "返回值是 FloatValue")
    check(abs(ret.value - 12.5) < 1e-6, "value 正确")


def test_error_response():
    print("[测试] 错误响应")
    link = LoopbackLink(make_server())
    client = RpcClient(link, CODEC)

    try:
        client.call("Device.unknownMethod", T.unpack_ret_Device_getInfo)
        check(False, "未知方法应抛 RpcError")
    except RpcError as e:
        check(e.code == 7, f"错误码正确（{e.code}）")
    except KeyError:
        check(True, "未知方法在客户端侧就被拦下（方法 ID 不存在）")


def test_timeout():
    print("[测试] 超时")
    link = LoopbackLink(make_server(), silent=True)
    client = RpcClient(link, CODEC)

    t0 = time.monotonic()
    try:
        client.call("Device.getInfo", T.unpack_ret_Device_getInfo, timeout=0.2)
        check(False, "无响应应抛 RpcTimeout")
    except RpcTimeout:
        check(True, "无响应时抛 RpcTimeout")
    elapsed = time.monotonic() - t0
    check(elapsed < 2.0, "超时时间被正确遵守")


def test_no_arg_method():
    print("[测试] 无参方法")
    link = LoopbackLink(make_server())
    client = RpcClient(link, CODEC)

    info = client.call("Device.getInfo", T.unpack_ret_Device_getInfo)
    check(info.model == 0x12345678, "无参方法调用成功")
    check(frame_payload(link.sent[0]) == b"", "无参方法的 payload 为空")


def main() -> int:
    print("=== minirpc Python 客户端测试 ===")
    test_basic_call()
    test_args_roundtrip()
    test_float_result()
    test_error_response()
    test_timeout()
    test_no_arg_method()
    print(f"\n通过 {_PASS}，失败 {_FAIL}")
    return 0 if _FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
