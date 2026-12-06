"""
minirpc - 客户端运行时（Python 侧）

设计要点：
  - 传输层是"收发整帧"，与 C 侧 mrpc_ep_* 接口对称。
  - req_id 由客户端自行分配，只需在本地发送窗口内唯一。
    因为主核做转发时会对 req_id 做重映射，全局唯一不是必需的。
  - 超时后按方法的幂等性决定是否重试（由调用方通过 retry 标志指定）。
"""

from __future__ import annotations

import time
from typing import Any, Callable, Dict, Optional

from .frame import FrameParser, MsgType, ParseResult, build_frame
from . import mrpc_types as _types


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
        client = RpcClient(link)
        info = client.call("Device.getInfo", unpack_ret_Device_getInfo)
        client.call("Device.setLed", unpack_ret_Device_setLed, on=True)
    """

    def __init__(self, link: Link, method_ids: Optional[Dict[str, int]] = None):
        """
        link      传输层实现
        method_ids 方法名 → 方法 ID；默认取生成器产出的 mrpc_types.METHOD_IDS
        """
        self._link = link
        self._parser = FrameParser()
        self._next_req_id = 1
        self._method_ids = dict(method_ids) if method_ids else dict(_types.METHOD_IDS)
        self._pending: Dict[int, float] = {}  # req_id -> 发出时刻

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
        unpack_result 为返回值解码函数；None 表示无返回值。
        retry 为重试次数，仅应对幂等方法使用。
        """
        mid = self._method_id(method)
        payload = pack_args_for(self, method, args) if args else b""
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
            return self._handle_response(resp, unpack_result)

        raise last_exc if last_exc else RpcTimeout("请求超时")

    def _await_response(self, req_id: int, timeout: float) -> bytes:
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RpcTimeout(f"req_id={req_id} 超时")
            frame = self._link.recv_frame(timeout=min(remaining, 0.05))
            if frame is None:
                continue
            result, out = self._parser.feed(frame)
            if result != ParseResult.OK or out is None:
                continue
            # 解析帧头，取出 req_id 与类型
            from .frame import parse_header, frame_payload
            parsed = parse_header(out)
            if parsed is None:
                continue
            _mt, _mid, rid, _plen, _flags = parsed
            if rid != req_id:
                continue  # 不是本次请求的响应，继续等
            if _mt == MsgType.ERROR:
                raise RpcError(int.from_bytes(frame_payload(out)[:2], "little"))
            return frame_payload(out)

    @staticmethod
    def _handle_response(payload: bytes, unpack_result: Optional[Callable[[bytes], Any]]) -> Any:
        if unpack_result is None:
            return None
        return unpack_result(payload)

    def call_oneway(self, method: str, **args: Any) -> None:
        """单向调用（不等待响应）。"""
        mid = self._method_id(method)
        payload = pack_args_for(self, method, args) if args else b""
        self._link.send_frame(build_frame(mid, 0, MsgType.ONEWAY, payload))


def pack_args_for(client: RpcClient, method: str, args: Dict[str, Any]) -> bytes:
    """按方法名找到对应的 pack_args 函数。"""
    from . import mrpc_types as T

    svc, name = method.split(".", 1)
    fn = getattr(T, f"pack_args_{svc}_{name}", None)
    if fn is None:
        raise KeyError(f"未找到参数打包函数: {method}")
    return fn(**args)
