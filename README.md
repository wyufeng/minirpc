# minirpc

面向 **MCU 异构多核 / 裸机或 RTOS** 的轻量级 RPC 运行时。

minirpc 包含 **IDL → 多语言 stub 的生成链** 与 **RPC 运行时**两部分：
帧格式与编解码采用 protobuf 线格式（[nanopb](https://jpa.kapsi.fi/nanopb/)），
框架层负责方法分发、请求路由、转发、编码协商、并发执行与零拷贝直投。

- **语言**：C（固件侧）+ Python（上位机侧）
- **传输**：链路抽象定在「帧级」，串口 / TCP / 共享内存同构可插
- **编解码**：WIRE（protobuf 线格式，跨架构安全）/ LAYOUT（同 ABI 下 struct 内存镜像直投）
- **体积**：nanopb 运行时为静态分配，无堆、无动态内存

---

## 特性

| 能力 | 说明 |
|---|---|
| 帧格式统一 | 12 字节帧头 + CRC16（覆盖 magic + len），杜绝 magic 误命中导致的流错位 |
| 链路抽象 | 传输层只负责「收发整帧」，帧同步 / CRC / 槽位所有权下沉到各链路内部 |
| 双向 RPC | 同一端点可同时扮演客户端与服务端，req_id 空间端点内唯一 |
| 服务端推送 | 服务端可主动向客户端推送数据，方向位消歧，不触发对端本地实现 |
| 转发路由 | 主核可作为从核的转发代理，`mrpc_forward_table` 维护 client↔target 映射 |
| 编码协商 | 6 字节 HELLO 握手协商能力位与布局哈希，哈希不一致自动降级 WIRE 而非拒服务 |
| 零拷贝直投 | 同架构同 ABI 下，nanopb 生成的定长 POD 结构体可按内存布局直接投递，省一次序列化 |
| 原地解码 | `mrpc_dispatch_view` 直接在链路缓冲上 `pb_decode`，省一次 memcpy |
| 异步并行 | 可选 job 池（`MRPC_ENABLE_ASYNC`）：多 worker 后台执行慢方法，**净增 2272 B RAM / 2372 B Flash**，宏关时零占用 |
| 跨语言一致 | C(nanopb) 与 Python(protobuf) 的字节级一致性由测试向量强制保证 |
| 代码生成 | `.proto` 单一声明源，protoc + nanopb 插件 + 自研 descriptor 驱动生成器产出 C / Python stub |

---

## 目录结构

```
minirpc/
├── include/            # 公开头文件（minirpc.h / minirpc_frame.h / minirpc_link.h /
│                       #   minirpc_client.h / minirpc_osal.h / minirpc_err.h）
├── src/                # 运行时实现：核心分发、帧格式、链路、异步 job 池
├── ports/bsd_socket/   # BSD socket 移植层（TCP 链路：成帧 + 非阻塞发送）
├── ports/uart/         # UART 移植层（串口链路：字节由应用 push，发送走 tx 回调）
├── python/minirpc/     # Python 运行时（帧格式 + 客户端 + 服务端 + ServiceCodec 接口）
├── tests/              # 与 IDL 无关的框架测试（C / Python 帧格式与端点一致性）
├── bench/esp32-c5/     # ESP32-C5 实测工程（PlatformIO）+ 原始采集数据
│   ├── idl/                #   IDL 唯一来源（C 侧实测用的接口定义）
│   │   ├── minirpc.proto     #     消息与服务定义（protobuf 自定义 option 分配 method_id）
│   │   └── minirpc.options   #     nanopb 静态分配约束（max_size / max_count）
│   ├── gen/                #   生成产物（由 tools/gen.py 与 protoc 产出）
│   │   ├── mrpc_service.{h,c}   #     C 方法表与类型化适配层
│   │   └── python/minirpc_gen/  #     Python protobuf 绑定 + 类型打包函数 + Codec 适配器
│   ├── bench/              #   编解码基准核心（平台无关）
│   ├── tests/              #   依赖 IDL 的测试（核心运行时 / WIRE 一致性 / Python 端到端）
│   ├── src/                #   基准与双任务端到端主程序
│   ├── scripts/            #   代码生成与联调脚本（见下）
│   └── results/            #   实测原始采集数据
├── third_party/nanopb/ # vendored nanopb 0.4.9.3 运行时（含生成器）
├── tools/              # build.sh / compile.sh / gen.py
└── docs/               # 架构设计与实测报告
```

**框架与测试工程的分界**：仓库根目录的 `include/` `src/` `python/minirpc/` `tools/`
是框架本体，**不包含任何 IDL 痕迹**。IDL 与其一切派生产物（nanopb 绑定、C 方法表、
Python 类型函数）都随实测工程放在 `bench/esp32-c5/` 下。两侧通过
`minirpc.codec.ServiceCodec` 接口交互，框架不 import 生成代码，生成代码也不 import 框架。

---

## 快速开始

### 1. 准备工具链

生成代码需要 protoc 与 nanopb 生成器（已 vendored，但生成器本身需要 Python 环境）：

```bash
python -m venv tools/.venv-gen
tools/.venv-gen/Scripts/pip install protoc-wheel-0==25.3 nanopb==0.4.9.3 protobuf==5.29.3
```

> `nanopb` pip 包自带的 `nanopb_pb2.py` 是用 protobuf 5.x 生成的，与 protoc 25.3 不匹配，
> 需用 protoc 25.3 自行生成一份覆盖（覆盖 `nanopb_pb2.py` 即可，其余文件用 pip 版无碍）。

### 2. 构建与测试

```bash
bash tools/build.sh          # 代码生成 → 编译 → 跑全部测试
bash tools/build.sh --gen    # 只跑代码生成
```

脚本会优先用本机 gcc；没有则自动转 WSL 编译（路径自动转换）。

### 3. 定义接口

```proto
// bench/esp32-c5/idl/minirpc.proto
syntax = "proto3";
package minirpc;
import "google/protobuf/descriptor.proto";

extend google.protobuf.MethodOptions {
  uint32 mrpc_method_id = 50001;   // 显式分配，禁止依赖声明顺序
  bool   mrpc_remote    = 50002;
}

message DeviceInfo {
  uint32 model = 1;
  string name  = 2;      // 约束见 bench/esp32-c5/idl/minirpc.options
  float  temp  = 3;
}

service Device {
  rpc getInfo (Void) returns (DeviceInfo) {
    option (minirpc.mrpc_method_id) = 1;
  }
}
```

```ini
# bench/esp32-c5/idl/minirpc.options —— nanopb 静态分配约束的唯一权威来源
minirpc.DeviceInfo.name   max_size:32
```

### 4. 实现与调用

```c
/* C 侧：实现类型化函数，签名由生成器固定 */
int mrpc_impl_Device_getInfo(minirpc_DeviceInfo *result)
{
    result->model = 0x1234;
    strncpy(result->name, "servo-0", sizeof(result->name) - 1);
    result->temp = 36.5f;
    return 0;
}
```

```python
# Python 侧
from minirpc.client import RpcClient

client = RpcClient(link, codec)             # link 需实现 send_frame / recv_frame
info = client.call("Device.getInfo")         # 返回 protobuf 消息对象
client.call_oneway("Device.setLed", on=True, brightness=255)
```

---

## 编码模式

| 模式 | 适用条件 | 行为 |
|---|---|---|
| **WIRE** | 始终可用 | protobuf 线格式，跨架构安全 |
| **LAYOUT** | 同架构同 ABI 且布局哈希一致 | struct 内存镜像直投，省一次序列化 |

启用 LAYOUT 的合取条件：

```
use_layout = method->layout_capable
           && link->negotiated
           && (peer_caps & MRPC_CAP_LAYOUT)
           && peer_layout_hash == local_layout_hash
```

布局哈希（FNV-1a 32 位）的输入是「消息字段结构 + 静态分配上限」的规范化 token，
而非编译后的内存字节——padding 与编译器细节在跨架构下不可比。

---

## 运行时接口（移植方必读）

框架把端点的驱动拆成**两条互不依赖的路径**，移植方自己决定节奏：

```c
/* 数据路径：移植层取到一帧后调用 */
int  mrpc_endpoint_on_frame(mrpc_endpoint *ep, mrpc_forward_table *fwd,
                            const mrpc_frame_view *view);

/* 时间路径（推荐）：框架持有端点注册表，移植层只挂这一个调用 */
int  mrpc_tick_all(uint32_t now_ms);

/* 时间路径（底层单端点 API：测试/手动推进用，移植层通常不直接调） */
void mrpc_endpoint_tick(mrpc_endpoint *ep, uint32_t now_ms);

/* 端点生命周期：init 自动登记，deinit 摘表 */
void mrpc_endpoint_deinit(mrpc_endpoint *ep);
int  mrpc_endpoint_can_free(const mrpc_endpoint *ep);
```

| API | 做什么 | 不做什么 |
|---|---|---|
| `mrpc_endpoint_on_frame` | 分发这一帧 + **无条件**回调 `on_view_consumed`（SHM 链路靠它释放槽位） | 不刷新时钟、不扫在途表、不回收超时 |
| `mrpc_tick_all` | 对**所有已注册端点**逐个 `endpoint_tick`，返回推进的端点数 | 不取帧、不分发；移植层不需要知道端点数量 |
| `mrpc_endpoint_tick` | 单个端点 `set_time(now_ms)` → `async_scan` → `tx_flush` → `client_expire` | 不取帧、不分发 |
| `mrpc_endpoint_deinit` | 从注册表摘除 + 标记不活跃（下一轮 tick_all 不再看到） | 不阻塞等在途 tick（框架层无 yield 原语） |

链路 vtable 因此只剩三项：`send_frame` / `on_view_consumed` / `flush_tx`。
**收帧由移植层自己做**（成帧逻辑留在传输层），框架不参与。
**端点注册表由框架持有**——「系统里有几个端点」是框架知识，不进传输层。

### 编译期开关与旋钮

| 宏 | 默认 | 含义 |
|---|---:|---|
| `MRPC_ENABLE_ASYNC` | 0 | 异步 job 池是否编入 |
| `MRPC_ASYNC_TICK` | 0 | tick 是否做超时扫描。`0` = 空桩（API 仍在，移植方代码无需条件编译）；`1` = 完整实现 |
| `MRPC_MAX_ENDPOINTS` | 8 | 框架端点注册表容量（`mrpc_tick_all` 一次最多推进的端点数） |
| `MRPC_ASYNC_WORKERS` | 4 | 常驻 worker 数 M |
| `MRPC_ASYNC_MQ_DEPTH` | 8 | 全局队列深度 D |
| `MRPC_ASYNC_MAX_INFLIGHT` | 2 | 每端点在途配额 q |
| `MRPC_ASYNC_TX_DEPTH` | 2 | 每端点发送队列深度 |
| `MRPC_MAX_PENDING` | 16 | 单端点 req_id 在途表容量（服务端 pending 与客户端 inflight 共用） |
| `MRPC_MAX_STRUCT_SIZE` | 256 | 允许的最大消息结构体尺寸 |
| `MRPC_SCRATCH_BYTES` | 256 | 解码暂存区容量（须 ≥ `MRPC_MAX_STRUCT_SIZE`，编译期断言保证） |
| `MRPC_DEFAULT_ASYNC_TIMEOUT_MS` | 5000 | 异步 job 默认超时 |
| `MRPC_MAX_FRAME_SIZE` | 256 | 单帧上限（含 12 字节帧头） |
| `MRPC_FRAME_BUF_SIZE` | 2×`MRPC_MAX_FRAME_SIZE` | 帧解析器缓冲容量（须 ≥ 单帧上限） |

四组宏组合都必须能编译：

| `MRPC_ENABLE_ASYNC` | `MRPC_ASYNC_TICK` | 行为 |
|---:|---:|---|
| 0 | 0 | 纯同步，tick 空桩，移植方不挂 |
| 1 | 0 | 手动模式，用 `mrpc_async_step()` 推进 |
| 1 | 1 | 全自动，tick 挂到 timer / tick hook 上 |
| 0 | 1 | 只跑 `client_expire` + link flush，无 job 超时 |

> **移植注意**：端点时钟必须在**第一次分发之前**与真实时间对齐。
> 异步 flight 的 deadline = 提交时刻的 `ep->now_ms + timeout`；
> 若提交时时钟还是初值 0 而真实时钟是个大数，下一轮 tick 会把它判成「早就超时」。
> 典型写法是**先 tick、再收帧分发**。

### 帧解析器的缓冲容量（`MRPC_FRAME_BUF_SIZE`）

**单帧上限与缓冲容量是两个独立的量**，必须解耦配：

| 量 | 宏 | 决定什么 |
|---|---|---|
| 单帧上限 | `MRPC_MAX_FRAME_SIZE` | 线格式上单帧能有多大（payload 上限 = 它 − 12） |
| 缓冲容量 | `MRPC_FRAME_BUF_SIZE` | 一次能攒多少字节再组帧 |

缓冲容量必须能容纳「**单次读入量 + 一个满帧**」。单次读入量由调用方决定：
真实串口一次只读几十~几百字节，而 TCP / USB CDC 可能一次给整窗甚至多帧。

> ⚠️ 两者绑在一起时，解析器在「读入量 + 缓冲内剩余字节 > 缓冲容量」时会
> **丢弃最旧的字节**腾空间 —— 而最旧的字节往往正好是一整帧的**帧头**，
> 于是这帧被整帧作废，接收端只能重同步。
> 精确边界（单帧上限 256 时）：一次喂入 **257 字节必丢，256 字节刚好安全**。
> 这就是 issue #2 修掉的那个缺陷。

调大即可（编译期）：

```bash
# 单帧上限 1024、缓冲 64KB（够装下整个数据窗口）
pio run -DMRPC_MAX_FRAME_SIZE=1024 -DMRPC_FRAME_BUF_SIZE=65536
```

Python 侧对应 `FrameParser(max_frame_size=..., buffer_size=...)`
（`buffer_size` 省略时取 2 倍单帧上限）。

### C5 落地示例（每条连接一个收帧任务，全局一个 tick 任务）

`bench/esp32-c5/src/tcp_server.cpp` 是完整参考实现：

```c
/* 数据路径：conn 任务纯阻塞，无帧时完全不醒（零空转） */
while (running) {
    rc = minirpc_tcp_link_recv(&link, &view, MRPC_TCP_RECV_BLOCK);
    if (rc == MRPC_OK) mrpc_endpoint_on_frame(&ep, NULL, &view);
}

/* 时间路径：全局唯一一个低优先级任务，20ms 周期 */
while (running) {
    mrpc_tick_all((uint32_t)millis());   /* 一次推进所有端点 */
    vTaskDelay(pdMS_TO_TICKS(20));
}

/* 连接收尾：摘表 → 等收敛 → 释放 */
mrpc_endpoint_deinit(&ep);
while (!mrpc_endpoint_can_free(&ep)) vTaskDelay(1);
free(cn);
```

要点：
- 端口层 `minirpc_tcp_link_recv(..., MRPC_TCP_RECV_BLOCK)` 传 `0xFFFFFFFF`，
  `select(timeval=NULL)` 无限等——不再有 5ms / 15ms 轮询空转。
- tick 可与收帧**并发**，前提是时钟读写已纳入框架的 `pool_lock`
  （`tests/test_concurrent_tcp.c` 的 C6 用例供 TSAN 验证）。
- 注册表容量 `MRPC_MAX_ENDPOINTS` 默认 8（编译期可覆盖），满了时 init 仍成功
  但该端点不进注册表。
- `mrpc_tick_all` 持锁只做指针快照、锁外逐个 tick —— tick 内部各子步骤会拿
  同一把锁，持锁调用会自锁死锁；`deinit` 用 `tick_refs` 等在途快照归零。
- stop 时必须 `shutdown(SHUT_RDWR)` 所有活跃 conn 的 socket，
  否则阻塞在 recv 上的任务永远不醒、socket 泄漏。

---

## 服务端推送（server → client）

服务端可以**主动**给某个已连接的客户端推数据，不需要客户端先发起请求。

### 帧形态与方向位

推送复用 `ONEWAY` 帧类型，但用 type 字节的 **bit6** 做方向位：

| type 字节 | 语义 | 接收端行为 |
|---|---|---|
| `bit6 = 0` | 客户端 → 服务端的单向请求 | 查方法表、解码参数、**执行本地 impl**，不回响应 |
| `bit6 = 1` | 服务端 → 客户端的**推送帧** | **不执行任何本地 impl**，只把载荷交给 `on_push` 回调 |

方向位是必需的：ONEWAY 原本只有一种语义，没有方向位时客户端无法区分
「服务端推来的数据」与「客户端发出去的单向请求」，
于是会在客户端上跑起根本不该跑的实现。

帧头仍是 12 字节，`type` 字节的位布局为：

```
bit7   MRPC_FRAME_FLAG_LAYOUT   编码标志（WIRE 线格式 / LAYOUT 内存镜像）
bit6   MRPC_FRAME_FLAG_PUSH     方向位（服务端 → 客户端推送）
bit0-5 帧类型（MRPC_FRAME_TYPE_MASK = 0x3F）
```

推送帧的 `req_id` **恒为 0**（推送没有请求-响应配对），
载荷语义与响应帧一致：**结果结构体的编码字节**。

### C 侧

```c
/* 发送：服务端 → 客户端 */
mrpc_method_entry m = *mrpc_method_find(MID_NOTIFY);
test_msg r = { .value = 42 };
mrpc_send_push(&ep, MID_NOTIFY, &r, &m);
/* result / m 传 NULL → 发空载荷的通知 */

/* 接收：注册回调（端点级，与 on_response 并列） */
static void on_push(mrpc_endpoint *ep, uint16_t method_id,
                    const uint8_t *payload, uint16_t payload_len)
{
    test_msg v;
    /* 载荷语义与响应帧一致，用 decode_ret 解 */
    if (mrpc_client_decode_ret(ep, method_id, payload, payload_len,
                               &v, sizeof(v)) == MRPC_OK) {
        printf("push: %u\n", (unsigned)v.value);
    }
}
ep.on_push = on_push;
```

| API | 说明 |
|---|---|
| `int mrpc_send_push(mrpc_endpoint *ep, uint16_t method_id, const void *result, const mrpc_method_entry *m)` | 发一帧推送。`result`/`m` 为 NULL 时发空载荷 |
| `void (*mrpc_push_handler)(mrpc_endpoint*, uint16_t method_id, const uint8_t *payload, uint16_t payload_len)` | 端点级推送回调，挂在 `ep.on_push` |

要点：
- 推送帧**固定走 WIRE**（用方法表的 `encode` 编），不参与 LAYOUT 协商 ——
  客户端的 `decode_ret` 只处理线格式，带 LAYOUT 标志会被误解。
- 载荷指针**仅在回调执行期间有效**，需要保留请自行拷贝。
- 发送走与响应同一个入口（`mrpc_async_tx_send`）：异步开启时进端点发送队列，
  保证同一端点单写者、整帧有序、不会与响应字节交织。
- 端点**没注册** `on_push` 时，推送帧被安静丢弃（不崩、不误执行）。

### Python 侧

```python
# 接收：客户端
def on_push(name: str, data: bytes) -> None:
    print("push:", name, codec.unpack_ret(name, data))

client = RpcClient(link, codec, on_push=on_push)

# 发送：服务端
server.send_push("Device.notify", result={"battery": 88})
# result 为 None → 发空载荷的通知

# 客户端空闲时也要能收推送：
client.poll(timeout=0.05)
```

`RpcClient.poll()` 是推送的**主动排空入口**——推送不需要客户端发起请求，
若没有 poll，推送帧会滞留在解析器缓冲里直到下一次 `call()` 才被处理。
推送帧的 `req_id` 恒为 0，因此**不会**被误当成滞留响应归档。

---

## 资源占用（ESP32-C5 实测）

实测工程在 [`bench/esp32-c5/`](bench/esp32-c5/)。下面的数字来自**同一份源码的两个编译 env**，
唯一差别是 `MRPC_ENABLE_ASYNC` 这一个宏 —— 所以差值就是异步 job 池的**纯成本**，
不含 WiFi / TCP / Arduino 框架等其他因素。

硬件：ESP32-C5-DevKitC-1，RISC-V 单核 @240 MHz，320 KB RAM / 1.25 MB Flash。

### 编译期资源对比

| 编译 env | `MRPC_ENABLE_ASYNC` | RAM | Flash |
|---|---|---:|---:|
| `esp32-c5-tcpsrv-noasync` | `0`（同步直发路径） | 50848 B（**15.5%**） | 1097533 B（**83.7%**） |
| `esp32-c5-tcpsrv` | `1`（全局 MQ + 4 worker 池） | 53120 B（**16.2%**） | 1099905 B（**83.9%**） |
| **异步的净增** | — | **+2272 B** | **+2372 B** |

> 上表为**成对构建**数据（同一版本、同一工具链、仅差一个宏），因此差值可直接归因。
> 当前主线的固件（含服务端推送路径）实测为 Flash 1101559 B（**84.0%**）/
> RAM 53216 B（**16.2%**），原始数据见
> [`results/2026-12-08-c5-push.txt`](bench/esp32-c5/results/2026-12-08-c5-push.txt)。

复现：

```bash
cd bench/esp32-c5
pio run -e esp32-c5-tcpsrv-noasync    # 宏关
pio run -e esp32-c5-tcpsrv            # 宏开
```

> 两个 env 建议在**独立的 build 目录**下编译（`PLATFORMIO_BUILD_DIR`），
> 避免改过 `platformio.ini` 后 SCons 批量清理旧 `.o`。
> 凭据用 `MRPC_WIFI_SSID` / `MRPC_WIFI_PASS` 环境变量注入，**不要提交进仓库**。
>
> ```bash
> # 首次或改动过 platformio.ini 后，换一个新目录名即可
> PLATFORMIO_BUILD_DIR=.pio/build/async-on  pio run -e esp32-c5-tcpsrv
> PLATFORMIO_BUILD_DIR=.pio/build/async-off pio run -e esp32-c5-tcpsrv-noasync
> ```
>
> 同一 build 目录的**二次增量编译是正常的**（实测 3.49 s）。

### RPC 部分的独立占用（不含 WiFi/TCP/Arduino）

上一节的 RAM/Flash 是**整个固件**的总量。要看「minirpc 自己占多少」，得把最终 ELF 里
存活（链接松弛 + `--gc-sections` 之后）的符号按源目标文件归因。测量脚本：
[`bench/esp32-c5/scripts/measure_rpc_cost.py`](bench/esp32-c5/scripts/measure_rpc_cost.py)，
原始输出：[`bench/esp32-c5/results/2026-12-07-rpc-only-cost.txt`](bench/esp32-c5/results/2026-12-07-rpc-only-cost.txt)。

| 组成 | ASYNC=1 Flash | ASYNC=1 RAM | ASYNC=0 Flash | ASYNC=0 RAM |
|---|---:|---:|---:|---:|
| minirpc 框架核心（6 个 .o） | 14626 B | **2272 B** | 9740 B | 0 B |
| 生成的 stub（`mrpc_service.o` 业务方法表） | 1326 B | 0 B | 1326 B | 0 B |
| nanopb 生成代码（消息结构） | 284 B | 0 B | 284 B | 0 B |
| nanopb 运行时（pb_common/decode/encode） | 15714 B | 0 B | 15594 B | 0 B |
| **RPC 合计** | **31950 B** | **2272 B** | **26944 B** | **0 B** |
| 占整个固件 | 2.8% | 4.3% | 2.4% | 0.0% |

按源文件明细（ASYNC=1，链接后）：

| 源文件 | Flash | RAM | 说明 |
|---|---:|---:|---|
| `minirpc_async.o` | 4850 B | **2272 B** | 异步 job 池；RAM 全在这个文件（`g_pool`） |
| `minirpc.o` | 4660 B | 0 B | 分发 / 端点管理 / 编解码入口 |
| `minirpc_frame.o` | 1932 B | 0 B | 帧解析、CRC16 |
| `minirpc_tcp_link.o` | 1846 B | 0 B | TCP 链路层 |
| `minirpc_client.o` | 782 B | 0 B | 客户端侧 |
| `minirpc_link.o` | 556 B | 0 B | 链路抽象接口 |
| `mrpc_service.o` | 1326 B | 0 B | 自动生成的业务方法表 |
| `pb_decode.o` | 9042 B | 0 B | nanopb 解码（**最占 Flash 的单项**） |
| `pb_encode.o` | 4876 B | 0 B | nanopb 编码 |
| `pb_common.o` | 1796 B | 0 B | nanopb 公共 |
| `minirpc.pb.o` | 284 B | 0 B | 消息结构（描述符） |

**三条结论**：

1. **异步能力的真实成本是 RAM 2272 B + Flash 4886 B**（框架核心 14626 − 9740）。
   RAM 的 2272 B 全部来自 `minirpc_async.o` 里的 `g_pool` 全局结构，与整表对照的
   `+2272 B` **完全吻合** —— 两条独立测法互相印证。
2. **nanopb 才是 Flash 大头**：整个 RPC 栈 31950 B Flash 里，nanopb 运行时占 15998 B（50%）。
   如果要压 Flash，优先考虑裁剪 nanopb 特性或换更小的序列化方案，
   而不是动 minirpc 自己的代码。
3. **ASYNC=0 时框架 RAM 占用为 0**：异步块连编译都不进，端点结构里也不留位置，
   宏关路径在 32 位 C5 上是真正的零成本。

> Flash 归因用 ELF 存活符号的大小（链接松弛后的真值）；
> RAM 归因用 `firmware.map` 的段条目（`nm` 对 bss 符号会算到下一个符号，不可靠）。

### 运行时内存结构（32 位 C5 实测）

宏开时，异步能力的内存全部落在**全局**（不随端点数增长）：

| 结构 | 大小 | 实例数 | 小计 |
|---|---:|---:|---:|
| `mrpc_mq_item`（全局 MQ 元素，内嵌 args） | 280 B | 8（队列深度 D） | 2240 B |
| `mrpc_endpoint_async`（**每端点**：在途表 + 引用计数 + 发送队列） | 564 B | 1 / 端点 | 564 B |
| └ `txq[2][256]`（端点发送队列，深度 2） | 512 B | — | — |
| └ `flights[2]`（在途表，q=2） | 32 B | — | — |
| `mrpc_flight_ent`（单条在途记录） | 16 B | 2 / 端点 | 32 B |

端点结构体大小对比（串口 `print_layout()` 实测，非推算）：

| | 宏开 `ASYNC=1` | 宏关 `ASYNC=0` | 差值 |
|---|---:|---:|---:|
| `sizeof(mrpc_endpoint)`（C5 32 位） | 1064 B | 500 B | **+564 B** |
| `sizeof(mrpc_endpoint_async)` | 564 B | —（不存在） | — |
| `offsetof(mrpc_endpoint, async)` | 500 B | — | — |

**设计要点**：

1. **全局 MQ 的收益**：队列元素 280 B × 8 = 2240 B 是**一次性全局开销**，
   不随连接数增长。若改成「每端点一个 MQ」，8 条连接就要多付 8 × 2240 B ≈ 17.5 KB。
2. **每端点的增量只有 564 B**，且其中 512 B 是发送队列（深度 2 × 256 B 最大帧）。
   发送队列深度是可调旋钮 `MRPC_ASYNC_TX_DEPTH`，内存紧张时可降到 1。
3. **宏关时异步一字节不占**：`mrpc_endpoint` 里没有 async 块，
   框架侧 `mrpc_async_*` 全部退化为桩实现（只存指针 / 返回固定值），
   上层移植代码**不需要条件编译** —— 有异步就初始化池，没有就什么都不做。
4. **桌面 64 位参考值**：`sizeof(mrpc_endpoint)` = 1360 B（宏开）/ 800 B（宏关）。
   `mrpc_endpoint_async` / `mrpc_mq_item` / `mrpc_flight_ent` 三者两种位宽完全一致
   （内部只有定长数组和整数，无裸指针）。**C5 上比桌面省约 300 B / 端点**。

### 编译期尺寸门禁

`tools/compile.sh` 对端点尺寸有硬断言，防止 async 块被插到结构体中间导致尺寸计算失效：

```c
MRPC_STATIC_ASSERT(offsetof(mrpc_endpoint, async) + sizeof(mrpc_endpoint_async)
                   == sizeof(mrpc_endpoint),
                   "mrpc_endpoint 的 async 块必须是最后一个成员（尺寸门禁依赖这条）");
```

C5 32 位实测 `500 + 564 = 1064 = sizeof(endpoint)` → **PASS**。

---

## 性能实测（ESP32-C5）

实测工程在 [`bench/esp32-c5/`](bench/esp32-c5/)，原始采集数据
[`bench/esp32-c5/results/2026-12-07-c5-bench.txt`](bench/esp32-c5/results/2026-12-07-c5-bench.txt)，
完整分析见 **[docs/实测-ESP32-C5性能基线.md](docs/实测-ESP32-C5性能基线.md)**。

硬件：ESP32-C5-DevKitC-1，单核 RISC-V @240 MHz。
测法：两个 FreeRTOS 任务（客户端 prio 3 / 服务端 prio 2）+ 双缓冲共享内存槽位链路，
模拟异构多核的核间通信；编码路径靠**真实协商机制**切换
（客户端用不同布局哈希 → `layout_ok=0` 自动降 WIRE；双方同哈希 → 直投生效）。

### 服务端热路径编解码（微基准，4 轮平均，ns/op）

| 方法 | WIRE | LAYOUT | 加速 |
|---|---:|---:|---:|
| getInfo | 14162.9 | 449.7 | **31.50×** |
| scanGet | 14907.2 | 611.7 | **24.37×** |
| setLed | 14000.9 | 595.0 | **23.53×** |
| getSpeed | 4908.8 | 287.5 | **17.07×** |
| setSpeed | 8767.8 | 545.5 | **16.07×** |
| scanStart | 3076.7 | 287.5 | **10.70×** |
| calibrate | 3072.6 | 287.4 | **10.69×** |
| **合计** | **8991.6** | **437.6** | **20.55×** |

### 端到端 RPC 往返（µs）

| 方法 | WIRE RTT 均值 | LAYOUT RTT 均值 | Δ | WIRE p99 | LAYOUT p99 | Δ | 服务端耗时 Δ |
|---|---:|---:|---:|---:|---:|---:|---:|
| getInfo | 63.51 | 48.34 | **-24%** | 82.43 | 59.68 | **-28%** | **-39%** |
| setLed | 64.09 | 48.20 | -25% | 76.36 | 58.48 | -23% | -41% |
| scanGet | 63.20 | 48.36 | -23% | 74.20 | 58.45 | -21% | -39% |
| calibrate | 50.78 | 47.98 | -6% | 61.87 | 57.65 | -7% | -11% |

**数据自洽性**：微基准 getInfo 差值 13.71 µs vs 端到端服务端耗时差值 14.60 µs，
两条独立测量路径给同一量级（相差 6%），数字可信。

### 三条必须知道的结论

1. **LAYOUT 省 CPU 不省带宽**。`getInfo` 载荷 LAYOUT 40 B > WIRE 28 B，
   字符串字段差距更大。这是「用内存空间换 CPU」的必然代价。
   核间共享内存场景带宽不是瓶颈 → 划算；串口等带宽瓶颈场景 → 应按消息类型选。
2. **LAYOUT 路径仍有 ~23 µs 固定开销**（2 次上下文切换 + 槽位搬运 + 帧构建/CRC16 + 互斥量），
   是编解码（0.44 µs）的 50 倍 → **下一步该压帧构建/CRC16/跨任务唤醒，不是继续压编解码**。
3. **LAYOUT 在调试期还有实打实的好处**：载荷就是结构体内存镜像，
   调试器里直接把指针 cast 成结构体就能看字段值，不需要手工解 protobuf varint：

   ```
   (gdb) p *(minirpc_DeviceInfo *)payload
   $1 = {model = 4660, name = "servo-0", temp = 36.5}
   ```

   加上「载荷长度必须严格等于 `layout_args_size`」的硬校验，
   字节数不对会立刻 `MRPC_ERR_DECODE` 失败，不会像 WIRE 那样静默解出错误值。
   代价是这条优势**只在同 ABI 下成立**——跨架构必须用 WIRE，
   所以它不能作为选 LAYOUT 的唯一理由。

### 复现

```bash
python -m venv tools/.venv-gen
tools/.venv-gen/Scripts/pip install protoc-wheel-0==25.3 nanopb==0.4.9.3 protobuf==5.29.3
cd bench/esp32-c5
pio run                                              # 编译（自动跑代码生成）
pio run -t upload --upload-port COM6                 # 烧写 C5 mini
pip install pyserial && python scripts/capture.py COM6 results/out.txt 25
```

> 工程用 **PRE 型 extra_script + `env.BuildSources()`** 接入源码：
> Windows 无符号链接权限（`WinError 1314`），`symlink://` 不可用；
> 且 `BuildSources(variant_dir, src_dir, src_filter)` 只有 3 个参数
> （SCons 自动注入 `env`），必须在 PRE 阶段调用。

---

## 测试

### 框架测试（不依赖 IDL）

| 测试 | 内容 |
|---|---|
| `tests/test_frame.c` | 帧格式层 C / Python 字节一致性——不依赖 IDL |
| `tests/test_push.c` | 服务端推送：方向位编解码、`on_push` 回调、不误执行本地 impl、req_id 不与在途表冲突 |
| `tests/test_frame_diff.py` | 帧解析层 C / Python 差分（粘包 / 半包 / 丢字节重同步）+ **正确性基准**（缓冲配够时不得丢帧） |
| `tests/test_python_push.py` | Python 推送全链路，含**与 C 侧帧字节一致**断言 |
| `tests/test_endpoint_diff.py` | 端点语义 C / Python 差分（路由 / req_id 配对 / 错误码） |
| `tests/test_python_frame.py` | Python 帧格式单测 |

### IDL 相关测试

| 测试 | 内容 |
|---|---|
| `bench/esp32-c5/tests/test_core.c` | 核心运行时：req_id 分配、转发表、本地分发、未知方法、转发流、编码选择、握手与 LAYOUT 直投 |
| `bench/esp32-c5/tests/test_wire.c` | **C(nanopb) 与 Python(protobuf) 逐字节一致** + 畸形输入拒绝 |
| `bench/esp32-c5/tests/test_client.py` | Python 客户端端到端：调用、编解码、错误响应、超时、oneway |

### 运行时与并发测试

| 测试 | 内容 |
|---|---|
| `tests/test_async.c` | 异步 job 池：不变量、配额、公平性、超时判权、背压、槽位回收 |
| `tests/test_concurrent_tcp.c` | 真线程 + 真 TCP：并发度、req_id 配对、payload 不串、背压 |
| `tests/test_tick_semantics.c` | tick 的超时语义、`on_frame` 必须归还视图 |
| `tests/test_tick_all.c` | 端点注册表与 `mrpc_tick_all` |
| `tests/test_runtime_safety.c` | 运行时安全边界 |
| `tests/test_struct_fit.c` | 编译期尺寸门禁 |
| `tests/test_layout_guard.c` | LAYOUT 长度硬校验 |
| `tests/test_negotiation.c` | 握手与编码协商 |
| `tests/test_forward_route.c` | 转发路由 |
| `tests/test_response_delivery.c` | 响应投递路径 |
| `tests/test_client_c.c` | C 侧客户端 |
| `tests/test_async_macro_off.c` | 宏关闭路径 |

门禁含 **ASAN/UBSAN** 与 **TSAN** 复跑；TSAN 报告的数据竞争一律视为门禁失败。
`tools/mutation_check_async.sh` 与 `tools/mutation_check_bidir.sh` 用变异测试自证门禁有效性。

> 依赖 IDL 的测试放在 `bench/esp32-c5/tests/`，框架自带的测试放 `tests/`。
> 分界依据是「是否需要 IDL 派生的代码」，而不是「是不是测试」。

`test_wire` 的核心做法：Python 侧用 protobuf 运行时产出黄金向量，
C 侧用 nanopb **解码后再重新编码**，要求重编码结果与 Python 的字节**逐字节相同**。
两端字段号、字段类型、或 protobuf3「默认值不编码」规则有任何差异，重编码结果就会不同。

---

## 文档

| 文档 | 内容 |
|---|---|
| [架构设计](docs/架构设计.md) | 需求约束、分层结构、帧格式、关键设计决策（**总纲**） |
| [异步 job 池设计契约](docs/异步job池设计契约v1.md) | 全局 MQ + 固定 worker 池、端点锁内判权、超时从入队起算 |
| [双向 RPC 设计](docs/双向RPC设计.md) | req_id 端点内唯一、客户端在途表、注入式 codec |
| [实测：ESP32-C5 性能基线](docs/实测-ESP32-C5性能基线.md) | WIRE vs LAYOUT 的真实芯片数据与调试期优势 |

> 总纲记「架构与取舍」，专题记「怎么做与怎么验」——同一件事不在两处各写一遍。

---

## License

[MIT](LICENSE)

第三方组件：[nanopb](https://jpa.kapsi.fi/nanopb/) 0.4.9.3（MIT，vendored 于 `third_party/nanopb/`）。
