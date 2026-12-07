/*
 * minirpc - 真实并发回归测试（真线程 + 真 TCP）
 *
 * 补的是什么空白
 * --------------
 * tests/test_async.c 覆盖的是**框架状态机逻辑**：单线程 + 假 OSAL（手动 drain），
 * 用来确定性地验证槽位分配、超时、背压、req_id 不撞号、逐字节等价。
 *
 * 它**没有**覆盖的东西，正是本文件要补的：
 *   1. 真实线程：worker 与 poll 线程同时操作 job 池的竞态
 *   2. 真实 TCP：字节流的粘包/半包、连接生命周期
 *   3. 真实并发：多个客户端同时打耗时方法，服务端是否真的并行
 *   4. 适配层自唤醒：worker 跑完后立刻叫醒 poll 线程发响应
 *
 * 为什么必须真跑
 * --------------
 * 假 OSAL 的价值是「确定性」，代价是**永远不会发生竞态**。
 * 而异步路径的整个存在理由就是跨线程共享 job 缓冲 ——
 * 「worker_done 必须在 job->ret 写完之后置位」这条契约在单线程下是废话。
 * 不真跑一遍，等于把最危险的假设留到了用户板上才第一次暴露。
 *
 * 线程模型
 * --------
 *   accept 线程   ：接受连接，每条连接派生一个处理线程
 *   连接处理线程  ：一个端点 + 一个 poll 循环（收帧 + 扫 job 池）
 *   worker        ：OSAL 的实现，两种模式（见下）
 *   客户端线程    ：M 个，各自建 TCP 连接并发调用
 *
 * 每条连接一个端点：端点持有自己的 job 池（MRPC_MAX_ASYNC_JOBS 个槽位），
 * 而 worker 池是**全局共享**的 —— 这正是「OSAL 是移植层、端点是资源单位」
 * 的设计意图。
 *
 * 唤醒机制（框架零改动，适配层自闭环）
 * ------------------------------------
 * 框架把 worker 函数交给适配层（mrpc_osal_ops.post），适配层在 worker
 * 上下文里调 fn(arg)；fn 返回时 job 的 state 已经是 READY（在框架的锁内置位）。
 * 所以「有后台任务结束了」这个信号，**适配层本来就天然知道**。
 *
 * 本文件把它落成动作：worker 跑完 fn(arg) 之后调 minirpc_tcp_link_wake(tl)，
 * 敲一下本链路的唤醒通道；poll 线程的 recv_frame_view 同时等
 * 「socket 可读」与「唤醒通道可读」，被唤醒时返回 MRPC_ERR_TIMEOUT，
 * 框架照常往下走「扫 job 池」那一步，响应随即发出。
 *
 * 两种 worker 模式（用户可以选择，框架不关心）
 * --------------------------------------------
 *   pool    共享线程池：N 个 worker 阻塞在条件变量上等任务
 *   perjob  每个 job 新建一个线程：post 时直接 pthread_create
 * 两者都在 fn(arg) 返回后敲唤醒通道。用法：
 *     ./build/test_concurrent_tcp pool
 *     ./build/test_concurrent_tcp perjob
 *
 * 用例
 * ----
 *   C1  多客户端并发：4 个客户端 × 各 1 个 200ms 耗时方法
 *       → 墙钟 ≈ 200ms（真并行）；退化为串行则 ≈ 800ms
 *   C2  单连接多路并发：1 个连接连发 4 个请求
 *       → 4 个响应全部回来，req_id 各自配对正确（不串号）
 *   C3  响应内容正确性：并发下 payload 不串（每个响应对应自己的请求）
 *   C4  同步方法语义不变
 *   C5  唤醒及时性：服务端 recv 超时放到 500ms，120ms 的耗时方法
 *       → 响应仍须在 ~130ms 内回到客户端（不等满 recv 超时）
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -pthread -DMRPC_ENABLE_ASYNC=1 -Iinclude \
 *       tests/test_concurrent_tcp.c src/minirpc.c src/minirpc_async.c \
 *       src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       src/minirpc_tcp_link.c -o build/test_concurrent_tcp
 */

