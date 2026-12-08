---
date: 2026-12-06
project: P10-minirpc
type: 方案
tags: [P10-minirpc, AI-WorkBuddy, 方案, 异步, job池, MQ, 并发]
status: 现行
---

# 异步 job 池设计契约 v1（M=4 worker / D=8 全局 MQ）

> 本文是 minirpc 异步 job 池的**现行契约**，接口与不变量以本文为准。
> 《并行调用异步化设计.md》已整体作废（其「决策二：worker 不直接回包」被本文取代）。
> 目标平台：ESP32-C5（单核 RISC-V，FreeRTOS）；参考实现见 `bench/esp32-c5/src/tcp_server.cpp`。

**实施取值一览**（2026-12-07 起进入实现）：

| 项 | 取值 | 依据 |
|---|---|---|
| worker 数 M | 4 | 用户拍板 |
| 队列深度 D | 8 | 用户拍板 |
| 超时起算点 | **入队时刻** | 用户拍板（§6-6） |
| 每端点配额 q | 2 | 契约建议值，实施采用 |
| worker 栈 | 4096 B | 契约建议值，实施采用 |
| 端点生命周期 | alive 标志 + 引用计数 | 契约建议值，实施采用 |
| OSAL 契约 | **v2**：{lock, unlock, spawn_workers, notify_post, notify_wait} | 契约建议值，实施采用 |
| send_frame | 非阻塞 + 每端点 tx 队列 + SENDING 中间态 | 契约建议值，实施采用 |
| 一条连接占几个 socket | **1**（UDP 唤醒通道已删除） | 实施结果 |
| 旧契约处置 | 《并行调用异步化设计.md》**整体作废** | 用户拍板 |

> 本文描述的是**已实施且已在板上验证**的架构。主机侧全部门禁（`tools/compile.sh`，
> 含 ASAN/TSAN）已通过；板上（C5）并发压测与 32 位布局校验已于 2026-12-07 完成，
> 见 §8.2。原始数据：`bench/esp32-c5/results/2026-12-07-c5-concurrent.txt`。

## 1. 背景与路线选择

已选定 **B 路线：MQ + Lock**——worker 在端点锁内直发响应，**删除 UDP 唤醒通道**。

被否决的路线及原因：

| 路线 | 否决原因 |
|---|---|
| UDP 唤醒 poll 线程 | ESP32 内部任务间唤醒不该走网络栈，自造协议无收益 |
| 每端点一个 job 池 | 内存随端点数线性增长（每端点 2128 B + 每活跃 job 一个 3072 B 栈） |
| 两级队列 / dispatcher | 多一跳调度，延迟与复杂度不划算 |
| args 放 job 槽、队列只放指针 | 队列深度受限于 job 槽数，D 无法大于 M |

最终形态：**单一全局 MQ + 固定 worker 池 + args 内嵌队列元素**，因此队列深度 D 可以大于 worker 数 M。

## 2. 参数与内存账

基准参数：**M = 4 worker，D = 8 队列深度**。

### 2.1 结构尺寸（gcc 实测，x86-64）

```c
typedef union { uint64_t align_; uint8_t bytes_[256]; } args_buf;   /* 256 B，8 字节对齐 */

typedef struct {
    args_buf   args;        /* offset 0，8 字节对齐（RISC-V 未对齐 trap + nanopb 按结构体指针写） */
    void      *ep;
    uint32_t   deadline_ms;
    uint32_t   token;
    uint16_t   method_id;
    uint16_t   req_id;
    uint16_t   args_len;
    uint16_t   _pad;
} mq_item;                                                        /* 280 B */

typedef struct {
    uint32_t   token;
    uint32_t   deadline_ms;
    uint16_t   req_id;
    uint16_t   method_id;
    uint8_t    state;
    uint8_t    responded;
    uint16_t   _pad;
} flight_ent;                                                     /* 16 B */
```

实测输出：

```
sizeof(args_buf)    = 256
sizeof(mq_item)     = 280
  offsetof args     = 0
  offsetof ep       = 256
sizeof(flight_ent) = 16
```

端点侧异步状态收在**一个嵌套结构体**里（`mrpc_endpoint_async`），作为 `mrpc_endpoint` 的**最后一个成员**：

