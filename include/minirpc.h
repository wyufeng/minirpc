/*
 * minirpc - 核心运行时
 *
 * 职责：
 *   1. 端点（Endpoint）管理：每个物理链路一个端点，各自独立的 req_id 空间
 *   2. 请求分发：收到 REQUEST → 查方法表 → 本地执行 或 转发到目标端点
 *   3. req_id 配对：响应按 req_id 找回原请求
 *   4. 转发映射：主核作为网关时，主控端点的 req_id 与从控端点的 req_id 相互重映射
 *
 * 内存模型：
 *   - 全部静态分配，无动态内存，无 malloc
 *   - 单线程/单任务使用；跨线程使用时由上层加锁
 *   - 共享内存链路的 spinlock 与 IPI 由传输层实现负责，本层不感知
 */

#ifndef MINIRPC_H
#define MINIRPC_H

#include <stddef.h>
#include <stdint.h>

#include "minirpc_err.h"
#include "minirpc_frame.h"
#include "minirpc_link.h"

/*
 * OSAL 抽象层（mrpc_osal_ops vtable）：并行调用异步化的移植接口。
 *
 * 形状与 mrpc_link_ops 同构（函数指针 vtable 注入），框架本体不依赖任何
 * 具体 OS/RTOS。依据：docs/并行调用异步化设计.md §2。
 */
#include "minirpc_osal.h"

/*
 * 客户端方向（异步调用）的接口：mrpc_client_codec / mrpc_call_async /
 * 在途表 / mrpc_endpoint_set_time。
 *
 * 它同时提供 mrpc_endpoint 的前置 typedef（minirpc_client.h 里只声明一次，
 * 避免 C99 重复 typedef 告警）。
 */
#include "minirpc_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 错误码见 minirpc_err.h */

/* 转发表容量：一个端点最多同时挂多少个待转发请求 */
#ifndef MRPC_MAX_FORWARD
#define MRPC_MAX_FORWARD 16u
#endif

/* 同时在途请求上限 */
#ifndef MRPC_MAX_PENDING
#define MRPC_MAX_PENDING 16u
#endif

/*
 * 方法结构体的最大字节数（请求/响应消息结构体）。
 *
 * 这是「方法表允许的上限」：方法表里声明的 args_size / ret_size /
 * layout_args_size / layout_ret_size 一旦超过本值，运行时会直接拒绝该方法
 * （MRPC_ERR_NO_SPACE），绝不会把栈写穿。
 *
 * 需要更大的结构体时，在编译期覆盖：-DMRPC_MAX_STRUCT_SIZE=1024
 * （注意：暂存区在栈上，太大时要评估任务的栈预算）。
 */
#ifndef MRPC_MAX_STRUCT_SIZE
#define MRPC_MAX_STRUCT_SIZE 256u
#endif

/*
 * 解码暂存区的实际容量（字节）。
 *
 * 这是「暂存区真实有多大」，与 MRPC_MAX_STRUCT_SIZE 是**两个独立的旋钮**：
 *   - MRPC_SCRATCH_BYTES   决定暂存区实际分配多少字节
 *   - MRPC_MAX_STRUCT_SIZE 决定允许多大的消息结构体
 *
 * 编译期有一条断言把两者绑在一起：MRPC_SCRATCH_BYTES >= MRPC_MAX_STRUCT_SIZE。
 * 只调大 MRPC_MAX_STRUCT_SIZE 而忘了调大 MRPC_SCRATCH_BYTES，编译直接失败——
 * 这正是 S-3 的根因（暂存区按帧长分配 244 字节，却要装 512 字节的结构体）。
 *
 * 需要更大时在编译期覆盖：-DMRPC_SCRATCH_BYTES=1024
 */
#ifndef MRPC_SCRATCH_BYTES
#define MRPC_SCRATCH_BYTES 256u
#endif

/* ------------------------------------------------------------ 异步并行能力 */

