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
#include "minirpc_assert.h"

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
 * 框架端点注册表容量（mrpc_tick_all 遍历的上限）。
 *
 * 框架持有全局注册表：endpoint_init 自动登记、endpoint_deinit 摘除，
 * 时间驱动只需调一次 mrpc_tick_all(now) 即可推进所有端点。
 * 静态数组、零动态内存；超出容量时 init 仍成功但该端点不进注册表
 * （不会崩，只是拿不到统一 tick —— 调用方可用 can_free 之外另行处理）。
 *
 * 默认 8：对齐 ESP32 lwIP 的常见连接上限（CONFIG_LWIP_MAX_SOCKETS=16 的一半）。
 * 编译期覆盖：-DMRPC_MAX_ENDPOINTS=16
 */
#ifndef MRPC_MAX_ENDPOINTS
#define MRPC_MAX_ENDPOINTS 8u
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
 *             端点上连在途表 / 发送队列字段都不存在（零内存成本）。
 * 1：编入异步路径；是否真的异步还取决于全局 job 池是否已初始化
 *    （未初始化时异步方法同步执行，行为完全等价）。
 *
 * 依据：docs/异步job池设计契约v1.md。
 */
#ifndef MRPC_ENABLE_ASYNC
#define MRPC_ENABLE_ASYNC 0
#endif

/*
 * 时间驱动开关（mrpc_endpoint_tick）。
 *
 * poll 时代「收帧」与「判超时」捆在一个循环里，传输层被迫实现
 * 「无数据时有界返回」的契约。现在两者拆开：
 *   - 数据路径：mrpc_endpoint_on_frame() —— 传输层收到帧就调；
 *   - 时间路径：mrpc_endpoint_tick()   —— 移植方周期性调（esp_timer / 任务循环）。
 *
 * 本宏只控制**时间路径**是否真正干活：
 *   0：mrpc_endpoint_tick() 是**空桩** —— 不刷新端点时钟、不扫在途表、
 *      不做超时回收。API 仍然存在，移植方代码不需要条件编译。
 *   1：完整实现 —— 推进时钟 → 扫异步在途表 → 推链路待发字节 → 回收客户端超时。
 *
 * 宏矩阵（行为由两个宏共同决定）：
 *
 *   MRPC_ENABLE_ASYNC | MRPC_ASYNC_TICK | 行为
 *   ------------------|-----------------|--------------------------------------
 *   0                  | 0               | 纯同步，tick 空桩，移植方不挂
 *   1                  | 0               | 手动模式，测试用 mrpc_async_step() 推进
 *   1                  | 1               | 全自动，挂到 esp_timer / tick hook
 *   0                  | 1               | 只跑 client_expire + 链路 flush，无 job 超时
 *
 * 注意：异步 job 的超时回收（回 ERROR 帧 + 回收槽位）属于 async_scan，
 * 只在 MRPC_ENABLE_ASYNC=1 且 MRPC_ASYNC_TICK=1 时才发生。
 */
#ifndef MRPC_ASYNC_TICK
#define MRPC_ASYNC_TICK 0
#endif

/*
 * 全局 worker 数 M：固定大小的全局 worker 池。
 *
 * 这是**并发上限**：同时真正在执行 impl 的请求数不超过 M。
 * 编译期覆盖：-DMRPC_ASYNC_WORKERS=8
 */
#ifndef MRPC_ASYNC_WORKERS
#define MRPC_ASYNC_WORKERS 4u
#endif

/*
 * 全局消息队列深度 D：全局 MQ 里最多同时排队的请求数。
 *
 * D 与 M **解耦**：D > M 是这套架构的核心收益 ——
 * args 内嵌在队列元素里，所以「排队区」不占执行区的成本，
 * 队列可以比 worker 多，突发流量先排队再被 worker 消化。
 *
 * 全局在途上限 = D + M（排队中的 + 正在执行的）。
 * 编译期覆盖：-DMRPC_ASYNC_MQ_DEPTH=16
 */
#ifndef MRPC_ASYNC_MQ_DEPTH
#define MRPC_ASYNC_MQ_DEPTH 8u
#endif