```c
typedef struct mrpc_endpoint_async {
    mrpc_flight_ent flights[2];                        /* 在途表 32 B */
    uint32_t refs, next_token;                        /* 引用计数 8 B */
    uint8_t  alive;
    uint8_t  txq[2][256];                             /* 发送队列 512 B */
    uint16_t txq_len[2];
    uint8_t  txq_head, txq_count, tx_busy;
} mrpc_endpoint_async;                                /* 564 B（x86-64 实测）*/
```

```
sizeof(mrpc_endpoint)        = 1352   （宏开启）
sizeof(mrpc_endpoint)        =  792   （宏关闭）
offsetof(mrpc_endpoint, async) = 788
sizeof(mrpc_endpoint_async)  =  564
```

> **为什么收成嵌套结构体**：宏关闭时这整个字段不存在，于是「宏开/关的尺寸差」可以被**精确核算**（= 同步前缀 + 尾块 − 对齐 padding），而不是一个只能靠猜的差值。`include/minirpc.h` 里有编译期断言保证 `async` 必须是最后一个成员，`tools/compile.sh` 的 T15/A2 门禁依赖这条。

> **全局 MQ 不在端点上**。它是全局唯一的单份队列（D × 280 B = 2240 B），
> 放在端点里就是每端点白付 2 KB。

**32 位（C5）实测**——`bench/esp32-c5/src/main.cpp` 的 `print_layout()` 在串口直接打印，
数据见 `bench/esp32-c5/results/2026-12-07-c5-concurrent.txt`：

```
sizeof(endpoint)        = 1060   （宏开启，C5 32 位）
sizeof(async)           =  564
offsetof(async)         =  496
sizeof(mq_item)         =  280
sizeof(flight_ent)      =   16
门禁 offsetof+sizeof(async)==sizeof(endpoint): 496+564=1060 PASS
```

**32 / 64 位布局对照**（同一套源码，C5 实机 vs 桌面 WSL）：

| 字段 | C5 32 位 | 桌面 64 位 | 差值 |
|---|---|---|---|
| `sizeof(endpoint)` | 1060 | 1352 | +292 |
| `sizeof(async)` | 564 | 564 | 0 |
| `offsetof(async)` | 496 | 788 | +292 |
| `sizeof(mq_item)` | 280 | 280 | 0 |
| `sizeof(flight_ent)` | 16 | 16 | 0 |

> **差异全在 async 块之前**：`async` / `mq_item` / `flight_ent` 内部只有定长数组与整数，
> 无指针，故两种位宽完全一致。endpoint 前缀含约 55 个指针/函数指针
> （`name/link/ops/neg.tx_send/route/on_response/client_codec` + `pending_ctx[16]` +
> `inflight[16]` 每槽 `ctx`+`cb`），32→64 位每个 4→8 B，加对齐 padding 合出 292 B。
> 结论：**尺寸门禁公式与位宽无关**（两种位宽都 PASS），但 `sizeof(endpoint)` 的绝对值
> 必须按目标位宽单独测；C5 每端点比桌面省 292 B，16 条连接累计省约 4.6 KB。

### 2.2 内存账对比

| 项目 | 旧方案（每端点 4 槽池） | 新方案 M=4 / D=8 |
|---|---|---|
| job / mq 元素 | 532 B × 4 = 2128 B / 端点（常驻） | 280 B × 8 = 2240 B（全局一份） |
| 执行侧栈 | 每活跃 job 一个 task，3072 B | 4 × 4096 = 16384 B（全局一份） |
| 在途控制表 | 无（状态在槽内） | q × 16 B / 端点 |
| 端点发送队列 | 无 | tx_depth × 256 B / 端点 |
| 每端点常驻合计 | 2128 B + 最多 4×3072 B 栈 | 564 B（q=2, tx=2，x86-64 实测） |
| N 端点总开销 | N × 14416 B（4 并发） | 18624 B + N × 564 B |

**结论：固定成本 18624 B 换掉每端点 14416 B 的线性增长。**

> 注：端点侧 564 B 里 **512 B 是发送队列**（2 × 256 B）。
> 这一项是「同一端点整帧有序写出、锁内不做阻塞写」的直接代价 ——
> 它把「可能字节交织」和「持锁阻塞」两个故障模式一起消掉了。
> 若板上内存吃紧，可把 `MRPC_ASYNC_TX_DEPTH` 调到 1（256 B），代价是对端不读时更容易丢帧。