/*
 * 异步并行能力开关。
 *
 * 未定义或 0：异步相关代码**完全不编入**，产物与同步框架等价，
 *             端点上连 job 池字段都不存在（零内存成本）。
 * 1：编入异步路径；是否真的异步还取决于端点是否注入了 OSAL
 *    （未注入时异步方法同步执行，行为完全等价）。
 *
 * 依据：docs/并行调用异步化设计.md §6。
 */
#ifndef MRPC_ENABLE_ASYNC
#define MRPC_ENABLE_ASYNC 0
#endif

/*
 * 异步 job 池容量：同一端点最多同时有多少个异步方法在跑。
 *
 * 这是**上限**，实际并发由 OSAL 侧的 worker 数量与业务资源决定。
 * 编译期覆盖：-DMRPC_MAX_ASYNC_JOBS=8
 */
#ifndef MRPC_MAX_ASYNC_JOBS
#define MRPC_MAX_ASYNC_JOBS 4u
#endif

/*
 * 异步 job 的默认超时（毫秒）。
 *
 * 端点可用 mrpc_endpoint_set_async_timeout() 覆盖；0 = 使用本值。
 * 超时后框架回 MRPC_ERR_TIMEOUT 错误帧（不静默丢弃）。
 */
#ifndef MRPC_DEFAULT_ASYNC_TIMEOUT_MS
#define MRPC_DEFAULT_ASYNC_TIMEOUT_MS 5000u
#endif

#if MRPC_ENABLE_ASYNC

/* 异步 job 的状态机取值（见 docs/并行调用异步化设计.md §4.3） */
#define MRPC_ASYNC_FREE 0u    /* 空闲槽位 */
#define MRPC_ASYNC_QUEUED 1u  /* 已投递，等待 worker 接手 */
#define MRPC_ASYNC_RUNNING 2u /* worker 正在执行 impl */
#define MRPC_ASYNC_READY 3u   /* worker 已写完 ret，等 poll 线程回包 */
#define MRPC_ASYNC_TIMEOUT 4u /* 已判超时并回过错误帧，等 worker 收尾 */

/*
 * 异步 job。
 *
 * 生命周期：FREE → QUEUED → RUNNING → READY →（回包）→ FREE
 *                                    ↘ TIMEOUT →（回错误帧）→ 等 worker_done → FREE
 *
 * 线程模型（见设计契约 §2.3）：
 *   - 槽位的分配 / 释放：poll 线程独占
 *   - args / ret：worker 独占写入，poll 线程只读
 *   - state / worker_done：双方读写，靠 OSAL 的 lock/unlock 保证可见性
 */
typedef struct mrpc_async_job {
    uint8_t state;       /* MRPC_ASYNC_* */
    uint8_t worker_done; /* worker 是否已写完 ret 并置位（1 = 是） */
    uint16_t method_id;
    uint16_t req_id;
    uint32_t deadline_ms;

    /* impl 的返回值：MRPC_OK = 成功，其余作为错误码回给对端 */
    int rc;

    /*
     * 所属端点（worker 需要它来取 OSAL 的 lock/unlock 做屏障）。
     * 设计契约 §5.1 的结构体清单里没有这一项 —— 它是本实现的补充。
     */
    mrpc_endpoint *ep;

    /*
     * 参数与返回值的暂存副本。
     * 尺寸取 MRPC_MAX_STRUCT_SIZE（与框架现有上限一致）。
     */
    uint8_t args[MRPC_MAX_STRUCT_SIZE];
    uint8_t ret[MRPC_MAX_STRUCT_SIZE];
} mrpc_async_job;

#endif /* MRPC_ENABLE_ASYNC */

/* ------------------------------------------------------------ 传输层接口 */

/* 链路抽象与传输层接口见 minirpc_link.h（帧视图 / 编码协商 / 握手） */

/* ------------------------------------------------------------ 端点 */

/* 转发目标描述：请求需要转发到哪个端点 */
typedef struct {
    mrpc_endpoint *target; /* 目标端点 */
    uint16_t target_method_id; /* 在目标端点上的方法 ID（可与本地不同） */
} mrpc_forward_route;

