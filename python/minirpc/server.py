"""
minirpc - 服务端运行时（Python 侧）

与 C 侧 mrpc_endpoint 的服务端方向对称：C 侧能收请求、执行方法、回响应，
Python 侧现在也能。补上这一半之后，同一进程可以同时扮演两侧，
且两侧的端点语义可以跨语言对拍（见 tests/test_endpoint_diff.py）。

框架不认识任何具体服务
--------------------
方法号、参数解码、返回值编码全部由注入的 ServiceCodec 提供，
与客户端方向用同一个接口（只是服务端额外需要 unpack_args / pack_ret
两个方法）。框架本体不 import 任何 IDL 生成物。

行为契约（与 C 侧逐条对齐 —— 这是跨语言对拍的基础）
--------------------------------------------------
    未知 method_id     → ERROR 帧，错误码 = MRPC_ERR_UNKNOWN_METHOD = -1
    unpack_args 失败   → ERROR 帧，错误码 = MRPC_ERR_DECODE       = -2
    impl 抛异常        → ERROR 帧，错误码 = MRPC_ERR_IMPL          = -6
    impl 正常返回      → RESPONSE 帧，payload = pack_ret(result)
    无返回值方法       → RESPONSE 帧，payload 长度为 0

ERROR 帧的载荷是 **2 字节小端 int16**（struct.pack("<h", code)），
与 C 侧 mrpc_send_error 写出的字节逐字节一致。
"""

from __future__ import annotations

import struct
from typing import Any, Callable, Dict, Mapping, Optional

from .client import Link
from .codec import ServiceCodec
from .errors import (
    MRPC_ERR_DECODE,
    MRPC_ERR_ENCODE,
    MRPC_ERR_IMPL,
    MRPC_ERR_UNKNOWN_METHOD,
)
from .frame import (
    FLAG_LAYOUT,
    FLAG_PUSH,
    FrameParser,
    MsgType,
    ParseResult,
    build_frame,
    frame_payload,
    parse_header,
)


