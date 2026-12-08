/*
 * minirpc - 真实并发回归测试（真线程 + 真 TCP）
 *
 * 补的是什么空白
 * --------------
 * tests/test_async.c 覆盖的是**框架状态机逻辑**：单线程 + 假 OSAL（手动 drain），
 * 用来确定性地验证槽位分配、超时、背压、req_id 不撞号、逐字节等价。
 *
 * 它**没有**覆盖的东西，正是本文件要补的：
 *   1. 真实线程：worker 与 poll 线程同时操作全局 MQ / 在途表时的竞态
 *   2. 真实 TCP：字节流的粘包/半包、连接生命周期
 *   3. 真实并发：多个客户端同时打耗时方法，服务端是否真的并行
 *   4. **worker 自己写回响应**：没有唤醒通道，延迟不依赖任何 poll 周期
 *
 * 为什么必须真跑
 * --------------
 * 假 OSAL 的价值是「确定性」，代价是**永远不会发生竞态**。
 * 而异步路径的整个存在理由就是跨线程共享内存 ——
 * 「worker 写完响应之前不能让第二个 worker 插队」这条契约在单线程下是废话。
 * 不真跑一遍，等于把最危险的假设留到了用户板上才第一次暴露。
 *
 * v2 架构下的形态（2026-12-07，MQ+Lock 路线）
 * -------------------------------------------
 * 旧版是「每端点一个 job 池 + OSAL.post(fn,arg) + UDP 唤醒通道」。
 * 现在是：
 *   - **全局一份 MQ**（深度 D = MRPC_ASYNC_MQ_DEPTH = 8），由框架持有；
 *   - **全局固定 M 个常驻 worker**（M = MRPC_ASYNC_WORKERS = 4），由适配层起；
 *   - **没有唤醒通道**：worker 判权成功后自己把响应帧写出去。
 *
 * 因此本文件的适配层（OSAL）只有三件事要做：
 *   1. 提供一把全局临界区锁（框架用它保护 MQ / 在途表 / 端点发送队列）；
 *   2. 提供 spawn_workers()：起 M 个常驻线程，每个反复调用框架给的 worker 入口；
 *   3. 提供 notify_post/notify_wait：队列事件的计数信号量（入队一次 give 一次）。
 *
 * 旧的「perjob 模式」（每个 job 新建一个线程）在 v2 里**不存在了**：
 * 框架只提供 spawn_workers 一个入口，「跑多少个执行上下文」由适配层决定，
 * 但「什么时候跑、跑什么」由框架决定 —— 适配层没有 per-job 的位置。
 *
 * 线程模型
 * --------
 *   accept 线程   ：接受连接，每条连接派生一个处理线程
 *   连接处理线程  ：一个端点 + 一个 poll 循环（收帧 + 判超时）
 *   worker        ：全局固定 M 个，吃全局 MQ 里的元素
 *   客户端线程    ：M 个，各自建 TCP 连接并发调用
 *
 * 每条连接一个端点：端点持有自己的在途表（q 个槽位）与发送队列，
 * 而 worker 池与 MQ 是**全局共享的** —— 这正是「OSAL 是移植层、端点是资源单位」
 * 的设计意图。
 *
 * 用例
 * ----
 *   C1  多客户端并发：4 个客户端 × 各 1 个 200ms 耗时方法
 *       → 墙钟 ≈ 200ms（真并行）；退化为串行则 ≈ 800ms
 *   C2  单连接多路并发：1 个连接连发 2 个请求（端点配额 q=2 之内）
 *       → 2 个响应全部回来，req_id 各自配对正确（不串号）
 *   C3  响应内容正确性：并发下 payload 不串（每个响应对应自己的请求）
 *   C3b 单连接超配额：连发 4 个请求（q=2 之外）
 *       → 超额部分必须被**明确背压**（MRPC_ERR_NO_SPACE），不能静默丢、不能卡死
 *   C4  同步方法语义不变
 *   C5  响应延迟与 poll 周期无关：服务端 recv 超时放到 500ms，120ms 的耗时方法
 *       → 响应仍须在 ~130ms 内回到客户端（worker 自己写出，不等 poll 醒）
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -pthread -DMRPC_ENABLE_ASYNC=1 -Iinclude \
 *       tests/test_concurrent_tcp.c src/minirpc.c src/minirpc_async.c \
 *       src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       src/minirpc_tcp_link.c -o build/test_concurrent_tcp
 */

#include "minirpc.h"
#include "minirpc_tcp_link.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcp.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if !MRPC_ENABLE_ASYNC
#error "本用例必须在 -DMRPC_ENABLE_ASYNC=1 下编译"
#endif

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...)                             \
    do                                                    \
    {                                                     \
        if (cond)                                         \
        {                                                 \
            g_pass++;                                     \
        }                                                 \
        else                                              \
        {                                                 \
            g_fail++;                                     \
            printf("  [FAIL] " fmt "\n", ##__VA_ARGS__); \
        }                                                 \
    } while (0)

/* ------------------------------------------------------------ 方法号 */

#define MID_SLOW 1u /* 耗时方法：args.value = 睡眠毫秒数，ret.value = 同值 */
#define MID_FAST 2u /* 快速方法：args.value = x，ret.value = x+1 */

/* 测试用消息结构体（8 字节，无填充） */
typedef struct {
    uint32_t value;
    uint32_t echo;
} test_msg;

/* ------------------------------------------------------------ 工具 */

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint32_t)ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000L));
}

static void sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000L);
    (void)nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------ 服务端方法表 */

static int test_decode(const uint8_t *buf, uint16_t len, void *args)
{
    test_msg *m = (test_msg *)args;
    memset(m, 0, sizeof(*m));
    if (len >= 4u) {
        m->value = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) |
                   ((uint32_t)buf[3] << 24);
    }
    return 0;
}

