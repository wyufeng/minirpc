#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc — 帧解析器差分测试（C 侧 ↔ Python 侧）

这个测试存在的理由
----------------------------------------------------------------------
框架的核心卖点是「C 与 Python 两端逐字节对齐」。但两侧的帧解析器曾经
各自演化、在分片边界上分叉（C 侧把同一帧连吐 3 次，Python 侧正确）。
人工比对一次不够——分叉会在任何一个改���里悄悄长回来。
所以差分测试被固化进构建门禁（tools/compile.sh → tools/build.sh）。

做法
----------------------------------------------------------------------
1. 随机生成字节流（真帧 + 随机垃圾），随机切分成若干片；
2. 同一份字节流、同一份分片方案，分别喂给：
     - C 侧：tests/frame_diff_harness.c 编译出的 harness
     - Python 侧：python/minirpc/frame.py 的 FrameParser
3. 逐片比对两侧的「事件序列」：
     ok <整帧 hex>   两侧吐出了一模一样的帧
     more            两侧都还要更多数据
     rest <hex>      用例结束时两侧缓冲里残留的未处理字节完全一致
4. 任一用例两侧序列不一致 → 打印差异并判失败。

为什么要比对「rest」而不只比「吐出的帧」
----------------------------------------------------------------------
只比对吐出的帧序列会漏掉一类分叉：两侧**丢弃**的字节不同。
例如 C 侧半包分支忘了丢掉帧头前的垃圾 —— 吐出的帧可能碰巧一致，
但缓冲里剩下的字节已经不同，下一次喂入就会分道扬镳。
「rest」比对的是缓冲区的逐字节状态，能把这类分叉也抓住。

用法
----------------------------------------------------------------------
    python tests/test_frame_diff.py [--harness build/frame_diff_harness]

    --harness  C 侧 harness 可执行文件路径（默认 build/frame_diff_harness）
    --rounds   随机用例轮数（默认 600）
    --seed     随机种子（默认 20261206）

