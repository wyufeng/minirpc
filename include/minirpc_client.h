/*
 * minirpc - 客户端方向（异步调用）的框架侧接口
 *
 * 为什么单独成文件
 * ----------------
 * 服务端方向的运行时在 minirpc.h；客户端方向是**另一侧的半张脸**：
 *   - 服务端用 mrpc_method_entry（生成物产出），语义是「payload → args」「result → payload」
 *   - 客户端要的是**反过来**的两个函数：「args → bytes」「bytes → ret」
 * 参数与返回值是不同消息类型，服务端方法表的 encode 拿来编请求参数并不成立，
 * 因此**不复用** mrpc_method_entry，改为新增注入式接口 mrpc_client_codec，
 * 与 Python 侧的 ServiceCodec 严格对称。
 *
 * 框架本体（include/ + src/）**不认识任何具体服务**：方法号、参数编码、
 * 返回值解码全部由调用方注入。本文件里的所有回调都是函数指针，
 * 没有任何一个指向 IDL 生成物。
 *
 * 内存模型：与核心运行时一致 —— 全静态分配，无动态内存，无 malloc。
 */

#ifndef MINIRPC_CLIENT_H
#define MINIRPC_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "minirpc_err.h"
#include "minirpc_frame.h"
#include "minirpc_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ 端点前置声明 */

/*
 * 端点结构体定义在 minirpc.h（服务端方向的运行时）。
 * 这里前置声明是因为客户端方向的 API 也要引用端点指针。
 *
 * typedef 只在本文件出现一次：minirpc.h 通过 #include "minirpc_client.h"
 * 获得它，不再重复声明 —— C99 下重复 typedef 是 -Wpedantic 警告。
 */
typedef struct mrpc_endpoint mrpc_endpoint;

/* ------------------------------------------------------------ 默认超时 */

/*
 * 客户端调用的默认超时（毫秒）。
 *
 * mrpc_call_async 的 timeout_ms 传 0 表示「用端点默认值」；
 * 端点的 call_timeout_ms 也为 0 时用本值。
 */
#ifndef MRPC_DEFAULT_CALL_TIMEOUT_MS
#define MRPC_DEFAULT_CALL_TIMEOUT_MS 3000u
#endif

/* ------------------------------------------------------------ 回调类型 */

/*
 * 调用结果。
 *
 * payload 指向帧内载荷，**仅在回调执行期间有效**，回调返回后即失效。
 * 需要留存由调用方自行拷贝。
 *
 * status：
 *   MRPC_OK        —— 正常响应，payload / payload_len 有效
 *   MRPC_ERR_TIMEOUT —— 调用超时（框架回收了在途条目）
 *   其他负值      —— 对端返回的错误码（ERROR 帧载荷里的 int16 小端错误码）
 */
typedef struct {
    mrpc_endpoint *ep;
    uint16_t req_id;
    uint16_t method_id;
    int status;
    const uint8_t *payload; /* 响应 payload，status==MRPC_OK 时有效 */
    uint16_t payload_len;
    void *ctx;              /* 发起调用时传入的上下文 */
} mrpc_call_result;

/* 完成回调 */
typedef void (*mrpc_call_cb)(const mrpc_call_result *r);

/* ------------------------------------------------------------ 推送回调 */

/*
 * 服务端推送（server → client）的接收回调。
 *
 * 推送帧是**服务端主动发起**的单向数据：没有对应的请求，也没有 req_id 配对。
 * 接收端**不会**执行任何本地实现（与普通 ONEWAY 请求相反 ——
 * 那个方向位为 0，接收端会查方法表并执行本地 impl）。
 *
 * payload 的语义与响应帧一致：**结果结构体的编码字节**
 * （服务端用方法表的 encode 编，客户端用 codec 的 decode_ret 解）。
 * 客户端可用 mrpc_client_decode_ret() 解码成结构体。
 *
 * payload 指向帧内缓冲，**仅在回调执行期间有效**，需要保留请自行拷贝。
 */
typedef void (*mrpc_push_handler)(mrpc_endpoint *ep, uint16_t method_id, const uint8_t *payload,
                                  uint16_t payload_len);

/* ------------------------------------------------------------ 在途表 */

/*
 * 客户端在途表条目。
 *
 * 与服务端方向「待处理请求表」（pending_req_id[]）是**两张不同的表**，
 * 但都是 req_id 键 —— 设计契约决策四要求 req_id 在端点内唯一，
 * 因此 req_id 分配器必须同时避开两张表。
 */
typedef struct {
    uint8_t used;         /* 1 = 该槽位在途 */
    uint16_t req_id;      /* 本端点分配的 req_id */
    uint16_t method_id;   /* 被调用的方法号 */
    uint32_t deadline_ms; /* 超时时刻（端点时钟） */
    void *ctx;            /* 调用方上下文 */
    mrpc_call_cb cb;      /* 完成回调 */
} mrpc_inflight_entry;

/* ------------------------------------------------------------ 注入式编解码接口 */

