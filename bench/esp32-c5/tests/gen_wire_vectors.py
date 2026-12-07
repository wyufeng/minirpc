#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成 WIRE 线格式黄金向量（Python protobuf 运行时 → bench/esp32-c5/tests/wire_vectors.json）

用途：验证 **C 侧 nanopb 与 Python 侧 protobuf 逐字节一致**。

做法：
  1. 本脚本用 Python 的 protobuf 运行时把一批规范化取值编码成线格式字节；
  2. bench/esp32-c5/tests/test_wire.c 读同一份 JSON，用 nanopb 解码后再重新编码，
     要求重新编码的结果与本脚本产出的字节**完全一致**。

  只要两端的字段号、字段类型、protobuf3 默认值省略规则有任何差异，
  重新编码的字节就会不同，测试立即失败。

运行：
    python bench/esp32-c5/tests/gen_wire_vectors.py
"""

from __future__ import annotations

import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

# 生成产物在 C5 工程内（gen/python/minirpc_gen/），框架本体在 python/
sys.path.insert(0, os.path.join(ROOT, "bench", "esp32-c5", "gen", "python"))

from minirpc_gen import minirpc_pb2 as pb  # noqa: E402


def build_cases():
    """(向量名, 消息实例) 列表。取值刻意覆盖边界情况。"""
    cases = []

    # ---- DeviceInfo ----
    m = pb.DeviceInfo(model=0x12345678, name="minirpc-dev", temp=36.5)
    cases.append(("DeviceInfo/normal", m))

    m = pb.DeviceInfo(model=0, name="", temp=0.0)
    cases.append(("DeviceInfo/all_default", m))

    # 名字刚好占满 max_size-1（nanopb 的 char[32] 含结尾 '\0'）
    m = pb.DeviceInfo(model=1, name="A" * 31, temp=-1.5)
    cases.append(("DeviceInfo/max_name", m))

    # ---- SetLedReq ----
    cases.append(("SetLedReq/normal", pb.SetLedReq(on=True, brightness=100)))
    cases.append(("SetLedReq/all_default", pb.SetLedReq()))

    # ---- IntResult ----
    cases.append(("IntResult/negative", pb.IntResult(code=-1)))
    cases.append(("IntResult/positive", pb.IntResult(code=2147483647)))
    cases.append(("IntResult/zero", pb.IntResult(code=0)))

    # ---- FloatValue ----
    cases.append(("FloatValue/positive", pb.FloatValue(value=3.5)))
    cases.append(("FloatValue/negative", pb.FloatValue(value=-0.125)))
    cases.append(("FloatValue/zero", pb.FloatValue(value=0.0)))

    # ---- ScanResult ----
    cases.append(("ScanResult/normal", pb.ScanResult(count=7, ssid_hash=0xABCDEF01)))
    cases.append(("ScanResult/all_default", pb.ScanResult()))

    # ---- StatusFrame ----
    cases.append(("StatusFrame/normal", pb.StatusFrame(seq=42, joint=[1.0, 2.0, 3.5, -4.25],
                                                       flags=0x8001)))
    cases.append(("StatusFrame/empty_joint", pb.StatusFrame(seq=1, joint=[], flags=0)))
    cases.append(("StatusFrame/max_joint",
                  pb.StatusFrame(seq=2, joint=[float(i) for i in range(8)], flags=0xFF)))

    return cases


def main() -> int:
    vectors = []
    for name, msg in build_cases():
        data = msg.SerializeToString()
        vectors.append({
            "name": name,
            "msg": type(msg).DESCRIPTOR.name,
            "hex": data.hex(),
            "len": len(data),
        })

    out = {
        "generator": "bench/esp32-c5/tests/gen_wire_vectors.py",
        "note": "Python protobuf 运行时产出的线格式黄金向量，"
                "供 bench/esp32-c5/tests/test_wire.c 用 nanopb 解码+重编码逐字节复核",
        "vectors": vectors,
    }

    path = os.path.join(HERE, "wire_vectors.json")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(out, f, ensure_ascii=False, indent=2)
        f.write("\n")

    total = sum(v["len"] for v in vectors)
    print(f"[wire] 写出 {len(vectors)} 条向量 → {os.path.relpath(path, ROOT)}"
          f"（共 {total} 字节）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