/*
 * 每端点在途配额 q：同一端点最多同时有多少个异步请求在途。
 *
 * 全局 FIFO 没有隔离：端点 A 突发会把队列占满，端点 B 全部被拒。
 * q 是唯一的隔离手段 —— 每端点在途 ≤ q，其余端点不受影响。
 *
 * q=2 时，全局 12 个在途可服务 6 个活跃端点。
 * 编译期覆盖：-DMRPC_ASYNC_MAX_INFLIGHT=4
 */
#ifndef MRPC_ASYNC_MAX_INFLIGHT
#define MRPC_ASYNC_MAX_INFLIGHT 2u
#endif

/*
 * 每端点发送队列深度：同一端点最多能有多少帧排队等写出。
 *
 * 存在的理由（设计契约 §5.3）：worker 在端点锁内判权后要把响应帧发出去，
 * 但锁内不得做阻塞式 socket 写；且同一端点的帧必须**整帧有序**地写出，
 * 不能两个线程同时往同一个 socket 写（会字节交织）。
 * 于是帧先入本端点发送队列，由拿到「发送权」的那一方在锁外写出。
 *
 * 深度取 2：每端点在途上限就是 q=2，正常情况下最多积压 2 帧。
 * 队列满 = 对端根本不在读 → 丢弃该帧（对端最终会超时），不阻塞 worker。
 */
#ifndef MRPC_ASYNC_TX_DEPTH
#define MRPC_ASYNC_TX_DEPTH 2u
#endif

/*
 * 异步 job 的默认超时（毫秒）。
 *
 * 端点可用 mrpc_endpoint_set_async_timeout() 覆盖；0 = 使用本值。
 * 超时后框架回 MRPC_ERR_TIMEOUT 错误帧（不静默丢弃）。
 *
 * **超时从入队时刻起算**（2026-12-07 拍板）：排队等待的时间计入超时预算。
 */
#ifndef MRPC_DEFAULT_ASYNC_TIMEOUT_MS
#define MRPC_DEFAULT_ASYNC_TIMEOUT_MS 5000u
#endif

#if MRPC_ENABLE_ASYNC

/*
 * 在途条目（flight）的状态机取值（设计契约 §4 不变量）。
 *
 *   FREE ──提交──> QUEUED ──worker 取件──> RUNNING ──判权成功──> SENDING ──写出──> DONE
 *                    │                        │                      │
 *                    └──── 超时（判权成功）───┴──── 超时 ──────────┴──> TIMEOUT
 *
 * SENDING / TIMEOUT 都是「已判权」状态：responded 已经置 1，
 * 谁先 CAS 成功谁发包，另一方必须闭嘴（保证一个 req_id 只回一帧）。
 */
#define MRPC_FLIGHT_FREE 0u    /* 空闲槽位 */
#define MRPC_FLIGHT_QUEUED 1u  /* 已入队，等待 worker 接手 */
#define MRPC_FLIGHT_RUNNING 2u /* worker 正在执行 impl */
#define MRPC_FLIGHT_SENDING 3u /* 已判权，响应帧在发送队列里 */
#define MRPC_FLIGHT_DONE 4u    /* 响应帧已写出，槽位可回收 */
#define MRPC_FLIGHT_TIMEOUT 5u /* 已判超时并回过错误帧 */

/*
 * 队列元素里内嵌的 args 缓冲。
 *
 * 用 union 强制 8 字节对齐：nanopb 按结构体指针写 args，
 * uint8_t 数组只有 1 字节对齐，RISC-V 上会触发未对齐 trap。
 */
typedef union {
    uint64_t align_;
    uint8_t bytes_[MRPC_MAX_STRUCT_SIZE];
} mrpc_async_args;

/*
 * 全局 MQ 的队列元素（设计契约 §2.1）。
 *
 * **不含 ret**：ret 只在 worker 执行期存在，放在 worker 栈上，
 * 不进队列元素 —— 否则 8 个槽位要常驻 2 KB 用不上的负载。
 */
typedef struct mrpc_mq_item {
    mrpc_async_args args; /* offset 0，8 字节对齐 */
    mrpc_endpoint *ep;
    uint32_t deadline_ms; /* 超时截止时刻（相对毫秒），入队时刻 + timeout */
    uint32_t token;       /* 在途表令牌：把队列元素与在途条目对上 */
    uint16_t method_id;
    uint16_t req_id;
    uint16_t args_len;
    uint16_t _pad;
} mrpc_mq_item;

