/*
 * minirpc - 核心运行时实现
 *
 * 纯 C99，无动态内存，可在 RTOS 上编译。
 */

#include "minirpc.h"

/*
 * 异步执行运行时（job 池 / 状态机 / worker）。
 *
 * 宏 MRPC_ENABLE_ASYNC 为 0 时本头里的声明全部被剔除，
 * 调用点也由 #if 包住 —— 异步代码完全不编入。
 */
#include "minirpc_async.h"

#include <string.h>

/*
 * 解码/编码用的暂存缓冲区。
 *
 * 不能用裸 uint8_t 数组：解码函数会把缓冲区 cast 成结构体指针访问，
 * uint8_t 数组只有 1 字节对齐，float / uint32 成员可能落在未对齐地址上，
 * 在 RISC-V 上会直接触发 trap。用 union 强制 8 字节对齐。
 *
 * 容量由 MRPC_SCRATCH_BYTES 决定（**不能**再用帧长推导）：
 * 解码写入的字节数是「消息结构体的大小」（生成代码按 sizeof(消息类型) 清零），
 * 与帧长（payload ≤ 244）毫无关系。早期版本按帧长分配（244 字节），
 * 只要有一个方法的结构体超过 244 字节，解码就会踩烂栈。
 */
typedef union {
    uint64_t align_;
    uint8_t bytes_[MRPC_SCRATCH_BYTES];
} mrpc_scratch;

/* 暂存区容量 */
#define MRPC_SCRATCH_CAPACITY ((size_t)sizeof(((mrpc_scratch *)0)->bytes_))

/*
 * 编译期兜底：暂存区必须容得下「方法表允许的最大结构体」。
 *
 * 这条断言之所以不是同义反复：暂存区容量来自 MRPC_SCRATCH_BYTES，
 * 上限来自 MRPC_MAX_STRUCT_SIZE，两个是**各自独立的编译期旋钮**。
 * 只调大 MRPC_MAX_STRUCT_SIZE（=1024）而忘了调大 MRPC_SCRATCH_BYTES 时，
 * 编译在此处失败，而不是等到运行时把栈写穿。
 */
MRPC_STATIC_ASSERT(MRPC_SCRATCH_CAPACITY >= (size_t)MRPC_MAX_STRUCT_SIZE,
                   "解码暂存区必须容得下 MRPC_MAX_STRUCT_SIZE");

/* 暂存区至少要能放下一个帧头（否则连最小消息都放不下） */
MRPC_STATIC_ASSERT(MRPC_SCRATCH_CAPACITY >= (size_t)MRPC_FRAME_HEADER_SIZE,
                   "解码暂存区至少要能容纳一个帧头");

/*
 * 方法结构体的尺寸上限必须装得进方法表里的 uint16 字段。
 *
 * 方法表用 uint16 声明 args_size / ret_size / layout_args_size / layout_ret_size，
 * 而 MRPC_MAX_STRUCT_SIZE 是可以覆盖的编译期旋钮。
 * 调到 65536 以上时尺寸会被静默截断，运行时按截断后的尺寸解码 → 语义错乱。
 */
MRPC_STATIC_ASSERT(MRPC_MAX_STRUCT_SIZE <= 0xFFFFu,
                   "方法结构体尺寸上限必须装得进方法表的 uint16 字段");

/*
 * 方法声明的结构体尺寸是否放得进暂存区。
 *
 * 框架**不信任**生成代码写入的字节数：decode 回调按 sizeof(消息结构体) 清零，
 * 一旦结构体超过暂存区容量就是栈溢出。因此解码前必须硬校验。
 */
static int method_fits_scratch(const mrpc_method_entry *m)
{
    if (m == NULL) {
        return 0;
    }
    if ((size_t)m->args_size > MRPC_SCRATCH_CAPACITY) {
        return 0;
    }
    if ((size_t)m->ret_size > MRPC_SCRATCH_CAPACITY) {
        return 0;
    }
    if ((size_t)m->layout_args_size > MRPC_SCRATCH_CAPACITY) {
        return 0;
    }
    if ((size_t)m->layout_ret_size > MRPC_SCRATCH_CAPACITY) {
        return 0;
    }
    return 1;
}

int mrpc_method_table_check(void)
{
    for (uint16_t i = 0; i < mrpc_method_count; ++i) {
        if (!method_fits_scratch(&mrpc_methods[i])) {
            return MRPC_ERR_NO_SPACE;
        }
    }
    return MRPC_OK;
}

/*
 * 握手帧的发送旁路。
 *
 * neg 嵌在 mrpc_endpoint 里，用 container_of 反查端点，
 * 再交给统一的端点发送入口：
 *   - 异步开启（全局池已就绪）→ 进端点发送队列，由唯一写者整帧写出；
 *   - 否则 → 直发，与同步框架行为完全一致。
 *
 * 这样握手回复与异步响应不会同时往同一个 socket 写（字节交织）。
 */
