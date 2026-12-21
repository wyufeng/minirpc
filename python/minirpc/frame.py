"""
minirpc - 帧格式层（Python 侧）

与 C 侧 include/minirpc_frame.h + src/minirpc_frame.c 逐字节对齐。
两端共用同一套测试向量，见 tests/vectors.json。

帧格式（12 字节固定帧头 + payload），小端：

  偏移  长度  字段        说明
  0     2    magic       0xA5 0x5A
  2     1    version     协议版本，当前 1
  3     1    type        帧类型
  4     2    method_id   方法路由 ID，小端
  6     2    req_id      请求响应配对 ID，小端
  8     2    length      payload 字节数，小端
  10    2    hdr_crc     CRC16，覆盖帧头字节 [0, 10)
  12    N    payload
"""

from __future__ import annotations

import struct
from enum import IntEnum
from typing import Optional, Tuple

MAGIC0 = 0xA5
MAGIC1 = 0x5A
VERSION = 0x01
FRAME_HEADER_SIZE = 12

CRC16_INIT = 0xEF4A

MAX_FRAME_SIZE = 256

#: 帧解析器的默认**缓冲容量**。与 MAX_FRAME_SIZE 是两个独立的概念：
#:
#:   MAX_FRAME_SIZE   单帧上限 —— payload 最大长度 = 它 - 帧头大小。
#:   FRAME_BUF_SIZE   缓冲容量 —— 决定「一次能攒多少字节再组帧」。
#:
#: 缓冲容量必须能容纳「单帧 + 单次读入的字节数」。链路一次交给解析器
#: 多少字节是**调用方决定**的（真实串口几十~几百字节，TCP / USB CDC 可能
#: 一次给整窗甚至多帧），与单帧上限无关。
#:
#: 两者绑在一起时，只要「一次读入量 + 缓冲内剩余字节 > 缓冲容量」，
#: 解析器就会**丢弃最旧的字节**来腾空间 —— 而最旧的字节往往正好是一整帧的
#: **帧头**，于是这帧被整帧作废，接收端只能重同步。
#:
#: 默认取 2 倍单帧上限：既能容下「一满帧 + 一满帧」的粘包，又不显著增加开销。
#: 需要更大（例如一次交付整个数据窗口）时传 ``buffer_size=`` 给 FrameParser。
FRAME_BUF_SIZE = MAX_FRAME_SIZE * 2


class MsgType(IntEnum):
    REQUEST = 0
    RESPONSE = 1
    ONEWAY = 2
    ERROR = 3
    HANDSHAKE = 4


# type 字节的高位用作标志位（借用 type 的空闲位，帧头保持 12 字节不变）：
#   bit7 = FLAG_LAYOUT：编码标志，payload 是 WIRE 线格式还是 LAYOUT 内存镜像
#   bit6 = FLAG_PUSH  ：方向位，服务端 → 客户端的单向推送
#
# 方向位存在的理由：ONEWAY 原本只有「客户端 → 服务端」一种语义，
# 接收端会查方法表并执行本地实现。服务端推送若不带方向位，
# 客户端会误当成"要执行的单向请求"，在客户端上跑起不该跑的实现。
TYPE_MASK = 0x3F
FLAG_LAYOUT = 0x80
FLAG_PUSH = 0x40
FLAGS_MASK = FLAG_LAYOUT | FLAG_PUSH


# 帧头字段偏移
OFF_MAGIC = 0
OFF_VERSION = 2
OFF_TYPE = 3
OFF_METHOD_ID = 4
OFF_REQ_ID = 6
OFF_LENGTH = 8
OFF_HDR_CRC = 10


class ParseResult(IntEnum):
    OK = 0
    NEED_MORE = 1
    BAD = 2
    CORRUPT = 3


def crc16(data: bytes) -> int:
    """CRC16：多项式 0x1021，初值 0xEF4A，不反射，无最终异或。"""
    crc = CRC16_INIT
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            temp = crc << 1
            if crc & 0x8000:
                temp ^= 0x1021
            crc = temp
    return crc & 0xFFFF


