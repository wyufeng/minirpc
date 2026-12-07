"""minirpc - 嵌入式自研 RPC 框架（Python 上位机侧）

框架本体**不依赖任何具体 IDL**：方法号与参数序列化由调用方注入的
ServiceCodec 提供（见 minirpc.codec）。IDL 与其生成产物属于各自的
工程，例如 ESP32-C5 实测工程下的 bench/esp32-c5/gen/python/minirpc_gen/。
"""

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
from .codec import ServiceCodec
from .client import (
    Link,
    RpcClient,
    RpcError,
    RpcTimeout,
)
from .server import RpcServer
from .errors import (
    MRPC_OK,
    MRPC_ERR_UNKNOWN_METHOD,
    MRPC_ERR_DECODE,
    MRPC_ERR_ENCODE,
    MRPC_ERR_NO_SPACE,
    MRPC_ERR_TIMEOUT,
    MRPC_ERR_IMPL,
    MRPC_ERR_BAD_FRAME,
    MRPC_ERR_DISPATCH,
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
    "ServiceCodec",
    "Link",
    "RpcClient",
    "RpcError",
    "RpcTimeout",
    "RpcServer",
    "MRPC_OK",
    "MRPC_ERR_UNKNOWN_METHOD",
    "MRPC_ERR_DECODE",
    "MRPC_ERR_ENCODE",
    "MRPC_ERR_NO_SPACE",
    "MRPC_ERR_TIMEOUT",
    "MRPC_ERR_IMPL",
    "MRPC_ERR_BAD_FRAME",
    "MRPC_ERR_DISPATCH",
]
