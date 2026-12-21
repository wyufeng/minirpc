#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc — 帧层回归测试（S-8 / S-9 / M-17）+ 跨语言常量一致性

覆盖的缺陷
----------------------------------------------------------------------
S-8  溢出裁剪分支把新数据**重复拼接**：
     早期实现是
         keep = FRAME_HEADER_SIZE - 1
         if len(data) >= keep:
             self._buf = bytearray(data[len(data) - keep:])
         else:
             tail = bytes(self._buf[-keep:])   # tail 已经含 data
             self._buf = bytearray(tail + data)  # ← data 被计入两次
     后续 while 循环的「无合法帧头 → 只保留尾部 11 字节」会把一部分
     重复字节裁掉，症状因此被掩盖。本测试在**裁剪发生之前**观察缓冲内容，
     并额外用公开可观测的行为（缓冲里新数据的出现次数）再钉一道。

S-9  单次喂入超长数据时**丢弃全部有效数据**：
     早期实现在 len(data) >= keep 时只保留 data 末尾 11 字节，
     于是尾部那个完整帧被整帧丢掉（实测：NEED_MORE + buf 塌到 11 字节）。
     现在溢出策略是「丢最旧、保留最新 max 字节」，与 C 侧一致。

M-17 frame_payload 不截断：
     早期实现直接返回 frame[FRAME_HEADER_SIZE:]，
     传入「一帧 + 后续字节」的缓冲区时会把后续字节一并当成载荷。

跨语言常量一致性（本批补的编译期/运行期兜底）：
     C 侧 include/minirpc_frame.h 与 Python 侧 python/minirpc/frame.py
     的帧头布局常量必须逐个相等。两侧一旦漂移，差分测试会立刻炸，
     但差分测试只覆盖「行为」，这里额外把「常量」本身钉死，
     出错时能直接指出是哪一个常量对不上。

用法：
    python tests/test_python_frame.py