static int mrpc_endpoint_neg_tx_send(struct mrpc_negotiation *neg, const uint8_t *frame,
                                      uint16_t len)
{
    mrpc_endpoint *ep;

    if (neg == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    ep = (mrpc_endpoint *)((char *)neg - offsetof(mrpc_endpoint, neg));
    return mrpc_async_tx_send(ep, frame, len);
}

/* ------------------------------------------------------------ 端点注册表 */

/*
 * 框架持有的全局端点表：init 自动登记、deinit 摘除、tick_all 遍历。
 *
 * 两个字段的含义：
 *   - tick_refs：有多少个 tick_all 快照已经取出了这个端点、但还没 tick 完。
 *     deinit 之后必须等它归零才能 free(ep)，否则 tick 会踩已释放内存。
 *   - closing：deinit 已调用但 tick_refs 未归零。tick_all 跳过 closing 条目，
 *     避免「正在销毁的端点」又启动新一轮 tick。
 *
 * 容量上限见 MRPC_MAX_ENDPOINTS。满了时 init 仍成功（端点可用），
 * 只是不进注册表 —— 该端点需要调用方自己 tick，不会崩。
 */
typedef struct {
    mrpc_endpoint *ep;
    uint16_t tick_refs;
    uint8_t closing;
} mrpc_reg_entry;

static mrpc_reg_entry g_ep_registry[MRPC_MAX_ENDPOINTS];

/* 调用方持锁 */
static int reg_find(const mrpc_endpoint *ep)
{
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ENDPOINTS; ++i) {
        if (g_ep_registry[i].ep == ep) {
            return (int)i;
        }
    }
    return -1;
}

static void reg_add(mrpc_endpoint *ep)
{
    mrpc_async_lock();
    /* 同一指针重复 init：先摘掉旧槽位，避免表里出现两份 */
    int old = reg_find(ep);
    if (old >= 0) {
        g_ep_registry[old].ep = NULL;
        g_ep_registry[old].tick_refs = 0;
        g_ep_registry[old].closing = 0;
    }
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ENDPOINTS; ++i) {
        /* 空槽或「已摘除且无在途 tick」的槽位可复用 */
        if (g_ep_registry[i].ep == NULL) {
            g_ep_registry[i].ep = ep;
            g_ep_registry[i].tick_refs = 0;
            g_ep_registry[i].closing = 0;
            break;
        }
    }
    mrpc_async_unlock();
}

/* ------------------------------------------------------------ 端点 */

void mrpc_endpoint_init_ex(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                           const mrpc_link_ops *ops, uint32_t local_layout_hash)
{
    if (ep == NULL) {
        return;
    }
    memset(ep, 0, sizeof(*ep));
    ep->name = name;
    ep->link = link;
    ep->ops = ops;
    ep->next_req_id = 1;
    mrpc_negotiation_init(&ep->neg, local_layout_hash);
#if MRPC_ENABLE_ASYNC
    /*
     * 端点默认是「活着」的：可以接受异步提交。
     * mrpc_async_endpoint_close() 会把它清掉（端点准备销毁时调用）。
     */
    ep->async.alive = 1u;
#endif
    /*
     * 握手帧也走端点的发送通道。
     *
     * 原因：握手回复由 poll 线程发，而异步响应由 worker 发，
     * 两者若同时往同一个 socket 写就会字节交织（帧损坏）。
     * neg 嵌在端点里，所以回调可以从 neg 反查端点（container_of）。
     */
    ep->neg.tx_send = mrpc_endpoint_neg_tx_send;

    /* 自动登记到框架注册表，统一时间驱动才能遍历到它 */
    reg_add(ep);
}

void mrpc_endpoint_init(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                         const mrpc_link_ops *ops)
{
    mrpc_endpoint_init_ex(ep, name, link, ops, 0u);
}

void mrpc_endpoint_init_client_ex(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                                  const mrpc_link_ops *ops, uint32_t local_layout_hash,
                                  const mrpc_client_codec *client_codec)
{
    mrpc_endpoint_init_ex(ep, name, link, ops, local_layout_hash);
    if (ep != NULL) {
        ep->client_codec = client_codec;
    }
}

void mrpc_endpoint_init_client(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                                const mrpc_link_ops *ops, const mrpc_client_codec *client_codec)
{
    mrpc_endpoint_init_client_ex(ep, name, link, ops, 0u, client_codec);
}

uint16_t mrpc_endpoint_alloc_req_id(mrpc_endpoint *ep)
{
    if (ep == NULL) {
        return 0;
    }
    /* 跳过在途的 req_id，最多尝试 MRPC_MAX_PENDING 次 */
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        uint16_t rid = ep->next_req_id;
        ep->next_req_id = (uint16_t)(ep->next_req_id + 1);
        if (ep->next_req_id == 0) {
            ep->next_req_id = 1;
        }
        /*
         * 占用判定只看 pending_used / pending_req_id，**不能**看 ctx 指针：
         * mrpc_endpoint_track(ep, rid, NULL) 是合法的（调用方不需要上下文），
         * 此时 find() 返回 NULL，但该 req_id 实际已被占用，
         * 靠 find() 判断会把它重复分配出去（M-4）。
         *
         * **三张表都要避开**（设计契约决策四：req_id 在端点内唯一）：
         *   pending_*  —— 本端点作为服务端时待处理的请求
         *   inflight[]  —— 本端点作为客户端时已发出、尚未回来的调用
         *   flights[]   —— 本端点作为服务端时正在执行的异步请求
         * 同一端点同时扮演两侧时，两套编号空间若独立，分配器会发出重复
         * req_id，响应将无法配对（要么错配，要么被当成超时）。
         */
        if (!mrpc_endpoint_is_tracked(ep, rid) && !mrpc_client_req_id_in_use(ep, rid) &&
            !mrpc_async_req_id_in_use(ep, rid)) {
            return rid;
        }
    }
    return 0; /* 空间耗尽 */
}

int mrpc_endpoint_track(mrpc_endpoint *ep, uint16_t req_id, void *ctx)
{
    if (ep == NULL) {
        return MRPC_ERR_NO_SPACE;
    }
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (!ep->pending_used[i]) {
            ep->pending_used[i] = 1;
            ep->pending_req_id[i] = req_id;
            ep->pending_ctx[i] = ctx;
            return MRPC_OK;
        }
    }
    return MRPC_ERR_NO_SPACE;
}

