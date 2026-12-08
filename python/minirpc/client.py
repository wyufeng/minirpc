"""
minirpc - 客户端运行时（Python 侧）

设计要点：
  - 传输层是"收发整帧"，与 C 侧 mrpc_ep_* 接口对称。
  - req_id 由客户端自行分配，只需在本地发送窗口内唯一。
    因为主核做转发时会对 req_id 做重映射，全局唯一不是必需的。
  - 超时后按方法的幂等性决定是否重试（由调用方通过 retry 标志指定）。
  - **框架不认识任何具体服务**：方法号与参数序列化由注入的
    ServiceCodec 提供（见 minirpc.codec）。这样框架本体可以脱离
    任何一份 IDL 独立使用，IDL 及其生成产物可以放在各自的工程里。
"""

from __future__ import annotations

import time
from typing import Any, Callable, Dict, Optional

from .frame import (
    FLAG_PUSH,
    FrameParser,
    MsgType,
    ParseResult,
    build_frame,
    frame_payload,
    parse_header,
)
from .codec import ServiceCodec

# 归档区上限：已到达但暂时没有对应等待者的响应帧最多留这么多个。
# 超出后丢弃最旧的（字典按插入有序），避免长时间运行后无限增长。
_MAX_STASH = 64

# 推送回调签名：(方法名, 载荷字节) -> None
PushHandler = Callable[[str, bytes], None]


class RpcTimeout(Exception):
    """请求超时。"""


class RpcError(Exception):
    """服务端返回错误。"""

    def __init__(self, code: int, message: str = ""):
        super().__init__(f"RPC 错误 {code}: {message}" if message else f"RPC 错误 {code}")
        self.code = code
        self.message = message


class Link:
    """传输层抽象：收发整帧。

    子类需实现：
      send_frame(frame: bytes) -> None
      recv_frame(timeout: float) -> bytes | None
    """

    def send_frame(self, frame: bytes) -> None:  # pragma: no cover - 抽象
        raise NotImplementedError

    def recv_frame(self, timeout: float) -> Optional[bytes]:  # pragma: no cover - 抽象
        raise NotImplementedError