/* 路由回调：决定某个方法应该转发到哪里 */
typedef int (*mrpc_route_fn)(uint16_t method_id, mrpc_forward_route *out_route);

/*
 * 响应投递回调。
 *
 * 收到属于本端点的 RESPONSE / ERROR 帧时调用，payload 是该响应的载荷。
 *
 * ctx 是发起请求时用 mrpc_endpoint_track() 登记的上下文；
 * payload 指向链路内部缓冲，**仅在回调期间有效**，需要保留请自行拷贝。
 */
typedef void (*mrpc_response_handler)(mrpc_endpoint *ep, void *ctx, uint16_t method_id, uint16_t req_id,
                                      mrpc_msg_type type, const uint8_t *payload, uint16_t payload_len);

struct mrpc_endpoint {
    const char *name;
    mrpc_link *link;
    const mrpc_link_ops *ops;

    /* 链路级协商状态：能力位与布局哈希（LAYOUT 可用性由此决定） */
    mrpc_negotiation neg;

    /* 本端点的 req_id 空间（端点私有） */
    uint16_t next_req_id;

    /* 本端点作为「服务器端」时，待处理请求的 req_id */
    uint16_t pending_req_id[MRPC_MAX_PENDING];
    void *pending_ctx[MRPC_MAX_PENDING];
    uint8_t pending_used[MRPC_MAX_PENDING];

    /* 路由回调：为 NULL 表示本端点不做转发 */
    mrpc_route_fn route;

    /*
     * 响应投递回调：为 NULL 表示不投递（框架只做 req_id 配对，载荷由调用方自己取）。
     *
     * 这是「响应内容投递路径」：框架收到响应后不再把载荷丢掉，
     * 而是按 req_id 找回原请求的 ctx 并回调出去。
     */
    mrpc_response_handler on_response;

    /* ------------------------------------------------------------ 客户端方向 */

    /*
     * 客户端在途表：本端点作为**客户端**发起、尚未收到响应的调用。
     *
     * 与上面的 pending_* 表是两张不同的表（pending_* 是「本端点作为服务端
     * 时待处理的请求」），但都是 req_id 键 —— 设计契约决策四要求
     * req_id 在端点内唯一，所以 mrpc_endpoint_alloc_req_id() 必须同时避开两张表。
     *
     * 容量复用 MRPC_MAX_PENDING：语义一致 —— 同一端点同时在途的
     * 服务端请求与客户端请求总数上限。
     *
     * 槽位的占用标记是条目内的 used 字段（单一事实源），
     * 不再另设一份平行的 inflight_used[] 数组，避免两份状态不同步。
     */
    mrpc_inflight_entry inflight[MRPC_MAX_PENDING];

    /* 客户端编解码适配层（NULL = 本端点不做客户端） */
    const mrpc_client_codec *client_codec;

    /* 客户端调用默认超时（毫秒）。0 = 使用编译期默认 MRPC_DEFAULT_CALL_TIMEOUT_MS */
    uint32_t call_timeout_ms;

    /* 端点时钟（毫秒）：由上层用 mrpc_endpoint_set_time() 周期性刷新 */
    uint32_t now_ms;

    /* ------------------------------------------------------------ 异步并行 */

    /*
     * OSAL 抽象层（NULL = 本端点不做异步，异步方法同步执行）。
     *
     * 生命周期由调用方保证（框架只存指针）。
     */
    const mrpc_osal_ops *osal;

    /*
     * 传给 osal 回调的私有上下文。
     *
     * 单独一个字段而不是塞进 mrpc_osal_ops，是为了让**多个端点可以共用同一份
     * OSAL 实现**（函数指针 vtable 一份，user 各不相同）。
     */
    void *osal_user;

    /* 异步 job 的默认超时（毫秒）。0 = 使用编译期默认 MRPC_DEFAULT_ASYNC_TIMEOUT_MS */
    uint32_t async_timeout_ms;

#if MRPC_ENABLE_ASYNC
    /* 异步 job 池（宏关闭时该字段完全不编入，零内存成本） */
    mrpc_async_job jobs[MRPC_MAX_ASYNC_JOBS];
#endif
};

