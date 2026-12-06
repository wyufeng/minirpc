"""minirpc - 嵌入式自研 RPC 框架（Python 上位机侧）"""

from .frame import (
    FRAME_HEADER_SIZE,
    MAX_FRAME_SIZE,
    FrameParser,
    MsgType,
    ParseResult,
    build_frame,
    crc16,
    frame_payload,
    parse_header,
)
from .client import (
    Link,
    RpcClient,
    RpcError,
    RpcTimeout,
)

__all__ = [
    "FRAME_HEADER_SIZE",
    "MAX_FRAME_SIZE",
    "FrameParser",
    "MsgType",
    "ParseResult",
    "build_frame",
    "crc16",
    "frame_payload",
    "parse_header",
    "Link",
    "RpcClient",
    "RpcError",
    "RpcTimeout",
]