void mrpc_endpoint_untrack(mrpc_endpoint *ep, uint16_t req_id)
{
    if (ep == NULL) {
        return;
    }
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->pending_used[i] && ep->pending_req_id[i] == req_id) {
            ep->pending_used[i] = 0;
            ep->pending_ctx[i] = NULL;
            return;
        }
    }
}

void *mrpc_endpoint_find(mrpc_endpoint *ep, uint16_t req_id)
{
    if (ep == NULL) {
        return NULL;
    }
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->pending_used[i] && ep->pending_req_id[i] == req_id) {
            return ep->pending_ctx[i];
        }
    }
    return NULL;
}

/*
 * 该 req_id 是否在途（登记过）。
 *
 * 与 mrpc_endpoint_find 区分开：find 返回的是 ctx，
 * 而 ctx 允许为 NULL（调用方不需要上下文），
 * 因此「find == NULL」既可能是「没登记」，也可能是「登记了但 ctx 为空」。
 * 响应路径必须用本函数区分这两种情况，否则登记过的 req_id 永远不会被注销，
 * pending 槽位泄漏（M-5）。
 */
int mrpc_endpoint_is_tracked(const mrpc_endpoint *ep, uint16_t req_id)
{
    if (ep == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->pending_used[i] && ep->pending_req_id[i] == req_id) {
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ 异步并行 */

/*
 * 设置本端点异步 job 的默认超时（毫秒）。0 = 使用编译期默认。
 *
 * **超时从入队时刻起算**：deadline = 入队时刻 + timeout_ms，
 * 排队等待的时间计入超时预算（2026-12-07 拍板）。
 */
void mrpc_endpoint_set_async_timeout(mrpc_endpoint *ep, uint32_t timeout_ms)
{
    if (ep == NULL) {
        return;
    }
    ep->async_timeout_ms = timeout_ms;
}

/* ------------------------------------------------------------ 转发映射表 */

void mrpc_forward_init(mrpc_forward_table *t)
{
    if (t == NULL) {
        return;
    }
    memset(t, 0, sizeof(*t));
}

int mrpc_forward_add(mrpc_forward_table *t, uint16_t client_req_id, uint16_t target_req_id,
                     uint16_t method_id, uint32_t now_ms, uint32_t timeout_ms)
{
    return mrpc_forward_add_host(t, client_req_id, target_req_id, method_id, now_ms, timeout_ms,
                                 NULL);
}

int mrpc_forward_add_host(mrpc_forward_table *t, uint16_t client_req_id, uint16_t target_req_id,
                          uint16_t method_id, uint32_t now_ms, uint32_t timeout_ms,
                          mrpc_endpoint *host)
{
    if (t == NULL) {
        return MRPC_ERR_NO_SPACE;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (!t->entries[i].used) {
            t->entries[i].used = 1;
            t->entries[i].client_req_id = client_req_id;
            t->entries[i].target_req_id = target_req_id;
            t->entries[i].method_id = method_id;
            t->entries[i].deadline_ms = now_ms + timeout_ms;
            /*
             * 记录宿主端点：响应必须从宿主端点的链路原路返回。
             * 少了这一项，响应会从「收到响应的那一端」发回去（S-6）。
             */
            t->entries[i].host = host;
            t->count++;
            return MRPC_OK;
        }
    }
    return MRPC_ERR_NO_SPACE;
}

uint16_t mrpc_forward_lookup(mrpc_forward_table *t, uint16_t target_req_id)
{
    if (t == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && t->entries[i].target_req_id == target_req_id) {
            return t->entries[i].client_req_id;
        }
    }
    return 0;
}

mrpc_endpoint *mrpc_forward_host(mrpc_forward_table *t, uint16_t target_req_id)
{
    if (t == NULL) {
        return NULL;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && t->entries[i].target_req_id == target_req_id) {
            return t->entries[i].host;
        }
    }
    return NULL;
}

uint16_t mrpc_forward_target(mrpc_forward_table *t, uint16_t client_req_id)
{
    if (t == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && t->entries[i].client_req_id == client_req_id) {
            return t->entries[i].target_req_id;
        }
    }
    return 0;
}

void mrpc_forward_remove(mrpc_forward_table *t, uint16_t client_req_id)
{
    if (t == NULL) {
        return;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && t->entries[i].client_req_id == client_req_id) {
            t->entries[i].used = 0;
            if (t->count > 0) {
                t->count--;
            }
            return;
        }
    }
}

int mrpc_forward_expire(mrpc_forward_table *t, uint32_t now_ms)
{
    int n = 0;
    if (t == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && (int32_t)(now_ms - t->entries[i].deadline_ms) >= 0) {
            t->entries[i].used = 0;
            if (t->count > 0) {
                t->count--;
            }
            n++;
        }
    }
    return n;
}

/* ------------------------------------------------------------ 响应发送 */

/*
 * 编码选择：方法侧可直投 ∧ 链路侧许可 → LAYOUT，否则 WIRE。
 * WIRE 永远可用，因此这里永不失败。
 */
static mrpc_codec pick_codec(const mrpc_endpoint *ep, const mrpc_method_entry *m)
{
    int capable = (m != NULL && m->layout_capable) ? 1 : 0;
    return mrpc_codec_select(&ep->neg, capable);
}