class RpcServer:
    """RPC 服务端。与 C 侧 mrpc_endpoint 的服务端方向对称。

    用法：
        server = RpcServer(link, codec)
        server.register("Device.getInfo", lambda **kw: {"name": "x"})
        server.serve_forever()

    codec 需要同时提供两个方向的编解码：
        客户端方向（必选）：method_ids / pack_args / unpack_ret
        服务端方向（构造时校验）：unpack_args / pack_ret
    """

    #: poll() 单次等待新数据的超时（秒）
    DEFAULT_POLL_TIMEOUT = 0.05

    def __init__(self, link: Link, codec: ServiceCodec):
        """
        link  传输层（与客户端共用 Link 接口：send_frame / recv_frame）
        codec 必须提供 unpack_args 与 pack_ret，缺失则抛 TypeError
        """
        missing = [name for name in ("unpack_args", "pack_ret") if not hasattr(codec, name)]
        if missing:
            raise TypeError(
                "RpcServer 需要 codec 提供服务端方向的编解码方法："
                + "、".join(missing)
                + "（客户端方向的 pack_args / unpack_ret 不够用）"
            )

        self._link = link
        self._codec = codec
        self._parser = FrameParser()
        # method_id → 实现函数
        self._impls: Dict[int, Callable[..., Any]] = {}
        # method_id → 方法名（编解码按方法名寻址）
        self._names: Dict[int, str] = {}
        self._running = False
        self._poll_timeout = self.DEFAULT_POLL_TIMEOUT

    # ------------------------------------------------------------ 公共 API

    def register(self, method_name: str, impl: Callable[..., Any]) -> None:
        """注册方法。impl 的返回值会被 pack_ret 编码回响应。

        method_name 必须出现在 codec.method_ids 里 —— 方法号由 codec 决定，
        服务端不自己编方法号。
        """
        method_ids = getattr(self._codec, "method_ids", None) or {}
        if method_name not in method_ids:
            raise KeyError(f"codec 的 method_ids 里没有方法: {method_name}")
        method_id = int(method_ids[method_name])
        self._impls[method_id] = impl
        self._names[method_id] = method_name

    def send_push(self, method_name: str, result: Any = None) -> None:
        """向客户端推送单向数据（服务端 → 客户端，无响应）。

        与 C 侧 mrpc_send_push() 对称：
          - 帧类型 ONEWAY + 方向位 FLAG_PUSH（接收端**不会**执行本地实现）
          - req_id 固定 0（推送没有请求-响应配对）
          - 载荷语义与响应帧一致：**结果结构体的编码字节**
            （这里用 codec.pack_ret 编，客户端用 unpack_ret 解）

        result 为 None 时发空载荷（通知型推送）。
        """
        method_ids = getattr(self._codec, "method_ids", None) or {}
        if method_name not in method_ids:
            raise KeyError(f"codec 的 method_ids 里没有方法: {method_name}")
        method_id = int(method_ids[method_name])

        payload = b""
        if result is not None:
            payload = self._codec.pack_ret(method_name, result)

        self._link.send_frame(
            build_frame(method_id, 0, MsgType.ONEWAY, payload, flags=FLAG_PUSH)
        )

    def poll(self) -> int:
        """收一帧 → 分发 → 回响应/错误。返回本轮处理的帧数（0 = 无数据）。

        收帧走 FrameParser：粘包/半包的处理与 C 侧一致
        （一帧里的多余字节会留在缓冲里，下一轮继续取）。
        """
        count = 0

        # 1) 先排空解析器缓冲（可能已经有完整的帧在等着）
        while True:
            result, frame = self._parser.feed(b"")
            if result != ParseResult.OK or frame is None:
                break
            self._handle_frame(frame)
            count += 1

        # 2) 再取新数据
        data = self._link.recv_frame(timeout=self._poll_timeout)
        if data:
            result, frame = self._parser.feed(data)
            while result == ParseResult.OK and frame is not None:
                self._handle_frame(frame)
                count += 1
                result, frame = self._parser.feed(b"")

        return count

    def serve_forever(self) -> None:
        """循环 poll，直到 shutdown()。"""
        self._running = True
        while self._running:
            self.poll()

    def shutdown(self) -> None:
        """停止 serve_forever 循环。"""
        self._running = False

    # ------------------------------------------------------------ 内部

    def _send_error(self, method_id: int, req_id: int, code: int) -> None:
        """回一个 ERROR 帧。

        载荷是 **2 字节小端 int16**：与 C 侧 mrpc_send_error 写出的字节完全一致
        （-1 在线上是 ff ff，不是 00 01）。
        """
        payload = struct.pack("<h", code)
        self._link.send_frame(build_frame(method_id, req_id, MsgType.ERROR, payload))

    def _handle_frame(self, frame: bytes) -> None:
        """处理一帧收到的数据。"""
        parsed = parse_header(frame)
        if parsed is None:
            # 帧头不合法：丢弃（正常路径下解析器已经保证帧头合法，这里只是兜底）
            return
        msg_type, method_id, req_id, _payload_len, flags = parsed
        method_id = int(method_id)
        req_id = int(req_id)

        # 方向位 = 1：服务端 → 客户端的推送。服务端不执行推送帧的本地实现
        # （那是对端的单向请求语义，与本端点无关）。
        if flags & FLAG_PUSH:
            return

        if msg_type == MsgType.RESPONSE or msg_type == MsgType.ERROR:
            # 服务端不处理响应帧（那是客户端方向的职责）
            return

        is_oneway = msg_type == MsgType.ONEWAY
        if not is_oneway and msg_type != MsgType.REQUEST:
            return

        impl = self._impls.get(method_id)
        if impl is None:
            if not is_oneway:
                self._send_error(method_id, req_id, MRPC_ERR_UNKNOWN_METHOD)
            return

        if flags & FLAG_LAYOUT:
            """
            Python 侧不参与握手协商 → 布局直投永远不被许可。

            C 侧接收端同样会校验协商状态（S-4）：协商不成立却收到
            FLAG_LAYOUT 帧，一律按解码失败处理。这里回 -2 与之对齐。
            """
            if not is_oneway:
                self._send_error(method_id, req_id, MRPC_ERR_DECODE)
            return

        name = self._names[method_id]
        payload = frame_payload(frame)

        try:
            args = self._codec.unpack_args(name, payload)
        except Exception:
            if not is_oneway:
                self._send_error(method_id, req_id, MRPC_ERR_DECODE)
            return

        try:
            result = impl(**args) if isinstance(args, Mapping) else impl(args)
        except Exception:
            if not is_oneway:
                self._send_error(method_id, req_id, MRPC_ERR_IMPL)
            return

        if is_oneway:
            # 单向通知：执行但不回响应（与 C 侧 mrpc_dispatch_view 的 ONEWAY 分支对称）
            return

        try:
            ret = self._codec.pack_ret(name, result)
        except Exception:
            # 契约表未覆盖的补充行为：返回值编码失败 → 回编码错误
            self._send_error(method_id, req_id, MRPC_ERR_ENCODE)
            return

        self._link.send_frame(build_frame(method_id, req_id, MsgType.RESPONSE, ret))