/*
 * 每端点的在途表条目（设计契约 §2.1，16 B）。
 *
 * 存在的理由（设计契约 §5.1）：FreeRTOS 队列不可遍历，
 * poll 线程看不到「已入队但未执行」的请求，deadline 到了也不知道该超时谁。
 * 每端点维护这张小表，入队登记、worker 更新、poll 线程周期扫描判超时。
 */
typedef struct mrpc_flight_ent {
    uint32_t token;       /* 与 mq_item.token 对应 */
    uint32_t deadline_ms; /* 与 mq_item.deadline_ms 相同（单一事实源在入队时写两处） */
    uint16_t req_id;
    uint16_t method_id;
    uint8_t state;    /* MRPC_FLIGHT_* */
    uint8_t responded; /* 判权标志：1 = 已有人负责回包 */
    uint16_t _pad;
} mrpc_flight_ent;

/*
 * 端点侧的异步状态（设计契约 §2.1）。
 *
 * 为什么收成一个嵌套结构体：宏关闭时整个结构体**不存在**，
 * 于是「宏开启比宏关闭多多少字节」可以被精确核算 =
 * sizeof(mrpc_endpoint_async)，而不是一个只能靠猜的差值。
 * 尺寸门禁（tools/compile.sh 的 T15 / A2 段）依赖这一点。
 *
 * 全局 MQ（MRPC_ASYNC_MQ_DEPTH × mrpc_mq_item）**不在端点里** ——
 * 它是全局唯一的，所以放在端点上就是纯浪费（D=8 时每端点多 2 KB）。
 */
typedef struct mrpc_endpoint_async {
    /* 在途表（每端点一张，q × 16 B） */
    mrpc_flight_ent flights[MRPC_ASYNC_MAX_INFLIGHT];

    /* 端点存活标志 + 引用计数（设计契约 §6-3） */
    uint32_t refs;
    uint32_t next_token;
    uint8_t alive;

    /*
     * 发送队列（设计契约 §5.3）。
     *
     * 端点锁内只做「状态迁移 + 入队」，实际 socket 写发生在锁外。
     * tx_busy 是「发送权」标志：保证同一端点同一时刻只有一个写者，
     * 否则两个 worker 同时往同一个 socket 写会字节交织。
     */
    uint8_t txq[MRPC_ASYNC_TX_DEPTH][MRPC_MAX_FRAME_SIZE];
    uint16_t txq_len[MRPC_ASYNC_TX_DEPTH];
    uint8_t txq_head;
    uint8_t txq_count;
    uint8_t tx_busy;
} mrpc_endpoint_async;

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

    /*
     * 推送接收回调（服务端 → 客户端）：为 NULL 表示不接收推送帧。
     *
     * 收到推送帧时框架**不会**执行任何本地实现（这与普通 ONEWAY 请求相反），
     * 只是把载荷原样交给本回调。
     *
     * 载荷语义与响应帧一致（结果结构体的编码字节），
     * 可用 mrpc_client_decode_ret() 解码成结构体。
     */
    mrpc_push_handler on_push;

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

    /* 异步 job 的默认超时（毫秒）。0 = 使用编译期默认 MRPC_DEFAULT_ASYNC_TIMEOUT_MS */
    uint32_t async_timeout_ms;

#if MRPC_ENABLE_ASYNC
    /*
     * 端点侧的异步状态（在途表 + 引用计数 + 发送队列）。
     *
     * 宏关闭时这整个字段不存在 → 端点里不残留任何异步内存。
     */
    mrpc_endpoint_async async;
#endif
};

/*
 * 编译期不变量：端点的异步块必须是**最后一个成员**。
 *
 * 理由：这条约束让「宏关闭时端点里还剩多少异步内存」可以被**精确核算** ——
 * 宏开启时端点 = 同步前缀 + 异步块，宏关闭时端点 = 同步前缀（按对齐补齐）。
 * 于是宏开/关的尺寸差只差一个尾块减去对齐 padding，尺寸门禁
 * （tools/compile.sh 的 T15 / A2 段）据此给出精确判定，而不是模糊的「差不多」。
 */
