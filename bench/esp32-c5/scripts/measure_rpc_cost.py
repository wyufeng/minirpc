#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
measure_rpc_cost.py — 精确切分「minirpc 框架本身」在最终固件里占用的 Flash / RAM。

问题
----
PlatformIO 报的 RAM/Flash 百分比是「整个固件」的（WiFi + lwIP + Arduino + FreeRTOS + RPC），
对评估「单独 RPC 框架占多少」没有意义。

做法（Flash 与 RAM 用两套可靠来源，因为它们各自的坑不一样）
----
Flash —— 用 ELF 符号归因：
  1. 对每个 minirpc 目标文件跑 `nm -t`，拿到「该文件定义了哪些符号」
  2. 对最终 firmware.elf 跑 `nm -S`，拿到「哪些符号真正存活（过了 --gc-sections）、各多大」
  3. 以 (符号名, 符号类型) 为键做交集，把存活符号的大小记回它所属的源文件
  text/rodata 符号有真实 size，可靠。

RAM —— 用链接器 map 的段条目：
  nm 对 bss 符号报的 size 是「到下一个符号的偏移」，会虚高（实测 g_pool 被报成
  8728 B，实际只有 2272 B），所以 RAM 必须直接读 map 里的 .bss.<name> / .data.<name>
  条目——那是链接器给的精确段大小。

用法
----
    python measure_rpc_cost.py <build_dir>
    python measure_rpc_cost.py .pio/build/esp32-c5-tcpsrv