#include "minirpc.h"
#include "minirpc_tcp_link.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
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

/* ------------------------------------------------------------ worker OSAL */

/*
 * 适配层（移植层）的 OSAL 实现。
 *
 * 这一层是「框架与真实线程之间的接缝」，也是**唤醒机制真正落地的地方**。
 *
 * 关键点：框架的 post 契约把 worker 函数交给适配层，适配层在 worker
 * 上下文里调 fn(arg)。fn 返回时 job 的 state 已经是 READY（在框架的锁内置位），
 * 所以「有后台任务结束了」这个信号适配层天然知道 —— 不需要框架补 wake 钩子。
 * 适配层只需在 fn 返回后敲一下自己链路的唤醒通道即可。
 *
 * osal_user 是**端点级**的（框架既有设计）：多个端点共用同一份 vtable，
 * 各自的 user 不同。所以每个连接的 user 里带着自己的链路，
 * 唤醒精确落到对应端点，不会惊群。
 */
#define OSAL_WORKERS 4
#define OSAL_QUEUE 32

typedef struct {
    void (*fn)(void *);
    void *arg;
    struct osal_ctx *ctx; /* 端点上下文：唤醒目标 */
} osal_task;

typedef struct osal_pool {
    pthread_mutex_t m; /* 队列锁（同时也是框架临界区的锁） */
    pthread_cond_t cv;
    osal_task q[OSAL_QUEUE];
    int head;
    int tail;
    int count;
    int stop;
    pthread_t workers[OSAL_WORKERS];
    int worker_count;
} osal_pool;

/*
 * 端点级 OSAL 上下文。
 *
 * ctx 生命周期：由连接处理线程持有，**必须活到本端点的所有异步 job 结束**。
 * 因为 job 里的 job->ep 指向端点，而 worker 完成任务后还要用它敲唤醒。
 */
typedef struct osal_ctx {
    osal_pool *pool;             /* 共享 worker 池 */
    minirpc_tcp_link *link;      /* 本端点的链路：唤醒目标 */
    int active;                  /* 在途 job 数（原子）：端点销毁前必须归零 */
} osal_ctx;

static osal_pool g_pool;

/* worker 模式：pool = 共享线程池；perjob = 每个 job 新建一个线程 */
#define WORKER_MODE_POOL 0
#define WORKER_MODE_PERJOB 1
static int g_worker_mode = WORKER_MODE_POOL;

static int ctx_active_inc(osal_ctx *ctx)
{
    return __atomic_add_fetch(&ctx->active, 1, __ATOMIC_ACQ_REL);
}

static void ctx_active_dec(osal_ctx *ctx)
{
    (void)__atomic_sub_fetch(&ctx->active, 1, __ATOMIC_ACQ_REL);
}

/*
 * worker 主体：跑框架给的 fn(arg)，返回后**敲唤醒通道**。
 *
 * 这一行就是「适配层自闭环唤醒」的全部实现 —— 框架侧零改动。
 */
static void osal_run_task(void (*fn)(void *), void *arg, osal_ctx *ctx)
{
    fn(arg);
    /*
     * fn 已返回 → job 的 state 已是 READY（在框架锁内置位）。
     * 现在叫醒 poll 线程，它下一轮就会扫 job 池并把响应发出去。
     * 唤醒失败也不要紧：最差是等 recv 超时后再扫，延迟变大但不出错。
     */
    minirpc_tcp_link_wake(ctx->link);
    ctx_active_dec(ctx);
}