/*
 * 初始化端点。
 *
 * local_layout_hash 传本端的消息布局哈希（两侧一致才允许 LAYOUT 直投）。
 * **传 0 不等于「用生成器默认值」**——核心层不依赖生成代码，0 就是 0，
 * 会对端哈希必然不一致，协商结果 layout_ok=0，即只走 WIRE。
 * 想启用 LAYOUT 必须显式传 MRPC_LAYOUT_HASH：
 *     mrpc_endpoint_init_ex(ep, "ep", link, ops, MRPC_LAYOUT_HASH);
 */
void mrpc_endpoint_init(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                         const mrpc_link_ops *ops);
void mrpc_endpoint_init_ex(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                           const mrpc_link_ops *ops, uint32_t local_layout_hash);

/*
 * 初始化一个**同时具备客户端能力**的端点。
 *
 * 这是 mrpc_endpoint_init_ex 的变体：额外注入客户端编解码适配层。
 * 旧的 init / init_ex 签名与行为**完全不变**（不注入 codec，client_codec 为 NULL）。
 *
 * client_codec 传 NULL 等价于 mrpc_endpoint_init_ex(ep, name, link, ops, 0)：
 * 本端点只做服务端。codec 的生命周期由调用方保证（框架只存指针）。
 */
void mrpc_endpoint_init_client(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                                const mrpc_link_ops *ops, const mrpc_client_codec *client_codec);

/* 同上，但可指定本端布局哈希（两侧一致才允许 LAYOUT 直投） */
void mrpc_endpoint_init_client_ex(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                                  const mrpc_link_ops *ops, uint32_t local_layout_hash,
                                  const mrpc_client_codec *client_codec);

/* 分配本端点的一个 req_id（端点私有空间，自动跳过在途的） */
uint16_t mrpc_endpoint_alloc_req_id(mrpc_endpoint *ep);

/* 登记一个待处理请求的 req_id */
int mrpc_endpoint_track(mrpc_endpoint *ep, uint16_t req_id, void *ctx);

/* 注销 */
void mrpc_endpoint_untrack(mrpc_endpoint *ep, uint16_t req_id);

/* 查找待处理请求的上下文 */
void *mrpc_endpoint_find(mrpc_endpoint *ep, uint16_t req_id);

/*
 * 该 req_id 是否在途（已登记）。
 *
 * mrpc_endpoint_find 返回的是上下文指针，而上下文允许为 NULL，
 * 因此「find == NULL」无法区分「没登记」与「登记了但上下文为空」。
 * 需要区分时用本函数。
 */
int mrpc_endpoint_is_tracked(const mrpc_endpoint *ep, uint16_t req_id);

/* ------------------------------------------------------------ 异步并行 */

/*
 * 给端点注入 OSAL。
 *
 * 必须在端点初始化之后、开始收帧之前调用。
 * osal 传 NULL 表示不做异步（异步方法同步执行）。
 * osal 的生命周期由调用方保证（框架只存指针）。
 *
 * 宏 MRPC_ENABLE_ASYNC 为 0 时本函数仍然存在且安全：只存指针，不生效。
 */
void mrpc_endpoint_set_osal(mrpc_endpoint *ep, const mrpc_osal_ops *osal);

/*
 * 设置传给 osal 回调的私有上下文。
 *
 * 与 mrpc_endpoint_set_osal 分开是为了让多个端点共用同一份 OSAL 实现：
 * vtable 一份，user 各不相同。
 */
void mrpc_endpoint_set_osal_user(mrpc_endpoint *ep, void *user);

/*
 * 设置本端点异步 job 的默认超时（毫秒）。
 * 传 0 表示使用编译期默认 MRPC_DEFAULT_ASYNC_TIMEOUT_MS。
 */
void mrpc_endpoint_set_async_timeout(mrpc_endpoint *ep, uint32_t timeout_ms);

/* ------------------------------------------------------------ 转发映射表 */