#if MRPC_ENABLE_ASYNC
MRPC_STATIC_ASSERT(offsetof(mrpc_endpoint, async) + sizeof(mrpc_endpoint_async) == sizeof(mrpc_endpoint),
                   "mrpc_endpoint 的 async 块必须是最后一个成员（尺寸门禁依赖这条）");
#endif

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
 * 初始化**全局**异步 job 池。
 *
 * 这是 v2 架构里唯一的 OSAL 注入点（旧的 mrpc_endpoint_set_osal 已废弃）：
 * 队列是全局一份、worker 是全局固定 M 个，因此 OSAL 也必须是全局一份
 * ——否则「一个端点一个池」，D > M 的收益就没了。
 *
 * osal / osal_user 的生命周期由调用方保证（框架只存指针）。
 * osal->spawn_workers 为 NULL 时进入**手动模式**：元素只入队，
 * 由应用调用 mrpc_async_step() 逐个取出执行（单线程确定性测试用）。
 *
 * 宏 MRPC_ENABLE_ASYNC 为 0 时本函数仍然存在且安全：只存指针，不生效。
 *
 * 返回 MRPC_OK 表示成功；MRPC_ERR_DISPATCH 表示参数非法或 worker 启动失败。
 */
int mrpc_async_pool_init(const mrpc_osal_ops *osal, void *osal_user);

/* 关闭全局 job 池（不再接受新的提交；已在跑的 worker 由适配层负责收尾）。 */
void mrpc_async_pool_shutdown(void);

/* 全局 job 池是否已就绪（未就绪时异步方法同步执行，行为与旧框架等价）。 */
int mrpc_async_pool_ready(void);

/*
 * 取出一个队列元素并就地执行（手动模式）。
 *
 * 返回 1 = 执行了一个元素；0 = 队列是空的。
 * 常驻 worker 模式下不需要调用（worker 自己取件）。
 */
int mrpc_async_step(void);

/* 全局队列当前排队元素数 / 容量（观测用）。 */
uint32_t mrpc_async_queue_depth(void);
uint32_t mrpc_async_queue_capacity(void);

/*
 * 本端点还没收敛的在途数（队列里指向它的元素 + 在途表里的条目）。
 *
 * 端点销毁**之前**必须等它归零，否则队列里的元素会指向已释放的内存
 * （设计契约 §6-3 / INV-4）。
 */
uint32_t mrpc_async_endpoint_pending(const mrpc_endpoint *ep);

/*
 * 标记端点不再接受新的异步提交。
 *
 * 已在队列里的元素会被 worker 取出后直接丢弃（不再回包）。
 * 端点内存的释放仍需由应用等 mrpc_async_endpoint_pending() 归零后自行完成。
 */
void mrpc_async_endpoint_close(mrpc_endpoint *ep);

/*
 * 设置本端点异步 job 的默认超时（毫秒）。
 * 传 0 表示使用编译期默认 MRPC_DEFAULT_ASYNC_TIMEOUT_MS。
 *
 * **超时从入队时刻起算**：deadline = 入队时刻 + 本值。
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
 * 处理一帧收到的数据（数据路径的唯一入口）。
 *
 * 语义 = 老版本「取帧 → dispatch → 归还视图」这三件事里的后两件：
 *   1. 把视图交给 mrpc_dispatch_view() 分发；
 *   2. **无论分发成功与否**，都回调 ep->ops->on_view_consumed(ep->link)
 *      （若该钩子非 NULL）—— 视图所有权随本次调用转移给框架，
 *      传输层不再负责归还（共享内存链路在此释放槽位所有权）。
 *
 * 本函数**不做任何时间驱动的事**：不推进时钟、不扫在途表、不回收超时。
 * 时间驱动的事情由 mrpc_endpoint_tick() 负责。
 *
 * 返回码沿用 mrpc_dispatch_view()：MRPC_OK 表示已处理。
 */
int mrpc_endpoint_on_frame(mrpc_endpoint *ep, mrpc_forward_table *fwd,
                           const mrpc_frame_view *view);

