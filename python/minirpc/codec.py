"""
minirpc - 服务编解码适配层（框架侧接口）

为什么框架需要这一层
--------------------
框架本体（include/ + src/ + python/minirpc）不认识任何具体服务：
它只负责「按方法号把请求送到、把响应收回来」，
至于「方法号是多少」「参数怎么序列化」由 IDL 决定。

而 IDL 是**测试工程**的一部分（见 bench/esp32-c5/idl/minirpc.proto），
生成产物也跟着测试工程走。因此框架不能在运行时硬依赖某个 mrpc_types 模块，
否则框架就被绑死在某一份测试 IDL 上。

本模块定义一个结构化接口（Protocol），把两侧解耦：

    框架 (RpcClient)  ──依赖──▶  ServiceCodec（接口）
                                      ▲
                                      │ 实现（duck typing，无需 import 框架）
    生成产物 (mrpc_types.Codec)  ──────┘

生成器（tools/gen.py）会在 IDL 派生的类型模块里产出一个 Codec 类，
只要结构上满足本 Protocol 即可，生成代码不必 import 框架。

字段说明
--------
method_ids
    「服务.方法」→ 方法号 的映射。方法号必须显式分配，不按声明顺序隐式编号。
pack_args(method, args)
    方法名 + 关键字参数 → 请求负载字节。无参方法应返回 b""。
unpack_ret(method, data)
    响应负载字节 → 返回值对象（无返回值的服务返回 None）。
"""

from __future__ import annotations

from typing import Any, Dict, Mapping, Protocol, runtime_checkable

__all__ = ["ServiceCodec"]


@runtime_checkable
class ServiceCodec(Protocol):
    """服务编解码适配器。

    实现方由代码生成器针对具体 IDL 产出；框架只依赖这个接口。
    """

    #: 「服务.方法」→ 方法号
    method_ids: Mapping[str, int]

    def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes:
        """方法名 + 关键字参数 → 请求负载字节。"""
        ...

    def unpack_ret(self, method: str, data: bytes) -> Any:
        """响应负载字节 → 返回值对象。"""
        ...

    # 服务端需要（**可选**，RpcServer 构造时校验存在性）：
    #
    #   def unpack_args(self, method: str, data: bytes) -> Mapping[str, Any]: ...
    #   def pack_ret(self, method: str, result: Any) -> bytes: ...
    #
    # 这两个方法**故意不写进 Protocol 的必选方法集**：
    # Protocol 是 @runtime_checkable 的，一旦写进去，
    # isinstance(codec, ServiceCodec) 就会要求它们存在，
    # 现有的客户端侧实现（只有 pack_args / unpack_ret）会全部判定失败。
    # 因此服务端方向由 RpcServer 在构造时用 hasattr 单独校验，
    # 缺哪个就报哪个，错误信息更明确。

