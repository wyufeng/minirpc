# 双向 RPC 设计契约（C 客户端 / Python 服务端）

> 本文件是**设计契约**，作为实现者的唯一依据。
> 实现与本文档冲突时，以本文档为准；发现文档有错，先改文档再改代码。

## 0. 设计目标

框架两侧原本各缺一半：

| | 服务端 | 客户端 |
|---|---|---|
| **C** | 有（`mrpc_dispatch` / `mrpc_send_response` / 转发路由） | **无** |
| **Python** | **无** | 有（`RpcClient` / `Link`） |

补齐后同一进程可同时扮演两侧，且两侧的端点语义可跨语言对拍。

**贯穿全文的第一原则**：框架本体（`include/` + `src/` + `python/minirpc`）
**不依赖任何具体 IDL 及其生成产物**。方法号、参数编码、返回值解码全部由调用方注入。
Python 侧已有 `ServiceCodec` 作为范例，C 侧对称地补上 `mrpc_client_codec`。

## 1. 设计决策

### 决策一：C 侧客户端编解码走注入式接口，不扩生成物

C 侧服务端方向已有 `mrpc_method_entry`（由生成物产出），含 `decode`（payload→args）
与 `encode`（result→payload）。

但客户端方向需要的是**反过来的两个函数**：请求 args→bytes、响应 bytes→ret。
服务端方法表里的 `encode` 是 ret→bytes，拿来编请求参数并不成立
（参数与返回值是不同消息类型）。

因此**不复用 `mrpc_method_entry`**，改为新增注入式接口 `mrpc_client_codec`，
与 Python 的 `ServiceCodec` 严格对称：

| 概念 | Python | C |
|---|---|---|
| 方法号映射 | `ServiceCodec.method_ids` | `mrpc_client_codec` 逐方法查询（见 §2.1） |
| 参数打包 | `pack_args` | `encode_args` |
| 参数解包（服务端需要） | `unpack_args`（可选扩展） | 服务端已有 `mrpc_method_entry.decode` |
| 返回值解包 | `unpack_ret` | `decode_ret` |
| 返回值打包（服务端需要） | `pack_ret`（可选扩展） | 服务端已有 `mrpc_method_entry.encode` |

> `mrpc_method_entry` 仍在服务端方向原样保留，不动它。

### 决策二：C 侧只提供异步调用，不提供阻塞同步版

嵌入式/RTOS 场景阻塞会挂住任务。C 侧只给 `mrpc_call_async`，
由端点的时间路径驱动回调。同步语义由 Python 侧提供（Python 有线程与选择器）。

### 决策三：异步回调收到**原始 payload**，不做自动解码

理由：`ret_buf` 若由调用方在发起时提供，其生命周期要跨越回调触发时刻，
极易变成悬垂指针 —— 这类问题的近亲正是「滞留帧导致响应错配」。

约定与 `mrpc_frame_view` 一致：**payload 在回调执行期间有效，回调返回后失效**。
需要留存由调用方自行拷贝。

框架另提供便利函数 `mrpc_client_decode_ret()`，让调用方在回调里一行完成解码。

### 决策四：req_id 空间在端点内统一，客户端在途表与服务端 pending 表共享

同一端点既是客户端又是服务端时，若两套 req_id 空间独立，分配器可能发出重复 req_id，
响应将无法配对。

因此：**req_id 在端点内唯一**。`mrpc_endpoint_alloc_req_id()` 必须同时避开
「客户端在途表」与「服务端 pending 表」。

已有的 `pending_req_id[] / pending_ctx[] / pending_used[]` 语义是
「本端点作为服务器端时，待处理请求的 req_id」—— 保留原样，
客户端方向另加一张表，但**分配器共用**。

### 决策五：不改帧头长度

帧头已有 `msg_type`（REQUEST / RESPONSE / ERROR / ONEWAY）与 `req_id`，
方向靠类型区分、配对靠 req_id。**不需要新增任何字段**。
这正是当初把 `req_id` 与 `method_id` 分开设计的原因，现在正好兑现。

服务端推送所需的**方向位**借用 type 字节的空闲 bit6，同样不扩帧头（见 §5）。

