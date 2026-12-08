"""
打开串口后复位 ESP32-C5，再抓 N 秒串口输出（用于抓 boot 阶段的 WiFi/IP 日志）。

用法：
    python reset_capture.py <PORT> <OUT> [SECONDS]
"""

import sys
import time

import serial


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else "COM6"
    out = sys.argv[2] if len(sys.argv) > 2 else "capture.txt"
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 40.0

    ser = serial.Serial(port, 115200, timeout=0.2)
    try:
        ser.reset_input_buffer()
    except Exception:
        pass

    # ESP32 复位序列：RTS 拉低 EN，释放后芯片重启
    ser.dtr = False
    ser.rts = True
    time.sleep(0.15)
    ser.rts = False
    time.sleep(0.2)

    chunks = []
    t0 = time.time()
    while time.time() - t0 < seconds:
        try:
            data = ser.read(4096)
        except Exception as exc:
            sys.stderr.write("read error: %s\n" % exc)
            time.sleep(0.5)
            continue
        if data:
            chunks.append(data)
            sys.stdout.write(data.decode("utf-8", "replace"))
            sys.stdout.flush()
        else:
            time.sleep(0.02)

    total = sum(len(c) for c in chunks)
    with open(out, "wb") as f:
        f.write(b"".join(chunks))
    sys.stderr.write("captured %d bytes -> %s\n" % (total, out))


if __name__ == "__main__":
    main()