"""
import os
import re
import subprocess
import sys
from collections import defaultdict

# 目标文件所在目录 → 类别
CATEGORY_RULES = [
    ("mrpc_src0", "minirpc 框架核心"),
    ("mrpc_src1", "生成的 stub（业务方法表）"),
    ("mrpc_src2", "nanopb 生成代码（消息结构）"),
    ("mrpc_src3", "nanopb 运行时"),
    ("mrpc_bench", "bench 基准代码（不属框架）"),
]


def classify(path):
    p = path.replace("\\", "/")
    for key, label in CATEGORY_RULES:
        if f"/{key}/" in p:
            return label
    return None


def find_tool(name):
    base = os.path.expanduser("~/.platformio/packages/toolchain-riscv32-esp/bin")
    for cand in (name + ".exe", name):
        p = os.path.join(base, cand)
        if os.path.exists(p):
            return p
    from shutil import which
    return which(name)


def elf_live_symbols(elf, nm):
    """最终 ELF 里存活的 (符号名, 类型) → 字节数。类型 t/r/d/b。"""
    r = subprocess.run([nm, "-S", "-t", "d", elf], capture_output=True, text=True)
    out = {}
    for line in r.stdout.splitlines():
        q = line.split()
        if len(q) < 4:
            continue
        t = q[2].lower()
        if t not in ("t", "r", "d", "b"):
            continue
        try:
            v = int(q[1], 16)
        except ValueError:
            continue
        if v:
            out[(q[3], t)] = v
    return out


def obj_symbol_names(obj, nm):
    """目标文件定义的 (符号名, 类型) 集合（不带大小）。"""
    r = subprocess.run([nm, "-t", "d", obj], capture_output=True, text=True)
    out = set()
    for line in r.stdout.splitlines():
        q = line.split()
        if len(q) >= 3 and q[1].lower() in ("t", "r", "d", "b"):
            out.add((q[2], q[1].lower()))
    return out


def map_ram_by_object(map_path):
    """从 map 的 .bss.<name> / .data.<name> 条目取每个输入对象的 RAM 占用。

    map 行格式：
        .bss.g_pool    0x40816fc0      0x8e0 .pio/build/.../minirpc_async.o
    """
    pat = re.compile(
        r"^\s*\.(bss|data)\.(\S+)\s+0x[0-9a-fA-F]+\s+0x([0-9a-fA-F]+)\s+(\S+\.o)\s*$")
    out = defaultdict(int)
    if not os.path.exists(map_path):
        return out
    with open(map_path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = pat.match(line)
            if m:
                out[(m.group(4), m.group(1))] += int(m.group(3), 16)
    return out


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    build_dir = os.path.abspath(sys.argv[1])
    elf = os.path.join(build_dir, "firmware.elf")
    map_path = os.path.join(build_dir, "firmware.map")
    if not os.path.exists(elf):
        print(f"[ERROR] 找不到 {elf}")
        return 2

    nm = find_tool("riscv32-esp-elf-nm")
    if not nm:
        print("[ERROR] 找不到 riscv32-esp-elf-nm")
        return 3

    live = elf_live_symbols(elf, nm)
    ram_map = map_ram_by_object(map_path)

    objs = []
    for root, _d, files in os.walk(build_dir):
        for fn in files:
            if fn.endswith(".o"):
                full = os.path.join(root, fn)
                cat = classify(full)
                if cat:
                    objs.append((full, cat))
    objs.sort()

    claimed = set()
    detail = defaultdict(lambda: defaultdict(int))
    for full, cat in objs:
        base = os.path.basename(full)
        # Flash：ELF 符号归因
        for (name, t) in obj_symbol_names(full, nm):
            key = (name, t)
            if key in live and key not in claimed:
                claimed.add(key)
                if t in ("t", "r"):
                    detail[cat][base + "|flash"] += live[key]
        # RAM：map 段条目（按对象路径匹配）
        for (objpath, sec), sz in ram_map.items():
            if os.path.basename(objpath) == base and \
               objpath.replace("\\", "/").endswith(
                   os.path.relpath(full, build_dir).replace("\\", "/")):
                detail[cat][base + "|ram"] += sz

    # 汇总
    cats = sorted({c for _, c in objs})
    print("=" * 78)
    print("minirpc 框架在最终固件中的实际占用（链接后 + GC-sections 后）")
    print(f"build dir : {build_dir}")
    print("=" * 78)

    per_cat = {}
    for cat in cats:
        fl = sum(v for k, v in detail[cat].items() if k.endswith("|flash"))
        ra = sum(v for k, v in detail[cat].items() if k.endswith("|ram"))
        per_cat[cat] = (fl, ra)
        if fl or ra:
            print(f"\n【{cat}】")
            print(f"  {'Flash (text+rodata)':<30} {fl:>7} B")
            print(f"  {'RAM (data+bss)':<30} {ra:>7} B")

    print("\n" + "-" * 78)
    print("按源文件明细")
    print("-" * 78)
    for cat in cats:
        if cat not in per_cat or not per_cat[cat]:
            continue
        print(f"\n  {cat}:")
        keys = sorted({k.split("|")[0] for k in detail[cat]})
        for obj in keys:
            fl = detail[cat].get(obj + "|flash", 0)
            ra = detail[cat].get(obj + "|ram", 0)
            if fl or ra:
                print(f"    {obj:<26} Flash {fl:>6} B   RAM {ra:>5} B")

    # 整个固件
    # ESP32（Xtensa/RISC-V ESP-IDF）的段名不是标准的 .text/.rodata，
    # 而是 .flash.text / .iram0.text / .flash.rodata / .dram0.data / .dram0.bss，
    # 所以要按前缀匹配，不能按精确名匹配。
    FLASH_SECS = (".flash.text", ".iram0.text", ".flash.rodata",
                   ".flash.init_array", ".flash.rodata_noload", ".eh_frame")
    RAM_SECS = (".dram0.data", ".dram0.bss", ".iram0.data", ".iram0.bss", ".noinit")
    total_flash = total_ram = 0
    sz_tool = find_tool("riscv32-esp-elf-size")
    if sz_tool:
        r = subprocess.run([sz_tool, "-A", elf], capture_output=True, text=True)
        for line in r.stdout.splitlines():
            p = line.split()
            if len(p) >= 2 and p[0].startswith("."):
                try:
                    v = int(p[1])
                except ValueError:
                    continue
                if p[0] in FLASH_SECS:
                    total_flash += v
                elif p[0] in RAM_SECS:
                    total_ram += v

    print("\n" + "=" * 78)
    print("汇总")
    print("=" * 78)
    order = ["minirpc 框架核心", "生成的 stub（业务方法表）",
             "nanopb 生成代码（消息结构）", "nanopb 运行时"]
    all_f = all_r = 0
    for cat in order:
        fl, ra = per_cat.get(cat, (0, 0))
        all_f += fl
        all_r += ra
        print(f"  {cat:<26} Flash {fl:>7} B    RAM {ra:>6} B")
    print(f"  {'-'*34}")
    print(f"  {'RPC 合计':<26} Flash {all_f:>7} B    RAM {all_r:>6} B")
    print()
    if total_flash:
        print(f"  整个固件：Flash {total_flash} B / RAM {total_ram} B")
        print(f"  → RPC 占固件 Flash 的 {100.0*all_f/total_flash:.1f}%，"
              f" RAM 的 {100.0*all_r/total_ram:.1f}%")
    return 0


if __name__ == "__main__":
    sys.exit(main())
