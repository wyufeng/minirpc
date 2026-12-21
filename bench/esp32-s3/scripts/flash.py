#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
按 USB SER 号锁定目标板烧写（绕开端口号漂移）

问题
----
ESP32-S3 同时暴露两个 USB 口：
  - USB-Serial/JTAG（VID 303A:1001）→ esptool 烧写用
  - 原生 USB CDC（VID 303A:1002）→ 固件日志用

而且 **USB-Serial/JTAG 口在芯片每次复位后都会重新枚举**，
Windows 会给它分配新的 COM 号。实测同一块板在 COM11 / COM12 / COM13
之间来回跳，`pio run -t upload --upload-port COM11` 有很大概率报
"port is busy or doesn't exist"。

解法
----
不用 COM 号，用 **USB SER 号**认板：先枚举串口，找到 SER 匹配的端口，
立刻用它烧写。烧写完成后板子复位、端口消失是正常现象。

三个已踩过的坑（都在下面代码里处理）
------------------------------------
1. **不能压缩写入**。`-z` 会让 ROM 启动时校验 SHA-256 失败
   （"SHA-256 comparison failed"），表现为固件反复看门狗重启。
   所以这里固定用 `--no-compress`。
2. **必须按 VID 过滤**。同一块板两个口的 SER 号相同，只按 SER 找会
   拿到日志口（VID 1002），esptool 烧不了。
3. **不能假设 RTS/DTR 一定能复位**。一旦固件用 TinyUSB 接管了 USB
   （原生 CDC 模式），DTR/RTS 就不再连到 EN/IO0，esptool 的自动复位
   完全失效，表现为「端口在，但连不上」。这种情况只能物理复位。

4. **收尾复位必须用 watchdog_reset，不能用 hard_reset**（实测）。
   本板是原生 USB-Serial/JTAG：`--after hard_reset` 走的是 USB 域复位，
   会把芯片重新拉进 bootloader（ROM 横幅显示 boot:0x23 (DOWNLOAD)），
   固件永远起不来。
   `--after watchdog_reset` 走芯片内部 WDT 复位（不经 USB 域），
   ROM 横幅变成 boot:0x28 (SPI_FAST_FLASH_BOOT)，固件正常启动。
   参考：esptool 的 targets/esp32s3.py 里 hard_reset() 特意清
   RTC_CNTL_FORCE_DOWNLOAD_BOOT_MASK，就是为了避开这个坑
   （上游 issue: espressif/arduino-esp32#6762）。

5. **esptool 路径**：PlatformIO 9.x 里包名是 `tool-esptool`
   （提供 esptool.exe），不是旧版的 `tool-esptoolpy`。

用法
----
    python scripts/flash.py --ser E072A1E79B58 firmware.bin

    # 多个文件 + 各自地址（烧分区表必须指定 0x8000）
    python scripts/flash.py --ser E072A1E79B58 \
        "--file=0x0=firmware.bin" "--file=0x8000=partitions.bin"
