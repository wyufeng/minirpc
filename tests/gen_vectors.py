"""
生成跨语言一致性测试向量。

产出 tests/vectors.json，C 侧测试程序 tests/test_frame.c 读取同一份文件，
逐条比对 C 与 Python 生成的字节是否完全一致。

用法：python tests/gen_vectors.py
"""

from __future__ import annotations

import json
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "python"))

from minirpc.frame import FLAG_LAYOUT, MsgType, build_frame  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))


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

    # 握手帧：协商能力位与布局哈希
    add("handshake", 0, 0, MsgType.HANDSHAKE, bytes([0x01, 0x01, 0xAB, 0xCD, 0x12, 0x34]))

    return {"version": 1, "cases": cases}


def main() -> None:
    vectors = make_vectors()
    out_path = os.path.join(HERE, "vectors.json")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(vectors, f, ensure_ascii=False, indent=2)
    print(f"已生成 {len(vectors['cases'])} 条测试向量 → {out_path}")


if __name__ == "__main__":
    main()
