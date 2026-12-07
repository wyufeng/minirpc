"""
串口采集脚本：抓 ESP32-C5 实测输出。

用法：
    python capture.py <PORT> <OUT> [SECONDS]

说明：
    固件在 setup() 跑完一轮后，每 5 秒在 loop() 里重跑一轮，
    因此串口监视器什么时候接入都能抓到一份完整数据。
"""

import sys
import time

try:
    import serial
except ImportError:
    sys.stderr.write("需要 pyserial：pip install pyserial\n")
    sys.exit(1)


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else "COM6"
    out = sys.argv[2] if len(sys.argv) > 2 else "capture.txt"
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 25.0

    ser = serial.Serial(port, 115200, timeout=0.2)
    try:
        ser.reset_input_buffer()
    except Exception:
        pass

    chunks = []
    t0 = time.time()
    while time.time() - t0 < seconds:
        try:
            data = ser.read(4096)
        except Exception as exc:  # 端口被重枚举时忽略，等待重连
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
