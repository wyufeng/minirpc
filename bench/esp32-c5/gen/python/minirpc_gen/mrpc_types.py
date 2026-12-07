"""
minirpc 生成的类型与打包函数（Python 侧）

本文件由 tools/gen.py 自动生成，请勿手工修改。
与 C 侧 bench/esp32-c5/gen/mrpc_service.h 使用同一份 bench/esp32-c5/idl/minirpc.proto，
线格式为 protobuf（nanopb WIRE），两端逐字节一致。

本模块属于 C5 实测工程，不属于框架本体。框架通过
minirpc.codec.ServiceCodec 接口与它交互，框架不 import 本模块。
"""

from __future__ import annotations

from typing import Any, Dict, Mapping

from . import minirpc_pb2 as pb


def pack_args_Device_getInfo(**kwargs: Any) -> bytes:
    """Device.getInfo 参数 → protobuf 线格式字节。"""
    if kwargs:
        raise TypeError(f"Device.getInfo 不接受参数: {list(kwargs)}")
    return b""


def unpack_args_Device_getInfo(data: bytes) -> Dict[str, Any]:
    """protobuf 线格式字节 → Device.getInfo 参数字典。"""
    return {}


def unpack_ret_Device_getInfo(data: bytes) -> Any:
    """protobuf 线格式字节 → Device.getInfo 返回值。"""
    msg = pb.DeviceInfo()
    msg.ParseFromString(data)
    return msg


def pack_args_Device_setLed(**kwargs: Any) -> bytes:
    """Device.setLed 参数 → protobuf 线格式字节。"""
    msg = pb.SetLedReq(**kwargs)
    return msg.SerializeToString()


def unpack_args_Device_setLed(data: bytes) -> Dict[str, Any]:
    """protobuf 线格式字节 → Device.setLed 参数字典。"""
    msg = pb.SetLedReq()
    msg.ParseFromString(data)
    return {
        "on": msg.on,
        "brightness": msg.brightness,
    }


def unpack_ret_Device_setLed(data: bytes) -> Any:
    """protobuf 线格式字节 → Device.setLed 返回值。"""
    msg = pb.IntResult()
    msg.ParseFromString(data)
    return msg


def pack_args_Device_scanStart(**kwargs: Any) -> bytes:
    """Device.scanStart 参数 → protobuf 线格式字节。"""
    if kwargs:
        raise TypeError(f"Device.scanStart 不接受参数: {list(kwargs)}")
    return b""


def unpack_args_Device_scanStart(data: bytes) -> Dict[str, Any]:
    """protobuf 线格式字节 → Device.scanStart 参数字典。"""
    return {}


def unpack_ret_Device_scanStart(data: bytes) -> Any:
    """protobuf 线格式字节 → Device.scanStart 返回值。"""
    msg = pb.IntResult()
    msg.ParseFromString(data)
    return msg


def pack_args_Device_scanGet(**kwargs: Any) -> bytes:
    """Device.scanGet 参数 → protobuf 线格式字节。"""
    msg = pb.IntResult(**kwargs)
    return msg.SerializeToString()


def unpack_args_Device_scanGet(data: bytes) -> Dict[str, Any]:
    """protobuf 线格式字节 → Device.scanGet 参数字典。"""
    msg = pb.IntResult()
    msg.ParseFromString(data)
    return {
        "code": msg.code,
    }


def unpack_ret_Device_scanGet(data: bytes) -> Any:
    """protobuf 线格式字节 → Device.scanGet 返回值。"""
    msg = pb.ScanResult()
    msg.ParseFromString(data)
    return msg


def pack_args_Motor_setSpeed(**kwargs: Any) -> bytes:
    """Motor.setSpeed 参数 → protobuf 线格式字节。"""
    msg = pb.FloatValue(**kwargs)
    return msg.SerializeToString()


def unpack_args_Motor_setSpeed(data: bytes) -> Dict[str, Any]:
    """protobuf 线格式字节 → Motor.setSpeed 参数字典。"""
    msg = pb.FloatValue()
    msg.ParseFromString(data)
    return {
        "value": msg.value,
    }


def unpack_ret_Motor_setSpeed(data: bytes) -> Any:
    """protobuf 线格式字节 → Motor.setSpeed 返回值。"""
    msg = pb.IntResult()
    msg.ParseFromString(data)
    return msg