/*
 * 转发映射：主控端点看到的 req_id ↔ 从控端点使用的 req_id。
 *
 * 因为主核做转发时，两条链路的 req_id 空间是独立的，
 * 必须显式维护映射，否则响应无法找回原请求。
 */
typedef struct {
    uint8_t used;
    uint16_t client_req_id; /* 主控端点侧 */
    uint16_t target_req_id; /* 目标端点侧 */
    uint16_t method_id;
    uint32_t deadline_ms; /* 超时时刻 */

    /*
     * 宿主端点：收到**原始请求**的那一端（上位机侧）。
     *
     * 响应必须原路返回：目标端点回来的响应带的是 target_req_id，
     * 框架在转发表里还原成 client_req_id 后，要从宿主端点的链路发出去。
     * 没有这一项，响应就会从「收到响应的那一端」发回去 —— 也就是原路返回给从核，
     * 上位机永远收不到（见 S-6）。
     *
     * 为 NULL 表示没有宿主信息（老接口 mrpc_forward_add 登记的条目）：
     * 此时退回「用收到响应的那一端发出」，保持旧行为。
     */
    mrpc_endpoint *host;
} mrpc_forward_entry;

typedef struct {
    mrpc_forward_entry entries[MRPC_MAX_FORWARD];
    uint8_t count;
} mrpc_forward_table;

void mrpc_forward_init(mrpc_forward_table *t);

/* 登记一条映射；表满返回 MRPC_ERR_NO_SPACE */
int mrpc_forward_add(mrpc_forward_table *t, uint16_t client_req_id, uint16_t target_req_id,
                     uint16_t method_id, uint32_t now_ms, uint32_t timeout_ms);

/*
 * 登记一条映射，并记录宿主端点（响应原路返回的出口）。
 *
 * host 传收到原始请求的那一端；为 NULL 等价于 mrpc_forward_add()。
 */
int mrpc_forward_add_host(mrpc_forward_table *t, uint16_t client_req_id, uint16_t target_req_id,
                          uint16_t method_id, uint32_t now_ms, uint32_t timeout_ms,
                          mrpc_endpoint *host);

/* 由目标端点的 req_id 反查主控端点的 req_id；找不到返回 0 */
uint16_t mrpc_forward_lookup(mrpc_forward_table *t, uint16_t target_req_id);

/* 由目标端点的 req_id 反查宿主端点；找不到返回 NULL */
mrpc_endpoint *mrpc_forward_host(mrpc_forward_table *t, uint16_t target_req_id);

/* 由主控端点的 req_id 取目标端点的 req_id；找不到返回 0 */
uint16_t mrpc_forward_target(mrpc_forward_table *t, uint16_t client_req_id);

/* 摘除一条映射 */
void mrpc_forward_remove(mrpc_forward_table *t, uint16_t client_req_id);

/* 清理超时映射，返回清理条数 */
int mrpc_forward_expire(mrpc_forward_table *t, uint32_t now_ms);

/* ------------------------------------------------------------ 服务端 */

/*
 * 方法处理表。由代码生成器产出（见 bench/esp32-c5/gen/mrpc_service.h）。
 * 本层通过函数指针间接调用，避免核心层依赖生成代码。
 */
