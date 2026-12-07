"""
minirpc 生成包（C5 实测工程专用）

本包由 tools/gen.py 自动生成，内容来自
bench/esp32-c5/idl/minirpc.proto。

它属于**测试工程**而不是框架本体：框架通过
minirpc.codec.ServiceCodec 接口与它交互，双方不互相 import。
"""

from . import mrpc_types
from .mrpc_types import (  # noqa: F401
    LAYOUT_HASH,
    METHODS,
    METHOD_IDS,
    Codec,
    codec,
)

__all__ = [
    "LAYOUT_HASH",
    "METHODS",
    "METHOD_IDS",
    "Codec",
    "codec",
    "mrpc_types",
]