/*
 * 按选定编码把返回值编码进 payload。
 *
 * WIRE：调 m->encode（线格式，跨架构安全）
 * LAYOUT：payload 就是返回值结构体的内存镜像，一次 memcpy，无编解码
 */
static int encode_result(const mrpc_method_entry *m, mrpc_codec codec, const void *result,
                          uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    if (m == NULL || result == NULL) {
        *out_len = 0;
        return MRPC_OK;
    }

    if (codec == MRPC_CODEC_LAYOUT && m->layout_ret_size > 0) {
        if (cap < m->layout_ret_size) {
            return MRPC_ERR_NO_SPACE;
        }
        memcpy(buf, result, m->layout_ret_size);
        *out_len = m->layout_ret_size;
        return MRPC_OK;
    }

    if (m->encode == NULL) {
        *out_len = 0;
        return MRPC_OK;
    }
    if (m->encode(result, buf, cap, out_len) != 0) {
        return MRPC_ERR_ENCODE;
    }
    return MRPC_OK;
}

/*
 * 按请求帧携带的编码标志解码请求参数到 args_buf。
 *
 * WIRE：调 m->decode
 * LAYOUT：payload 即参数结构体内存镜像，直接 memcpy（长度必须严格相等）
 *
 * args_cap 是目标缓冲的容量。框架**不能信任**生成的 decode 会写多少字节
 * （生成代码按 sizeof(消息结构体) 清零），因此必须在调用前硬校验：
 * 结构体放不进缓冲就直接返回 MRPC_ERR_NO_SPACE，绝不越界写。
 *
 * neg 是本端点的协商状态：LAYOUT 分支必须校验它（见下面 S-4 的说明）。
 *
 * out_written（可为 NULL）回填「实际写入 args_buf 的字节数」：
 * 异步路径要把参数从栈上暂存区拷进 job->args，必须知道拷多少字节。
 *
 * 返回 MRPC_OK / 错误码。
 */
static int decode_args(const mrpc_method_entry *m, const mrpc_negotiation *neg, uint8_t flags,
                       const uint8_t *payload, uint16_t payload_len, void *args_buf, size_t args_cap,
                       uint16_t *out_written)
{
    if (out_written != NULL) {
        *out_written = 0;
    }

    if (m == NULL) {
        return MRPC_OK;
    }

    /* 硬校验：声明的结构体必须放得进目标缓冲 */
    if ((size_t)m->args_size > args_cap || (size_t)m->layout_args_size > args_cap) {
        return MRPC_ERR_NO_SPACE;
    }

    if (m->args_size == 0 && m->layout_args_size == 0) {
        return MRPC_OK;
    }

    if ((flags & MRPC_FRAME_FLAG_LAYOUT) != 0u) {
        /*
         * 接收端也必须校验协商状态（S-4）。
         *
         * FLAG_LAYOUT 来自**收到的帧头**，是完全不可信的外部输入。
         * 早期版本无条件按本机内存镜像解释，对端只要在协商失败
         * （未握手 / 布局哈希不一致 / 对端不支持 LAYOUT）时仍发 LAYOUT 帧，
         * 本端就会用错误的语义解释这段内存（字节序、对齐、填充全都可能不同）。
         *
         * 判据与发送侧完全一致（mrpc_codec_select）：
         *   已协商 ∧ 布局一致 ∧ 对端支持 LAYOUT ∧ 方法可直投。
         * 任一不成立 → 按 WIRE 语义之外的处理：直接拒绝（MRPC_ERR_DECODE）。
         */
        if (mrpc_codec_select(neg, m->layout_capable) != MRPC_CODEC_LAYOUT) {
            return MRPC_ERR_DECODE;
        }
        if (m->layout_args_size == 0 || payload_len != m->layout_args_size) {
            return MRPC_ERR_DECODE;
        }
        memcpy(args_buf, payload, m->layout_args_size);
        if (out_written != NULL) {
            *out_written = m->layout_args_size;
        }
        return MRPC_OK;
    }

    if (m->decode == NULL) {
        return MRPC_ERR_DECODE;
    }
    if (m->decode(payload, payload_len, args_buf) != 0) {
        return MRPC_ERR_DECODE;
    }
    if (out_written != NULL) {
        *out_written = m->args_size;
    }
    return MRPC_OK;
}

int mrpc_send_response(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id, const void *result,
                       const mrpc_method_entry *m)
{
    uint8_t payload[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
    uint16_t payload_len = 0;

    if (ep == NULL || ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    mrpc_codec codec = pick_codec(ep, m);
    int rc = encode_result(m, codec, result, payload, (uint16_t)sizeof(payload), &payload_len);
    if (rc != MRPC_OK) {
        return rc;
    }

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), method_id, req_id, MRPC_MSG_RESPONSE,
                                   MRPC_CODEC_FLAG(codec), payload, payload_len);
    if (n == 0) {
        return MRPC_ERR_ENCODE;
    }
    /*
     * 统一走端点发送入口：
     *   - 异步开启 → 进端点发送队列，保证同一端点只有一个写者、整帧有序；
     *   - 否则 → 直发（与同步框架行为一致）。
     */
    return mrpc_async_tx_send(ep, frame, (uint16_t)n);
}

