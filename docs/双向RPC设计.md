# 双向 RPC 设计契约（C 客户端 / Python 服务端）

> 本文件是**设计契约**，由维护方编写，作为实现者的唯一依据。
> 实现与本文档冲突时，以本文档为准；发现文档有错，先改文档再改代码。
>
> 前置依赖：P0/P1 缺陷修复全部落地并通过门禁。

## 0. 为什么需要这份文档

当前框架两侧各缺一半：

| | 服务端 | 客户端 |
|---|---|---|
| **C** | 有（`mrpc_dispatch` / `mrpc_send_response` / `mrpc_endpoint_poll` / 转发表） | **无** |
| **Python** | **无** | 有（`RpcClient` / `Link`） |

补齐后同一进程可同时扮演两侧，且两侧的端点语义可跨语言对拍。

**贯穿全文的第一原则**：框架本体（`include/` + `src/` + `python/minirpc`）**不依赖任何具体 IDL 及其生成产物**。方法号、参数编码、返回值解码全部由调用方注入。这条约束来自《决策-2026-12-06-核间零拷贝与类型化传输层》与《经验-框架本体与IDL解耦的ServiceCodec模式》，Python 侧已有 `ServiceCodec` 作为范例，C 侧必须对称地补上。

## 1. 设计决策（已拍板，不再讨论）

### 决策一：C 侧客户端编解码走注入式接口，不扩生成物

C 侧服务端方向已有 `mrpc_method_entry`（由生成物产出），含 `decode`（payload→args）与 `encode`（result→payload）。

但客户端方向需要的是**反过来的两个函数**：请求 args→bytes、响应 bytes→ret。服务端方法表里的 `encode` 是 ret→bytes，拿来编请求参数并不成立（参数与返回值是不同消息类型）。

因此**不复用 `mrpc_method_entry`**，改为新增注入式接口 `mrpc_client_codec`，与 Python 的 `ServiceCodec` 严格对称：

| 概念 | Python | C |
|---|---|---|
| 方法号映射 | `ServiceCodec.method_ids` | `mrpc_client_codec` 逐方法查询（见 §2.1） |
| 参数打包 | `pack_args` | `encode_args` |
| 参数解包（服务端需要） | `unpack_args`（**待补**） | 服务端已有 `mrpc_method_entry.decode` |
| 返回值解包 | `unpack_ret` | `decode_ret` |
| 返回值打包（服务端需要） | `pack_ret`（**待补**） | 服务端已有 `mrpc_method_entry.encode` |

> **注意**：`mrpc_method_entry` 仍在服务端方向原样保留，不动它。

### 决策二：C 侧只提供异步调用，不提供阻塞同步版

嵌入式/RTOS 场景阻塞会挂住任务。C 侧只给 `mrpc_call_async`，由 `mrpc_endpoint_poll` 驱动回调。同步语义由 Python 侧提供（Python 有线程与选择器）。

### 决策三：异步回调收到**原始 payload**，不做自动解码

理由：`ret_buf` 若由调用方在发起时提供，其生命周期要跨越回调触发时刻，极易变成悬垂指针 —— 这类问题的近亲正是 P1 要修的 M-1（滞留帧导致响应错配）。

约定与 `mrpc_frame_view` 一致：**payload 在回调执行期间有效，回调返回后失效**。需要留存由调用方自行拷贝。

框架另提供便利函数 `mrpc_client_decode_ret()`，让调用方在回调里一行完成解码。

### 决策四：req_id 空间在端点内统一，客户端在途表与服务端 pending 表共享

同一端点既是客户端又是服务端时，若两套 req_id 空间独立，分配器可能发出重复 req_id，响应将无法配对。

因此：**req_id 在端点内唯一**。`mrpc_endpoint_alloc_req_id()` 必须同时避开「客户端在途表」与「服务端 pending 表」。

已有的 `pending_req_id[] / pending_ctx[] / pending_used[]` 语义是「本端点作为服务器端时，待处理请求的 req_id」—— 保留原样，客户端方向另加一张表，但**分配器共用**。

### 决策五：不改帧格式

帧头已有 `msg_type`（REQUEST / RESPONSE / ERROR / ONEWAY）与 `req_id`，方向靠类型区分、配对靠 req_id。**不需要新增任何字段**。这正是当初把 `req_id` 与 `method_id` 分开设计的原因，现在正好兑现。

## 2. C 侧契约

### 2.1 客户端编解码接口

新增文件 `include/minirpc_client.h`：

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

**框架不信任这些回调**：所有返回的长度都要经过框架的容量校验，任何写入前必须确认 `size <= cap`。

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

挂在 `struct mrpc_endpoint` 上，容量 `MRPC_MAX_PENDING`（复用现有旋钮，语义一致：同一端点同时在途的服务端请求与客户端请求总数上限）。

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
    /* ... 现有字段不动 ... */

    /* 客户端方向的在途请求表 */
    mrpc_inflight_entry inflight[MRPC_MAX_PENDING];
    uint8_t inflight_used[MRPC_MAX_PENDING];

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
3. 服务端 pending 表 `mrpc_endpoint_find`（现有行为）