static void *osal_worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        osal_task t;
        pthread_mutex_lock(&g_pool.m);
        while (g_pool.count == 0 && !g_pool.stop) {
            pthread_cond_wait(&g_pool.cv, &g_pool.m);
        }
        if (g_pool.stop && g_pool.count == 0) {
            pthread_mutex_unlock(&g_pool.m);
            break;
        }
        t = g_pool.q[g_pool.head];
        g_pool.head = (g_pool.head + 1) % OSAL_QUEUE;
        g_pool.count--;
        pthread_mutex_unlock(&g_pool.m);

        /*
         * 在 worker 线程里执行 —— 这才是真并发。
         *
         * 注意执行时**不持有** g_pool.m：框架的 job_lock 用的就是这把锁，
         * 持有它再调用 fn 会自死锁。
         */
        osal_run_task(t.fn, t.arg, t.ctx);
    }
    return NULL;
}

/* perjob 模式的任务载体 */
typedef struct {
    void (*fn)(void *);
    void *arg;
    osal_ctx *ctx;
} osal_thread_task;

static void *osal_thread_main(void *arg)
{
    osal_thread_task *t = (osal_thread_task *)arg;
    osal_run_task(t->fn, t->arg, t->ctx);
    free(t);
    return NULL;
}

/*
 * post：把 fn(arg) 投递到后台执行。
 *
 * 语义要求（见 minirpc_osal.h）：必须立即返回，不得等 fn 执行完毕。
 */
