# minirpc @ ESP32-S3 —— 真双核板内 RPC 实测

在**真正的双核**（client 钉 core0、server 钉 core1）上验证 minirpc 的板内 RPC，
并回答两个问题：

- **Q1** 真双核并行相比 C5 单核模拟，快多少？
- **Q2** 跨核共享内存的 **cache 一致性** 在 LAYOUT 直投下会不会出问题？

结论速览（详见 `results/2026-12-12-s3-summary.txt`）：

| 结论 | 内容 |
|---|---|
| 双核 RPC 可用 | 两阶段各 1400 次请求，内容级校验 0 失败 |
| cache 同步是否必需 | **本场景下冗余** —— S3 两核共享 L2 且有 snooping，硬件自动保持一致 |
| cache 同步代价 | 约 5~6 µs/往返（占 RTT 5%~6%） |
| 真双核 vs 单核模拟 | **S3 反而慢约一倍**（108 µs vs 63 µs @ WIRE） |

---

## 一、硬件与工程

- 板卡：ESP32-S3 rev v0.2（Xtensa 双核 @ 240 MHz），N4R2（4MB Flash + 2MB PSRAM）
- MAC：`e0:72:a1:e7:9b:58`，USB-Serial/JTAG（VID `303A:1001`）
- 板卡定义：`boards/minirpc_s3_n4r2.json`
  （官方 `esp32-s3-devkitc-1` 定义的是 8MB Flash，用错分区表会导致
  "SHA-256 comparison failed" + 启动即看门狗重启）

## 二、实验设计

### 两阶段

| 阶段 | 布局哈希 | 编码路径 | 验证内容 |
|---|---|---|---|
| A（WIRE） | 故意不一致（`0xDEADBEEF`） | protobuf 线格式 | 协商能否自动降级 |
| B（LAYOUT） | 一致（`0xC80CCC3A`） | 结构体内存镜像直投 | 直投路径数据是否正确 |

每阶段 7 个方法 × 200 次 = 1400 次 RPC。

### 四个对照 env

| env | 缓冲数 | cache 同步 | 用途 |
|---|---|---|---|
| `esp32-s3-dual` | 2 | 开 | 主配置 |
| `esp32-s3-dual-nocache` | 2 | 关 | 量化同步代价 |
| `esp32-s3-single-cache` | 1 | 开 | 单缓冲 + 正确做法 |
| `esp32-s3-single-nocache` | 1 | 关 | **决定性对照**（见下） |

单缓冲的设计意图：双缓冲轮转下读核每次读**新地址**，L1 必然 miss，
共享的 L2 会把写核的新值带回来 —— 于是即便不做显式同步也「看起来正确」。
单缓冲让读核每次读**同一地址**，才能真正逼出 L1 里的脏副本。

### 校验口径（三层，缺一不可）

1. 响应到达且 `req_id` 配对成功 —— 框架 `on_response` 回调计数
2. 载荷长度符合返回结构体大小 —— LAYOUT 路径要求严格相等
3. **载荷内容逐字节相等** —— `on_response` 回调内 `memcmp(收到, 期望)`

第 3 层是核心：跨核 cache 脏数据场景下，**长度和 req_id 往往照样是对的**，
只有字段内容会露马脚。

> 校验器有效性自测：把 `getInfo` 的期望 `temp` 从 42.5 改成 43.5 后重跑，
> 精确报出「内容比对失败 200 次」= getInfo 的全部迭代数。

---

## 三、复现步骤

### 编译

```bash
pio run -e esp32-s3-dual
```

### 烧录

```bash
python scripts/flash.py --ser E072A1E79B58 --baud 921600 --after watchdog_reset \
  "--file=0x0=.pio/build/esp32-s3-dual/bootloader.bin" \
  "--file=0x8000=.pio/build/esp32-s3-dual/partitions.bin" \
  "--file=0x10000=.pio/build/esp32-s3-dual/firmware.bin"
```

★ **必须 `--after watchdog_reset`**：`hard_reset` 走 USB 域复位，
会把芯片重新拉进 bootloader（ROM 横幅 `boot:0x23 (DOWNLOAD)`），固件永远起不来。
`watchdog_reset` 走芯片内部 WDT 复位，ROM 横幅变成 `boot:0x28 (SPI_FAST_FLASH_BOOT)`。

### 采集日志

```bash
python scripts/capture.py --ser E072A1E79B58 --secs 90
```

