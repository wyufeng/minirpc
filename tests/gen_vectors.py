"""
生成跨语言一致性测试向量。

产出 tests/vectors.json，C 侧测试程序 tests/test_frame.c 读取同一份文件，
逐条比对 C 与 Python 生成的字节是否完全一致。

用法：
    python tests/gen_vectors.py            # 写出 tests/vectors.json
    python tests/gen_vectors.py --check    # 只校验，不写文件（构建门禁用）

关于 --check：
    tests/vectors.json 是**已跟踪**文件，且不同平台的换行符不一致
    （仓库 core.autocrlf=true，工作区里是 CRLF）。直接重写会制造无意义的
    换行符 diff，把真正的问题淹没掉。所以校验模式只比对 **JSON 语义**
    （解析后逐字段比较），不碰文件字节。
"""

from __future__ import annotations

import argparse
import json
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "python"))

from minirpc.frame import FLAG_LAYOUT, FLAG_PUSH, MsgType, build_frame  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
VECTORS_PATH = os.path.join(HERE, "vectors.json")


def make_vectors() -> dict:
    cases = []

    def add(name, method_id, req_id, msg_type, payload: bytes, flags: int = 0):
        frame = build_frame(method_id, req_id, msg_type, payload, flags=flags)
        cases.append(
            {
                "name": name,
                "method_id": method_id,
                "req_id": req_id,
                "type": int(msg_type),
                "flags": flags,
                "payload_hex": payload.hex(),
                "frame_hex": frame.hex(),
            }
        )

    # 基本组合
    add("empty_request", 0, 0, MsgType.REQUEST, b"")
    add("empty_response", 0, 0, MsgType.RESPONSE, b"")
    add("oneway_empty", 0, 0, MsgType.ONEWAY, b"")
    add("error_empty", 0, 0, MsgType.ERROR, b"")

    add("req_method1", 1, 1, MsgType.REQUEST, b"\x01\x02\x03\x04")
    add("resp_method1", 1, 1, MsgType.RESPONSE, b"\xde\xad\xbe\xef")
    add("req_max_method", 0xFFFF, 0xFFFF, MsgType.REQUEST, b"\xff" * 8)

    # payload 覆盖多种长度（含边界）
    rnd = random.Random(20261206)
    for length in (1, 2, 3, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, 200, 243, 244):
        payload = bytes(rnd.randrange(256) for _ in range(length))
        add(f"payload_len_{length}", length, length & 0xFFFF, MsgType.REQUEST, payload)

    # 关键反例：payload 内含 magic 字节序列 A5 5A
    # 若帧同步只靠 magic 而无 CRC，这里就会被误判为帧头
    add("payload_contains_magic", 7, 7, MsgType.REQUEST, b"\xa5\x5a" + b"\x00" * 6)
    add("payload_contains_magic_head", 8, 8, MsgType.REQUEST, b"\xa5\x5a\xa5\x5a")

    # payload 含 A5 5A 且后面跟着能构成合法长度的字节
    add("payload_magic_trap", 9, 9, MsgType.REQUEST, b"\xa5\x5a\xff\xff\x00\x01")

    # 全 0xFF 与全 0x00 边界
    add("payload_all_ff", 10, 10, MsgType.REQUEST, b"\xff" * 244)
    add("payload_all_00", 11, 11, MsgType.REQUEST, b"\x00" * 244)

    # LAYOUT 编码标志：payload 是结构体内存镜像，type 的 bit7 置位
    add("layout_request", 1, 1, MsgType.REQUEST, b"\x01\x02\x03\x04", flags=FLAG_LAYOUT)
    add("layout_response", 1, 1, MsgType.RESPONSE, b"\xde\xad\xbe\xef", flags=FLAG_LAYOUT)

    # PUSH 方向位：服务端 → 客户端的推送帧，type 的 bit6 置位
    # （req_id 恒为 0：推送没有请求-响应配对）
    add("push_empty", 1, 0, MsgType.ONEWAY, b"", flags=FLAG_PUSH)
    add("push_with_payload", 2, 0, MsgType.ONEWAY, b"\xca\xfe\xba\xbe", flags=FLAG_PUSH)
    # 两个标志位同时置位（方向位 + 编码标志）
    add("push_layout", 3, 0, MsgType.ONEWAY, b"\x01\x02\x03\x04",
        flags=FLAG_PUSH | FLAG_LAYOUT)

    # 握手帧：协商能力位与布局哈希
    add("handshake", 0, 0, MsgType.HANDSHAKE, bytes([0x01, 0x01, 0xAB, 0xCD, 0x12, 0x34]))

    return {"version": 1, "cases": cases}


def diff_vectors(expected: dict, actual: dict) -> list:
    """返回两批向量的差异描述（空列表表示一致）。"""
    problems = []

    exp_cases = expected.get("cases", [])
    act_cases = actual.get("cases", [])

    if expected.get("version") != actual.get("version"):
        problems.append(
            f"version 不同：期望 {expected.get('version')}，实际 {actual.get('version')}"
        )

    exp_by_name = {c["name"]: c for c in exp_cases}
    act_by_name = {c["name"]: c for c in act_cases}

    only_exp = sorted(set(exp_by_name) - set(act_by_name))
    only_act = sorted(set(act_by_name) - set(exp_by_name))
    if only_exp:
        problems.append(f"文件里缺少这些用例：{', '.join(only_exp)}")
    if only_act:
        problems.append(f"文件里多出这些用例：{', '.join(only_act)}")

    for name in sorted(set(exp_by_name) & set(act_by_name)):
        e = exp_by_name[name]
        a = act_by_name[name]
        for key in ("method_id", "req_id", "type", "flags", "payload_hex", "frame_hex"):
            if e.get(key) != a.get(key):
                problems.append(f"用例 {name} 的 {key} 不一致：期望 {e.get(key)}，实际 {a.get(key)}")

    return problems


def main() -> None:
    ap = argparse.ArgumentParser(description="生成 / 校验跨语言测试向量")
    ap.add_argument(
        "--check",
        action="store_true",
        help="只校验 tests/vectors.json 是否与当前生成器一致，不写文件",
    )
    args = ap.parse_args()

    vectors = make_vectors()

    if args.check:
        if not os.path.isfile(VECTORS_PATH):
            print(f"[FAIL] 向量文件不存在：{VECTORS_PATH}", file=sys.stderr)
            sys.exit(1)
        with open(VECTORS_PATH, "r", encoding="utf-8") as f:
            actual = json.load(f)
        problems = diff_vectors(vectors, actual)
        if problems:
            print(f"[FAIL] tests/vectors.json 与生成器不一致（{len(problems)} 处）：", file=sys.stderr)
            for p in problems:
                print(f"       {p}", file=sys.stderr)
            print("       修复：python tests/gen_vectors.py", file=sys.stderr)
            sys.exit(1)
        print(f"[ ok ] tests/vectors.json 与生成器一致（{len(vectors['cases'])} 条向量）")
        return

    with open(VECTORS_PATH, "w", encoding="utf-8") as f:
        json.dump(vectors, f, ensure_ascii=False, indent=2)
    print(f"已生成 {len(vectors['cases'])} 条测试向量 → {VECTORS_PATH}")


if __name__ == "__main__":
    main()