/*
 * 服务端 → 客户端的单向推送（无响应）。
 *
 * 帧形态：type = MRPC_MSG_ONEWAY，且带方向位 MRPC_FRAME_FLAG_PUSH。
 * 接收端看到方向位就**不会**执行任何本地实现，只把载荷交给 on_push 回调。
 *
 * 载荷语义与响应帧一致：**结果结构体的编码字节**。
 *   服务端用方法表的 encode 编（客户端用 codec 的 decode_ret 解），
 *   即"服务端编码器 ↔ 客户端解码器"这一对刚好对称。
 *
 * 编码固定用 WIRE：
 *   LAYOUT 直投的解码路径（客户端的 decode_ret）目前只处理 WIRE 语义，
 *   推送帧若带 LAYOUT 标志会被按线格式误解。因此这里**不**参与编码协商，
 *   一律走 m->encode，跨架构也安全。
 *
 * req_id 固定 0：推送没有请求-响应配对，0 表示"无请求"。
 *
 * result / m 为 NULL 时发空载荷（通知型推送）。
 */
int mrpc_send_push(mrpc_endpoint *ep, uint16_t method_id, const void *result,
                   const mrpc_method_entry *m)
{
    uint8_t payload[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
    uint16_t payload_len = 0;

    if (ep == NULL || ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    if (m != NULL && result != NULL && m->encode != NULL) {
        if (m->encode(result, payload, (uint16_t)sizeof(payload), &payload_len) != 0) {
            return MRPC_ERR_ENCODE;
        }
    }

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), method_id, 0, MRPC_MSG_ONEWAY,
                                   MRPC_FRAME_FLAG_PUSH, payload, payload_len);
    if (n == 0) {
        return MRPC_ERR_ENCODE;
    }
    /* 与响应同一条发送入口：异步开启时进端点发送队列，保证整帧有序、不交织 */
    return mrpc_async_tx_send(ep, frame, (uint16_t)n);
}

int mrpc_send_error(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id, int code)
{
    uint8_t payload[2];
    uint16_t payload_len = 0;

    if (ep == NULL || ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    payload[0] = (uint8_t)(code & 0xFF);
    payload[1] = (uint8_t)((code >> 8) & 0xFF);
    payload_len = 2;

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), method_id, req_id, MRPC_MSG_ERROR, payload,
                                payload_len);
    if (n == 0) {
        return MRPC_ERR_ENCODE;
    }
    return mrpc_async_tx_send(ep, frame, (uint16_t)n);
}

/* ------------------------------------------------------------ 分发 */

static int mrpc_dispatch_request(mrpc_endpoint *ep, mrpc_forward_table *fwd, uint16_t method_id,
                                  uint16_t req_id, uint8_t flags, const uint8_t *payload,
                                  uint16_t payload_len)
{
    const mrpc_method_entry *m = mrpc_method_find(method_id);

    /*
     * 转发判定以**端点**为准，而不是方法表的全局 remote 标记。
     *
     * 原因：同一个方法在主核上要转发、在从核上要本地执行，
     * 这是端点属性，不是方法属性（方法注册表全局共享，见架构设计决策四）。
     * 方法表的 remote 标记只用于生成 stub 形态（本地实现骨架 vs 转发代理），
     * 不参与运行时判定。
     *
     * 因此：路由回调命中即转发；不命中即本地执行。
     */
    mrpc_forward_route route;
    int have_route = 0;
    if (ep->route != NULL && ep->route(method_id, &route) == MRPC_OK && route.target != NULL) {
        have_route = 1;
    }

    /* 1) 方法不存在 → 错误响应 */
    if (m == NULL) {
        mrpc_send_error(ep, method_id, req_id, MRPC_ERR_UNKNOWN_METHOD);
        return MRPC_OK;
    }

    /* 3) 路由命中 → 转发 */
    if (have_route) {        /* 目标端点分配自己的 req_id，与本端点空间独立 */
        uint16_t target_rid = mrpc_endpoint_alloc_req_id(route.target);
        if (target_rid == 0) {
            mrpc_send_error(ep, method_id, req_id, MRPC_ERR_NO_SPACE);
            return MRPC_OK;
        }

        /*
         * 登记映射：目标 req_id ↔ 本端点 req_id。
         *
         * 宿主端点记为 ep —— 也就是**收到原始请求的那一端**（上位机侧）。
         * 响应回来时要从它的链路原路返回上位机（S-6）。
         */
        if (fwd != NULL) {
            int rc = mrpc_forward_add_host(fwd, req_id, target_rid, method_id, 0, 0, ep);
            if (rc != MRPC_OK) {
                mrpc_send_error(ep, method_id, req_id, MRPC_ERR_NO_SPACE);
                return MRPC_OK;
            }
        }

        /*
         * 改写 method_id 后转发。
         *
         * 编码标志原样带过去：本端不解码、不重编码，payload 字节原样转发。
         * 因此上游用什么编码，下游就按什么编码解释——这正是"主核盲转"能成立的前提。
         */
        uint8_t frame[MRPC_MAX_FRAME_SIZE];
        size_t n = mrpc_frame_build_ex(frame, sizeof(frame), route.target_method_id, target_rid,
                                       MRPC_MSG_REQUEST, flags, payload, payload_len);
        if (n == 0) {
            if (fwd != NULL) {
                mrpc_forward_remove(fwd, req_id);
            }
            mrpc_send_error(ep, method_id, req_id, MRPC_ERR_ENCODE);
            return MRPC_OK;
        }
        return mrpc_async_tx_send(route.target, frame, (uint16_t)n);
    }

    /* 4) 本地实现 */
    mrpc_scratch args_scratch;
    mrpc_scratch ret_scratch;
    void *args_buf = args_scratch.bytes_;
    void *ret_buf = ret_scratch.bytes_;
    uint16_t args_len = 0; /* 解码实际写入的字节数（异步路径要拷进 job->args） */

    /*
     * 结构体尺寸硬校验：请求/响应结构体都必须放得进暂存区。
     * 不合规的方法直接回错误，绝不让 decode 去踩栈。
     */
    if (!method_fits_scratch(m)) {
        mrpc_send_error(ep, method_id, req_id, MRPC_ERR_NO_SPACE);
        return MRPC_OK;
    }

    if (m->args_size > 0 || m->layout_args_size > 0) {
        int rc = decode_args(m, &ep->neg, flags, payload, payload_len, args_buf,
                             MRPC_SCRATCH_CAPACITY, &args_len);
        if (rc != MRPC_OK) {
            mrpc_send_error(ep, method_id, req_id, rc);
            return MRPC_OK;
        }
    }

    /*
     * 返回缓冲区先清零：实现函数只填自己关心的字段，
     * 未填的字段必须是确定的默认值，否则 nanopb 会把栈上的垃圾编码上线。
     */
    if (m->ret_size > 0) {
        memset(ret_buf, 0, m->ret_size);
    }

#if MRPC_ENABLE_ASYNC
    /*
     * 异步拦截（设计契约 v1 §5）。
     *
     * 三个降级条件（不满足就是同步执行，行为与异步路径完全等价）：
     *   - 方法未标记 async_capable
     *   - 全局异步池未初始化（mrpc_async_pool_ready() == 0）
     *   - 请求是 ONEWAY —— ONEWAY 走的是 mrpc_dispatch_view 的独立分支，
     *     根本到不了这里，天然同步
     */
    if (m->async_capable && mrpc_async_pool_ready()) {
        int arc = mrpc_async_submit(ep, m, method_id, req_id, args_buf, args_len);
        if (arc == MRPC_OK) {
            /*
             * 投递成功：**本帧不回任何响应**。
             * 响应由 worker 执行完 impl 后自行发出（B 路线）。
             */
            return MRPC_OK;
        }
        if (arc == MRPC_ERR_DISPATCH) {
            /*
             * 端点已关闭（正在被销毁）：**不回任何帧**。
             *
             * 端点都要拆了还往它的链路上写帧没有意义；
             * 对端收不到回应，自会在自己的超时里收尾。
             */
            return MRPC_OK;
        }
        /*
         * 投递失败（在途超配额 / 全局队列满）：
         * 回 MRPC_ERR_NO_SPACE 背压，**不静默丢弃**。
         * 在途条目与队列元素已由 mrpc_async_submit 回收。
         */
        mrpc_send_error(ep, method_id, req_id, MRPC_ERR_NO_SPACE);
        return MRPC_OK;
    }
#endif

    int rc = m->impl((m->args_size > 0) ? args_buf : NULL, (m->ret_size > 0) ? ret_buf : NULL);
    if (rc != MRPC_OK) {
        mrpc_send_error(ep, method_id, req_id, rc);
        return MRPC_OK;
    }
    return mrpc_send_response(ep, method_id, req_id, (m->ret_size > 0) ? ret_buf : NULL, m);
}