def build_frame(
    method_id: int,
    req_id: int,
    msg_type: "MsgType | int",
    payload: bytes = b"",
    flags: int = 0,
) -> bytes:
    """组帧：把 method_id / req_id / type / payload 打成一条完整帧。

    flags 里的 FLAG_LAYOUT 表示 payload 是结构体内存镜像而非线格式；
    FLAG_PUSH 表示这是服务端 → 客户端的推送帧（方向位）。
    """
    if len(payload) > MAX_FRAME_SIZE - FRAME_HEADER_SIZE:
        raise ValueError(
            f"payload 超长：{len(payload)} > {MAX_FRAME_SIZE - FRAME_HEADER_SIZE}"
        )

    header = bytearray(FRAME_HEADER_SIZE)
    header[OFF_MAGIC] = MAGIC0
    header[OFF_MAGIC + 1] = MAGIC1
    header[OFF_VERSION] = VERSION
    # type 低 6 位是帧类型，高 2 位是标志位（编码标志 + 方向位）
    header[OFF_TYPE] = (int(msg_type) & TYPE_MASK) | (flags & FLAGS_MASK)
    struct.pack_into("<H", header, OFF_METHOD_ID, method_id)
    struct.pack_into("<H", header, OFF_REQ_ID, req_id)
    struct.pack_into("<H", header, OFF_LENGTH, len(payload))
    struct.pack_into("<H", header, OFF_HDR_CRC, crc16(bytes(header[:OFF_HDR_CRC])))

    return bytes(header) + payload


def parse_header(
    frame: bytes,
) -> Optional[Tuple["MsgType | int", int, int, int, int]]:
    """解析帧头。返回 (type, method_id, req_id, payload_len, flags)；不合法返回 None。"""
    if len(frame) < FRAME_HEADER_SIZE:
        return None
    if frame[OFF_MAGIC] != MAGIC0 or frame[OFF_MAGIC + 1] != MAGIC1:
        return None
    if frame[OFF_VERSION] != VERSION:
        return None
    want = struct.unpack_from("<H", frame, OFF_HDR_CRC)[0]
    if crc16(bytes(frame[:OFF_HDR_CRC])) != want:
        return None

    raw_type = frame[OFF_TYPE]
    msg_type = raw_type & TYPE_MASK
    flags = raw_type & FLAGS_MASK
    method_id = struct.unpack_from("<H", frame, OFF_METHOD_ID)[0]
    req_id = struct.unpack_from("<H", frame, OFF_REQ_ID)[0]
    payload_len = struct.unpack_from("<H", frame, OFF_LENGTH)[0]
    return (
        MsgType(msg_type) if msg_type in MsgType else msg_type,
        method_id,
        req_id,
        payload_len,
        flags,
    )


def frame_payload(frame: bytes) -> bytes:
    """取 payload：按帧头声明的长度截断。

    早期版本直接返回 frame[FRAME_HEADER_SIZE:]，不截断 ——
    传入「一帧 + 后续字节」的缓冲区时，会把后续字节一并当成载荷返回。
    现在按帧头里的 length 字段截断；帧头不合法（长度不可信）时返回空。
    """
    parsed = parse_header(frame)
    if parsed is None:
        # 帧头不合法：没有可信的声明长度，按「无载荷」处理
        return b""
    payload_len = parsed[3]
    return frame[FRAME_HEADER_SIZE : FRAME_HEADER_SIZE + payload_len]