def pack_args_Motor_getSpeed(**kwargs: Any) -> bytes:
    """Motor.getSpeed 参数 → protobuf 线格式字节。"""
    if kwargs:
        raise TypeError(f"Motor.getSpeed 不接受参数: {list(kwargs)}")
    return b""


def unpack_args_Motor_getSpeed(data: bytes) -> Dict[str, Any]:
    """protobuf 线格式字节 → Motor.getSpeed 参数字典。"""
    return {}


def unpack_ret_Motor_getSpeed(data: bytes) -> Any:
    """protobuf 线格式字节 → Motor.getSpeed 返回值。"""
    msg = pb.FloatValue()
    msg.ParseFromString(data)
    return msg


def pack_args_Motor_calibrate(**kwargs: Any) -> bytes:
    """Motor.calibrate 参数 → protobuf 线格式字节。"""
    if kwargs:
        raise TypeError(f"Motor.calibrate 不接受参数: {list(kwargs)}")
    return b""


def unpack_args_Motor_calibrate(data: bytes) -> Dict[str, Any]:
    """protobuf 线格式字节 → Motor.calibrate 参数字典。"""
    return {}


def unpack_ret_Motor_calibrate(data: bytes) -> Any:
    """protobuf 线格式字节 → Motor.calibrate 返回值。"""
    msg = pb.IntResult()
    msg.ParseFromString(data)
    return msg


# 方法 ID → 服务/方法/请求类型/响应类型/是否远端实现/是否允许异步
METHODS: Dict[int, Dict[str, Any]] = {
    1: {
        "service": "Device",
        "name": "getInfo",
        "args": "minirpc.Void",
        "ret": "minirpc.DeviceInfo",
        "remote": False,
        "async": False,
    },
    2: {
        "service": "Device",
        "name": "setLed",
        "args": "minirpc.SetLedReq",
        "ret": "minirpc.IntResult",
        "remote": True,
        "async": False,
    },
    3: {
        "service": "Device",
        "name": "scanStart",
        "args": "minirpc.Void",
        "ret": "minirpc.IntResult",
        "remote": False,
        "async": True,
    },
    4: {
        "service": "Device",
        "name": "scanGet",
        "args": "minirpc.IntResult",
        "ret": "minirpc.ScanResult",
        "remote": False,
        "async": False,
    },
    5: {
        "service": "Motor",
        "name": "setSpeed",
        "args": "minirpc.FloatValue",
        "ret": "minirpc.IntResult",
        "remote": False,
        "async": False,
    },
    6: {
        "service": "Motor",
        "name": "getSpeed",
        "args": "minirpc.Void",
        "ret": "minirpc.FloatValue",
        "remote": False,
        "async": False,
    },
    7: {
        "service": "Motor",
        "name": "calibrate",
        "args": "minirpc.Void",
        "ret": "minirpc.IntResult",
        "remote": False,
        "async": True,
    },
}

# "服务.方法" → 方法 ID
METHOD_IDS: Dict[str, int] = {
    "Device.getInfo": 1,
    "Device.setLed": 2,
    "Device.scanStart": 3,
    "Device.scanGet": 4,
    "Motor.setSpeed": 5,
    "Motor.getSpeed": 6,
    "Motor.calibrate": 7,
}

# 布局哈希（与 C 侧 MRPC_LAYOUT_HASH 同源，用于上位机自检）
LAYOUT_HASH = 0xC80CCC3A


# ---------------------------------------------------------------- 框架适配

# Codec 实现框架侧的 minirpc.codec.ServiceCodec 接口（duck typing，
# 生成代码不 import 框架，避免框架与本份 IDL 产生循环依赖）。
class Codec:
    """把本模块的方法表与打包函数适配成框架可用的 ServiceCodec。"""

    method_ids = METHOD_IDS

    def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes:
        """方法名 + 关键字参数 → 请求负载字节。"""
        svc, name = method.split('.', 1)
        fn = globals().get(f"pack_args_{svc}_{name}")
        if fn is None:
            raise KeyError(f"未找到参数打包函数: {method}")
        return fn(**args)

    def unpack_ret(self, method: str, data: bytes) -> Any:
        """响应负载字节 → 返回值对象。"""
        svc, name = method.split('.', 1)
        fn = globals().get(f"unpack_ret_{svc}_{name}")
        if fn is None:
            raise KeyError(f"未找到返回值解包函数: {method}")
        return fn(data)


#: 模块级单例，直接传给 minirpc.client.RpcClient(link, codec)
codec = Codec()