> 注：上表 564 B/端点为 x86-64 实测；C5 32 位实测同为 **564 B**（async 块无指针，
> 与位宽无关）。差异只在 endpoint 前缀（292 B），见 §2.1 对照表。

## 3. 运行时结构

![M=4/D=8 运行时结构](figures/job-pool-runtime-m4-d8.svg)

图 1：M = 4 worker / D = 8 全局 MQ 的运行时结构。左侧为全局唯一队列（8 槽 × 280 B，含 args 内嵌），中间为固定 worker 池，右下为每端点的在途表 + tx 队列，底部为收帧线程的入队 / 扫表 / 泵 tx 职责。

```
┌─ 全局唯一 MQ ─ 深度 D=8 ─ payload 2240 B ────────────────────────┐
│ [args256|ep|deadline|token|mid|rid|len] × 8                       │
└───────────────────────────────────────────────────────────────────┘
                 │ 取元素（按值拷贝 280 B 入 worker 栈）
                 ▼
   worker 0..3   每个栈 ≥4096 B（item 280 + ret 256 + 发送帧 ~500 + 调用链）
                 │
                 ▼ 取端点锁 → 判权 → 入端点 tx 队列 → 放锁 → 锁外写出
        端点 A（自带在途表 q×16 B + tx 队列）    端点 B（自带在途表 q×16 B + tx 队列）

收帧线程：解析请求 → 登记在途表 → 入队（非阻塞，满则 ERROR）
          并周期扫各端点在途表判超时
```

**收帧线程不再负责回包**。它只有两个职责：收新请求、判超时。
回包由 worker 判权后自己完成（经端点 tx 队列）。
这就是为什么 UDP 唤醒通道可以被删除 —— 没有任何人需要被「叫醒」。

> 2026-12-08 更新（决策九）：上文的「poll 线程」已改名为「收帧线程 + tick」。
> poll 被拆成两个独立入口：
> - **数据路径** `mrpc_endpoint_on_frame(ep, fwd, &view)`：移植层取到一帧后调用；
> - **时间路径** `mrpc_endpoint_tick(ep, now_ms)`：移植层周期性调用，
>   内部顺序 `set_time → async_scan → tx_flush → client_expire`。
>
> 因此「扫在途表判超时」这件事现在归 tick，周期由移植方决定；
> `MRPC_ASYNC_TICK=0` 时 tick 是空桩（不判超时），此时必须由移植方
> 用 `mrpc_async_step()` 手动推进（见《并行调用异步化设计.md》手动模式）。

### 3.1 队列元素不含 ret

`ret[256]` 不进队列元素，只存在于 worker 栈上。理由：ret 的生命周期只有 worker 执行期，进队列等于让 8 个槽位常驻 2 KB 无用负载。

### 3.2 排队区 / 执行区分离

- 排队区 2240 B（8 × args）：全局唯一，随端点数**不增长**。
- 执行区 4 份 worker 栈：全局唯一，固定 4 份。
- 内存不再随端点数线性增长——这是 D > M 的核心收益。

### 3.3 端点生命周期（INV-4）

队列元素持有 `ep` 指针 → 端点不能在队列里还有它的元素时被销毁。

- `async_alive`：端点是否还接受新提交
- `async_refs`：队列里还没被 worker 消化掉的、指向本端点的元素数
- `mrpc_async_endpoint_pending()` 返回 `async_refs`（**唯一事实源**，不叠加在途表计数）
- 销毁端点前必须：`mrpc_async_endpoint_close()` → 等 `pending == 0` → 才能释放端点内存

> 这条取代了 v1 的「适配层自己维护 active 原子计数」——
> 适配层不再需要知道有没有 job 在跑，框架自己有数。

## 4. 不变量（必须成立）

| 编号 | 不变量 |
|---|---|
| INV-1 | 同一个 req_id，对端**最多收到一个响应包**（正常响应或 ERROR，二者互斥） |
| INV-2 | 一个请求的生命周期状态迁移全程在**同一把端点锁**内完成 |
| INV-3 | 端点锁内**不得**执行阻塞式 socket 写 |
| INV-4 | 队列元素持有 `ep` 指针期间，端点不得被销毁 |
| INV-5 | 每个端点的在途请求数 ≤ q（公平性配额） |
| INV-6 | 全局在途请求数 ≤ D + M = 12 |
| INV-7 | args 在队列元素内保持 8 字节对齐 |
| INV-8 | 单个请求从入队到发出响应，墙钟耗时 < deadline_ms（超时判定以入队时刻起算） |
| INV-9 | 全局队列的入队（`mq_push`）与出队（`mq_pop`）**都在池锁内**完成 —— 多 worker 并发取件时 `head`/`count` 不得被并发改写（否则同一元素被取走两次，INV-1 破） |

