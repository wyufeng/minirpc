"""
minirpc - 错误码（Python 侧）

与 C 侧 include/minirpc_err.h **一一对应**，值也必须一致：
错误码要在线上传输（ERROR 帧载荷是 2 字节小端 int16），
两侧对同一个错误给出的码不同，跨语言调用方就无法区分错误原因。

C 侧写出的是 (uint8_t)(code & 0xFF) 两字节小端，
Python 侧用 struct.pack("<h", code) 写出 —— 两者逐字节一致。
"""

from __future__ import annotations

__all__ = [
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

MRPC_OK = 0
MRPC_ERR_UNKNOWN_METHOD = -1
MRPC_ERR_DECODE = -2
MRPC_ERR_ENCODE = -3
MRPC_ERR_NO_SPACE = -4
MRPC_ERR_TIMEOUT = -5
MRPC_ERR_IMPL = -6
MRPC_ERR_BAD_FRAME = -7
MRPC_ERR_DISPATCH = -8
