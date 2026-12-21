"""
S3 串口日志采集：先连口 -> 全程抓取。

为什么需要这个脚本
------------------
ESP32-S3 的 USB-Serial/JTAG 主机口如果不先打开，固件缓存的日志
在连上的瞬间会被一次性倒出，很容易错过；而如果等固件跑完再连，
就什么都收不到（实测踩过：0 字节）。

所以这里的顺序是：
    1. 打开串口（阻塞等待设备出现）
    2. 立刻开始抓取，覆盖整个启动 + 测试过程

★ 关于 DTR/RTS（实测踩过，最容易坑人的一点）★
----------------------------------------------
pyserial 默认 _dtr_state=True，一打开串口就会把 DTR 拉高。
在 USB-Serial/JTAG 上 **DTR 高 = IO0 低 = 芯片被直接打进下载模式**，
ROM 横幅会显示：
    rst:0x15 (USB_UART_CHIP_RESET), boot:0x23 (DOWNLOAD(USB/UART0))
固件根本起不来。

正确打开方式：dsrdtr=True + setDTR(False) + setRTS(False)。
另外，本板是 USB-Serial/JTAG，**没有独立的复位线**，
DTR/RTS 序列无法可靠触发硬复位（实测无效），所以默认不复位，
而是靠「板子刚烧完 / 刚复位时就在采集」的时序拿到完整日志。

用法
----
    python scripts/capture.py --ser E072A1E79B58 --vid 303A:1001 --secs 60 -o log.txt
"""

import argparse
import os
import subprocess
import sys
import time

import serial
import serial.tools.list_ports as lp


def ser_of(p):
    h = (p.hwid or "").upper()
    i = h.find("SER=")
    if i < 0:
        return ""
    return h[i + 4:].split(" ")[0].replace(":", "").replace("-", "")


def vid_of(p):
    h = (p.hwid or "").upper()
    i = h.find("VID:PID=")
    if i < 0:
        return ""
    return h[i + 8:].split(" ")[0].replace(":", "")


def find_port(ser, vid=None, timeout=20.0):
    """按 SER(+VID) 找端口；S3 复位后端口号会漂移，所以要轮询。"""
    target = ser.upper().replace(":", "").replace("-", "")
    want_vid = vid.upper().replace(":", "") if vid else None
    t0 = time.time()
    while time.time() - t0 < timeout:
        for p in lp.comports():
            if ser_of(p) != target:
                continue
            if want_vid and vid_of(p) != want_vid:
                continue
            return p.device
        time.sleep(0.4)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ser", required=True, help="板子 SER 号，如 E072A1E79B58")
    ap.add_argument("--vid", default="303A:1001",
                    help="303A:1001=USB-Serial/JTAG（烧写+日志），"
                         "303A:1002=原生 USB CDC；none=不限")
    ap.add_argument("--secs", type=float, default=60.0, help="抓取时长（秒）")
    ap.add_argument("--no-reset", action="store_true", help="不复位，直接抓（默认行为）")
    ap.add_argument("-o", "--out", default=None, help="输出文件")
    args = ap.parse_args()

    vid = None if args.vid.lower() == "none" else args.vid

    port = find_port(args.ser, vid)
    if not port:
        print(f"[capture] 找不到 SER={args.ser} VID={args.vid} 的端口")
        return 1
    print(f"[capture] 端口 {port} 已打开")

    # ★ 必须 dsrdtr=True 且 DTR/RTS 保持低，否则会把芯片打进下载模式
    s = serial.Serial(port, 115200, timeout=0.2, dsrdtr=True)
    s.setDTR(False)
    s.setRTS(False)
    # 清空可能存在的旧数据
    try:
        s.reset_input_buffer()
    except Exception:
        pass

    if not args.no_reset:
        # 本板是 USB-Serial/JTAG，没有独立复位线，DTR/RTS 序列不可靠。
        # 这里只做一次「低电平保持」，不发上升沿，避免误触发下载模式。
        try:
            s.setDTR(False)
            s.setRTS(False)
            print("[capture] DTR/RTS 保持低（不触发下载模式）")
        except Exception as exc:
            print(f"[capture] 复位失败（忽略）：{exc}")

    t0 = time.time()
    buf = b""
    while time.time() - t0 < args.secs:
        try:
            d = s.read(8192)
            if d:
                buf += d
                sys.stdout.write(d.decode("utf-8", "replace"))
                sys.stdout.flush()
        except Exception:
            pass
    s.close()

    print(f"\n[capture] 共 {len(buf)} 字节")
    if args.out:
        with open(args.out, "wb") as f:
            f.write(buf)
        print(f"[capture] 已保存 {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