static int test_encode(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    const test_msg *m = (const test_msg *)result;
    if (cap < 4u) {
        return -1;
    }
    buf[0] = (uint8_t)(m->value & 0xFFu);
    buf[1] = (uint8_t)((m->value >> 8) & 0xFFu);
    buf[2] = (uint8_t)((m->value >> 16) & 0xFFu);
    buf[3] = (uint8_t)((m->value >> 24) & 0xFFu);
    *out_len = 4u;
    return 0;
}

/*
 * 耗时 impl：睡 args.value 毫秒。
 *
 * 这是并发度的探针：如果框架没有把耗时方法投递到 worker，
 * 服务端的 poll 线程就会被这个 sleep 堵住，墙钟时间线性叠加。
 *
 * 注意这里用 nanosleep 而不是忙等：单核平台上（ESP32-C5）忙等无法体现
 * 并发收益，而睡眠会让出 CPU，正是异步化在单核上的真实价值所在。
 */
static int slow_impl(const void *args, void *result)
{
    const test_msg *a = (const test_msg *)args;
    test_msg *r = (test_msg *)result;
    uint32_t ms = (a != NULL) ? a->value : 0u;
    struct timespec ts;

    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000L);
    (void)nanosleep(&ts, NULL);

    r->value = ms;
    r->echo = 0u;
    return MRPC_OK;
}

static int fast_impl(const void *args, void *result)
{
    const test_msg *a = (const test_msg *)args;
    test_msg *r = (test_msg *)result;
    r->value = (a != NULL) ? (a->value + 1u) : 0u;
    r->echo = 0u;
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_SLOW, "T", "slow",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        slow_impl,
        1u /* async_capable */
    },
    {
        MID_FAST, "T", "fast",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        fast_impl,
        0u
    },
};

const uint16_t mrpc_method_count = (uint16_t)(sizeof(mrpc_methods) / sizeof(mrpc_methods[0]));