命中客户端在途表时：
- 摘除在途条目
- 组装 `mrpc_call_result`，`status` = `MRPC_OK`（RESPONSE）或对端错误码（ERROR）
- `payload` 指向帧内 payload（**在回调返回前有效**）
- 调用 `cb`
- 返回 `MRPC_OK`

### 2.6 超时回收（`mrpc_endpoint_poll`）

每轮 poll 结束后扫描在途表，超时条目摘除并以 `status = MRPC_ERR_TIMEOUT` 触发回调。

时间基准：沿用现有 `mrpc_forward_expire` 的 `uint32_t now_ms` 毫秒时钟风格（`(int32_t)(now - deadline) >= 0`）。**端点需要能拿到当前时间** —— 现有 `mrpc_forward_expire` 由调用方传入 `now_ms`，沿用同样风格：`mrpc_endpoint_poll` 增加一个带 `now_ms` 的变体，或在端点上存一个由上层周期性更新的 `now_ms` 字段。

> **实现选择**：采用端点上的 `uint32_t now_ms` 字段，由上层周期性刷新（`mrpc_endpoint_set_time(ep, now_ms)`）。理由是与 `mrpc_forward_expire` 的既有风格一致，且不引入新的时钟依赖。

### 2.7 LAYOUT 直投

客户端发起时同样做编码选择：`layout_capable(method_id) ∧ 链路协商 layout_ok` → LAYOUT（payload 即 args 结构体内存镜像），否则 WIRE。

`mrpc_codec_select(&ep->neg, capable)` 已经封装了这个规则，直接复用。

注意：LAYOUT 直投时 payload 长度必须严格等于 `args_size(method_id)`。

## 3. Python 侧契约

### 3.1 `ServiceCodec` 扩展

服务端需要「payload → 参数」与「返回值 → bytes」，现有 Protocol 只有 `pack_args` / `unpack_ret`。

**不直接改 Protocol 的必选方法**（那会破坏现有客户端侧实现），而是新增两个可选方法，由 `RpcServer` 在构造时检查：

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

### 3.2 新增 `python/minirpc/server.py`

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

> P1 正在修 M-2（错误码符号丢失），修完后两侧编码一致。本条以 P1 落地后的实现为准。

### 3.4 导出

`python/minirpc/__init__.py` 增加导出 `RpcServer`。

## 4. 跨语言对拍要求

帧解析层的差分测试已在 P0 建立（`tests/test_frame_diff.py`）。本阶段把**端点语义**也纳入差分：

同一段请求/响应字节流序列，分别喂 C 侧端点与 Python 侧端点，断言以下行为一致：

1. **方法号路由**：同一个 method_id，两侧路由到同一实现。
2. **req_id 配对**：响应按 req_id 回填到正确的调用；不匹配的 req_id 被忽略而非错配。
3. **错误码**：未知方法 / 解码失败 / 实现失败，三种错误码两侧完全相同。
4. **ERROR payload 编码**：2 字节小端 int16，逐字节一致。
5. **超时行为**：超时后调用被回收，同 req_id 后续不产生幽灵回调。

对拍载体沿用 P0 的形态：C 侧 harness（`tests/endpoint_diff_harness.c`）输出规范化文本，Python 侧解析并比对，纳入 `tools/build.sh` 门禁。

**门禁强度必须用变异测试自证**（P0 沉淀的方法论）：构造若干变异（改错错误码、错配 req_id、漏回收超时），确认对拍能全部抓出，且对照组通过。

## 5. 验收标准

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

## 6. 不做（明确排除，避免范围蔓延）

- 不改帧格式（决策五）
- 不改 `mrpc_method_entry` 的服务端语义
- 不引入动态内存（C 侧全程静态分配，与现有内存模型一致）
- 不引入新的第三方依赖
- 不把生成物重新拉回框架依赖链
- 不做 ESP32-C5 实测工程的接入（另立任务）

## 7. 风险

| 风险 | 缓解 |
|---|---|
| 客户端在途表与服务端 pending 表共用 req_id 空间，分配器改动波及服务端 | 分配器改为「扫描两张表」，服务端行为不变；新增回归测试覆盖服务端分配路径 |
| LAYOUT 直投在客户端方向的长度校验遗漏 → 写穿 | 严格校验 `payload_len == args_size`，不等即退回 WIRE 或拒绝 |
| 回调里 payload 失效导致用户误用 | 契约文档明确 + 便利函数 `mrpc_client_decode_ret` + 测试用例演示正确用法 |
| 对拍门禁强度不足（重蹈 P0 第一版覆辙） | 强制变异测试自证（验收标准 A10） |