## 2. C 侧契约

### 2.1 客户端编解码接口

`include/minirpc_client.h`：

```c
/*
 * 客户端编解码适配层（框架侧接口）。
 *
 * 与 Python 侧 ServiceCodec 对称：框架本体不认识任何具体服务，
 * 方法号与参数编码由调用方注入。实现通常由 IDL 生成器产出。
 */
typedef struct {
    /*
     * 方法的请求参数结构体大小（字节）。无参方法返回 0。
     * 未知方法必须返回 0 且不得越界写。
     */
    uint16_t (*args_size)(uint16_t method_id);

    /*
     * 请求参数结构体 → 字节。
     * 返回 MRPC_OK，out_len 写出实际字节数；空间不足返回 MRPC_ERR_NO_SPACE。
     */
    int (*encode_args)(uint16_t method_id, const void *args,
                       uint8_t *buf, uint16_t cap, uint16_t *out_len);

    /*
     * 响应字节 → 返回值结构体。
     * ret_cap 是目标缓冲容量，框架必须先按 ret_size 校验。
     */
    int (*decode_ret)(uint16_t method_id, const uint8_t *payload, uint16_t len,
                      void *ret, uint16_t ret_cap);

    /*
     * 返回值结构体大小（字节）。无返回值的方法返回 0。
     */
    uint16_t (*ret_size)(uint16_t method_id);

    /*
     * 该方法能否按内存镜像直投（LAYOUT）。
     * 1 = 参数与返回值均为有界字段，可直投；0 = 只能用 WIRE。
     * 与 mrpc_method_entry.layout_capable 同义。
     */
    uint8_t (*layout_capable)(uint16_t method_id);
} mrpc_client_codec;
```

**框架不信任这些回调**：所有返回的长度都要经过框架的容量校验，
任何写入前必须确认 `size <= cap`。

### 2.2 客户端在途表

```c
typedef struct {
    uint8_t  used;
    uint16_t req_id;
    uint16_t method_id;
    uint32_t deadline_ms;
    void    *ctx;          /* 调用方上下文 */
    mrpc_call_cb cb;       /* 完成回调 */
} mrpc_inflight_entry;
```

挂在 `struct mrpc_endpoint` 上，容量 `MRPC_MAX_PENDING`（复用现有旋钮，
语义一致：同一端点同时在途的服务端请求与客户端请求总数上限）。

槽位的占用标记是条目内的 `used` 字段（单一事实源），不另设一份平行的占用数组，
避免两份状态不同步。

### 2.3 公开 API

```c
/* 异步发起一次调用。立即返回，不阻塞。
 *
 * args      请求参数结构体指针（由 codec 的 args_size 决定大小）；NULL 表示无参
 * timeout_ms 超时时限；0 表示用端点默认值
 *
 * 返回 MRPC_OK 并在 *out_req_id 写出 req_id；
 * 在途表满返回 MRPC_ERR_NO_SPACE。
 */
int mrpc_call_async(mrpc_endpoint *ep, uint16_t method_id,
                    const void *args,
                    mrpc_call_cb cb, void *ctx,
                    uint32_t timeout_ms,
                    uint16_t *out_req_id);

/* 回调结果。payload 仅在回调执行期间有效。 */
typedef struct {
    mrpc_endpoint *ep;
    uint16_t req_id;
    uint16_t method_id;
    int      status;       /* MRPC_OK / MRPC_ERR_TIMEOUT / 对端返回的错误码 */
    const uint8_t *payload;/* 响应 payload，status==MRPC_OK 时有效 */
    uint16_t payload_len;
    void    *ctx;
} mrpc_call_result;

typedef void (*mrpc_call_cb)(const mrpc_call_result *r);

/* 便利函数：在回调里把 payload 解码成返回值结构体。
 * 返回 MRPC_OK / MRPC_ERR_DECODE / MRPC_ERR_NO_SPACE。
 */
int mrpc_client_decode_ret(const mrpc_endpoint *ep, uint16_t method_id,
                            const uint8_t *payload, uint16_t len,
                            void *ret, uint16_t ret_cap);
```

### 2.4 端点结构新增字段