const mrpc_method_entry *mrpc_method_find(uint16_t method_id)
{
    for (uint16_t i = 0; i < mrpc_method_count; ++i) {
        if (mrpc_methods[i].method_id == method_id) {
            return &mrpc_methods[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ 客户端 codec */

static uint16_t cc_args_size(uint16_t method_id)
{
    (void)method_id;
    return (uint16_t)sizeof(test_msg);
}

static int cc_encode_args(uint16_t method_id, const void *args, uint8_t *buf, uint16_t cap,
                          uint16_t *out_len)
{
    (void)method_id;
    const test_msg *m = (const test_msg *)args;
    if (cap < 4u) {
        return MRPC_ERR_NO_SPACE;
    }
    buf[0] = (uint8_t)(m->value & 0xFFu);
    buf[1] = (uint8_t)((m->value >> 8) & 0xFFu);
    buf[2] = (uint8_t)((m->value >> 16) & 0xFFu);
    buf[3] = (uint8_t)((m->value >> 24) & 0xFFu);
    *out_len = 4u;
    return MRPC_OK;
}

static int cc_decode_ret(uint16_t method_id, const uint8_t *payload, uint16_t len, void *ret,
                          uint16_t ret_cap)
{
    (void)method_id;
    if (ret_cap < (uint16_t)sizeof(test_msg)) {
        return MRPC_ERR_NO_SPACE;
    }
    test_msg *m = (test_msg *)ret;
    memset(m, 0, sizeof(*m));
    if (len >= 4u) {
        m->value = (uint32_t)payload[0] | ((uint32_t)payload[1] << 8) | ((uint32_t)payload[2] << 16) |
                   ((uint32_t)payload[3] << 24);
    }
    return 0;
}

static uint16_t cc_ret_size(uint16_t method_id)
{
    (void)method_id;
    return (uint16_t)sizeof(test_msg);
}

static uint8_t cc_layout_capable(uint16_t method_id)
{
    (void)method_id;
    return 0u; /* 走 WIRE */
}

static const mrpc_client_codec CLIENT_CODEC = {
    cc_args_size,
    cc_encode_args,
    cc_decode_ret,
    cc_ret_size,
    cc_layout_capable
};

/* ------------------------------------------------------------ 适配层 OSAL（v2） */

/*
 * v2 的 OSAL 是**全局一份**（不是每端点一份）：
 * MQ 与 worker 池都是全局的，适配层提供的那把临界区锁因此也是全局的。
 *
 * 三组能力：
 *   [1] lock / unlock      —— 框架用它保护 MQ 头尾、各端点在途表、端点发送队列
 *   [2] spawn_workers      —— 起 count 个常驻线程，每个反复调用框架给的 worker 入口
 *   [3] notify_post / wait —— 队列事件的计数信号量（入队一次 give 一次）
 *
 * 生命周期：osal_user 必须**长生命周期**（静态对象）。
 * 全局池会一直持有它的指针 —— 指向栈对象就是 UAF。
 */
#define OSAL_MAX_WORKERS 8u

typedef struct {
    pthread_mutex_t m;   /* 框架临界区 */
    pthread_cond_t cv;   /* 队列事件 */
    unsigned sem;        /* 计数信号量：未消费的事件数 */
    pthread_t workers[OSAL_MAX_WORKERS];
    uint32_t worker_count;
} osal_ctx;

/* 静态：全局池长期持有它的指针 */
static osal_ctx g_osal;

static void osal_lock(void *user)
{
    osal_ctx *c = (osal_ctx *)user;
    pthread_mutex_lock(&c->m);
}

static void osal_unlock(void *user)
{
    osal_ctx *c = (osal_ctx *)user;
    pthread_mutex_unlock(&c->m);
}

/*
 * 队列里多了一个元素：唤醒等待中的 worker。
 *
 * 用**计数信号量**而不是布尔标志：入队一次 give 一次，
 * 「队列里有几个元素」与「信号量计数」天然对齐，不会丢唤醒。
 *
 * 用 broadcast 而不是 signal：一次 give 只应唤醒一个 worker，
 * 但多唤醒只是让其余 worker 重新检查计数（count == 0 就继续等），
 * 换来的是「框架关闭池后所有 worker 都能及时看到 ready == 0」。
 */
static int osal_notify_post(void *user)
{
    osal_ctx *c = (osal_ctx *)user;

    pthread_mutex_lock(&c->m);
    c->sem++;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->m);
    return MRPC_OK;
}

/*
 * 等队列事件。
 *
 * 超时返回非 MRPC_OK（框架会继续等，不会因此退出）。
 * 框架的 worker 入口是「void 内部自己循环」的形式，
 * 因此这里只要保证「有事件就尽快返回、没事件就最多等 timeout_ms」。
 */
static int osal_notify_wait(void *user, uint32_t timeout_ms)
{
    osal_ctx *c = (osal_ctx *)user;
    struct timespec ts;
    int rc = MRPC_ERR_TIMEOUT;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(timeout_ms / 1000u);
    ts.tv_nsec += (long)((timeout_ms % 1000u) * 1000000L);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&c->m);
    while (c->sem == 0u) {
        if (pthread_cond_timedwait(&c->cv, &c->m, &ts) == ETIMEDOUT) {
            break;
        }
    }
    if (c->sem > 0u) {
        c->sem--;
        rc = MRPC_OK;
    }
    pthread_mutex_unlock(&c->m);
    return rc;
}

/* worker 线程的入口载体 */
typedef struct {
    void (*fn)(void *);
    void *arg;
} worker_boot;

/*
 * worker 线程体。
 *
 * 框架给的 worker 入口自己就是一个常驻循环（等事件 → 取件 → 执行 → 继续等），
 * 它只在全局池关闭时返回 —— 所以这里调用一次就够了。
 */
static void *osal_worker_body(void *p)
{
    worker_boot *b = (worker_boot *)p;
    b->fn(b->arg);
    free(b);
    return NULL;
}

/*
 * 起 count 个常驻 worker。
 *
 * 语义要求（见 minirpc_osal.h）：
 *   - 必须**立即返回**，不得等 worker 执行完；
 *   - fn 在**另一个执行上下文**里被反复调用。
 */
static int osal_spawn_workers(void *user, void (*fn)(void *), void *arg, uint32_t count)
{
    osal_ctx *c = (osal_ctx *)user;

    if (count == 0u || count > OSAL_MAX_WORKERS) {
        return MRPC_ERR_DISPATCH;
    }
    c->worker_count = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        worker_boot *b = (worker_boot *)malloc(sizeof(*b));
        if (b == NULL) {
            return MRPC_ERR_NO_SPACE;
        }
        b->fn = fn;
        b->arg = arg;
        if (pthread_create(&c->workers[i], NULL, osal_worker_body, b) != 0) {
            free(b);
            return MRPC_ERR_NO_SPACE;
        }
        c->worker_count++;
    }
    return MRPC_OK;
}

static const mrpc_osal_ops OSAL_OPS = {
    osal_lock,
    osal_unlock,
    osal_spawn_workers,
    osal_notify_post,
    osal_notify_wait
};

/* ------------------------------------------------------------ 服务端 */

/*
 * 服务端连接的 recv 超时（毫秒）。
 *
 * 用原子量：accept 线程读它，主线程在用例之间改它。
 * C5 会把它放大到 500ms —— 放大之后「响应是否仍及时」就完全取决于
 * **响应是不是 worker 自己写出去的**（没有唤醒通道，收帧线程醒不醒都无所谓）。
 */
#define TEST_RECV_TIMEOUT_MS 5u

static int g_srv_recv_timeout_ms = (int)TEST_RECV_TIMEOUT_MS;

/* ------------------------------------------------------------ 泵帧 */

/*
 * 一轮「推进时间 → 收帧 → 分发」。
 *
 * poll 被拆掉后两条路径各自显式：
 *   - 时间路径：mrpc_endpoint_tick()
 *   - 数据路径：TCP 移植层取一帧 → mrpc_endpoint_on_frame()
 *
 * **顺序：tick 在前**。
 *
 * 端点时钟的基准必须在第一次分发**之前**就与 now_ms() 对齐：
 * 异步 flight 的 deadline = 提交时刻的 ep->now_ms + timeout，
 * 若提交时 ep->now_ms 还是初值 0，而真实 now_ms() 是个大数，
 * 那么下一轮 tick 就会把这个 flight 判成「早就超时」→ 请求被秒杀。
 *
 * 返回值沿用旧 poll 的语义：
 *   MRPC_OK          —— 本轮处理了一帧；
 *   MRPC_ERR_TIMEOUT —— 本轮没有数据（超时）；
 *   MRPC_ERR_DISPATCH—— 对端关闭或链路出错（连接应当收尾）。
 */
static int pump_conn(mrpc_endpoint *ep, minirpc_tcp_link *tl, uint32_t timeout_ms)
{
    mrpc_frame_view view;
    int rc;

    /* 时间路径：先把端点时钟推到当前时刻 */
    mrpc_endpoint_tick(ep, now_ms());

    /* 数据路径：取一帧 → 分发 */
    rc = minirpc_tcp_link_recv(tl, &view, timeout_ms);
    if (rc == MRPC_OK) {
        (void)mrpc_endpoint_on_frame(ep, NULL, &view);
    }
    return rc;
}

/* 每条连接一个处理线程：一个端点 + 一个收帧循环 */
typedef struct {
    int listen_fd;
    /*
     * 用 C11 原子语义（GCC 内建）而不是 volatile：
     * volatile 只保证不被优化掉，**不提供 happens-before**，
     * 主线程写 running 与 accept 线程读 running 之间仍是数据竞争
     * （TSAN 实测会报）。
     */
    int running;
    pthread_t accept_thread;
} server_ctx;

/* 在途的连接处理线程数（原子）：主线程收尾前要等它们退出 */
static int g_conn_active = 0;

static int server_running(const server_ctx *ctx)
{
    return __atomic_load_n(&ctx->running, __ATOMIC_ACQUIRE);
}

static void server_stop(server_ctx *ctx)
{
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
}

static void *conn_thread_main(void *arg)
{
    minirpc_tcp_link *tl = (minirpc_tcp_link *)arg;
    mrpc_endpoint ep;

    mrpc_endpoint_init(&ep, "srv", &tl->link, minirpc_tcp_link_ops());
    mrpc_endpoint_set_async_timeout(&ep, 5000u);

    for (;;) {
        /* 服务端连接的 recv 超时由用例控制（C5 放大它来检验响应不依赖收帧周期） */
        uint32_t timeout_ms = (uint32_t)__atomic_load_n(&g_srv_recv_timeout_ms, __ATOMIC_ACQUIRE);
        int rc = pump_conn(&ep, tl, timeout_ms);
        if (rc == MRPC_ERR_DISPATCH) {
            break; /* 对端关闭或链路出错 */
        }
    }

    /*
     * 端点销毁前必须等本端点的异步请求全部收敛。
     *
     * 队列元素持有 ep 指针（worker 还要用它回包），
     * ep 在本线程的栈上 —— 不等收敛就返回就是 UAF。
     *
     * 步骤：
     *   1. close：不再接受新提交，队列里残留的元素会被 worker 直接丢弃；
     *   2. 等 pending 归零（worker 处理完每个元素都会减引用）。
     */
    mrpc_async_endpoint_close(&ep);
    {
        uint32_t waited = 0;
        while (mrpc_async_endpoint_pending(&ep) > 0u && waited < 5000u) {
            sleep_ms(1u);
            waited++;
        }
    }

    minirpc_tcp_link_close(tl);
    free(tl);
    (void)__atomic_sub_fetch(&g_conn_active, 1, __ATOMIC_ACQ_REL);
    return NULL;
}

static void *accept_thread_main(void *arg)
{
    server_ctx *ctx = (server_ctx *)arg;

    while (server_running(ctx)) {
        minirpc_tcp_link *tl = (minirpc_tcp_link *)calloc(1, sizeof(*tl));
        if (tl == NULL) {
            break;
        }
        if (minirpc_tcp_accept(ctx->listen_fd, tl) != MRPC_OK) {
            free(tl);
            break;
        }
        {
            pthread_t th;
            (void)__atomic_add_fetch(&g_conn_active, 1, __ATOMIC_ACQ_REL);
            if (pthread_create(&th, NULL, conn_thread_main, tl) != 0) {
                minirpc_tcp_link_close(tl);
                free(tl);
                (void)__atomic_sub_fetch(&g_conn_active, 1, __ATOMIC_ACQ_REL);
                break;
            }
            pthread_detach(th);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ 客户端 */

typedef struct {
    mrpc_endpoint *ep;
    volatile int done;
    int status;
    uint32_t value;
} call_slot;

static void on_call_done(const mrpc_call_result *r)
{
    call_slot *slot = (call_slot *)r->ctx;
    test_msg ret;

    if (slot == NULL) {
        return;
    }
    slot->status = r->status;
    if (r->status == MRPC_OK) {
        memset(&ret, 0, sizeof(ret));
        if (mrpc_client_decode_ret(r->ep, r->method_id, r->payload, r->payload_len, &ret,
                                    (uint16_t)sizeof(ret)) == MRPC_OK) {
            slot->value = ret.value;
        }
    }
    slot->done = 1;
}

typedef struct {
    const char *host;
    uint16_t port;
    uint16_t method_id;
    uint32_t arg_value;
    uint32_t timeout_ms;
    call_slot slot;
    int err;
} client_arg;

static void *client_thread_main(void *arg)
{
    client_arg *ca = (client_arg *)arg;
    minirpc_tcp_link tl;
    mrpc_endpoint ep;
    test_msg args;

    if (minirpc_tcp_connect(ca->host, ca->port, &tl) != MRPC_OK) {
        ca->err = MRPC_ERR_DISPATCH;
        return NULL;
    }

    mrpc_endpoint_init_client(&ep, "cli", &tl.link, minirpc_tcp_link_ops(), &CLIENT_CODEC);
    mrpc_endpoint_set_async_timeout(&ep, ca->timeout_ms);

    memset(&args, 0, sizeof(args));
    args.value = ca->arg_value;
    ca->slot.ep = &ep;
    ca->slot.done = 0;
    ca->slot.status = MRPC_ERR_TIMEOUT;
    ca->slot.value = 0xFFFFFFFFu;

    /*
     * 端点时钟必须先刷一次再发起调用。
     *
     * mrpc_call_async 用 ep->now_ms + timeout 计算 deadline；
     * 若此时端点时钟还是 0，deadline 会变成一个很小的绝对值，
     * 下一次 poll 刷新时钟后就被判为「已超时」→ 调用立刻以 TIMEOUT 失败。
     */
    mrpc_endpoint_set_time(&ep, now_ms());

    {
        uint16_t req_id = 0;
        int rc = mrpc_call_async(&ep, ca->method_id, &args, on_call_done, &ca->slot,
                                 ca->timeout_ms, &req_id);
        if (rc != MRPC_OK) {
            ca->err = rc;
            minirpc_tcp_link_close(&tl);
            return NULL;
        }
    }

    /* 收帧直到回调触发或超时回收 */
    while (!ca->slot.done) {
        (void)pump_conn(&ep, &tl, TEST_RECV_TIMEOUT_MS);
    }

    minirpc_tcp_link_close(&tl);
    return NULL;
}

/* ------------------------------------------------------------ 用例 */

/*
 * C1：多客户端并发。
 *
 * 4 个客户端各打一个 200ms 的耗时方法。
 * 若耗时方法被正确投递到 worker，4 个请求在 ~200ms 内一起完成；
 * 若退化为串行（poll 线程自己执行 impl），总耗时 ≈ 800ms。
 *
 * 阈值取 500ms：既能区分并行(200ms)与串行(800ms)，又给 TCP/调度留足余量。
 */
static void case_concurrent_clients(uint16_t port)
{
    enum { N = 4 };
    pthread_t th[N];
    client_arg ca[N];
    uint32_t t0;
    uint32_t elapsed;
    int all_ok = 1;

    memset(ca, 0, sizeof(ca));
    for (int i = 0; i < N; ++i) {
        ca[i].host = "127.0.0.1";
        ca[i].port = port;
        ca[i].method_id = MID_SLOW;
        ca[i].arg_value = 200u;
        ca[i].timeout_ms = 5000u;
    }

    t0 = now_ms();
    for (int i = 0; i < N; ++i) {
        if (pthread_create(&th[i], NULL, client_thread_main, &ca[i]) != 0) {
            g_fail++;
            printf("  [FAIL] 创建客户端线程 %d 失败\n", i);
            return;
        }
    }
    for (int i = 0; i < N; ++i) {
        pthread_join(th[i], NULL);
    }
    elapsed = now_ms() - t0;

    for (int i = 0; i < N; ++i) {
        if (ca[i].err != MRPC_OK || ca[i].slot.status != MRPC_OK) {
            all_ok = 0;
        }
        if (ca[i].slot.value != ca[i].arg_value) {
            all_ok = 0;
        }
    }

    CHECK(all_ok, "C1 并发耗时方法：4 个客户端全部成功且返回值正确");
    printf("  墙钟 %u ms（串行约 800ms，并行约 200ms）\n", (unsigned)elapsed);
    CHECK(elapsed < 500u, "C1 并发耗时方法真并行：墙钟 %u ms < 500ms（未退化为串行）",
          (unsigned)elapsed);
}

/*
 * C2 + C3：单连接多路并发 + 响应内容不串。
 *
 * 一个客户端连接上连发 2 个请求（端点配额 q = MRPC_ASYNC_MAX_INFLIGHT = 2），
 * 收 2 个响应，验证每个响应的 req_id 与 payload 都对得上。
 *
 * 注意并发度上限：每端点在途配额是 q，超出部分会被**明确背压**
 * （见 C3b）。所以这里用 q 个请求，而不是旧版的 4 个。
 */
static void case_multiplex_one_connection(uint16_t port)
{
    enum { N = 2 };
    minirpc_tcp_link tl;
    mrpc_endpoint ep;
    call_slot slots[N];
    uint16_t req_ids[N];
    test_msg args[N];
    uint32_t t0;
    uint32_t elapsed;

    if (minirpc_tcp_connect("127.0.0.1", port, &tl) != MRPC_OK) {
        g_fail++;
        printf("  [FAIL] C2 连接失败\n");
        return;
    }

    mrpc_endpoint_init_client(&ep, "cli", &tl.link, minirpc_tcp_link_ops(), &CLIENT_CODEC);
    mrpc_endpoint_set_async_timeout(&ep, 5000u);

    for (int i = 0; i < N; ++i) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].value = 50u + (uint32_t)i * 10u; /* 每个请求不同的参数 */
        memset(&slots[i], 0, sizeof(slots[i]));
        slots[i].ep = &ep;
        slots[i].status = MRPC_ERR_TIMEOUT;
        slots[i].value = 0xFFFFFFFFu;
    }

    t0 = now_ms();
    mrpc_endpoint_set_time(&ep, now_ms()); /* 先刷端点时钟再发起调用（见 client 线程内注释） */

    /* 连发 N 个请求，全部在途 */
    for (int i = 0; i < N; ++i) {
        int rc = mrpc_call_async(&ep, MID_SLOW, &args[i], on_call_done, &slots[i], 5000u,
                                 &req_ids[i]);
        if (rc != MRPC_OK) {
            g_fail++;
            printf("  [FAIL] C2 发起第 %d 个请求失败：%d\n", i, rc);
            minirpc_tcp_link_close(&tl);
            return;
        }
    }

    /* N 个请求 req_id 必须互不相同（框架保证端点内唯一，这里验一遍） */
    for (int i = 0; i < N; ++i) {
        for (int j = i + 1; j < N; ++j) {
            CHECK(req_ids[i] != req_ids[j], "C2 req_id 唯一：第 %d 与第 %d 个请求编号不同（%u vs %u）",
                  i, j, (unsigned)req_ids[i], (unsigned)req_ids[j]);
        }
    }

    /* 等全部回调触发 */
    {
        int done_count = 0;
        while (done_count < N) {
            int before = done_count;
            (void)pump_conn(&ep, &tl, TEST_RECV_TIMEOUT_MS);
            done_count = 0;
            for (int i = 0; i < N; ++i) {
                if (slots[i].done) {
                    done_count++;
                }
            }
            if (done_count == before && mrpc_client_inflight_count(&ep) == 0) {
                break; /* 全部超时回收了 */
            }
        }
    }
    elapsed = now_ms() - t0;

    for (int i = 0; i < N; ++i) {
        CHECK(slots[i].status == MRPC_OK, "C2 第 %d 个请求拿到成功响应", i);
        CHECK(slots[i].value == args[i].value, "C3 第 %d 个响应内容正确（期望 %u，实得 %u）", i,
              (unsigned)args[i].value, (unsigned)slots[i].value);
    }
    printf("  单连接 %d 路并发墙钟 %u ms（串行约 100ms，并行约 50ms）\n", N, (unsigned)elapsed);

    minirpc_tcp_link_close(&tl);
}

/*
 * C3b：单连接超出端点配额 → 必须被明确背压。
 *
 * 每端点在途配额 q = 2。连发 4 个请求时，第 3、4 个必须拿到
 * MRPC_ERR_NO_SPACE 的错误帧 —— **不能静默丢弃，也不能卡死**。
 *
 * 判据（宽松但有意义的）：
 *   - 每个请求都**有终态**（要么成功，要么明确的 NO_SPACE），不能挂死；
 *   - 至少 2 个成功（配额之内的那批必须真跑完）；
 *   - 成功的那些，payload 必须与自己的参数对得上（配对没错乱）。
 */
static void case_backpressure_one_connection(uint16_t port)
{
    enum { N = 4 };
    minirpc_tcp_link tl;
    mrpc_endpoint ep;
    call_slot slots[N];
    test_msg args[N];
    int ok_count = 0;
    int bp_count = 0;
    int stuck = 0;

    if (minirpc_tcp_connect("127.0.0.1", port, &tl) != MRPC_OK) {
        g_fail++;
        printf("  [FAIL] C3b 连接失败\n");
        return;
    }

    mrpc_endpoint_init_client(&ep, "cli", &tl.link, minirpc_tcp_link_ops(), &CLIENT_CODEC);
    mrpc_endpoint_set_async_timeout(&ep, 5000u);

    for (int i = 0; i < N; ++i) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].value = 200u + (uint32_t)i; /* 足够长，保证前 2 个还占着配额 */
        memset(&slots[i], 0, sizeof(slots[i]));
        slots[i].ep = &ep;
        slots[i].status = MRPC_ERR_TIMEOUT;
        slots[i].value = 0xFFFFFFFFu;
    }

    mrpc_endpoint_set_time(&ep, now_ms());

    for (int i = 0; i < N; ++i) {
        uint16_t req_id = 0;
        int rc = mrpc_call_async(&ep, MID_SLOW, &args[i], on_call_done, &slots[i], 5000u, &req_id);
        if (rc != MRPC_OK) {
            /* 客户端侧发不出去（本地在途表满等）：也算一种背压，但不能算成功 */
            slots[i].done = 1;
            slots[i].status = rc;
        }
    }

    {
        int done_count = 0;
        uint32_t waited = 0;
        while (done_count < N && waited < 8000u) {
            (void)pump_conn(&ep, &tl, TEST_RECV_TIMEOUT_MS);
            done_count = 0;
            for (int i = 0; i < N; ++i) {
                if (slots[i].done) {
                    done_count++;
                }
            }
            if (done_count < N) {
                sleep_ms(1u);
                waited++;
            }
        }
        if (done_count < N) {
            stuck = 1;
        }
    }

    for (int i = 0; i < N; ++i) {
        if (slots[i].status == MRPC_OK) {
            ok_count++;
            if (slots[i].value != args[i].value) {
                g_fail++;
                printf("  [FAIL] C3b 第 %d 个成功响应的内容串了（期望 %u，实得 %u）\n", i,
                       (unsigned)args[i].value, (unsigned)slots[i].value);
                continue;
            }
        } else if (slots[i].status == MRPC_ERR_NO_SPACE) {
            bp_count++;
        } else {
            g_fail++;
            printf("  [FAIL] C3b 第 %d 个请求既没成功也没被明确背压（status=%d）\n", i,
                   slots[i].status);
        }
    }

    CHECK(stuck == 0, "C3b 超配额请求全部有终态（没有卡死）");
    CHECK(ok_count >= (int)MRPC_ASYNC_MAX_INFLIGHT,
          "C3b 配额内的请求全部真跑完（成功 %d 个，配额 %u）", ok_count,
          (unsigned)MRPC_ASYNC_MAX_INFLIGHT);
    CHECK(bp_count >= 1, "C3b 超配额请求被明确背压（NO_SPACE %d 个）", bp_count);
    printf("  成功 %d 个 / 背压 %d 个（端点配额 q=%u，全局队列 D=%u）\n", ok_count, bp_count,
           (unsigned)MRPC_ASYNC_MAX_INFLIGHT, (unsigned)MRPC_ASYNC_MQ_DEPTH);

    minirpc_tcp_link_close(&tl);
}