"""

from __future__ import annotations

import os
import re
import sys
from typing import Dict, List, Optional, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "python"))

from minirpc.frame import (  # noqa: E402
    FLAG_LAYOUT,
    FLAG_PUSH,
    FLAGS_MASK,
    FRAME_BUF_SIZE,
    FRAME_HEADER_SIZE,
    MAGIC0,
    MAGIC1,
    MAX_FRAME_SIZE,
    MsgType,
    OFF_HDR_CRC,
    OFF_LENGTH,
    OFF_MAGIC,
    OFF_METHOD_ID,
    OFF_REQ_ID,
    OFF_TYPE,
    OFF_VERSION,
    ParseResult,
    TYPE_MASK,
    VERSION,
    FrameParser,
    build_frame,
    frame_payload,
)

_PASS = 0
_FAIL = 0


def check(cond: bool, msg: str) -> None:
    global _PASS, _FAIL
    if cond:
        _PASS += 1
        print(f"  [ ok ] {msg}")
    else:
        _FAIL += 1
        print(f"  [FAIL] {msg}")


class _CaptureParser(FrameParser):
    """捕获「溢出裁剪之后、帧扫描之前」的缓冲快照。

    S-8 的症状（新数据被重复拼接）会被后续 while 循环的
    「无合法帧头 → 只保留尾部 11 字节」部分掩盖，
    因此必须在裁剪发生**之前**观察缓冲内容。

    buffer_size 显式传成与 max_frame_size 相同 ——
    这样断言里的「最新 N 字节」口径不变（这些用例考的是
    「裁剪后内容对不对」，不是「缓冲该多大」）。
    """

    def __init__(self, max_frame_size: int = MAX_FRAME_SIZE,
                 buffer_size: int = 0):
        super().__init__(max_frame_size,
                         buffer_size or max_frame_size)
        self.snapshots: List[bytes] = []

    def _find_header(self) -> int:
        self.snapshots.append(bytes(self._buf))
        return super()._find_header()


# ---------------------------------------------------------------- S-8


def _partial_frame(payload_len: int) -> bytes:
    """一帧的前 14 字节（完整帧头 + 2 字节载荷）。

    用它当「已到达但没收全」的半包：解析器会把它原样留在缓冲里
    （半包分支不做尾部裁剪），因此两次 feed 之间缓冲长度不被裁剪，
    第二次 feed 触发的就是纯粹的「溢出裁剪」。
    """
    return build_frame(1, 2, MsgType.RESPONSE, bytes(range(payload_len)))[:14]


def test_s8_no_duplication():
    print("[测试] S-8：溢出裁剪不得重复拼接新数据")
    parser = _CaptureParser(max_frame_size=16)

    partial = _partial_frame(4)
    new = bytes([0xEE, 0xEE, 0xEE])

    parser.feed(partial)
    check(
        len(parser.pending_bytes) == len(partial),
        f"半包应被完整保留：期望 {len(partial)} 字节，实际 {len(parser.pending_bytes)}",
    )

    parser.feed(new)
    check(len(parser.snapshots) >= 2, "应能在扫描前抓到缓冲快照")
    if len(parser.snapshots) < 2:
        return

    # 裁剪后、扫描前的缓冲：应为 (旧数据 + 新数据) 的最新 16 字节
    snapshot = parser.snapshots[-1]
    expect = (partial + new)[-16:]
    check(
        snapshot == expect,
        f"裁剪后的缓冲应等于最新 16 字节：期望 {expect.hex()}，实际 {snapshot.hex()}",
    )
    check(
        snapshot.count(0xEE) == 3,
        f"新数据不得被计入两次：出现 {snapshot.count(0xEE)} 次（应为 3）",
    )

    # 公开可观测的行为再钉一道：最终缓冲里新数据仍只出现一次
    pending = parser.pending_bytes
    check(
        pending.count(0xEE) == 3,
        f"缓冲里新数据应只出现一次：出现 {pending.count(0xEE)} 次（应为 3）",
    )
    check(pending.endswith(new), "缓冲尾部应保留完整的新数据")


def test_s8_no_duplication_variants():
    print("[测试] S-8：不同长度组合下都不得重复拼接")
    for max_size, payload_len, new_len in ((16, 4, 3), (16, 4, 5), (20, 8, 7), (22, 10, 10), (16, 4, 1)):
        parser = _CaptureParser(max_frame_size=max_size)
        partial = _partial_frame(payload_len)
        new = bytes([0xEE] * new_len)
        parser.feed(partial)
        parser.feed(new)
        if not parser.snapshots:
            check(False, f"max={max_size} old=14 new={new_len}：应能抓到快照")
            continue
        snapshot = parser.snapshots[-1]
        expect = (partial + new)[-max_size:]
        dup = snapshot.count(0xEE) != new_len
        check(
            snapshot == expect and not dup,
            f"max={max_size} payload={payload_len} new={new_len}："
            f"裁剪结果应等于最新 {max_size} 字节且不重复（实际 {snapshot.hex()}）",
        )


# ---------------------------------------------------------------- S-9


def test_s9_oversized_feed_keeps_tail():
    print("[测试] S-9：单次喂入超长数据时尾部有效帧仍要保留")
    frame = build_frame(1, 2, MsgType.RESPONSE, b"\xAA\xBB")
    blob = bytes(600) + frame

    parser = FrameParser(max_frame_size=MAX_FRAME_SIZE)
    result, out = parser.feed(blob)
    check(result == ParseResult.OK and out is not None, "超长喂入后尾部的完整帧仍应被取出")
    if out is not None:
        check(out == frame, "取出的应是尾部那一帧")
    check(
        len(parser.pending_bytes) <= FRAME_BUF_SIZE,
        f"缓冲不得超过缓冲容量（{FRAME_BUF_SIZE}），实际 {len(parser.pending_bytes)}",
    )


def test_s9_oversized_feed_keeps_tail_variants():
    print("[测试] S-9：不同超限幅度下尾部帧都应保留")
    frame = build_frame(7, 9, MsgType.REQUEST, b"\x01\x02\x03\x04")
    for pad in (MAX_FRAME_SIZE, MAX_FRAME_SIZE * 2, MAX_FRAME_SIZE * 5):
        blob = bytes([0x5A] * pad) + frame
        parser = FrameParser(max_frame_size=MAX_FRAME_SIZE)
        result, out = parser.feed(blob)
        check(result == ParseResult.OK and out == frame, f"填充 {pad} 字节时尾部帧仍应完整取出")


def test_s9_c_side_equivalence():
    print("[测试] S-9：溢出策略与 C 侧一致（丢最旧、保留最新）")
    parser = _CaptureParser(max_frame_size=16)
    partial = _partial_frame(4)
    parser.feed(partial)
    parser.feed(bytes([0x02] * 10))

    check(len(parser.snapshots) >= 2, "应能抓到裁剪后的快照")
    if len(parser.snapshots) < 2:
        return
    snapshot = parser.snapshots[-1]
    # 裁剪后、扫描前：恰好是上限长度，且保留的是最新的那批字节
    check(len(snapshot) == 16, f"裁剪后缓冲应恰好是上限 16 字节，实际 {len(snapshot)}")
    check(snapshot.endswith(bytes([0x02] * 10)), "裁剪后应完整保留最新的 10 字节")
    check(
        snapshot[:6] == partial[-6:] and snapshot[6:] == bytes([0x02] * 10),
        f"裁剪后应只剩最新的 16 字节（旧的 6 字节 + 新的 10 字节），实际 {snapshot.hex()}",
    )


# ---------------------------------------------------------------- M-17


def test_m17_frame_payload_truncated():
    print("[测试] M-17：frame_payload 必须按帧头声明长度截断")
    frame = build_frame(1, 2, MsgType.RESPONSE, b"\x01\x02\x03")
    check(frame_payload(frame) == b"\x01\x02\x03", "正常帧的 payload 不变")

    buffer = frame + b"\xDE\xAD\xBE\xEF"
    got = frame_payload(buffer)
    check(got == b"\x01\x02\x03", f"帧后多余的字节不得被当成载荷：实际 {got.hex()}")
    check(len(got) == 3, f"载荷长度应为 3，实际 {len(got)}")

    # 空载荷
    empty = build_frame(1, 2, MsgType.RESPONSE, b"")
    check(frame_payload(empty) == b"", "空载荷帧应返回空")
    check(frame_payload(empty + b"\x01\x02") == b"", "空载荷帧后多余的字节不得被当成载荷")

    # 帧头不合法 → 没有可信的声明长度 → 返回空
    check(frame_payload(b"\x00" * 32) == b"", "帧头不合法时应返回空载荷")


def test_m17_error_code_payload():
    print("[测试] M-17：错误码载荷按声明长度取出")
    frame = build_frame(1, 2, MsgType.ERROR, (-1 & 0xFFFF).to_bytes(2, "little"))
    payload = frame_payload(frame)
    check(len(payload) == 2, f"错误载荷应为 2 字节，实际 {len(payload)}")
    check(int.from_bytes(payload, "little", signed=True) == -1, "错误码应为 -1")


# ---------------------------------------------------------------- 跨语言常量


def _parse_c_defines(path: str) -> Dict[str, int]:
    """从 C 头文件里取出 #define 的整数值。

    支持两种写法：
      - 直接的数值字面量：#define MRPC_FRAME_TYPE_MASK 0x3Fu
      - 由其它 MRPC_ 常量或位或组成的表达式：
        #define MRPC_FRAME_FLAGS_MASK (MRPC_FRAME_FLAG_LAYOUT | MRPC_FRAME_FLAG_PUSH)
    """
    out: Dict[str, int] = {}
    literal = re.compile(r"^\s*#define\s+(MRPC_[A-Za-z0-9_]+)\s+([0-9A-Fa-fxXuUlL]+)\s*$")
    expr = re.compile(
        r"^\s*#define\s+(MRPC_[A-Za-z0-9_]+)\s+\(([A-Za-z0-9_ |&]+)\)\s*$"
    )
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            m = literal.match(line)
            if m:
                name, raw = m.group(1), m.group(2)
                raw = raw.rstrip("uUlL")
                try:
                    out[name] = int(raw, 0)
                except ValueError:
                    continue
                continue

            m = expr.match(line)
            if m:
                name, body = m.group(1), m.group(2)
                try:
                    out[name] = _eval_c_expr(body, out)
                except (KeyError, ValueError):
                    continue
    return out


def _eval_c_expr(body: str, known: Dict[str, int]) -> int:
    """求值只含「常量名 | & 数字」的 C 表达式。"""
    value = 0
    for term in body.split("|"):
        term = term.strip()
        if not term:
            continue
        if term in known:
            value |= known[term]
            continue
        value |= int(term.rstrip("uUlL"), 0)
    return value


def test_cross_language_constants():
    print("[测试] 跨语言帧头常量必须逐个一致")
    header = os.path.join(ROOT, "include", "minirpc_frame.h")
    if not os.path.exists(header):
        check(False, f"找不到 C 头文件 {header}")
        return
    c_defs = _parse_c_defines(header)

    expect: List[Tuple[str, int]] = [
        ("MRPC_MAGIC0", MAGIC0),
        ("MRPC_MAGIC1", MAGIC1),
        ("MRPC_VERSION", VERSION),
        ("MRPC_FRAME_HEADER_SIZE", FRAME_HEADER_SIZE),
        ("MRPC_MAX_FRAME_SIZE", MAX_FRAME_SIZE),
        ("MRPC_OFF_MAGIC", OFF_MAGIC),
        ("MRPC_OFF_VERSION", OFF_VERSION),
        ("MRPC_OFF_TYPE", OFF_TYPE),
        ("MRPC_OFF_METHOD_ID", OFF_METHOD_ID),
        ("MRPC_OFF_REQ_ID", OFF_REQ_ID),
        ("MRPC_OFF_LENGTH", OFF_LENGTH),
        ("MRPC_OFF_HDR_CRC", OFF_HDR_CRC),
        ("MRPC_FRAME_FLAG_LAYOUT", FLAG_LAYOUT),
        ("MRPC_FRAME_FLAG_PUSH", FLAG_PUSH),
        ("MRPC_FRAME_TYPE_MASK", TYPE_MASK),
        ("MRPC_FRAME_FLAGS_MASK", FLAGS_MASK),
    ]
    for name, py_value in expect:
        if name not in c_defs:
            check(False, f"C 侧缺少常量 {name}")
            continue
        check(c_defs[name] == py_value, f"{name}：C={c_defs[name]} Python={py_value}")

    # 帧头字段偏移必须首尾相接（与 C 侧 minirpc_frame.c 的编译期断言同一判据）
    check(OFF_MAGIC + 2 == OFF_VERSION, "帧头偏移必须首尾相接")
    check(OFF_VERSION + 1 == OFF_TYPE, "帧头偏移必须首尾相接")
    check(OFF_TYPE + 1 == OFF_METHOD_ID, "帧头偏移必须首尾相接")
    check(OFF_METHOD_ID + 2 == OFF_REQ_ID, "帧头偏移必须首尾相接")
    check(OFF_REQ_ID + 2 == OFF_LENGTH, "帧头偏移必须首尾相接")
    check(OFF_LENGTH + 2 == OFF_HDR_CRC, "帧头偏移必须首尾相接")
    check(OFF_HDR_CRC + 2 == FRAME_HEADER_SIZE, "帧头字段必须正好铺满帧头")


def test_issue2_buffer_decoupled():
    """issue #2：缓冲容量与单帧上限必须解耦。

    旧实现里缓冲容量被钉死在单帧上限上，于是「一次读入量 + 缓冲内剩余
    字节 > 缓冲容量」时会丢弃最旧的字节 —— 而最旧的字节往往正好是一整帧的
    **帧头**，这帧被整帧作废。精确边界：一次 feed 257 字节必丢，256 刚好安全。
    """
    print("[测试] issue #2：缓冲容量与单帧上限解耦")

    cap = MAX_FRAME_SIZE
    hdr = FRAME_HEADER_SIZE
    full = build_frame(1, 1, MsgType.ONEWAY, bytes([0xAB]) * (cap - hdr))

    # 默认缓冲（= 2 倍单帧上限）必须扛住「满帧 + 1 字节」这个必丢边界
    parser = FrameParser()
    result, frame = parser.feed(full + b"\x00")
    check(
        result == ParseResult.OK and frame is not None,
        f"默认配置下满帧+1 字节不应丢帧（结果 {result.name}）",
    )
    if frame is not None:
        check(frame == full, "取出的应是那一整帧")

    # 两个满帧一次喂入：旧实现会丢第 1 帧
    parser2 = FrameParser()
    got = []
    result, frame = parser2.feed(full + full)
    if result == ParseResult.OK and frame is not None:
        got.append(frame)
    while True:
        result, frame = parser2.feed(b"")
        if result != ParseResult.OK or frame is None:
            break
        got.append(frame)
    check(len(got) == 2, f"两个满帧一次喂入应吐出 2 帧，实际 {len(got)} 帧")

    # 显式把缓冲容量压回单帧上限 → 应当复现旧行为（丢第 1 帧）
    parser3 = FrameParser(max_frame_size=cap, buffer_size=cap)
    got3 = []
    result, frame = parser3.feed(full + full)
    if result == ParseResult.OK and frame is not None:
        got3.append(frame)
    while True:
        result, frame = parser3.feed(b"")
        if result != ParseResult.OK or frame is None:
            break
        got3.append(frame)
    check(
        len(got3) == 1,
        f"缓冲=单帧上限时应复现旧行为（只吐 1 帧），实际 {len(got3)} 帧",
    )

    # 默认缓冲容量必须大于单帧上限（否则「解耦」只是名义上的）
    check(
        FRAME_BUF_SIZE > MAX_FRAME_SIZE,
        f"默认缓冲容量 {FRAME_BUF_SIZE} 应大于单帧上限 {MAX_FRAME_SIZE}",
    )


def test_issue2_frame_length_vs_buffer():
    """issue #2 配套：「帧超长」判定按单帧上限算，不是按缓冲容量。

    缓冲容量大于单帧上限是常态（大缓冲为了容下粘包）。若「帧超长」按
    缓冲容量判，一个 payload_len 略大于单帧上限的帧会被误判为
    「合法但没收全」而永久卡在缓冲里 —— 帧永远吐不出来。
    """
    print("[测试] issue #2：帧长上限与缓冲容量是两回事")

    # 造一帧 payload 超过单帧上限、但帧头 CRC 合法的帧
    over = bytearray(build_frame(3, 3, MsgType.REQUEST, b"\x00" * 4))
    over[8] = 0xFF
    over[9] = 0xFF  # payload_len = 65535
    from minirpc.frame import crc16  # noqa: E402

    over[10] = crc16(bytes(over[:10])) & 0xFF
    over[11] = (crc16(bytes(over[:10])) >> 8) & 0xFF

    # 缓冲给得很大（远超帧长），也必须把坏帧头丢掉并继续找后面的真帧
    good = build_frame(4, 4, MsgType.RESPONSE, b"\x11\x22")
    parser = FrameParser(max_frame_size=MAX_FRAME_SIZE,
                          buffer_size=MAX_FRAME_SIZE * 16)
    parser.feed(bytes(over))
    result, frame = parser.feed(good)
    check(
        result == ParseResult.OK and frame == good,
        "缓冲很大时，超长帧头必须被跳过、后面的真帧仍要取出",
    )


def main() -> int:
    print("=== minirpc Python 帧层回归测试（S-8 / S-9 / M-17 / issue #2） ===")
    test_s8_no_duplication()
    test_s8_no_duplication_variants()
    test_s9_oversized_feed_keeps_tail()
    test_s9_oversized_feed_keeps_tail_variants()
    test_s9_c_side_equivalence()
    test_m17_frame_payload_truncated()
    test_m17_error_code_payload()
    test_issue2_buffer_decoupled()
    test_issue2_frame_length_vs_buffer()
    test_cross_language_constants()
    print(f"\n通过 {_PASS}，失败 {_FAIL}")
    return 0 if _FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