```c
struct mrpc_endpoint {
    /* ... 既有字段不动 ... */

    /* 客户端方向的在途请求表 */
    mrpc_inflight_entry inflight[MRPC_MAX_PENDING];

    /* 客户端编解码适配层（NULL = 本端点不做客户端） */
    const mrpc_client_codec *client_codec;

    /* 客户端调用默认超时（毫秒）。0 = 使用编译期默认 MRPC_DEFAULT_CALL_TIMEOUT_MS */
    uint32_t call_timeout_ms;
};
```

### 2.5 分流改动（`mrpc_dispatch_view`）

`MRPC_MSG_RESPONSE` / `MRPC_MSG_ERROR` 分支的查找顺序改为：

1. 转发映射表 `fwd`（从核回给主核的响应走这条）
2. **客户端在途表**（本端点作为客户端发起的调用，响应直接回到本端点）
3. 服务端 pending 表 `mrpc_endpoint_find`（既有行为）

命中客户端在途表时：

- 摘除在途条目
- 组装 `mrpc_call_result`，`status` = `MRPC_OK`（RESPONSE）或对端错误码（ERROR）
- `payload` 指向帧内 payload（**在回调返回前有效**）
- 调用 `cb`
- 返回 `MRPC_OK`

### 2.6 超时回收

超时回收归**时间路径**：每轮 tick 结束后扫描在途表，
超时条目摘除并以 `status = MRPC_ERR_TIMEOUT` 触发回调。

时间基准：沿用 `mrpc_forward_expire` 的 `uint32_t now_ms` 毫秒时钟风格
（`(int32_t)(now - deadline) >= 0`）。端点时钟由上层周期性刷新
（`mrpc_endpoint_set_time(ep, now_ms)`），与 `mrpc_forward_expire` 的既有风格一致，
不引入新的时钟依赖。

### 2.7 LAYOUT 直投

客户端发起时同样做编码选择：
`layout_capable(method_id) ∧ 链路协商 layout_ok` → LAYOUT
（payload 即 args 结构体内存镜像），否则 WIRE。
`mrpc_codec_select(&ep->neg, capable)` 已经封装了这个规则，直接复用。

注意：LAYOUT 直投时 payload 长度必须严格等于 `args_size(method_id)`。

## 3. Python 侧契约

### 3.1 `ServiceCodec` 扩展

服务端需要「payload → 参数」与「返回值 → bytes」，既有 Protocol 只有
`pack_args` / `unpack_ret`。

**不直接改 Protocol 的必选方法**（那会破坏现有客户端侧实现），
而是新增两个可选方法，由 `RpcServer` 在构造时检查：

```python
@runtime_checkable
class ServiceCodec(Protocol):
    method_ids: Mapping[str, int]
    def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes: ...
    def unpack_ret(self, method: str, data: bytes) -> Any: ...
    # 服务端需要（可选，RpcServer 构造时校验存在性）：
    #   def unpack_args(self, method: str, data: bytes) -> Mapping[str, Any]: ...
    #   def pack_ret(self, method: str, result: Any) -> bytes: ...
```

### 3.2 `python/minirpc/server.py`

```python
class RpcServer:
    """RPC 服务端。与 C 侧 mrpc_endpoint 的服务端方向对称。"""

    def __init__(self, link: Link, codec: ServiceCodec):
        """
        link  传输层（与客户端共用 Link 接口：send_frame / recv_frame）
        codec 必须提供 unpack_args 与 pack_ret
        """

    def register(self, method_name: str, impl: Callable[..., Any]) -> None:
        """注册方法。impl 的返回值会被 pack_ret 编码回响应。"""

    def send_push(self, method_name: str, result: Any = None) -> None:
        """向客户端推送一帧（服务端 → 客户端）。result 为 None → 空载荷。"""

    def poll(self) -> int:
        """收一帧 → 分发 → 回响应/错误。返回本轮处理的帧数（0 = 无数据）。"""

    def serve_forever(self) -> None:
        """循环 poll。"""

    def shutdown(self) -> None: ...
```

行为契约（**必须与 C 侧逐条对齐**，这是跨语言对拍的基础）：