static int osal_post(void *user, void (*fn)(void *), void *arg)
{
    osal_ctx *ctx = (osal_ctx *)user;

    if (ctx == NULL || ctx->pool == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    if (g_worker_mode == WORKER_MODE_PERJOB) {
        osal_thread_task *t = (osal_thread_task *)malloc(sizeof(*t));
        pthread_t th;
        if (t == NULL) {
            return MRPC_ERR_NO_SPACE;
        }
        t->fn = fn;
        t->arg = arg;
        t->ctx = ctx;
        (void)ctx_active_inc(ctx);
        if (pthread_create(&th, NULL, osal_thread_main, t) != 0) {
            free(t);
            ctx_active_dec(ctx);
            return MRPC_ERR_NO_SPACE;
        }
        pthread_detach(th);
        return MRPC_OK;
    }

    pthread_mutex_lock(&g_pool.m);
    if (g_pool.count >= OSAL_QUEUE) {
        pthread_mutex_unlock(&g_pool.m);
        return MRPC_ERR_NO_SPACE; /* 队列满 → 背压 */
    }
    g_pool.q[g_pool.tail].fn = fn;
    g_pool.q[g_pool.tail].arg = arg;
    g_pool.q[g_pool.tail].ctx = ctx;
    g_pool.tail = (g_pool.tail + 1) % OSAL_QUEUE;
    g_pool.count++;
    (void)ctx_active_inc(ctx);
    pthread_cond_signal(&g_pool.cv);
    pthread_mutex_unlock(&g_pool.m);
    return MRPC_OK;
}

static void osal_lock(void *user)
{
    osal_ctx *ctx = (osal_ctx *)user;
    if (ctx == NULL || ctx->pool == NULL) {
        return;
    }
    pthread_mutex_lock(&ctx->pool->m);
}

static void osal_unlock(void *user)
{
    osal_ctx *ctx = (osal_ctx *)user;
    if (ctx == NULL || ctx->pool == NULL) {
        return;
    }
    pthread_mutex_unlock(&ctx->pool->m);
}

static const mrpc_osal_ops OSAL_OPS = {osal_post, osal_lock, osal_unlock};

static int osal_pool_start(int workers)
{
    memset(&g_pool, 0, sizeof(g_pool));
    pthread_mutex_init(&g_pool.m, NULL);
    pthread_cond_init(&g_pool.cv, NULL);
    g_pool.worker_count = workers;
    for (int i = 0; i < workers; ++i) {
        if (pthread_create(&g_pool.workers[i], NULL, osal_worker_main, NULL) != 0) {
            return -1;
        }
    }
    return 0;
}

static void osal_pool_stop(void)
{
    pthread_mutex_lock(&g_pool.m);
    g_pool.stop = 1;
    pthread_cond_broadcast(&g_pool.cv);
    pthread_mutex_unlock(&g_pool.m);
    for (int i = 0; i < g_pool.worker_count; ++i) {
        pthread_join(g_pool.workers[i], NULL);
    }
}

/* ------------------------------------------------------------ 服务端 */

/* 每条连接一个处理线程：一个端点 + 一个 poll 循环 */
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

/*
 * 服务端连接的 recv 超时（毫秒）。
 *
 * 用原子量：accept 线程读它，主线程在用例之间改它。
 * C5 会把它放大到 500ms —— 放大之后「响应是否仍及时」就完全取决于
 * 唤醒通道是否生效（没有唤醒就得等满 500ms）。
 */
static int g_srv_recv_timeout_ms = MRPC_TCP_RECV_TIMEOUT_MS;

static void *conn_thread_main(void *arg)
{
    minirpc_tcp_link *tl = (minirpc_tcp_link *)arg;
    mrpc_endpoint ep;
    osal_ctx ctx;

    memset(&ctx, 0, sizeof(ctx));
    ctx.pool = &g_pool;
    ctx.link = tl;
    ctx.active = 0;

    mrpc_endpoint_init(&ep, "srv", &tl->link, minirpc_tcp_link_ops());
    mrpc_endpoint_set_osal(&ep, &OSAL_OPS);
    mrpc_endpoint_set_osal_user(&ep, &ctx); /* 端点级 user：唤醒精确落点 */
    mrpc_endpoint_set_async_timeout(&ep, 5000u);

    for (;;) {
        int rc;
        mrpc_endpoint_set_time(&ep, now_ms());
        rc = mrpc_endpoint_poll(&ep, NULL);
        if (rc == MRPC_ERR_DISPATCH) {
            break; /* 对端关闭或链路出错 */
        }
    }

    /*
     * 端点销毁前必须等本端点的异步 job 全部收尾：
     * job->ep 指向栈上的 ep，worker 跑完后还要用它敲唤醒。
     * ctx_active 由 post 加一、worker 完成后减一，归零即安全。
     */
    {
        uint32_t waited = 0;
        while (__atomic_load_n(&ctx.active, __ATOMIC_ACQUIRE) > 0 && waited < 5000u) {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 1000000L; /* 1ms */
            (void)nanosleep(&ts, NULL);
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
        /* 服务端连接的 recv 超时由用例控制（C5 放大它来检验唤醒） */
        tl->recv_timeout_ms = (uint32_t)__atomic_load_n(&g_srv_recv_timeout_ms, __ATOMIC_ACQUIRE);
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

    /* poll 直到回调触发或超时回收 */
    while (!ca->slot.done) {
        mrpc_endpoint_set_time(&ep, now_ms());
        (void)mrpc_endpoint_poll(&ep, NULL);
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
 * 一个客户端连接上连发 4 个请求（req_id 各不相同），
 * 收 4 个响应，验证每个响应的 req_id 与 payload 都对得上。
 */
static void case_multiplex_one_connection(uint16_t port)
{
    enum { N = 4 };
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

    /* 连发 4 个请求，全部在途 */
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

    /* 4 个请求 req_id 必须互不相同（框架保证端点内唯一，这里验一遍） */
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
            mrpc_endpoint_set_time(&ep, now_ms());
            (void)mrpc_endpoint_poll(&ep, NULL);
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
    printf("  单连接 4 路并发墙钟 %u ms（串行约 200ms，并行约 50ms）\n", (unsigned)elapsed);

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
        mrpc_endpoint_set_time(&ep, now_ms());
        (void)mrpc_endpoint_poll(&ep, NULL);
    }

    CHECK(slot.status == MRPC_OK, "C4 同步方法调用成功");
    CHECK(slot.value == 42u, "C4 同步方法返回值正确（期望 42，实得 %u）", (unsigned)slot.value);

    minirpc_tcp_link_close(&tl);
}

/*
 * C5：唤醒及时性。
 *
 * 把**服务端**连接的 recv 超时放大到 500ms，然后调一个 120ms 的耗时方法。
 *
 * 判据：
 *   - 有唤醒通道：worker 在 120ms 时跑完 → 敲唤醒 → 服务端 poll 立刻醒来
 *     → 扫 job 池 → 发响应 → 客户端约 130ms 内收到。
 *   - 没有唤醒通道：服务端 poll 要等满 500ms 的 select 超时才会醒
 *     → 客户端要等 ~500ms 才收到。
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
            return;
        }
    }

    while (!slot.done) {
        mrpc_endpoint_set_time(&ep, now_ms());
        (void)mrpc_endpoint_poll(&ep, NULL);
    }
    elapsed = now_ms() - t0;

    CHECK(slot.status == MRPC_OK, "C5 耗时方法调用成功");
    CHECK(slot.value == 120u, "C5 返回值正确（期望 120，实得 %u）", (unsigned)slot.value);
    CHECK(elapsed >= 120u, "C5 方法确实执行了 120ms（墙钟 %u ms）", (unsigned)elapsed);
    CHECK(elapsed < 350u,
          "C5 唤醒及时：墙钟 %u ms < 350ms（服务端 recv 超时为 500ms，未被超时拖住）",
          (unsigned)elapsed);
    printf("  墙钟 %u ms（方法耗时 120ms，服务端 recv 超时 500ms）\n", (unsigned)elapsed);

    minirpc_tcp_link_close(&tl);

    /* 还原默认 recv 超时，免得影响后续用例 */
    __atomic_store_n(&g_srv_recv_timeout_ms, MRPC_TCP_RECV_TIMEOUT_MS, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    int listen_fd;
    uint16_t port;
    server_ctx ctx;
    const char *mode = (argc > 1) ? argv[1] : "pool";

    if (strcmp(mode, "pool") == 0) {
        g_worker_mode = WORKER_MODE_POOL;
    } else if (strcmp(mode, "perjob") == 0) {
        g_worker_mode = WORKER_MODE_PERJOB;
    } else {
        printf("用法：%s [pool|perjob]\n", argv[0]);
        return 2;
    }

    printf("===== 真实并发回归（真线程 + 真 TCP，worker 模式：%s） =====\n", mode);

    if (osal_pool_start(OSAL_WORKERS) != 0) {
        printf("[FAIL] worker 池启动失败\n");
        return 1;
    }

    listen_fd = minirpc_tcp_listen(0, 8);
    if (listen_fd < 0) {
        printf("[FAIL] 监听 socket 创建失败\n");
        osal_pool_stop();
        return 1;
    }
    port = minirpc_tcp_local_port(listen_fd);

    memset(&ctx, 0, sizeof(ctx));
    ctx.listen_fd = listen_fd;
    ctx.running = 1;
    if (pthread_create(&ctx.accept_thread, NULL, accept_thread_main, &ctx) != 0) {
        printf("[FAIL] accept 线程创建失败\n");
        osal_pool_stop();
        return 1;
    }

    printf("-- C1：多客户端并发耗时方法 --\n");
    case_concurrent_clients(port);

    printf("-- C2/C3：单连接多路并发 + 响应配对 --\n");
    case_multiplex_one_connection(port);

    printf("-- C4：同步方法语义不变 --\n");
    case_sync_method_unchanged(port);

    printf("-- C5：适配层自唤醒的及时性 --\n");
    case_wake_latency(port);

    server_stop(&ctx);
    (void)shutdown(listen_fd, 2);
    pthread_join(ctx.accept_thread, NULL);

    /*
     * 等所有连接处理线程退出：它们的 worker 可能还在跑，
     * 而 worker 会用到端点（栈上）—— 必须等 job 收尾后才能停 worker 池。
     */
    {
        uint32_t waited = 0;
        while (__atomic_load_n(&g_conn_active, __ATOMIC_ACQUIRE) > 0 && waited < 5000u) {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 1000000L;
            (void)nanosleep(&ts, NULL);
            waited++;
        }
    }

    osal_pool_stop();

    printf("=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