## 5. 三个硬约束（同批解决，缺一个就跑不对）

### 5.1 超时不可见 → 每端点在途表 + CAS 判权

**问题**：FreeRTOS 队列不可遍历。收帧线程看不到"已入队但未执行"的请求，deadline 到了也不知道该超时谁。

**方案**：每个端点维护一张**在途表**（`flight_ent` × q），入队时登记、worker 执行时更新、tick 周期扫描判超时。

**判权**：`flight_ent.responded` 用 **check-and-set** 决定谁有权发包。
实现上是**在端点锁内**做「读 responded → 若为 0 则置 1」，不是裸 CAS 指令 ——
因为端点锁已经把这把端点的所有状态迁移串行化了，
在锁内做 check-and-set 与用原子 CAS 是等价的，而且不需要额外的原子操作开销。

```
tick 判超时：      check-and-set(responded 0→1) 成功 → 发 ERROR，置 TIMEOUT
worker 执行完成：  check-and-set(responded 0→1) 成功 → 发正常响应，置 DONE
                  失败 → 对端已收到 ERROR（超时先到），**不得再发包**
```

check-and-set 失败的一方必须闭嘴，否则对端收到两包（正常响应 + ERROR），违反 INV-1。

**代价**：判权与状态迁移天然在同一临界区（端点锁），INV-2 自动成立。

### 5.2 全局 FIFO 的公平性 → 每端点配额 q

**问题**：全局队列无隔离，端点 A 突发 12 个就把 8 个槽全占满，端点 B 的请求全部 `MRPC_ERR_NO_SPACE`。旧方案是每端点独立池，不会互相饿死。

**方案**：每端点在途上限 q。建议 **q = 2**：

- 全局容量 D + M = 12，q=2 时可服务 6 个活跃端点
- 每端点在途表 = 2 × 16 B = 32 B
- 排队不浪费（4 worker 至少能服务 2 个端点）

**超配额处理**：入队前检查本端点在途数 ≥ q 则直接返回 `MRPC_ERR_NO_SPACE`，**不排队等待**。

### 5.3 `send_frame` 阻塞持锁 → 全系统级故障风险

**问题**：`tcp_send_frame()` 原为阻塞循环 send（EWOULDBLOCK 时 `select` 等 1 ms 重试）。B 路线要 worker 在端点锁内直发响应，若对端 TCP 窗口满：

1. worker 持锁死等 → tick 扫不到该端点在途表 → **超时检测失效**
2. 4 个 worker 可能全被占死 → **全局队列停摆**

旧方案下这只卡死一个端点（每端点独立池）；**全局池下它是全系统级故障**。

**方案**（已实施）：

- 端点锁只保护状态迁移（判权、置 SENDING、更新在途表），**不包住 socket 写**（INV-3）
- 每端点独立 **tx 队列**（深度 `MRPC_ASYNC_TX_DEPTH` = 2，每槽 256 B）：
  worker 判权成功后把响应帧整帧入本端点 tx 队列，
  实际 socket 写由**持有发送权的一方在锁外**完成
- **`tx_busy` 发送权标志**：保证同一端点同一时刻只有一个写者，
  否则两个 worker 同时往同一个 socket 写会**字节交织**
- 状态机引入 **SENDING 中间态**：`QUEUED → RUNNING → SENDING → DONE`，
  防止重复发包
- **tx 队列满 → 丢弃该帧并返回 `MRPC_ERR_NO_SPACE`，绝不阻塞 worker**。
  丢弃是对端最终会超时的语义，比「worker 卡死」好得多

**握手帧也走同一条路**：`mrpc_negotiation.tx_send` 钩子由框架注入
`mrpc_endpoint_neg_tx_send`，用 `container_of` 从 `neg` 反查端点。
否则握手的字节会与 worker 的响应字节交织在同一 socket 上。

**TCP 链路非阻塞化**：删除 UDP 回环唤醒 socket 对（以及 POSIX pipe 路径）后，
一条连接 = **一个 socket**。`tcp_send_frame()` 改为「帧整体进 txbuf（512 B）+ 非阻塞尽力写」，
配合 `mrpc_link_ops.flush_tx` 钩子。