| 场景 | 行为 |
|---|---|
| 未知 method_id | 回 ERROR 帧，错误码 = `MRPC_ERR_UNKNOWN_METHOD` = -1 |
| `unpack_args` 失败 | 回 ERROR 帧，错误码 = `MRPC_ERR_DECODE` = -2 |
| `impl` 抛异常 | 回 ERROR 帧，错误码 = `MRPC_ERR_IMPL` = -6 |
| `impl` 正常返回 | 回 RESPONSE 帧，payload = `pack_ret(result)` |
| 无返回值方法 | 回 RESPONSE 帧，payload 长度为 0 |

### 3.3 ERROR 帧的 payload 编码

C 侧 `mrpc_send_error` 写的是 **2 字节小端 int16 错误码**。Python 侧必须完全一致：

```python
payload = struct.pack("<h", code)
```

### 3.4 导出

`python/minirpc/__init__.py` 增加导出 `RpcServer`。

## 4. 服务端推送（server → client）

推送复用 `ONEWAY` 帧类型，用 type 字节的 **bit6** 作方向位：

| bit6 | 语义 | 接收端行为 |
|---|---|---|
| 0 | 客户端 → 服务端的单向请求 | 查方法表、解码参数、**执行本地 impl**，不回响应 |
| 1 | 服务端 → 客户端的推送帧 | **不执行任何本地 impl**，只把载荷交给 `on_push` 回调 |

**为什么必须加方向位**：ONEWAY 原本只有一种语义，接收端会执行本地 impl。
若服务端推送也用裸 ONEWAY，客户端会把它当成「客户端发来的单向请求」去执行 ——
语义完全错位。

**载荷语义与响应帧一致**：结果结构体的编码字节。
服务端用方法表的 `encode` 编，客户端用 `decode_ret` / `unpack_ret` 解。

**推送帧固定走 WIRE**，不参与 LAYOUT 协商 —— 客户端的 `decode_ret` 只处理线格式，
带 LAYOUT 标志会被误解。

**`req_id` 恒为 0**（推送没有请求-响应配对）。
这条约束让接收端能在 req_id 匹配与滞留响应归档**之前**拦截推送帧，
否则 `req_id=0` 会被误当成滞留响应存进归档表，挤占响应位且永远不会被消费。

### 4.1 C 侧 API

```c
/* 发一帧推送。result / m 传 NULL → 空载荷通知。 */
int mrpc_send_push(mrpc_endpoint *ep, uint16_t method_id,
                   const void *result, const mrpc_method_entry *m);

/* 端点级推送回调（与 on_response 并列）。 */
typedef void (*mrpc_push_handler)(mrpc_endpoint *ep, uint16_t method_id,
                                   const uint8_t *payload, uint16_t payload_len);

/* 接收端投递入口（框架内部使用，移植方通常不直接调）。 */
int mrpc_client_deliver_push(mrpc_endpoint *ep, uint16_t method_id,
                              const uint8_t *payload, uint16_t payload_len);
```

约束：

- 载荷指针**仅在回调执行期间有效**，需要保留请自行拷贝。
- 发送走与响应同一个入口（`mrpc_async_tx_send`）：异步开启时进端点发送队列，
  保证同一端点单写者、整帧有序、不会与响应字节交织。
- 端点**没注册** `on_push` 时，推送帧被安静丢弃（不崩、不误执行）。

### 4.2 Python 侧 API

```python
# 接收：客户端
client = RpcClient(link, codec, on_push=on_push)
client.set_push_handler(handler)   # 运行期设置/清除

# 发送：服务端
server.send_push("Device.notify", result={"battery": 88})
```

`RpcClient.poll()` 是推送的**主动排空入口** —— 推送不需要客户端发起请求，
若没有 poll，推送帧会滞留在解析器缓冲里直到下一次 `call()` 才被处理。

## 5. 帧头位定义（不扩帧头）

```
bit7   MRPC_FRAME_FLAG_LAYOUT   编码标志（WIRE 线格式 / LAYOUT 内存镜像）
bit6   MRPC_FRAME_FLAG_PUSH     方向位（服务端 → 客户端推送）
bit0-5 帧类型（MRPC_FRAME_TYPE_MASK = 0x3F）
```