/*
 * C4：同步方法不受异步影响。
 *
 * 快速方法没有 async_capable，必须在 poll 线程里同步执行 ——
 * 这是「异步化不改变既有语义」的回归点。
 */
static void case_sync_method_unchanged(uint16_t port)
{
    minirpc_tcp_link tl;
    mrpc_endpoint ep;
    call_slot slot;
    test_msg args;

    if (minirpc_tcp_connect("127.0.0.1", port, &tl) != MRPC_OK) {
        g_fail++;
        printf("  [FAIL] C4 连接失败\n");
        return;
    }

    mrpc_endpoint_init_client(&ep, "cli", &tl.link, minirpc_tcp_link_ops(), &CLIENT_CODEC);
    mrpc_endpoint_set_async_timeout(&ep, 5000u);

    memset(&args, 0, sizeof(args));
    args.value = 41u;
    memset(&slot, 0, sizeof(slot));
    slot.ep = &ep;
    slot.status = MRPC_ERR_TIMEOUT;
    slot.value = 0xFFFFFFFFu;

    mrpc_endpoint_set_time(&ep, now_ms()); /* 先刷端点时钟再发起调用 */

    {
        uint16_t req_id = 0;
        int rc = mrpc_call_async(&ep, MID_FAST, &args, on_call_done, &slot, 5000u, &req_id);
        if (rc != MRPC_OK) {
            g_fail++;
            printf("  [FAIL] C4 发起请求失败：%d\n", rc);
            minirpc_tcp_link_close(&tl);
            return;
        }
    }

    while (!slot.done) {
        (void)pump_conn(&ep, &tl, TEST_RECV_TIMEOUT_MS);
    }

    CHECK(slot.status == MRPC_OK, "C4 同步方法调用成功");
    CHECK(slot.value == 42u, "C4 同步方法返回值正确（期望 42，实得 %u）", (unsigned)slot.value);

    minirpc_tcp_link_close(&tl);
}