int mrpc_dispatch_view(mrpc_endpoint *ep, mrpc_forward_table *fwd, const mrpc_frame_view *view)
{
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;
    uint8_t flags = 0;

    if (ep == NULL || view == NULL || view->frame == NULL) {
        return MRPC_ERR_BAD_FRAME;
    }
    /*
     * 帧头解析会读满 12 字节（magic..hdr_crc），
     * 因此**必须先确认帧长足够**，否则短帧会越界读（M-11）。
     * 早期版本先解析帧头再校验长度，短帧就已经越界了。
     */
    if (view->frame_len < (uint16_t)MRPC_FRAME_HEADER_SIZE) {
        return MRPC_ERR_BAD_FRAME;
    }
    if (!mrpc_frame_parse_header_ex(view->frame, &type, &method_id, &req_id, &payload_len, &flags)) {
        return MRPC_ERR_BAD_FRAME;
    }
    if (view->frame_len < (uint16_t)(MRPC_FRAME_HEADER_SIZE + payload_len)) {
        return MRPC_ERR_BAD_FRAME;
    }

    const uint8_t *payload = view->payload;

    switch (type) {
    case MRPC_MSG_HANDSHAKE:
        /* 握手：更新协商状态，必要时回应 */
        return mrpc_negotiation_on_hello(ep->link, ep->ops, &ep->neg, payload, payload_len);

    case MRPC_MSG_REQUEST:
        return mrpc_dispatch_request(ep, fwd, method_id, req_id, flags, payload, payload_len);

    case MRPC_MSG_ONEWAY: {
        /*
         * 方向位消歧：
         *   bit6 = 0 → 客户端 → 服务端的单向请求：查方法表并执行本地 impl，不回响应。
         *   bit6 = 1 → 服务端 → 客户端的推送：**绝不执行本地 impl**，
         *               只把载荷原样交给 on_push 回调。
         *
         * 没有方向位时，服务端推送会被客户端误当成"要执行的单向请求"，
         * 从而在客户端上跑起不该跑的实现 —— 这是这个方向位存在的全部理由。
         */
        if ((flags & MRPC_FRAME_FLAG_PUSH) != 0u) {
            /*
             * 投递结果（1 = 已被 on_push 消费）不是错误码，
             * 分发层对外只报 MRPC_OK / 错误码，所以这里统一回 MRPC_OK。
             */
            (void)mrpc_client_deliver_push(ep, method_id, payload, payload_len);
            return MRPC_OK;
        }
        /* 单向通知：执行但不回响应 */
        const mrpc_method_entry *m = mrpc_method_find(method_id);
        if (m == NULL) {
            return MRPC_OK;
        }
        if (m->impl == NULL) {
            return MRPC_OK;
        }
        mrpc_scratch args_scratch;
        void *args_buf = args_scratch.bytes_;
        if (!method_fits_scratch(m)) {
            return MRPC_ERR_NO_SPACE;
        }
        if (m->args_size > 0 || m->layout_args_size > 0) {
            int rc = decode_args(m, &ep->neg, flags, payload, payload_len, args_buf,
                                 MRPC_SCRATCH_CAPACITY, NULL);
            if (rc != MRPC_OK) {
                return rc;
            }
        }
        (void)m->impl((m->args_size > 0) ? args_buf : NULL, NULL);
        return MRPC_OK;
    }

    case MRPC_MSG_RESPONSE:
    case MRPC_MSG_ERROR: {
        /* 响应：先查转发映射（从核回给主核的响应走这条路） */
        if (fwd != NULL) {
            uint16_t client_rid = mrpc_forward_lookup(fwd, req_id);
            if (client_rid != 0) {
                /*
                 * 响应必须**原路返回**：从宿主端点（收到原始请求的那一端）的链路发出去。
                 *
                 * 早期版本用 ep->ops->send_frame(ep->link, ...)，
                 * 而 ep 是**收到响应的那一端**（从核侧），
                 * 于是响应被原路退回从核，上位机永远收不到（见 S-6：
                 * 实测 host_link 发出 0 字节、slave_link 发出 14 字节）。
                 *
                 * 宿主端点在转发登记时就写进了转发表（mrpc_forward_add_host）。
                 */
                mrpc_endpoint *host = mrpc_forward_host(fwd, req_id);
                /* 重映射回主控端点的 req_id，转发给主控端点 */
                mrpc_forward_remove(fwd, client_rid);
                uint8_t out[MRPC_MAX_FRAME_SIZE];
                size_t n = mrpc_frame_build_ex(out, sizeof(out), method_id, client_rid, type, flags,
                                               payload, payload_len);
                if (n == 0) {
                    return MRPC_ERR_ENCODE;
                }
                if (host != NULL && host->ops != NULL && host->ops->send_frame != NULL) {
                    return mrpc_async_tx_send(host, out, (uint16_t)n);
                }
                /* 没有宿主信息（老接口登记的条目）→ 退回旧行为：从当前端点发出 */
                return mrpc_async_tx_send(ep, out, (uint16_t)n);
            }
        }
        /*
         * 2) 客户端在途表：本端点作为客户端发起的调用，响应直接回到本端点。
         *
         * 查找顺序固定为 fwd → 客户端在途表 → 服务端 pending 表
         * （设计契约 §2.5）。三张表都以 req_id 为键，靠顺序区分归属：
         *   fwd     —— 从核回给主核的响应（要还原 req_id 并原路返回）
         *   inflight—— 本端点作为客户端发出去的请求
         *   pending —— 本端点作为服务端收到的请求
         */
        if (mrpc_client_deliver_response(ep, req_id, type, payload, payload_len)) {
            /*
             * 已由客户端完成回调消费。
             * 载荷指针指向帧内缓冲，**仅在回调执行期间有效** —— 这里不做拷贝，
             * 回调返回后 payload 即失效（与 mrpc_frame_view 的约定一致）。
             */
            return MRPC_OK;
        }
        /*
         * 3) 服务端 pending 表：本端点直接收到的响应。
         *
         * 早期版本找到 ctx 后只做 untrack，**载荷整个丢掉**，
         * 框架本体因此无法完成一次请求/响应闭环（见 M-3）。
         * 现在：注销的同时把载荷交给端点的 on_response 回调。
         *
         * 判定用 mrpc_endpoint_is_tracked 而不是 find() != NULL：
         * 登记时 ctx 允许为 NULL，那种情况下早期版本不会 untrack，
         * pending 槽位永久泄漏（M-5）。
         */
        if (mrpc_endpoint_is_tracked(ep, req_id)) {
            void *ctx = mrpc_endpoint_find(ep, req_id);
            /*
             * 注意：异步请求**不进** pending 表（在途表 flights[] 是它的事实源），
             * 所以这里不需要「ctx 是不是 job」的判定 —— 异步请求的 req_id
             * 在 pending 表里查不到，落到这里就说明是普通响应。
             */
            mrpc_endpoint_untrack(ep, req_id);
            if (ep->on_response != NULL) {
                ep->on_response(ep, ctx, method_id, req_id, type, payload, payload_len);
            }
        }
        return MRPC_OK;
    }

    default:
        return MRPC_ERR_BAD_FRAME;
    }
}