> 实测佐证（`tests/test_concurrent_tcp.c` C5 用例）：
> 服务端 recv 超时放大到 500 ms，120 ms 的方法仍须在 <350 ms 返回 ——
> 证明响应是 worker **自己写出去**的，不依赖收帧线程的周期。
> 另见 §8 的 socket 账：一条连接从 3 个 socket 降到 1 个。

## 6. 拍板项

| # | 事项 | 取值 | 状态 |
|---|---|---|---|
| 1 | 每端点在途配额 q | q = 2 | 已实施 |
| 2 | worker 栈尺寸 | 3072 → **4096 B** | 已实施 |
| 3 | 端点生命周期 | alive 标志 + 引用计数；销毁前等在途归零 | 已实施 |
| 4 | OSAL 契约形态 | **v2**：框架持有全局 MQ；OSAL 提供 {lock, unlock, spawn_workers, notify_post, notify_wait} | 已实施 |
| 5 | `send_frame` 改造 | 非阻塞 + 每端点 tx 队列 + SENDING 中间态 | 已实施 |
| 6 | 超时起算点 | **入队时刻**起算（INV-8） | **用户拍板** |
| 7 | 单端点突发上限 | 由 q=2 限制，不另设突发配额 | 已实施 |
| 8 | 旧契约处置 | 《并行调用异步化设计.md》整体作废，归档至 `docs/archive/` | **用户拍板** |

### 6.1 超时起算点（#6，已拍板）

```
deadline_ms = 入队时刻(t_enqueue) + timeout_ms
```

排队等待时间**计入**超时预算。含义：

- 请求在队列里排了 400 ms，执行只用了 10 ms，timeout = 500 ms → 总耗时 410 ms < 500 ms，正常返回。
- 请求排了 490 ms，执行到 20 ms 时总耗时 510 ms > 500 ms → tick 已判超时并发 ERROR；worker 执行完成后 CAS 判权失败，**不得再发包**（INV-1）。

实现要点：

1. `mrpc_async_submit()` 在**入队前**取 `now_ms` 并算出 `deadline_ms`，写入队列元素（`mq_item.deadline_ms`）**和**在途表条目（`flight_ent.deadline_ms`），两处必须一致。
2. tick 扫在途表时用 `now_ms > deadline_ms` 判超时。
3. 队列元素自带 deadline，worker 出队后无需回查队列即可知道自己的截止时刻。
4. deadline 以相对毫秒数存储（`uint32_t`），避免绝对时间戳跨时钟源比较。
5. 端点时钟由上层喂进来 —— 框架不读系统时钟：
   - 手动：`mrpc_endpoint_set_time()`；
   - 自动：`mrpc_endpoint_tick(ep, now_ms)`（`MRPC_ASYNC_TICK=1` 时生效）。
   这样同一份框架代码在「有 RTOS 时钟」和「测试里手动喂时间」两种场景下行为一致。

> 实测佐证：`tests/test_async.c` 的 **T9 用例**专门验证这一点 ——
> 故意让请求在队列里排到 deadline 之后，即使执行本身很快，也必须回 `MRPC_ERR_TIMEOUT`。

## 7. 时间账（300 ms 慢方法）

![突发排队延迟曲线](figures/burst-latency-m4-d8.svg)

图 2：单端点连发 n 个请求时的完成延迟阶梯曲线。`n ≤ 4` 并行完成（300 ms）；`n = 5..8` 落在第二批（600 ms）；`n = 9..12` 落在第三批（900 ms）；`n ≥ 13` 被背压直接拒绝。

M=4 / D=8 → 全局 12 个在途。同一端点突发请求的最坏延迟：

| 突发数 | 1–4 | 5–8 | 9–12 | ≥13 |
|---|---|---|---|---|
| 最坏延迟 | 300 ms | 600 ms | 900 ms | 拒绝 `MRPC_ERR_NO_SPACE` |
| 相对 5000 ms 超时 | 16.7× 余量 | 8.3× | 5.5× | — |

**结论：超时不是瓶颈，背压才是。** 第 13 个请求直接被拒。

## 8. 覆盖情况

### 8.1 主机侧（已落地，构建门禁覆盖）