/*
 * C5：响应延迟与 poll 周期无关。
 *
 * 把**服务端**连接的 recv 超时放大到 500ms，然后调一个 120ms 的耗时方法。
 *
 * 判据：
 *   - 响应由 **worker 自己写出**（判权成功后直接进端点发送队列 → 写 socket），
 *     服务端 poll 线程此刻正阻塞在 select 里 —— 它醒不醒与响应无关；
 *   - 因此客户端约 130ms 内收到，而不是等满 500ms 的 recv 超时。
 *
 * 阈值取 350ms：稳稳落在两者之间。
 */
static void case_wake_latency(uint16_t port)
{
    minirpc_tcp_link tl;
    mrpc_endpoint ep;
    call_slot slot;
    test_msg args;
    uint32_t t0;
    uint32_t elapsed;

    __atomic_store_n(&g_srv_recv_timeout_ms, 500, __ATOMIC_RELEASE);

    if (minirpc_tcp_connect("127.0.0.1", port, &tl) != MRPC_OK) {
        g_fail++;
        printf("  [FAIL] C5 连接失败\n");
        __atomic_store_n(&g_srv_recv_timeout_ms, TEST_RECV_TIMEOUT_MS, __ATOMIC_RELEASE);
        return;
    }

    mrpc_endpoint_init_client(&ep, "cli", &tl.link, minirpc_tcp_link_ops(), &CLIENT_CODEC);
    mrpc_endpoint_set_async_timeout(&ep, 5000u);

    memset(&args, 0, sizeof(args));
    args.value = 120u;
    memset(&slot, 0, sizeof(slot));
    slot.ep = &ep;
    slot.status = MRPC_ERR_TIMEOUT;
    slot.value = 0xFFFFFFFFu;

    mrpc_endpoint_set_time(&ep, now_ms());

    t0 = now_ms();
    {
        uint16_t req_id = 0;
        int rc = mrpc_call_async(&ep, MID_SLOW, &args, on_call_done, &slot, 5000u, &req_id);
        if (rc != MRPC_OK) {
            g_fail++;
            printf("  [FAIL] C5 发起请求失败：%d\n", rc);
            minirpc_tcp_link_close(&tl);
            __atomic_store_n(&g_srv_recv_timeout_ms, TEST_RECV_TIMEOUT_MS, __ATOMIC_RELEASE);
            return;
        }
    }

    while (!slot.done) {
        (void)pump_conn(&ep, &tl, TEST_RECV_TIMEOUT_MS);
    }
    elapsed = now_ms() - t0;

    CHECK(slot.status == MRPC_OK, "C5 耗时方法调用成功");
    CHECK(slot.value == 120u, "C5 返回值正确（期望 120，实得 %u）", (unsigned)slot.value);
    CHECK(elapsed >= 120u, "C5 方法确实执行了 120ms（墙钟 %u ms）", (unsigned)elapsed);
    CHECK(elapsed < 350u,
          "C5 响应不依赖 poll 周期：墙钟 %u ms < 350ms（服务端 recv 超时为 500ms）",
          (unsigned)elapsed);
    printf("  墙钟 %u ms（方法耗时 120ms，服务端 recv 超时 500ms）\n", (unsigned)elapsed);

    minirpc_tcp_link_close(&tl);

    /* 还原默认 recv 超时，免得影响后续用例 */
    __atomic_store_n(&g_srv_recv_timeout_ms, TEST_RECV_TIMEOUT_MS, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------ C6：跨线程 tick */

/*
 * tick 独立后，移植方可以把 mrpc_endpoint_tick() 挂到独立任务 / timer 回调，
 * 与收帧任务并发。此时 ep->now_ms 由 tick 线程写、由数据路径
 * （mrpc_async_submit 算 deadline / mrpc_async_scan 判超时）读。
 *
 * 这个用例让这两条路径真正跑在不同线程上，供 TSAN 抓竞态：
 *   - tick 线程：只调 mrpc_endpoint_tick(ep, now_ms())；
 *   - 主线程：mrpc_call_async + 收帧 + on_frame（不碰时钟）。
 *
 * 修复前 mrpc_endpoint_set_time() 无锁写 now_ms，TSAN 会报数据竞争；
 * 现在时钟读写纳入 pool_lock，本用例应零竞争。
 */
typedef struct {
    mrpc_endpoint *ep;
    int running; /* C11 原子，避免 running 本身成为假阳性 */
} tick_thread_ctx;

static void *tick_thread_main(void *arg)
{
    tick_thread_ctx *tc = (tick_thread_ctx *)arg;
    while (__atomic_load_n(&tc->running, __ATOMIC_ACQUIRE)) {
        mrpc_endpoint_tick(tc->ep, now_ms());
        sleep_ms(1u);
    }
    return NULL;
}

static void case_cross_thread_tick(uint16_t port)
{
    minirpc_tcp_link tl;
    mrpc_endpoint ep;
    call_slot slot;
    test_msg args;
    tick_thread_ctx tc;
    pthread_t ticker;

    if (minirpc_tcp_connect("127.0.0.1", port, &tl) != MRPC_OK) {
        g_fail++;
        printf("  [FAIL] C6 连接失败\n");
        return;
    }

    mrpc_endpoint_init_client(&ep, "cli-tick", &tl.link, minirpc_tcp_link_ops(), &CLIENT_CODEC);
    mrpc_endpoint_set_async_timeout(&ep, 5000u);

    memset(&slot, 0, sizeof(slot));
    slot.ep = &ep;
    slot.status = MRPC_ERR_TIMEOUT;
    slot.value = 0xFFFFFFFFu;

    memset(&args, 0, sizeof(args));
    args.value = 30u; /* 30ms 耗时方法：期间 tick 线程会推进多次时钟 */

    /*
     * 先对齐一次时钟：deadline = ep->now_ms + timeout 用相对时钟算，
     * 而 tick 线程喂的是 now_ms() 绝对时钟。不同步会让首个请求被秒判超时。
     * 这次是初始化写（在 tick 线程启动前），不构成竞态。
     */
    mrpc_endpoint_set_time(&ep, now_ms());

    /* 之后时钟交给独立 tick 线程推进；主线程不调 set_time，也不在 pump 里调 tick */
    tc.ep = &ep;
    tc.running = 1;
    if (pthread_create(&ticker, NULL, tick_thread_main, &tc) != 0) {
        g_fail++;
        printf("  [FAIL] C6 tick 线程创建失败\n");
        minirpc_tcp_link_close(&tl);
        return;
    }

    {
        uint16_t req_id = 0;
        int rc = mrpc_call_async(&ep, MID_SLOW, &args, on_call_done, &slot, 5000u, &req_id);
        CHECK(rc == MRPC_OK, "C6 跨线程 tick 下发起调用应成功，得到 %d", rc);
    }

    /* 数据路径：只收帧 + 分发；时间路径完全交给 tick 线程 */
    {
        uint32_t waited = 0;
        while (!slot.done && waited < 2000u) {
            mrpc_frame_view view;
            if (minirpc_tcp_link_recv(&tl, &view, TEST_RECV_TIMEOUT_MS) == MRPC_OK) {
                (void)mrpc_endpoint_on_frame(&ep, NULL, &view);
            }
            sleep_ms(1u);
            waited++;
        }
    }

    CHECK(slot.done, "C6 跨线程 tick 下调用应完成");
    CHECK(slot.status == MRPC_OK, "C6 调用成功（不应被误判超时），status=%d", slot.status);
    CHECK(slot.value == 30u, "C6 返回值正确（期望 30，实得 %u）", (unsigned)slot.value);

    __atomic_store_n(&tc.running, 0, __ATOMIC_RELEASE);
    pthread_join(ticker, NULL);
    minirpc_tcp_link_close(&tl);
}

/* ------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    int listen_fd;
    uint16_t port;
    server_ctx ctx;

    printf("===== 真实并发回归（真线程 + 真 TCP，全局 MQ + 固定 %u worker） =====\n",
           (unsigned)MRPC_ASYNC_WORKERS);

    /* 适配层上下文：静态，长生命周期（全局池长期持有它的指针） */
    memset(&g_osal, 0, sizeof(g_osal));
    pthread_mutex_init(&g_osal.m, NULL);
    pthread_cond_init(&g_osal.cv, NULL);

    /*
     * 初始化全局异步池。
     *
     * 这是 v2 架构里唯一的 OSAL 注入点：队列是全局一份、worker 是全局固定 M 个，
     * 因此 OSAL 也只有一份。spawn_workers 由适配层实现 → 起 M 个常驻线程。
     */
    if (mrpc_async_pool_init(&OSAL_OPS, &g_osal) != MRPC_OK) {
        printf("[FAIL] 全局异步池初始化失败\n");
        return 1;
    }
    if (!mrpc_async_pool_ready()) {
        printf("[FAIL] 全局异步池未就绪\n");
        return 1;
    }

    listen_fd = minirpc_tcp_listen(0, 8);
    if (listen_fd < 0) {
        printf("[FAIL] 监听 socket 创建失败\n");
        mrpc_async_pool_shutdown();
        return 1;
    }
    port = minirpc_tcp_local_port(listen_fd);

    memset(&ctx, 0, sizeof(ctx));
    ctx.listen_fd = listen_fd;
    ctx.running = 1;
    if (pthread_create(&ctx.accept_thread, NULL, accept_thread_main, &ctx) != 0) {
        printf("[FAIL] accept 线程创建失败\n");
        mrpc_async_pool_shutdown();
        return 1;
    }

    printf("-- C1：多客户端并发耗时方法 --\n");
    case_concurrent_clients(port);

    printf("-- C2/C3：单连接多路并发 + 响应配对 --\n");
    case_multiplex_one_connection(port);

    printf("-- C3b：单连接超配额 → 明确背压 --\n");
    case_backpressure_one_connection(port);

    printf("-- C4：同步方法语义不变 --\n");
    case_sync_method_unchanged(port);

    printf("-- C5：响应延迟与 poll 周期无关 --\n");
    case_wake_latency(port);

    printf("-- C6：跨线程 tick 与收帧并发（TSAN 竞态门禁） --\n");
    case_cross_thread_tick(port);

    server_stop(&ctx);
    (void)shutdown(listen_fd, 2);
    pthread_join(ctx.accept_thread, NULL);

    /*
     * 等所有连接处理线程退出：它们会等自己的端点收敛后才返回，
     * 而收敛需要 worker 还在跑 —— 所以池的关闭必须放在这一步**之后**。
     */
    {
        uint32_t waited = 0;
        while (__atomic_load_n(&g_conn_active, __ATOMIC_ACQUIRE) > 0 && waited < 8000u) {
            sleep_ms(1u);
            waited++;
        }
    }

    /* 关闭全局池：框架会 notify 多次让所有 worker 看到 ready == 0 并退出 */
    mrpc_async_pool_shutdown();
    for (uint32_t i = 0; i < g_osal.worker_count; ++i) {
        pthread_join(g_osal.workers[i], NULL);
    }

    printf("=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