/*
 * 端点时间驱动（时间路径的唯一入口）。
 *
 * 内部顺序固定：set_time(now_ms) → async_scan → tx_flush → client_expire。
 *
 * now_ms 由移植方传入 —— 框架**不读系统时钟**
 * （沿用「时间不进 OSAL」的决策，与 mrpc_forward_expire 同一套时间基准）。
 *
 * 编译期开关 MRPC_ASYNC_TICK：
 *   0 → 本函数是**空桩**：不刷新时钟、不扫在途表、不做超时回收。
 *   1 → 完整实现。
 * API 在两种情况下都存在，移植方代码不需要条件编译。
 *
 * 线程约束：可以与数据路径（mrpc_endpoint_on_frame）并发调用 ——
 * 框架内部对该端点的共享状态（客户端在途表、异步在途表）都做了加锁保护。
 */
void mrpc_endpoint_tick(mrpc_endpoint *ep, uint32_t now_ms);

/*
 * 统一时间驱动（框架级入口）：一次推进**所有已注册端点**。
 *
 * 框架持有端点注册表（init 自动登记、deinit 摘除），移植方只需把这一个
 * 调用挂到某个 tick 源上（esp_timer / 任务循环 / 裸机定时器），
 * 不必知道系统里有几个端点、也不必自己维护端点列表。
 *
 * 内部对每个端点调用 mrpc_endpoint_tick(ep, now_ms)，语义完全相同。
 * 实现要点：
 *   - 持锁只做**指针快照**，放锁后逐个 tick —— tick 内部各子步骤会
 *     自己拿同一把锁，持锁调用会自锁死锁；
 *   - tick_refs 记录「快照已取出、尚未 tick 完」的端点，deinit 据此等收敛。
 *
 * MRPC_ASYNC_TICK=0 时为空桩（API 恒在，移植方代码不需要条件编译）。
 * 返回本次实际 tick 的端点数（空桩恒返回 0）。
 */
int mrpc_tick_all(uint32_t now_ms);

/*
 * 从框架注册表摘除端点（生命周期终点）。
 *
 * 摘除后 mrpc_tick_all 不再看到该端点；内部同时标记 async 端点为不活跃。
 * 本函数**不阻塞等待**在途 tick（框架层是纯 C99，没有 yield 原语）——
 * 调用方在 free(ep) 之前应该用 mrpc_endpoint_can_free() 确认收敛。
 */
void mrpc_endpoint_deinit(mrpc_endpoint *ep);

/*
 * 端点是否已收敛、可以安全释放。
 *
 * 同时满足：异步在途 pending==0 且没有在途的 tick 快照引用。
 * 调用方典型写法：
 *     mrpc_endpoint_deinit(ep);
 *     while (!mrpc_endpoint_can_free(ep)) yield();  // 让出 CPU
 *     free(ep);
 */
int mrpc_endpoint_can_free(const mrpc_endpoint *ep);

/* 构造并发送一个响应帧（编码由端点协商状态与方法的 layout_capable 决定） */
int mrpc_send_response(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id,
                       const void *result, const mrpc_method_entry *m);

/* 构造并发送一个错误响应帧 */
int mrpc_send_error(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id, int code);

/*
 * 构造并发送一个**推送帧**（服务端 → 客户端的单向数据）。
 *
 * 这是「服务端主动推数据给客户端」的 API。与 mrpc_send_response 的区别：
 *   - 方向相反：帧带 MRPC_FRAME_FLAG_PUSH 方向位，接收端**不会**执行本地 impl；
 *   - 不需要 req_id 配对：req_id 固定为 0（推送没有对应的请求）；
 *   - 没有响应：发出去就结束，对端不会回任何东西。
 *
 * method_id 指向「被推送的那个方法」，payload 的语义与响应帧一致 ——
 * **结果结构体的编码字节**：
 *   - 服务端用方法表的 encode 编（与 mrpc_send_response 同一套编码规则，
 *     含 LAYOUT 直投）；
 *   - 客户端用 codec 的 decode_ret 解。
 * 这样服务端与客户端的编解码天然对称，不需要新增任何编解码接口。
 *
 * result 为 NULL 或 m 为 NULL 时发空载荷（用于「只通知、不带数据」的场景）。
 *
 * 返回 MRPC_OK 表示已交给发送通道；其余为错误码。
 */
int mrpc_send_push(mrpc_endpoint *ep, uint16_t method_id, const void *result,
                   const mrpc_method_entry *m);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_H */