★ **必须 `dsrdtr=True` + DTR/RTS 保持低**：pyserial 默认 `_dtr_state=True`，
一打开串口就把 DTR 拉高；在 USB-Serial/JTAG 上 **DTR 高 = IO0 低 = 芯片被打进下载模式**
（ROM 横幅 `rst:0x15 (USB_UART_CHIP_RESET), boot:0x23 (DOWNLOAD)`）。

★ **端口号会漂移**（COM11/12/13），必须按 SER 动态定位，别写死 COM 号。

---

## 四、踩过的坑（全部已修复，代码里有注释）

### 跨核 cache 相关

1. **`len` 字段跨越 cache line 边界**
   槽位 `buf[256]` 正好占满 4 条 64B line，`len` 落在**下一条 line**（offset 256）。
   只 writeback `s->buf` 的话 `len` 永远留在写侧 L1 里，读侧 invalidate 不到，
   读到 `len=0` 的旧值 → 帧长下溢 → 服务端不响应 → 客户端永久阻塞。
   *修复*：写侧 writeback 整个槽位，读侧 invalidate 整个槽位。

2. **元数据字段被两个核共写同一条 cache line**
   最初 `head/tail/pending` 挤在一条 line。第一次修法是「按方向拆成 `meta[2]`」，
   但这只解决了**方向之间**的伪共享 —— 同一方向内
   「写侧写 `head`/`pending++`」与「读侧写 `pending--`/`tail++`」仍在抢同一条 line，
   读侧的 writeback 会把写侧刚提交的 `head` 覆盖成旧值 → 写指针回退 → 死锁。
   *修复（最终方案）*：改成**单调序号**协议 ——
   `wmeta[dir].seq`（只有写侧改）/ `rmeta[dir].seq`（只有读侧改），
   读侧判断有无帧 = `rseq != wseq`，彻底不需要 `pending` 计数。

3. **读序号不能在「取帧时」推进**
   视图 `out->frame` 指向槽位内部，框架还要用它做 dispatch。
   若取帧时就推进 `rseq`，写侧会认为槽位已空闲，在 dispatch 期间覆盖它
   → 服务端读到半新半旧的帧。
   *修复*：推进放在 `on_view_consumed()` 回调里（dispatch 完之后）。

4. **`rmeta` 必须 writeback**
   `rmeta` 由读侧独占写，但**必须 writeback** —— 写侧读它判断缓冲是否满，
   而它只会 invalidate 自己的 L1 副本，拉不到另一个核 L1 里尚未落 SRAM 的新值。
   不 writeback → 误判缓冲已满 → 死锁。

### 非 cache 相关

5. **队列深度 1 + `xQueueSend(..., 0)`** → 信号被丢弃 → 客户端永久阻塞。
   *修复*：两侧信号发送改用 `pdMS_TO_TICKS(1000)`。

6. **握手遗留的 hello 帧**排在真请求前面 → 服务端消费到旧帧 → 响应发不出去。
   *修复*：`shm_pump()` 返回是否取到帧，服务端/客户端都改成「排空」循环；
   握手后再立即排空两侧残留帧。

7. **校验判据本身有坑**
   - 用链路全局状态 `last_rx_payload_len` 校验：排空循环里会被后面的帧覆盖；
   - 用「payload 长度 > 0」当合法性判据：protobuf 会省略默认值字段，
     `result.code=0` 时响应 payload 合法地长度为 0 ——
     三个方法（`scanStart` / `setSpeed` / `calibrate`）全部误判为失败。

---

## 五、结果文件

```
results/
├── 2026-12-12-s3-summary.txt              汇总报告（含全部结论与对照表）
├── 2026-12-12-s3-dualcore-cache-sync.txt  双缓冲 + cache 同步开
├── 2026-12-12-s3-dualcore-nocache.txt     双缓冲 + cache 同步关
├── 2026-12-12-s3-singlebuf-cache-sync.txt 单缓冲 + cache 同步开
└── 2026-12-12-s3-singlebuf-nocache.txt    单缓冲 + cache 同步关
```

---

## 六、结论的适用边界

「cache 同步冗余」这个结论**不能外推**：

- ✅ 成立前提：两个核在**同一个 SoC 内、共享同一个 L2**，且数据在内部 SRAM；
- ❌ 不适用：核间通过 NoC / PCIe / DMA 搬运，或数据落在 **PSRAM / 外部 flash** ——
  这些场景 snooping 不覆盖，显式 msync 变成必需；
- ❌ 不适用：单核芯片（C5/C6）—— 本来就只有一个 L1，两个任务共享，不存在此问题。

显式 msync 的另一层价值是**不依赖硬件行为的可移植性** ——
换平台时只要保留这段代码，就不用重新踩坑。