int mrpc_dispatch(mrpc_endpoint *ep, mrpc_forward_table *fwd, const uint8_t *frame, uint16_t len)
{
    mrpc_frame_view view;

    if (frame == NULL) {
        return MRPC_ERR_BAD_FRAME;
    }
    view.frame = frame;
    view.frame_len = len;
    view.payload = mrpc_frame_payload(frame);
    view.payload_len = 0;
    return mrpc_dispatch_view(ep, fwd, &view);
}

/*
 * 数据路径：处理一帧收到的数据。
 *
 * 语义 = 旧 poll() 里的「dispatch → 归还视图」部分。
 *
 * 视图所有权随本次调用转移给框架：无论分发成功与否，
 * 都必须回调 on_view_consumed —— 共享内存链路靠它释放槽位所有权。
 * 漏掉这一句 = SHM 槽位永久泄漏（端点很快耗尽槽位）。
 */
int mrpc_endpoint_on_frame(mrpc_endpoint *ep, mrpc_forward_table *fwd,
                           const mrpc_frame_view *view)
{
    int rc;

    if (ep == NULL || view == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    rc = mrpc_dispatch_view(ep, fwd, view);

    if (ep->ops != NULL && ep->ops->on_view_consumed != NULL) {
        ep->ops->on_view_consumed(ep->link);
    }
    return rc;
}

/*
 * 时间路径：推进端点时钟 + 扫在途表 + 推链路待发字节 + 回收客户端超时。
 *
 * 顺序固定（设计契约 §5.1）：
 *   set_time → async_scan → tx_flush → client_expire
 *
 * - set_time 在最前：async_scan 与 client_expire 都以 ep->now_ms 为时间基准，
 *   时钟没先推进就会用旧时间判超时（判早了或判晚了）。
 * - async_scan 在 tx_flush 之前：超时要先判权（回 ERROR 帧），
 *   帧进发送队列后由 tx_flush 推出去。
 * - client_expire 最后：它触发的完成回调可能重入 RPC，
 *   放在最后可以让本轮该做的帧先落进发送队列。
 *
 * MRPC_ASYNC_TICK=0 时本函数是**空桩**：不刷新时钟、不扫在途表、
 * 不做超时回收。API 仍然存在，移植方代码不需要条件编译。
 */
void mrpc_endpoint_tick(mrpc_endpoint *ep, uint32_t now_ms)
{
#if MRPC_ASYNC_TICK
    if (ep == NULL) {
        return;
    }

    /* 1) 推进端点时钟（框架不读系统时钟，时间由移植方给） */
    mrpc_endpoint_set_time(ep, now_ms);

    /* 2) 扫异步在途表：判超时（判权成功 → 回 ERROR 帧） */
#if MRPC_ENABLE_ASYNC
    mrpc_async_scan(ep);
#endif

    /* 3) 排空端点发送队列 / 链路内部没写完的字节 */
    mrpc_async_tx_flush(ep);

    /* 4) 回收超时的客户端调用（触发 status=MRPC_ERR_TIMEOUT 的完成回调） */
    mrpc_client_expire(ep);
#else
    (void)ep;
    (void)now_ms;
#endif
}

int mrpc_tick_all(uint32_t now_ms)
{
#if MRPC_ASYNC_TICK
    mrpc_endpoint *snap[MRPC_MAX_ENDPOINTS];
    uint16_t idx[MRPC_MAX_ENDPOINTS];
    int n = 0;
    int j;

    /*
     * 阶段 1：持锁快照。
     *
     * 只拷指针、不在这里调 tick —— tick 内部的 set_time / scan /
     * tx_flush / expire 每一个都会拿同一把池锁，持锁调用就是自锁死锁。
     * 同时给每个端点记一次 tick_refs，deinit 据此判断能否释放。
     */
    mrpc_async_lock();
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ENDPOINTS; ++i) {
        mrpc_reg_entry *e = &g_ep_registry[i];
        if (e->ep != NULL && !e->closing) {
            snap[n] = e->ep;
            idx[n] = i;
            e->tick_refs++;
            n++;
        }
    }
    mrpc_async_unlock();

    /* 阶段 2：锁外逐个 tick —— 与单个 mrpc_endpoint_tick 语义完全相同 */
    for (j = 0; j < n; ++j) {
        mrpc_endpoint_tick(snap[j], now_ms);
    }

    /* 阶段 3：归还 tick_refs；已摘表且归零的槽位在此真正释放、可复用 */
    mrpc_async_lock();
    for (j = 0; j < n; ++j) {
        mrpc_reg_entry *e = &g_ep_registry[idx[j]];
        if (e->tick_refs > 0u) {
            e->tick_refs--;
        }
        if (e->closing && e->tick_refs == 0u) {
            e->ep = NULL;
            e->closing = 0;
        }
    }
    mrpc_async_unlock();
    return n;
#else
    (void)now_ms;
    return 0;
#endif
}