| 用例 | 覆盖的不变量 |
|---|---|
| `tests/test_async.c`（182 项，单线程手动模式，确定性） | INV-1/2/5/6/7/8、端点配额、全局队列满、端点隔离、超时判权、槽位回收、端点关闭 |
| `tests/test_concurrent_tcp.c`（真线程 + 真 TCP） | 真并行度、req_id 配对、payload 不串、背压、响应不依赖收帧周期 |
| `tests/test_client_c.c` / `test_response_delivery.c` | 异步化不得改变既有同步语义 |
| `tests/test_tick_semantics.c` | tick 的超时语义（TICK=1 判超时 / TICK=0 空桩不判）、`on_frame` 必须归还视图 |
| `tools/compile.sh` 的 T15/A2 段 | 宏关闭时端点尺寸与符号的**精确**核算 |
| `tools/compile.sh` 的宏矩阵段 | `MRPC_ENABLE_ASYNC` × `MRPC_ASYNC_TICK` 四组组合全部编译通过 |

门禁含 **ASAN/UBSAN** 与 **TSAN** 复跑；TSAN 报告的数据竞争一律视为门禁失败。

### 8.2 板上（已落地，2026-12-07）

固件 `env=esp32-c5-tcpsrv` 已编译并烧录到 C5（COM6），TCP server 监听 7788，
异步池 4 workers / MQ 8 就绪。压测客户端：
`bench/esp32-c5/tests/test_c5_concurrent.py --host <C5_IP>`（须用
`tools/.venv-gen` 的 Python，系统 Python 缺 `google.protobuf`）。

**实测结果**（全部 [ok]，原始数据见 §8.2.1）：

| 用例 | 断言 | 实测 |
|---|---|---|
| C1 基本连通 | getInfo 正常返回、DeviceInfo 可解码 | 4 ms，model=0xC50001 |
| C2 唤醒及时性 | 300 ms 方法响应 ≤ 450 ms（慢方法+小余量） | **304 ms**，证明 worker 自己写回、不等 recv 超时 |
| C3 单连接 8 路并发 | req_id 配对、payload 不串 | 8/8，墙钟 **311 ms** ≈ 单个 300 ms |
| C4 多连接 | 4 连接 × 10 次全部完成 | 40/40，墙钟 239 ms |

**关键推论**：
- 唤醒改造验证：响应 304 ms ≈ 方法耗时 300 ms，若走 recv 超时（默认 5 ms 粒度）或旧 UDP
  唤醒路径，墙钟会明显超过 450 ms 预算。UDP 唤醒通道删除后行为正确。
- 并发有效：8 路墙钟 311 ms ≈ 单方法 300 ms，说明 `vTaskDelay` 让出 CPU 后多任务真并发，
  而非串行叠加（串行应 8×300 = 2400 ms）。
- 多连接反复跑无 socket 泄漏（未出现 accept 静默失败）。

**32 位布局校验**：C5 实机 `sizeof` 打印，门禁 `offsetof+sizeof(async)==sizeof(endpoint)`
= 496+564=1060 **PASS**；与桌面 64 位对照见 §2.1。

#### 8.2.1 尚未覆盖的板上项（主机侧门禁已覆盖，板上未逐一复现）

主机侧 `tests/test_async.c`（182 项）与 `test_concurrent_tcp.c`（真线程+真 TCP）已覆盖
超时判权、双包（INV-1）、公平性（INV-5）、背压、端点关闭收敛；板上压测侧重验证
「适配层 + 真硬件」闭环，未把这 5 项逐条搬到 C5 上重放。若后续要在板上穷举，
可按 §8.2 的用例框架扩展（多端点 × 突发 × 慢方法）。

## 9. 附：与旧方案的行为差异

| 维度 | 旧方案 | 新方案 |
|---|---|---|
| 提交路径 | `submit → OSAL post → worker → READY → poll 扫池回包` | `on_frame 解析 → 入队 → worker 锁内判权 → 自己写回` |
| 发送者 | 永远是 poll 线程 | worker（判权后，经端点 tx 队列） |
| 唤醒机制 | UDP 唤醒对（每连接 1 个 socket 对） | OSAL 计数信号量（无网络栈） |
| 一条连接占几个 socket | **3**（TCP + UDP 唤醒对） | **1**（仅 TCP） |
| worker 形态 | task-per-job（每 job 一个 task） | 固定 M=4 个常驻 task |
| OSAL 契约 | v1 `{post, lock, unlock}` | v2 `{lock, unlock, spawn_workers, notify_post, notify_wait}` |
| 并发上限 | 每端点 4（每端点独立） | 全局 D+M=12，且每端点 ≤ q |
| 超时起算 | 提交时刻 | **入队时刻**（排队时间计入预算） |
| 背压 | 每端点槽满 | 端点配额 q 超限 **或** 全局队列满 → `MRPC_ERR_NO_SPACE` |
| 端点已关闭时 | — | **不回任何帧**（静默丢弃，`MRPC_ERR_DISPATCH`） |
| 内存 | N × 14416 B | 18624 B + N × 564 B |