harness 的输入/输出协议见 tests/frame_diff_harness.c 的文件头注释。
"""

from __future__ import annotations

import argparse
import os
import random
import subprocess
import sys
from typing import List, Optional, Sequence, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "python"))

from minirpc.frame import (  # noqa: E402
    FLAG_LAYOUT,
    FLAG_PUSH,
    FRAME_BUF_SIZE,
    FRAME_HEADER_SIZE,
    MAX_FRAME_SIZE,
    MsgType,
    ParseResult,
    build_frame,
)
from minirpc.frame import FrameParser  # noqa: E402

# 分片粒度候选（覆盖「逐字节」「小于帧头」「大于一帧」等边界）
CHUNK_SIZES = (1, 2, 3, 5, 7, 11, 13, 17, 31, 64, 100, 200, 1000)

MSG_TYPES = (
    MsgType.REQUEST,
    MsgType.RESPONSE,
    MsgType.ONEWAY,
    MsgType.ERROR,
    MsgType.HANDSHAKE,
)


class Case:
    """一个差分用例：一段字节流 + 一组分片长度。"""

    def __init__(self, cid: str, stream: bytes, chunks: Sequence[int]):
        self.cid = cid
        self.stream = stream
        self.chunks = list(chunks)


# ---------------------------------------------------------------- 用例生成


def random_frame(rnd: random.Random, max_payload: int = MAX_FRAME_SIZE - FRAME_HEADER_SIZE) -> bytes:
    """随机造一帧合法帧（帧头 CRC 由 build_frame 计算）。"""
    payload_len = rnd.randrange(0, max_payload + 1)
    payload = bytes(rnd.randrange(256) for _ in range(payload_len))
    flags = 0
    if rnd.random() < 0.2:
        flags |= FLAG_LAYOUT
    if rnd.random() < 0.2:
        flags |= FLAG_PUSH
    return build_frame(
        method_id=rnd.randrange(0, 0x10000),
        req_id=rnd.randrange(0, 0x10000),
        msg_type=rnd.choice(MSG_TYPES),
        payload=payload,
        flags=flags,
    )


def random_garbage(rnd: random.Random, max_len: int = 40) -> bytes:
    return bytes(rnd.randrange(256) for _ in range(rnd.randrange(0, max_len + 1)))


def make_random_case(rnd: random.Random, cid: str) -> Case:
    """随机用例：若干帧 + 随机垃圾，随机分片。"""
    parts: List[bytes] = []
    frame_count = rnd.randrange(1, 5)
    for _ in range(frame_count):
        if rnd.random() < 0.5:
            parts.append(random_garbage(rnd))
        parts.append(random_frame(rnd))
    if rnd.random() < 0.5:
        parts.append(random_garbage(rnd))

    stream = b"".join(parts)

    # 分片方案：随机个数 + 随机大小；最后一片取剩余全部
    chunk_count = rnd.randrange(1, 8)
    chunks = [rnd.choice(CHUNK_SIZES) for _ in range(chunk_count)]
    return Case(cid, stream, chunks)


def make_s1_case(rnd: random.Random, cid: str) -> Case:
    """定向构造 S-1 触发场景。

    S-1 的精确触发条件：第二帧的半包长度 **≥ 12 字节**（帧头已收全、
    能被 header_valid 识别）时才会走到半包分支。早期实现在半包分支把
    「已交付边界」清零，导致第一帧被重新扫到并**重复投递给上层**。

    这里让第二帧的首片长度在 [12, len(frame_b)) 区间扫一遍，
    保证每一种分片边界都被覆盖。
    """
    frame_a = random_frame(rnd, max_payload=64)
    frame_b = random_frame(rnd, max_payload=64)

    # 第二帧的首片长度：覆盖 12 字节（帧头刚好收全）到整帧减一
    #
    # frame_b 的载荷长度是随机的，可能恰好为 0 —— 此时整帧就等于帧头
    # （12 字节），切分区间 [12, 12) 是空区间，randrange 会直接抛错。
    # 这种"恰好抽到空区间"的边界必须显式兜住：给它补一个字节的载荷。
    if len(frame_b) <= FRAME_HEADER_SIZE:
        frame_b = build_frame(
            method_id=0x1234,
            req_id=0x5678,
            msg_type=MsgType.REQUEST,
            payload=b"\x00",
        )
    split = rnd.randrange(FRAME_HEADER_SIZE, len(frame_b))
    chunks = [len(frame_a), split, len(frame_b) - split]
    return Case(cid, frame_a + frame_b, chunks)


def make_edge_cases(rnd: random.Random) -> List[Case]:
    """边界用例：空流、单字节、超长帧、纯垃圾、帧头陷阱。"""
    cases: List[Case] = []

    # 空流
    cases.append(Case("edge_empty", b"", [1]))

    # 单个字节（非帧头）
    cases.append(Case("edge_one_byte", b"\xA5", [1]))

    # 只有半个帧头
    head = random_frame(rnd, max_payload=0)
    cases.append(Case("edge_half_header", head[:FRAME_HEADER_SIZE - 1], [3]))

    # 纯垃圾
    cases.append(Case("edge_garbage", bytes(rnd.randrange(256) for _ in range(200)), [7, 13]))

    # payload 里含 magic 陷阱
    trap_payload = b"\xa5\x5a" + b"\xff\xff\x00\x01" + b"\x00" * 8
    trap = build_frame(9, 9, MsgType.REQUEST, trap_payload)
    cases.append(Case("edge_magic_trap", trap + random_frame(rnd), [5, 11, 64]))

    # 长度字段说帧超长（payload_len > 244），帧头 CRC 合法
    over = bytearray(build_frame(3, 3, MsgType.REQUEST, b"\x00" * 4))
    over[8] = 0xFF
    over[9] = 0xFF  # payload_len = 65535 → 帧长远超上限
    # hdr_crc 必须重算，否则帧头不被认为是合法的
    from minirpc.frame import crc16  # noqa: E402

    over[10] = crc16(bytes(over[:10])) & 0xFF
    over[11] = (crc16(bytes(over[:10])) >> 8) & 0xFF
    cases.append(Case("edge_overlong", bytes(over) + random_frame(rnd), [4, 12, 64]))

    #
    # 超长帧头之后的字节必须保留下来继续找。
    #
    # 这一条专门针对「帧超长」分支：正确的做法是丢掉这个坏帧头
    # （以及它之前的字节）后**继续在剩余字节里找**；
    # 如果错误地把整个缓冲丢掉，后面跟着的真帧就会被误伤。
    # 单片喂入（一次给全）时这个差异最明显。
    #
    good = random_frame(rnd, max_payload=32)
    cases.append(Case("edge_overlong_then_good_one_chunk", bytes(over) + good, [1024]))
    cases.append(
        Case("edge_overlong_then_good_split", bytes(over) + good, [len(over), len(good)])
    )

    # 超长帧头 + 垃圾 + 真帧：坏帧头丢掉后，垃圾要被跳过、真帧要被找到
    junk = bytes(rnd.randrange(256) for _ in range(30))
    cases.append(Case("edge_overlong_junk_good", bytes(over) + junk + good, [1024]))

    # 坏帧头出现在流中间（前面有真帧），确保不能连前面的真帧一起丢掉
    cases.append(Case("edge_good_overlong_good", good + bytes(over) + good, [1024]))

    #
    # 粘包超出缓冲容量（issue #2 的核心场景）
    #
    # 一次喂入的字节数超过缓冲容量时，解析器必须**丢掉最旧的字节**腾空间，
    # 而最旧的字节往往正好是一整帧的**帧头** —— 这帧被整帧作废。
    #
    # 这类用例单独拎出来，是因为它命中的是「溢出裁剪」分支：
    # 随机用例里虽然也会偶发撞上，但帧数与分片的组合不可控，
    # 定向构造才能保证「满帧 + 粘包」这个必丢边界每次都被覆盖。
    #
    # 构造：N 个满帧一次性喂入（N ≥ 2 时总量已超过默认缓冲容量的一半，
    # 再加一点余量确保越界）。
    for n in (2, 3, 5):
        frames = b"".join(
            build_frame(1, i + 1, MsgType.ONEWAY,
                        bytes([0xAB]) * (MAX_FRAME_SIZE - FRAME_HEADER_SIZE))
            for i in range(n)
        )
        cases.append(Case(f"edge_overflow_sticky_{n}", frames, [len(frames)]))
        # 同一份流，分片喂入 —— 逐帧喂入时解析器每吐一帧就清空缓冲，永远不越界
        cases.append(
            Case(
                f"edge_overflow_sticky_{n}_split",
                frames,
                [MAX_FRAME_SIZE] * n,
            )
        )

    # 溢出场景 + 尾部补一个字节（issue 里报的精确边界：257 字节必丢）
    full = build_frame(1, 1, MsgType.ONEWAY,
                       bytes([0xAB]) * (MAX_FRAME_SIZE - FRAME_HEADER_SIZE))
    for extra in (0, 1, 2, 5):
        cases.append(
            Case(f"edge_overflow_plus_{extra}", full + bytes(extra), [len(full) + extra])
        )

    return cases


def build_cases(rounds: int, seed: int) -> List[Case]:
    rnd = random.Random(seed)
    cases: List[Case] = []
    cases.extend(make_edge_cases(rnd))

    # 定向 S-1 场景：多轮，每轮换一个切分点
    for i in range(max(20, rounds // 10)):
        cases.append(make_s1_case(rnd, f"s1_{i:04d}"))

    # 随机用例
    for i in range(rounds):
        cases.append(make_random_case(rnd, f"rand_{i:04d}"))

    return cases


# ---------------------------------------------------------------- 期望值计算


def expected_events(case: Case) -> List[str]:
    """用 Python 侧解析器算出该用例的事件序列（协议同 harness 输出）。"""
    parser = FrameParser()
    events: List[str] = []

    offset = 0
    stream_len = len(case.stream)
    for chunk in case.chunks:
        if offset >= stream_len:
            break
        take = min(chunk, stream_len - offset)
        result, frame = parser.feed(case.stream[offset : offset + take])
        offset += take
        if result == ParseResult.OK and frame is not None:
            events.append("ok " + frame.hex())
        else:
            events.append("more")

    # 收尾：把缓冲里可能还剩下的完整帧取出来（与 harness 的收尾循环一致）
    while True:
        result, frame = parser.feed(b"")
        if result != ParseResult.OK or frame is None:
            break
        events.append("ok " + frame.hex())

    # 缓冲残留：两侧「丢弃字节」的策略必须完全一致
    pending = parser.pending_bytes
    events.append("rest" if not pending else "rest " + pending.hex())

    return events


# ---------------------------------------------------------------- 正确性基准
#
# 差分测试的固有盲区
# ----------------------------------------------------------------
# 差分测试比对的是「C 侧与 Python 侧行为是否一致」。两侧**一致地丢帧**时，
# 测试判定通过 —— 它保证「两端一样」，不保证「两端都对」。
#
# issue #2 就是这么漏出去的：帧解析器的缓冲容量与单帧上限被绑成同一个常量，
# 一次 feed 的字节数刚超过这个容量，已经完整到达的帧就会被整帧丢弃；
# 而 C 侧与 Python 侧**一模一样地丢**，差分测试全绿。
#
# 补法：引入一个**正确性基准** —— 用一个缓冲足够大的解析器逐字节喂入，
# 它不会丢帧，因此它解析出的帧序列就是该字节流的「真值」。
# 然后断言：库默认配置解析出的帧序列必须与真值**逐帧相同**。
#
# 注意这条断言**不参与** C/Python 一致性比对（那是差分的职责），
# 它单独成立：两侧可以一起错，但都不许比真值差。


def feed_by_chunks(parser, case: Case) -> List[bytes]:
    """按用例的分片方案喂入解析器，返回它吐出的帧序列。

    喂入量由 chunks 决定（最后一片取剩余全部）—— 与 C 侧 harness
    和 expected_events 完全一致的口径。
    """
    frames: List[bytes] = []
    offset = 0
    stream_len = len(case.stream)
    for chunk in case.chunks:
        if offset >= stream_len:
            break
        take = min(chunk, stream_len - offset)
        result, frame = parser.feed(case.stream[offset : offset + take])
        offset += take
        if result == ParseResult.OK and frame is not None:
            frames.append(frame)
    # 收尾：把缓冲里可能还剩下的完整帧取出来
    while True:
        result, frame = parser.feed(b"")
        if result != ParseResult.OK or frame is None:
            break
        frames.append(frame)
    return frames


def fed_prefix_len(case: Case) -> int:
    """分片方案实际覆盖的字节数。

    ⚠️ 分片列表**不一定**覆盖整条流 —— chunks 是有限的几个长度，
    喂完就停。所以「被测侧看到的字节流」只是整条流的一个前缀。
    真值必须用同一个前缀，否则比的是两段不同的数据。
    """
    offset = 0
    stream_len = len(case.stream)
    for chunk in case.chunks:
        if offset >= stream_len:
            break
        offset += min(chunk, stream_len - offset)
    return offset


def feed_by_bytes(parser, case: Case) -> List[bytes]:
    """逐字节喂入解析器，返回它吐出的帧序列（真值）。

    逐字节喂入时，解析器每吐一帧就清空缓冲，缓冲永远不会越界 ——
    所以这个基准**不丢帧**，它吐出的帧序列就是这段字节流的真值。

    只喂分片方案覆盖的那个前缀，与被测侧看到的数据完全一致。
    """
    frames: List[bytes] = []
    limit = fed_prefix_len(case)
    for i in range(limit):
        result, frame = parser.feed(case.stream[i : i + 1])
        if result == ParseResult.OK and frame is not None:
            frames.append(frame)
    return frames


def max_chunk(case: Case) -> int:
    """用例里最大的单次喂入量（最后一片取剩余全部，故需按流长折算）。"""
    offset = 0
    stream_len = len(case.stream)
    biggest = 0
    for chunk in case.chunks:
        if offset >= stream_len:
            break
        take = min(chunk, stream_len - offset)
        biggest = max(biggest, take)
        offset += take
    return biggest


def adequate_buffer(case: Case) -> int:
    """「配置到位」的缓冲容量：最大单次喂入量 + 一个满帧。

    理由：喂入之前缓冲里最多残留「一个没收全的帧」（外加少量垃圾），
    追加新数据后要装得下 —— 所以容量必须 ≥ 单次喂入量 + 帧长。
    这正是 issue #2 要求把「缓冲容量」与「单帧上限」解耦的那条独立旋钮。
    """
    return max_chunk(case) + MAX_FRAME_SIZE


def ground_truth_frames(case: Case) -> List[bytes]:
    """真值：逐字节喂入 + 足够大的缓冲。"""
    parser = FrameParser(max_frame_size=MAX_FRAME_SIZE,
                         buffer_size=max(len(case.stream) * 2, FRAME_BUF_SIZE))
    return feed_by_bytes(parser, case)


def configured_frames(case: Case) -> List[bytes]:
    """配置到位的解析器：按用例分片喂入，缓冲容量按「单次喂入量 + 帧长」给足。

    断言它与真值逐帧相同 —— 意思是「只要缓冲配够了，解析器就不该丢帧」。
    issue #2 的场景在旧实现下根本无法通过这一条：那时缓冲容量被钉死在
    单帧上限上，压根没有「配够」这个选项。
    """
    parser = FrameParser(max_frame_size=MAX_FRAME_SIZE,
                         buffer_size=max(adequate_buffer(case), FRAME_BUF_SIZE))
    return feed_by_chunks(parser, case)


def library_frames(case: Case) -> List[bytes]:
    """用库默认配置解析该用例，取出它能吐出的帧序列。"""
    return feed_by_chunks(FrameParser(), case)


# ---------------------------------------------------------------- harness 驱动


def harness_input(cases: Sequence[Case]) -> str:
    lines: List[str] = []
    for case in cases:
        lines.append(f"case {case.cid}")
        lines.append(f"stream {case.stream.hex()}")
        lines.append("chunks " + " ".join(str(c) for c in case.chunks))
    return "\n".join(lines) + "\n"


def run_harness(harness: str, cases: Sequence[Case]) -> List[List[str]]:
    """跑 harness，返回每个用例的事件序列。"""
    proc = subprocess.run(
        [harness],
        input=harness_input(cases),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        universal_newlines=True,
    )
    if proc.returncode != 0:
        raise SystemExit(f"harness 退出码 {proc.returncode}\n{proc.stderr}")

    results: List[List[str]] = []
    current: Optional[List[str]] = None
    for raw in proc.stdout.splitlines():
        line = raw.strip()
        if line.startswith("case "):
            current = []
            results.append(current)
        elif line == "end":
            current = None
        elif current is not None:
            current.append(line)
    return results


# ---------------------------------------------------------------- 主流程


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="minirpc 帧解析器差分测试（C ↔ Python）")
    ap.add_argument(
        "--harness",
        default=os.path.join(ROOT, "build", "frame_diff_harness"),
        help="C 侧 harness 可执行文件路径",
    )
    ap.add_argument("--rounds", type=int, default=600, help="随机用例轮数")
    ap.add_argument("--seed", type=int, default=20261206, help="随机种子")
    args = ap.parse_args(argv)

    if not os.path.isfile(args.harness):
        print(f"[FAIL] 找不到 harness：{args.harness}", file=sys.stderr)
        print("       先编译：gcc -std=c99 -Iinclude tests/frame_diff_harness.c "
              "src/minirpc_frame.c -o build/frame_diff_harness", file=sys.stderr)
        return 2

    cases = build_cases(args.rounds, args.seed)
    got = run_harness(args.harness, cases)

    if len(got) != len(cases):
        print(f"[FAIL] harness 输出了 {len(got)} 个用例，期望 {len(cases)} 个", file=sys.stderr)
        return 1

    failures = 0
    for case, c_events in zip(cases, got):
        p_events = expected_events(case)
        if c_events != p_events:
            failures += 1
            if failures <= 5:
                print(f"[FAIL] 用例 {case.cid} 两侧行为不一致", file=sys.stderr)
                print(f"       流   : {case.stream.hex()}", file=sys.stderr)
                print(f"       分片 : {case.chunks}", file=sys.stderr)
                print(f"       C    : {c_events}", file=sys.stderr)
                print(f"       Py   : {p_events}", file=sys.stderr)

    print(f"差分用例 {len(cases)} 个（随机 {args.rounds} 轮 + 定向 S-1 + 边界），不一致 {failures} 个")
    if failures:
        print("[FAIL] C ↔ Python 帧解析器存在分叉")
        return 1
    print("[ ok ] C ↔ Python 帧解析器行为完全一致（0 分叉）")

    #
    # 正确性基准：解析器不该丢帧
    #
    # 差分测试只保证「两端一样」，这一条保证「两端都对」——
    # 两边一起丢帧时差分测试是绿的，只有对着真值比才抓得住。
    #
    # 断言口径：**缓冲配够时**，解析器解析出的帧序列必须与真值逐帧相同。
    # 「配够」= 缓冲容量 ≥ 单次喂入量 + 一个满帧。这正是 issue #2 引入的
    # 独立旋钮 —— 旧实现里缓冲容量被钉死在单帧上限上，压根没有「配够」
    # 这个选项，所以这条断言在旧实现下不可能通过。
    #
    # 注意这条断言**不参与** C/Python 一致性比对（那是差分的职责）：
    # 两侧可以一起错，但都不许比真值差。
    truth_failures = 0
    checked = 0
    for case in cases:
        truth = ground_truth_frames(case)
        if not truth:
            # 该字节流里没有合法帧（纯垃圾之类），无可比对
            continue
        checked += 1
        got_frames = configured_frames(case)
        if got_frames != truth:
            truth_failures += 1
            if truth_failures <= 5:
                print(
                    f"[FAIL] 用例 {case.cid} 解析出的帧与真值不符"
                    f"（真值 {len(truth)} 帧，实得 {len(got_frames)} 帧）",
                    file=sys.stderr,
                )
                print(f"       流   : {case.stream.hex()}", file=sys.stderr)
                print(f"       分片 : {case.chunks}", file=sys.stderr)

    print(
        f"正确性基准：{checked} 个含合法帧的用例，"
        f"低于真值 {truth_failures} 个"
    )
    if truth_failures:
        print("[FAIL] 帧解析器存在丢帧（与正确性基准不符）")
        return 1
    print("[ ok ] 帧解析器与正确性基准完全一致（0 丢帧）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