/*
 * 客户端编解码适配层（框架侧接口）。
 *
 * 与 Python 侧 ServiceCodec 对称：框架本体不认识任何具体服务，
 * 方法号与参数编码由调用方注入。实现通常由 IDL 生成器产出。
 *
 * 框架**不信任**这些回调：所有返回的长度都要经过框架的容量校验，
 * 任何写入前必须确认 size <= cap。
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
    int (*encode_args)(uint16_t method_id, const void *args, uint8_t *buf, uint16_t cap,
                       uint16_t *out_len);

    /*
     * 响应字节 → 返回值结构体。
     * ret_cap 是目标缓冲容量，框架必须先按 ret_size 校验。
     */
    int (*decode_ret)(uint16_t method_id, const uint8_t *payload, uint16_t len, void *ret,
                      uint16_t ret_cap);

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

/* ------------------------------------------------------------ 公开 API */

/*
 * 异步发起一次调用。立即返回，不阻塞。
 *
 * ep         端点；ep->client_codec 必须已注入（否则返回 MRPC_ERR_DISPATCH）
 * method_id  方法号
 * args       请求参数结构体指针（大小由 codec 的 args_size 决定）；NULL 表示无参
 * cb         完成回调；可为 NULL（此时仍会走完在途表与超时回收，只是不通知）
 * ctx        调用方上下文，回调时原样带回
 * timeout_ms 超时时限；0 表示用端点默认值（再退到 MRPC_DEFAULT_CALL_TIMEOUT_MS）
 * out_req_id 写出本次使用的 req_id（可为 NULL）
 *
 * 返回 MRPC_OK 并在 *out_req_id 写出 req_id；
 * 在途表满返回 MRPC_ERR_NO_SPACE；端点没有注入 codec 返回 MRPC_ERR_DISPATCH。
 */
int mrpc_call_async(mrpc_endpoint *ep, uint16_t method_id, const void *args, mrpc_call_cb cb,
                    void *ctx, uint32_t timeout_ms, uint16_t *out_req_id);

/*
 * 便利函数：在回调里把 payload 解码成返回值结构体。
 *
 * 框架先按 codec 的 ret_size 校验目标缓冲容量（装不下返回 MRPC_ERR_NO_SPACE），
 * 再调用 codec 的 decode_ret。返回 MRPC_OK / MRPC_ERR_DECODE / MRPC_ERR_NO_SPACE。
 */
int mrpc_client_decode_ret(const mrpc_endpoint *ep, uint16_t method_id, const uint8_t *payload,
                            uint16_t len, void *ret, uint16_t ret_cap);

/*
 * 刷新端点时钟（毫秒）。
 *
 * 框架不自带时钟：超时回收沿用 mrpc_forward_expire 的既有风格 ——
 * 由上层周期性调用本函数把 now_ms 推进端点。
 * 时间基准是 uint32 毫秒计数器的差值比较：(int32_t)(now - deadline) >= 0。
 */
void mrpc_endpoint_set_time(mrpc_endpoint *ep, uint32_t now_ms);

/* ------------------------------------------------------------ 框架内部接口 */

/*
 * 以下函数供核心运行时使用（分流与 req_id 分配），不属于对外 API，
 * 但需要跨编译单元，因此声明在此。

 * 取出一个在途条目并摘除（原子操作）。找到返回 1，否则返回 0。
 */
int mrpc_client_inflight_take(mrpc_endpoint *ep, uint16_t req_id, mrpc_inflight_entry *out);

/*
 * 把 RESPONSE / ERROR 帧交给客户端在途表里对应的调用。
 *
 * 返回 1 = 已由某个完成回调消费；0 = 没有匹配的在途条目
 * （调用方应继续走服务端 pending 表的逻辑）。
 */
int mrpc_client_deliver_response(mrpc_endpoint *ep, uint16_t req_id, mrpc_msg_type type,
                                  const uint8_t *payload, uint16_t payload_len);

/*
 * 把一个**推送帧**（服务端 → 客户端）交给端点上的推送回调。
 *
 * 与 mrpc_client_deliver_response 的区别：
 *   - 推送帧没有 req_id 配对，不查在途表；
 *   - 推送帧绝不触发本地 impl（那是普通 ONEWAY 请求的语义）。
 *
 * 返回 1 = 已投递给推送回调；0 = 端点没有设置推送回调（帧被丢弃）。
 */
int mrpc_client_deliver_push(mrpc_endpoint *ep, uint16_t method_id, const uint8_t *payload,
                              uint16_t payload_len);

/* 该 req_id 是否在客户端在途表里（req_id 分配器必须避开它） */
int mrpc_client_req_id_in_use(const mrpc_endpoint *ep, uint16_t req_id);

/* 在途条目计数 */
int mrpc_client_inflight_count(const mrpc_endpoint *ep);

/* 扫描在途表，回收超时条目并以 status=MRPC_ERR_TIMEOUT 触发回调。返回回收条数。 */
int mrpc_client_expire(mrpc_endpoint *ep);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_CLIENT_H */