class FrameParser:
    """帧解析器状态机。

    与 C 侧 mrpc_frame_parser 行为一致：
    - 粘包：一帧内多出后续字节会留在缓冲区
    - 半包：数据不足返回 NEED_MORE
    - 丢字节：扫帧头重同步（magic + hdr_crc 双重校验）
    - 溢出：丢弃最旧的字节，保留最新的尾部

    与 C 侧的一处**实现**差异（不影响可观测行为）：
    Python 侧吐出帧时立刻把它从缓冲里删掉；C 侧把已交付的帧留在缓冲头部，
    直到下一次 feed() 入口才丢弃。这段「已交付区」不参与扫描，
    所以两侧的未处理区内容、容量语义、裁剪行为完全相同 ——
    这一点由 tests/test_frame_diff.py 逐片比对守住（0 分叉）。
    """

    def __init__(self, max_frame_size: int = MAX_FRAME_SIZE,
                 buffer_size: int = 0):
        """构造解析器。

        max_frame_size  单帧上限 —— payload 最大长度 = 它 - 帧头大小。
                        决定「线格式上单帧能有多大」。
        buffer_size     缓冲容量 —— 决定「一次能攒多少字节再组帧」。
                        0 表示取默认值 FRAME_BUF_SIZE（= 2 倍单帧上限）。

        两者**必须解耦**：缓冲容量要能容纳「单帧 + 单次读入的字节数」，
        而单次读入量由调用方决定（真实串口几十~几百字节，
        TCP / USB CDC 可能一次给整窗甚至多帧），与单帧上限无关。

        绑在一起的后果：只要「一次读入量 + 缓冲内剩余字节 > 缓冲容量」，
        解析器就丢弃最旧的字节来腾空间 —— 最旧的字节往往正好是一整帧的
        **帧头**，这帧被整帧作废，接收端只能重同步。
        """
        self._buf = bytearray()
        self._max = max_frame_size
        self._cap = buffer_size or (max_frame_size * 2)

    @property
    def pending_bytes(self) -> bytes:
        """缓冲里尚未处理的字节（当前快照）。

        主要给跨语言差分测试用：两侧「吐出的帧序列一致」还不够，
        缓冲里剩下的字节也必须一致，否则说明两侧丢弃字节的策略已经分叉。
        """
        return bytes(self._buf)

    def feed(self, data: bytes) -> Tuple[ParseResult, Optional[bytes]]:
        """喂入字节，尝试取一帧。

        返回 (结果, 帧)。结果为 OK 时帧非 None；NEED_MORE 时帧为 None。

        溢出策略（与 C 侧 mrpc_frame_feed 完全一致）：
        缓冲上限为**缓冲容量** self._cap；追加后若超限，丢弃最旧的字节、
        保留最新的尾部。单次喂入本身超过上限时，只保留该次数据的尾部。
        """
        if data:
            self._buf.extend(data)
            if len(self._buf) > self._cap:
                # 溢出：丢弃最旧的字节，保留最新的尾部。
                # （此处不能只保留尾部 11 字节：那会把缓冲里已经成帧的
                #   有效数据一起丢掉，两侧行为也会就此分叉。）
                overflow = len(self._buf) - self._cap
                del self._buf[:overflow]

        while True:
            pos = self._find_header()
            if pos < 0:
                # 无合法帧头：保留尾部可能是一半帧头的字节
                keep = min(len(self._buf), FRAME_HEADER_SIZE - 1)
                if keep > 0:
                    self._buf = bytearray(self._buf[-keep:])
                else:
                    self._buf = bytearray()
                return (ParseResult.NEED_MORE, None)

            hdr = bytes(self._buf[pos:pos + FRAME_HEADER_SIZE])
            parsed = parse_header(hdr)
            assert parsed is not None
            payload_len = parsed[3]
            total = FRAME_HEADER_SIZE + payload_len

            if total > self._max:
                # 长度字段不可信：丢掉这个帧头继续找
                del self._buf[: pos + 1]
                continue

            if pos + total > len(self._buf):
                # 半包：保留从 pos 起的全部字节
                if pos > 0:
                    del self._buf[:pos]
                return (ParseResult.NEED_MORE, None)

            frame = bytes(self._buf[pos:pos + total])
            del self._buf[: pos + total]
            return (ParseResult.OK, frame)

    def _find_header(self) -> int:
        """在缓冲里找合法帧头位置，找不到返回 -1。"""
        buf = self._buf
        limit = len(buf) - FRAME_HEADER_SIZE
        for pos in range(limit + 1):
            if buf[pos] != MAGIC0 or buf[pos + 1] != MAGIC1:
                continue
            if buf[pos + 2] != VERSION:
                continue
            want = struct.unpack_from("<H", buf, pos + OFF_HDR_CRC)[0]
            if crc16(bytes(buf[pos:pos + OFF_HDR_CRC])) == want:
                return pos
        return -1