class RpcClient:
    """RPC 客户端。

    用法：
        client = RpcClient(link, codec)
        info = client.call("Device.getInfo")
        client.call("Device.setLed", on=True, brightness=100)

    codec 提供「方法名 → 方法 ID」与「参数 ↔ 字节」的映射，
    通常由代码生成器针对具体 IDL 产出。
    """

    def __init__(
        self,
        link: Link,
        codec: ServiceCodec,
        method_ids: Optional[Dict[str, int]] = None,
        on_push: Optional[PushHandler] = None,
    ):
        """
        link      传输层实现
        codec     服务编解码适配器（方法号 + 参数打包 + 返回值解包）
        method_ids 方法名 → 方法 ID 覆盖表；不给则用 codec 提供的
        on_push   服务端推送的接收回调：(方法名, 载荷字节) -> None。
                  载荷语义与响应帧一致（结果结构体的编码字节），
                  需要结构体请自己调 codec.unpack_ret。
                  None 表示不接收推送（收到的推送帧会被丢弃）。
        """
        self._link = link
        self._codec = codec
        self._parser = FrameParser()
        self._next_req_id = 1
        base = dict(codec.method_ids)
        if method_ids:
            base.update(method_ids)
        self._method_ids = base
        # 方法号 → 方法名（推送帧只带方法号，回调里要给方法名）
        self._names: Dict[int, str] = {int(v): k for k, v in base.items()}
        self._on_push = on_push
        self._pending: Dict[int, float] = {}  # req_id -> 发出时刻
        # 已到达但当前没有等待者的响应帧，按 req_id 归档（M-1/M-3）。
        # 早期版本把不匹配的帧直接丢弃，滞留帧因此挤占响应位：
        # 要么本次请求超时，要么把上一次请求的响应当成本次结果。
        self._stash: Dict[int, bytes] = {}

    # ------------------------------------------------------------ 推送接收

    def set_push_handler(self, handler: Optional[PushHandler]) -> None:
        """设置/清除推送接收回调。"""
        self._on_push = handler

    def _dispatch_push(self, method_id: int, frame: bytes) -> None:
        """把推送帧交给回调。

        推送帧的 req_id 恒为 0，不参与响应配对 —— 必须**在归档之前**拦截，
        否则会被当成"某个 req_id 的滞留响应"存进 _stash，
        挤占响应位且永远不会被消费。
        """
        if self._on_push is None:
            return
        name = self._names.get(int(method_id))
        if name is None:
            # 未知方法号：没有方法名可给回调，直接丢弃
            return
        self._on_push(name, frame_payload(frame))

    # ------------------------------------------------------------ 内部

    def _alloc_req_id(self) -> int:
        rid = self._next_req_id
        self._next_req_id = (self._next_req_id + 1) & 0xFFFF
        if self._next_req_id == 0:
            self._next_req_id = 1
        return rid

    def _method_id(self, name: str) -> int:
        if name in self._method_ids:
            return self._method_ids[name]
        raise KeyError(f"未知方法: {name}")

    def _pack_args(self, method: str, args: Dict[str, Any]) -> bytes:
        return self._codec.pack_args(method, args)

    def _unpack_ret(self, method: str, data: bytes) -> Any:
        return self._codec.unpack_ret(method, data)

    def _pump(self) -> None:
        """从链路读数据喂给解析器（当前为同步一问一答，读到完整帧为止）。"""
        frame = self._link.recv_frame(timeout=0.05)
        if frame:
            self._parser.feed(frame)

    # ------------------------------------------------------------ 公共 API

    def call(
        self,
        method: str,
        unpack_result: Optional[Callable[[bytes], Any]] = None,
        *,
        timeout: float = 3.0,
        retry: int = 0,
        **args: Any,
    ) -> Any:
        """发起一次请求并等待响应。

        method 形如 "Device.setLed"。
        unpack_result 为返回值解码函数；None 表示用 codec 提供的解码。
        retry 为重试次数，仅应对幂等方法使用。
        """
        mid = self._method_id(method)
        payload = self._pack_args(method, args) if args else b""
        req_id = self._alloc_req_id()

        attempts = retry + 1
        last_exc: Optional[Exception] = None
        for _ in range(attempts):
            frame = build_frame(mid, req_id, MsgType.REQUEST, payload)
            self._link.send_frame(frame)
            self._pending[req_id] = time.monotonic()
            try:
                resp = self._await_response(req_id, timeout)
            except RpcTimeout as e:
                last_exc = e
                continue
            self._pending.pop(req_id, None)
            if unpack_result is not None:
                return unpack_result(resp)
            return self._unpack_ret(method, resp)

        raise last_exc if last_exc else RpcTimeout("请求超时")

    def _handle_frame(self, frame: bytes, req_id: int) -> Optional[bytes]:
        """处理一帧响应。

        推送帧（方向位为 1）→ 派发给 on_push 回调，**不参与响应配对**。
        req_id 匹配 → 返回载荷；错误帧则抛 RpcError。
        req_id 不匹配 → **归档**（不丢弃），返回 None 表示「本次还没等到」。

        归档而不是丢弃，是 M-1 的关键：滞留帧既不能挤占本次请求的响应位，
        也不能凭空消失 —— 它可能是上一次超时请求的迟到响应，
        也可能是重试时同 req_id 的响应。
        """
        parsed = parse_header(frame)
        if parsed is None:
            return None
        msg_type, method_id, rid, _payload_len, flags = parsed

        # 方向位 = 1：服务端 → 客户端的推送。必须在归档之前拦截，
        # 否则 req_id=0 的推送帧会被存进 _stash 永远不被消费。
        if flags & FLAG_PUSH:
            self._dispatch_push(int(method_id), frame)
            return None

        if rid != req_id:
            self._stash[rid] = frame
            while len(self._stash) > _MAX_STASH:
                # 字典按插入有序：丢最旧的一个
                oldest = next(iter(self._stash))
                del self._stash[oldest]
            return None
        if msg_type == MsgType.ERROR:
            raise RpcError(self._error_code(frame))
        return frame_payload(frame)

    @staticmethod
    def _error_code(frame: bytes) -> int:
        """从 ERROR 帧里取错误码。

        错误码是 **int16 有符号小端**：C 侧写的是 (uint8)(code & 0xFF) 两字节，
        -1 在线上是 ff ff。用无符号解析会得到 65535，把错误码变成正数（M-2）。
        """
        payload = frame_payload(frame)
        if len(payload) < 2:
            return 0
        return int.from_bytes(payload[:2], "little", signed=True)

    def _await_response(self, req_id: int, timeout: float) -> bytes:
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RpcTimeout(f"req_id={req_id} 超时")

            # 1) 归档里已经有本次请求的响应（早先到达、当时还没在等）
            stashed = self._stash.pop(req_id, None)
            if stashed is not None:
                resp = self._handle_frame(stashed, req_id)
                if resp is not None:
                    return resp
                continue

            # 2) **先排空解析器缓冲**再等新数据。
            #    早期版本只在收到新数据时才 feed()，于是缓冲里已经到达的完整帧
            #    永远取不出来：滞留帧挤占响应位，后到的响应被丢弃（M-1）。
            #    feed(b"") 表示「不喂新数据，只把缓冲里已有的帧取出来」。
            result, out = self._parser.feed(b"")
            if result == ParseResult.OK and out is not None:
                resp = self._handle_frame(out, req_id)
                if resp is not None:
                    return resp
                continue

            # 3) 缓冲里没有可用的帧 → 等新数据
            frame = self._link.recv_frame(timeout=min(remaining, 0.05))
            if frame is None:
                continue
            result, out = self._parser.feed(frame)
            if result != ParseResult.OK or out is None:
                continue
            resp = self._handle_frame(out, req_id)
            if resp is not None:
                return resp

    def call_oneway(self, method: str, **args: Any) -> None:
        """单向调用（不等待响应）。"""
        mid = self._method_id(method)
        payload = self._pack_args(method, args) if args else b""
        self._link.send_frame(build_frame(mid, 0, MsgType.ONEWAY, payload))

    def poll(self, timeout: float = 0.05) -> int:
        """收一帧 → 处理（派发推送 / 归档滞留响应）。返回处理的帧数。

        推送是**服务端主动发起**的，不需要客户端发起请求。
        因此客户端必须有一个主动排空的入口 —— 否则在没有正在进行的
        call() 时，推送帧会一直滞留在解析器缓冲里，直到下一次调用才被处理。
        """
        count = 0

        # 1) 先排空解析器缓冲
        while True:
            result, frame = self._parser.feed(b"")
            if result != ParseResult.OK or frame is None:
                break
            self._handle_frame(frame, req_id=-1)
            count += 1

        # 2) 再取新数据
        data = self._link.recv_frame(timeout=timeout)
        if data:
            result, frame = self._parser.feed(data)
            while result == ParseResult.OK and frame is not None:
                self._handle_frame(frame, req_id=-1)
                count += 1
                result, frame = self._parser.feed(b"")

        return count