typedef struct {
    uint16_t method_id;
    const char *service;
    const char *name;
    uint16_t args_size;
    uint16_t ret_size;
    uint8_t remote; /* 1 = 该方法在远端实现 */

    /*
     * LAYOUT 可行性（编译期属性，生成器给出）：
     *   1 = 该方法的请求/响应消息字段全部有界，可按内存镜像直投
     *   0 = 存在无界字段（含回调指针），只能用 WIRE 编解码
     */
    uint8_t layout_capable;

    /* WIRE 编解码（跨架构安全，永远可用） */
    int (*decode)(const uint8_t *buf, uint16_t len, void *args);
    int (*encode)(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len);

    /*
     * LAYOUT 直投：payload 即结构体内存镜像。
     * 请求 payload 长度必须等于 layout_args_size，响应等于 layout_ret_size。
     */
    uint16_t layout_args_size;
    uint16_t layout_ret_size;

    int (*impl)(const void *args, void *result);

    /*
     * 异步可行（编译期属性，生成器给出）：
     *   1 = 该方法允许被投递到 OSAL 后台执行
     *   0 = 必须同步执行
     *
     * 与 mrpc_method_entry.remote / layout_capable 同构。
     * 仅当编译期开启 MRPC_ENABLE_ASYNC 时该字段才被框架读取。
     *
     * **位置说明**：本字段放在结构体末尾（而不是紧跟 layout_capable），
     * 是为了保持既有手写方法表（位置初始化）的源码兼容 —— 插在中间会让
     * 全部既有方法表的 decode / encode / impl 函数指针整体错位。
     * 契约 §3.1 只规定字段语义，未规定其在结构体中的位置。
     *
     * **线程安全契约**：async_capable == 1 的方法，其 impl 必须线程安全 ——
     * 同一方法的多个实例可能并发进入（并发度由 job 池容量与 OSAL worker 数
     * 决定）。每次调用有独立的 args / ret 缓冲，框架不共享。
     */
    uint8_t async_capable;
} mrpc_method_entry;

extern const mrpc_method_entry mrpc_methods[];
extern const uint16_t mrpc_method_count;

const mrpc_method_entry *mrpc_method_find(uint16_t method_id);

/*
 * 方法表自检：确认所有方法声明的结构体尺寸都不超过解码暂存区容量
 * （MRPC_MAX_STRUCT_SIZE）。
 *
 * 返回 MRPC_OK 表示合规；返回 MRPC_ERR_NO_SPACE 表示有方法的结构体过大，
 * 该方法在运行时会一直被拒绝。启动时调用一次可以早发现配置错误。
 */
int mrpc_method_table_check(void);

/*
 * 处理一帧收到的请求/响应。
 *
 * - HANDSHAKE：更新协商状态（能力位 / 布局哈希），必要时回应
 * - REQUEST：本地方法直接执行并回响应；remote 方法或路由命中则转发
 * - RESPONSE / ERROR：查找顺序为
 *     1) 转发映射表（命中则还原 req_id 并从宿主端点的链路原路返回）
 *     2) 客户端在途表（命中则摘除条目并触发 mrpc_call_cb 回调）
 *     3) 服务端 pending 表（按 req_id 找回原请求并投递 on_response 回调）
 *
 * frame 指向一整帧（帧头 + payload），视图内有效。
 * 返回 MRPC_OK 表示已处理。
 */
int mrpc_dispatch(mrpc_endpoint *ep, mrpc_forward_table *fwd, const uint8_t *frame,
                  uint16_t len);

/*
 * 处理一帧收到的请求/响应（视图形式）。
 *
 * payload 指针直接指向链路内部缓冲（共享内存槽位 / 串口解析缓冲），
 * 因此 WIRE 路径可以原地 decode，省掉一次 memcpy（L1）。
 *
 * 视图仅在本次调用内有效：调用方不得持有 payload 指针跨调用使用。
 */
int mrpc_dispatch_view(mrpc_endpoint *ep, mrpc_forward_table *fwd, const mrpc_frame_view *view);

/*
 * 从链路取一帧并分发（视图路径的标准入口）。
 *
 * 取到帧 → dispatch → 归还视图（调用链路的 on_view_consumed）。
 * 无论本轮有没有数据，最后都会扫描客户端在途表：
 * 超时条目被摘除并以 status=MRPC_ERR_TIMEOUT 触发完成回调。
 * 返回 MRPC_OK 表示已处理；MRPC_ERR_TIMEOUT 表示本轮没有数据。
 */
int mrpc_endpoint_poll(mrpc_endpoint *ep, mrpc_forward_table *fwd);

/* 构造并发送一个响应帧（编码由端点协商状态与方法的 layout_capable 决定） */
int mrpc_send_response(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id,
                       const void *result, const mrpc_method_entry *m);

/* 构造并发送一个错误响应帧 */
int mrpc_send_error(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id, int code);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_H */