void mrpc_endpoint_deinit(mrpc_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }

    /*
     * 摘表：tick_all 的下一轮快照将不再看到本端点。
     * closing 引脚让「已取出但还没 tick 完」的快照自然收敛：
     * 那些快照的 tick_refs 会在阶段 3 归零，can_free 据此放行。
     */
    mrpc_async_lock();
    int at = reg_find(ep);
    if (at >= 0) {
        if (g_ep_registry[at].tick_refs == 0u) {
            /* 无在途 tick：立即清槽，注册表名额可复用 */
            g_ep_registry[at].ep = NULL;
            g_ep_registry[at].closing = 0;
        } else {
            /* 有在途 tick：标记 closing，等 tick_all 阶段 3 归零后清槽 */
            g_ep_registry[at].closing = 1;
        }
    }
    mrpc_async_unlock();

    /* 标记异步端点不活跃（宏关闭时是空桩） */
    mrpc_async_endpoint_close(ep);
}

int mrpc_endpoint_can_free(const mrpc_endpoint *ep)
{
    if (ep == NULL) {
        return 1;
    }

    int in_flight_tick = 0;
    mrpc_async_lock();
    int at = reg_find(ep);
    if (at >= 0 && g_ep_registry[at].tick_refs > 0u) {
        in_flight_tick = 1;
    }
    mrpc_async_unlock();

    if (in_flight_tick) {
        return 0;
    }
    /* 异步在途归零（宏关闭时空桩恒返回 0） */
    return mrpc_async_endpoint_pending(ep) == 0u;
}