标志位合集为 `MRPC_FRAME_FLAGS_MASK`，组帧 / 解帧时按该掩码透传。
帧头保持 12 字节不变。

## 6. 跨语言对拍要求

帧解析层的差分测试见 `tests/test_frame_diff.py`。端点语义也纳入差分：

同一段请求/响应字节流序列，分别喂 C 侧端点与 Python 侧端点，断言以下行为一致：

1. **方法号路由**：同一个 method_id，两侧路由到同一实现。
2. **req_id 配对**：响应按 req_id 回填到正确的调用；不匹配的 req_id 被忽略而非错配。
3. **错误码**：未知方法 / 解码失败 / 实现失败，三种错误码两侧完全相同。
4. **ERROR payload 编码**：2 字节小端 int16，逐字节一致。
5. **超时行为**：超时后调用被回收，同 req_id 后续不产生幽灵回调。
6. **推送方向**：PUSH 位置位的帧两侧都不执行本地 impl，载荷投递到回调；
   `req_id=0` 不进滞留响应归档。

对拍载体：C 侧 harness（`tests/endpoint_diff_harness.c`）输出规范化文本，
Python 侧解析并比对，纳入 `tools/build.sh` 门禁。

**门禁强度用变异测试自证**：构造若干变异（改错错误码、错配 req_id、漏回收超时），
确认对拍能全部抓出，且对照组通过。
脚本见 `tools/mutation_check_bidir.sh`。

## 7. 验收标准

| # | 标准 | 验证方式 |
|---|---|---|
| A1 | C 客户端调用 C 服务端成功 | 新增 C 测试 |
| A2 | C 客户端调用 Python 服务端成功 | 跨语言端到端用例 |
| A3 | Python 客户端调用 C 服务端成功 | 跨语言端到端用例 |
| A4 | Python 客户端调用 Python 服务端成功 | 新增 Python 测试 |
| A5 | 同进程同时做客户端与服务端，req_id 不碰撞 | 新增测试 |
| A6 | 三种错误路径两侧错误码一致 | 对拍用例 |
| A7 | 超时回收正确，无幽灵回调 | 对拍用例 + C 测试 |
| A8 | LAYOUT 直投在客户端方向可用且与 WIRE 等价 | 两种编码各跑一遍对拍 |
| A9 | 端点语义对拍纳入 `tools/build.sh` 门禁，0 分叉 | 门禁输出 |
| A10 | 变异测试自证门禁有效 | 变异全部被抓 + 对照组通过 |
| A11 | `bash tools/build.sh` 全绿 | 门禁输出 |
| A12 | ASAN/UBSAN 无告警 | 门禁输出 |
| A13 | 服务端推送帧方向位正确、不触发本地 impl | `tests/test_push.c` / `tests/test_python_push.py` |
| A14 | 推送与 C 侧帧字节一致 | `tests/test_python_push.py` |

## 8. 不做（明确排除，避免范围蔓延）

- 不改帧头长度
- 不改 `mrpc_method_entry` 的服务端语义
- 不引入动态内存（C 侧全程静态分配，与现有内存模型一致）
- 不引入新的第三方依赖
- 不把生成物重新拉回框架依赖链

## 9. 风险

| 风险 | 缓解 |
|---|---|
| 客户端在途表与服务端 pending 表共用 req_id 空间，分配器改动波及服务端 | 分配器改为「扫描两张表」，服务端行为不变；新增回归测试覆盖服务端分配路径 |
| LAYOUT 直投在客户端方向的长度校验遗漏 → 写穿 | 严格校验 `payload_len == args_size`，不等即退回 WIRE 或拒绝 |
| 回调里 payload 失效导致用户误用 | 契约文档明确 + 便利函数 `mrpc_client_decode_ret` + 测试用例演示正确用法 |
| 对拍门禁强度不足 | 强制变异测试自证（验收标准 A10） |
| 推送帧 `req_id=0` 被误当成滞留响应归档 | 在归档之前拦截推送帧；`tests/test_python_push.py` 的 PP5 用例专钉这一点 |