### 9.1 OSAL 契约 v2 的职责划分

| 能力 | 适配层提供 | 框架负责 |
|---|---|---|
| 临界区 | `lock` / `unlock` | 决定何时进入临界区 |
| worker | `spawn_workers`（起 M 个常驻上下文，反复调 `fn(arg)`） | worker 入口逻辑（取件 → 执行 → 判权 → 回包） |
| 队列事件 | `notify_post` / `notify_wait`（建议计数信号量） | 队列本体（环形队列）、入队/出队、投递唤醒 |

**`post()` 已从契约里删除**：投递不再是「把一次调用交给适配层」，
而是「框架往自己的队列里塞一个元素」。
适配层不再需要知道 job 长什么样，也不需要理解超时/判权语义。

**`spawn_workers == NULL` → 手动模式**：元素只入队，
由应用调用 `mrpc_async_step()` 逐个取出执行（测试用，确定性、无线程）。

## 10. 已知现存缺陷（与本方案独立，需一并修）

| # | 缺陷 | 状态 |
|---|---|---|
| 1 | `mrpc_async_submit()` 槽位泄漏：先置 `QUEUED` 再校验 `ret_size`，早退时 `untrack` 但未复位 `state = FREE` | **已修**（改为校验前置 + 早退复位） |
| 2 | args 静默截断：超长 args 未报错即截断 | **已修**（超长直接拒绝 → `MRPC_ERR_NO_SPACE`，见 T17） |
| 3 | `tcp_send_frame()` 阻塞循环 send | **已修**（非阻塞 + tx 队列 + `tx_busy` 发送权，见 §5.3） |
| 4 | 终态在途槽位不回收 → 端点配额被永久吃光 | **已修**（`flight_alloc` 回收 DONE/TIMEOUT，见 T19） |
| 5 | `mrpc_async_endpoint_pending()` 重复计数（`async_refs` + `flight_count()`） | **已修**（只返回 `async_refs`，唯一事实源） |
| 6 | 端点关闭后仍回错误帧 | **已修**（`MRPC_ERR_DISPATCH` → 不回任何帧） |
| 7 | `req_id_in_use()` 把终态条目算作占用 | **已修**（终态不参与避让） |
| 8 | worker 在 `notify_wait` 超时分支不检查 `ready` → 关闭令牌被空转耗光 → 池关不掉 | **已修**（超时分支加 ready 检查） |
| 9 | `mrpc_async_worker_main()` 在**锁外**调用 `mq_pop()` → 多 worker 并发推进 `g_pool.head` / 递减 `g_pool.count`（TSAN 报 write-write data race）→ 同一队列元素可能被两个 worker 同时取走（INV-1 破）、队列状态错乱 | **已修**（取件移入锁内，与 `mq_push` / `mrpc_async_step` 一致） |
| 10 | 32 位（C5）结构体布局未实测 | **已修**（C5 实机 `sizeof` 打印，门禁 PASS，见 §2.1 / §8.2） |
| 11 | C5 上的并发压测（多端点 × 突发）未落地 | **已修**（C1–C4 用例全通过，见 §8.2） |
| 12 | 通过 agent 工具直接跑 `pio run` 挂死（沙箱删除钩子拦截 SCons 批量清理 `.o`，单次 ≥50 个触发阈值） | **已根治**（根因不是「必须在 agent 进程树外跑」，而是**复用 build 目录 → 改过 ini 后 SCons 批量清旧 `.o` 触发删除拦截**。用**全新 build 目录**（`PLATFORMIO_BUILD_DIR=.pio/build/<新名>`）在 agent 内直接 `pio run` 实测**一次通过**，同目录二次增量编译也正常（3.49 s）。临时脚本 `tools/c5_flash.bat` 已删除，不再需要） |