"""

import argparse
import glob
import os
import subprocess
import sys
import time

import serial
import serial.tools.list_ports as lp

# ★ Windows 控制台默认编码不是 UTF-8，中文提示会变成乱码。
#   显式把 stdout/stderr 换成 UTF-8，并让 Python 优先用 UTF-8 写控制台。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass


def _find_esptool():
    """
    定位 esptool 可执行文件。

    PlatformIO 9.x 的包名是 tool-esptool（旧版是 tool-esptoolpy），
    里面提供 esptool.exe / esptool.py 两种形态。
    """
    base = os.path.expanduser("~/.platformio/packages")
    cands = []
    for pkg in ("tool-esptool", "tool-esptoolpy"):
        d = os.path.join(base, pkg)
        cands.extend(glob.glob(os.path.join(d, "esptool.exe")))
        cands.extend(glob.glob(os.path.join(d, "esptool.py")))
    return cands[0] if cands else None


def ser_of(p):
    """从 hwid 提取 SER 编号（去掉分隔符）。hwid 形如
    'USB VID:PID=303A:1001 SER=E0:72:A1:E7:9B:58'"""
    hwid = (p.hwid or "").upper()
    idx = hwid.find("SER=")
    if idx < 0:
        return ""
    return hwid[idx + 4:].split(" ")[0].replace(":", "").replace("-", "")


def vid_of(p):
    """从 hwid 提取 VID:PID，只取 VID 部分。"""
    hwid = (p.hwid or "").upper()
    idx = hwid.find("VID:PID=")
    if idx < 0:
        return ""
    return hwid[idx + 8:].split(" ")[0].replace(":", "")


def find_port(ser, hint=None, want_vid="303A:1001", timeout=15.0):
    """
    按 SER 号（+ VID）找端口。S3 复位后端口号会漂移，所以要轮询等待。
    """
    target = ser.upper().replace(":", "").replace("-", "").replace(" ", "")
    want = want_vid.upper().replace(":", "").replace("-", "") if want_vid else None

    t0 = time.time()
    while time.time() - t0 < timeout:
        ports = list(lp.comports())
        if hint:
            for p in ports:
                if p.device.upper() == hint.upper():
                    return p.device
        for p in ports:
            if ser_of(p) != target:
                continue
            if want and vid_of(p) != want:
                continue
            return p.device
        time.sleep(0.4)
    return None


def hard_reset(port):
    """
    手动 DTR/RTS 复位序列，把芯片送进下载模式。

    经典 ESP32 序列：
        GPIO0(=DTR) 拉低 + EN(=RTS) 拉低  -> 保持
        释放 RTS(EN=1) 让芯片复位          -> 保持 GPIO0 低
        释放 DTR(GPIO0=1)                  -> 进入下载模式

    注意：只有 USB 栈还由 ROM 掌控时这条线才有效。
    若固件用 TinyUSB 接管了 USB（原生 CDC 模式），DTR/RTS 不再连到
    EN/IO0，这个序列无效，必须物理复位。

    ★ 打开串口时必须 dsrdtr=True + DTR/RTS 先拉低（见下）。
      pyserial 默认 _dtr_state=True，一打开就把 DTR 拉高；
      在 USB-Serial/JTAG 上 DTR 高 = IO0 低 = 芯片被直接打进下载模式，
      这会干扰 esptool 后续的握手（表现为 "No serial data received"）。
    """
    try:
        s = serial.Serial(port, 115200, timeout=0.1, dsrdtr=True)
        s.setDTR(False)
        s.setRTS(False)
        time.sleep(0.15)
        s.setRTS(True)          # EN=1 -> 复位
        time.sleep(0.10)
        s.setDTR(False)
        s.setRTS(False)
        time.sleep(0.05)
        s.close()
        return True
    except Exception:
        return False


def main():
    ap = argparse.ArgumentParser(description="按 USB SER 号锁定烧写")
    ap.add_argument("firmware", nargs="?", default=None,
                    help="要烧写的 .bin 路径（不指定 --file 时烧到 0x0）")
    ap.add_argument("--ser", required=True, help="目标板 USB SER 号（不含分号）")
    ap.add_argument("--port-hint", default=None, help="优先尝试的 COM 号")
    ap.add_argument("--baud", default="460800", help="烧写波特率")
    ap.add_argument("--attempts", type=int, default=6, help="重试次数")
    ap.add_argument("--vid", default="303A:1001",
                    help="目标 USB VID（1001=USB-Serial/JTAG 烧写口，1002=原生 CDC 日志口）；"
                         "传 none 表示不限")
    ap.add_argument("--no-reset-seq", action="store_true",
                    help="跳过烧写前的手动 DTR/RTS 复位序列")
    ap.add_argument("--after", default="watchdog_reset",
                    choices=["watchdog_reset", "hard_reset", "no_reset"],
                    help="烧写后的复位方式（默认 watchdog_reset）。"
                         "★ 本板必须用 watchdog_reset：hard_reset 走 USB 域复位，"
                         "会把芯片拉回 bootloader，固件起不来。")
    ap.add_argument("--file", action="append", default=[], metavar="ADDR=PATH",
                    help="要烧的文件，格式 起始地址=路径（可重复）。"
                         "注意地址以 0x 开头，命令行上要用 --file=ADDR=PATH 的写法，"
                         "否则会被 argparse 当成选项解析。")
    args = ap.parse_args()
    if args.vid.lower() == "none":
        args.vid = None

    # 组装 (地址, 文件) 列表
    entries = []
    if args.file:
        for spec in args.file:
            if "=" not in spec:
                print(f"[flash] --file 格式应为 ADDR=PATH，收到：{spec}")
                return 1
            addr, path = spec.split("=", 1)
            entries.append((addr.strip(), os.path.abspath(path.strip())))
    else:
        if not args.firmware:
            print("[flash] 需要指定 firmware 或至少一个 --file")
            return 1
        entries.append(("0x0", os.path.abspath(args.firmware)))

    for addr, path in entries:
        if not os.path.isfile(path):
            print(f"[flash] 找不到文件：{path}")
            return 1

    py = sys.executable
    esptool = _find_esptool()
    if esptool is None:
        print("[flash] 找不到 esptool（~/.platformio/packages/tool-esptool/esptool.exe）")
        return 1

    for attempt in range(1, args.attempts + 1):
        port = find_port(args.ser, args.port_hint, args.vid)
        if port is None:
            print(f"[flash] 第 {attempt} 次：没找到 SER={args.ser} VID={args.vid} "
                  f"的端口，等板子枚举 ...")
        else:
            print(f"[flash] 第 {attempt} 次：使用端口 {port} 烧写 "
                  f"{len(entries)} 个文件 ...")
            if not args.no_reset_seq:
                hard_reset(port)
                time.sleep(0.6)

            cmd = []
            if esptool.endswith(".exe"):
                # esptool.exe 是编译好的可执行文件，直接跑，不要塞给 python
                cmd.append(esptool)
            else:
                cmd.extend([py, esptool])
            cmd.extend([
                "--port", port,
                "--baud", args.baud,
                "--before", "default-reset",
                "--after", args.after.replace("_", "-"),
                # 不能用 -z：ROM 启动时会校验 SHA-256，压缩镜像会导致
                # "SHA-256 comparison failed" + 反复看门狗重启
                "write-flash", "--no-compress",
            ])
            for addr, path in entries:
                cmd.extend([addr, path])
            try:
                proc = subprocess.run(cmd, capture_output=True, text=True,
                                      encoding="utf-8", errors="replace")
                out = (proc.stdout or "") + (proc.stderr or "")
                sys.stdout.write(out)
                sys.stdout.flush()
                # ★ 判定「写入成功」不能只看返回码。
                #   watchdog_reset 之后芯片立刻复位、USB 端口重新枚举，
                #   esptool 想重开串口就会报 PermissionError 并返回 1 ——
                #   但此时数据**已经写完并校验通过**了。
                #   真正的成功标志是 "Hash of data verified"。
                if "Hash of data verified" in out:
                    print("[flash] 烧写成功（哈希校验通过）")
                    return 0
                print(f"[flash] 烧写失败（返回码 {proc.returncode}）")
            except Exception as exc:  # noqa: BLE001
                print(f"[flash] 烧写异常：{exc}")

        # 端口在复位后会消失，等它重新枚举
        time.sleep(2.0)

    print("[flash] 全部尝试失败")
    print("[flash] 提示：若板子跑的是原生 USB CDC 固件，USB 栈会被 TinyUSB 接管，")
    print("        DTR/RTS 不再连到 EN/IO0，需要**物理复位**（拔插 USB 或按 RESET）")
    print("[flash]       另：本板收尾复位必须用 --after watchdog_reset，")
    print("        hard_reset 会把芯片留在 bootloader 里。")
    return 1


if __name__ == "__main__":
    sys.exit(main())
