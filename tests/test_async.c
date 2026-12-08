/*
 * minirpc - 异步 job 池回归测试（全局 MQ + 固定 worker 池架构）
 *
 * 依据：docs/异步job池设计契约v1.md。
 *
 * 测试模型
 * ------------------------------------------------------------------
 * 全部用例在**单线程**下跑，用 OSAL 的**手动模式**：
 *
 *     框架 poll（收帧 / 分发 / 投递） → mrpc_async_step()（取件执行）
 *
 * 手动模式：mrpc_async_pool_init() 传入的 osal->spawn_workers == NULL，
 * 框架就只往全局队列里塞元素，由测试代码用 mrpc_async_step() 逐个取出执行。
 *
 * **不创建真线程、不用 sleep、不依赖竞态检测**。
 * 异步路径的绝大多数逻辑（投递、判权、回包时机、超时、背压、槽位回收）
 * 都能在无线程环境下被完整验证 —— 这正是 OSAL 选 vtable 注入的主要收益。
 *
 * 真实并发（真线程 + 真 TCP + 竞态检测）由 tests/test_concurrent_tcp.c 覆盖，
 * 那份用例跑在 ASAN/TSAN 门禁下。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -DMRPC_ENABLE_ASYNC=1 -Iinclude -Isrc \
 *       tests/test_async.c src/minirpc.c src/minirpc_async.c \
 *       src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       -o build/test_async
 */

#include "minirpc.h"
#include "minirpc_async.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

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

#define MID_SYNC 1u   /* 普通方法：永远同步 */
#define MID_ASYNC 2u  /* 耗时方法：允许异步 */
#define MID_AFAIL 3u  /* 耗时方法：impl 返回错误 */
#define MID_ONEWAY 4u /* 耗时方法：只走 ONEWAY */
#define MID_FWD 5u    /* 耗时方法：命中转发路由 */

/* 测试用消息结构体（8 字节，无填充） */
typedef struct {
    uint32_t value;
    uint32_t echo;
} test_msg;

/* ------------------------------------------------------------ 服务端方法表 */

/* WIRE 解码：只取第一个 uint32，其余清零 */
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

/* WIRE 编码：只写第一个 uint32 */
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
 * impl 调用记录：用来观察「哪个方法被执行」「执行了几次」。
 */
#define IMPL_LOG_MAX 32
static uint16_t g_impl_log[IMPL_LOG_MAX];
static int g_impl_log_count = 0;

static void impl_log(uint16_t method_id)
{
    if (g_impl_log_count < IMPL_LOG_MAX) {
        g_impl_log[g_impl_log_count] = method_id;
    }
    g_impl_log_count++;
}

static void impl_log_reset(void)
{
    memset(g_impl_log, 0, sizeof(g_impl_log));
    g_impl_log_count = 0;
}

/* 参数 +1 返回 */
static int echo_impl(const void *args, void *result)
{
    const test_msg *a = (const test_msg *)args;
    test_msg *r = (test_msg *)result;
    impl_log(MID_ASYNC);
    r->value = (a != NULL) ? (a->value + 1u) : 0u;
    r->echo = 0u;
    return MRPC_OK;
}

/* 同步方法的 impl（与 echo_impl 分开，便于日志区分） */
static int sync_impl(const void *args, void *result)
{
    const test_msg *a = (const test_msg *)args;
    test_msg *r = (test_msg *)result;
    impl_log(MID_SYNC);
    r->value = (a != NULL) ? (a->value + 1u) : 0u;
    r->echo = 0u;
    return MRPC_OK;
}

/* impl 返回错误码：必须原样透传给对端 */
static int fail_impl(const void *args, void *result)
{
    (void)args;
    (void)result;
    impl_log(MID_AFAIL);
    return MRPC_ERR_IMPL;
}

/* ONEWAY 用的 impl */
static int oneway_impl(const void *args, void *result)
{
    (void)args;
    (void)result;
    impl_log(MID_ONEWAY);
    return MRPC_OK;
}

/* 转发用的 impl（正常路径下不该被调用） */
static int fwd_impl(const void *args, void *result)
{
    (void)args;
    (void)result;
    impl_log(MID_FWD);
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_SYNC, "T", "sync",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        sync_impl, 0u
    },
    {
        MID_ASYNC, "T", "async",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl, 1u
    },
    {
        MID_AFAIL, "T", "afail",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        fail_impl, 1u
    },
    {
        MID_ONEWAY, "T", "oneway",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        oneway_impl, 1u
    },
    {
        MID_FWD, "T", "fwd",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        fwd_impl, 1u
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

/* ------------------------------------------------------------ 内存链路（一对管道） */

typedef struct {
    uint8_t buf[8192];
    size_t len;
    size_t pos;
} pipe_t;

typedef struct {
    pipe_t *tx; /* 本端发出的字节流向对端的 rx */
    pipe_t *rx; /* 本端收到的字节 */
    int sent_count;
    uint8_t sent[16][MRPC_MAX_FRAME_SIZE];
    uint16_t sent_len[16];
} test_link_t;

static void pipe_push(pipe_t *p, const uint8_t *data, size_t len)
{
    if (p->len + len > sizeof(p->buf)) {
        size_t drop = (p->len + len) - sizeof(p->buf);
        if (drop >= p->len) {
            p->len = 0;
            p->pos = 0;
        } else {
            memmove(p->buf, p->buf + drop, p->len - drop);
            p->len -= drop;
            p->pos = (p->pos > drop) ? (p->pos - drop) : 0;
        }
    }
    memcpy(p->buf + p->len, data, len);
    p->len += len;
}

static int pipe_pop_frame(pipe_t *p, mrpc_frame_view *out)
{
    size_t avail = p->len - p->pos;
    if (avail < MRPC_FRAME_HEADER_SIZE) {
        return 0;
    }
    const uint8_t *frame = p->buf + p->pos;
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;
    if (!mrpc_frame_parse_header_ex(frame, &type, &method_id, &req_id, &payload_len, NULL)) {
        p->pos++;
        return 0;
    }
    size_t total = (size_t)MRPC_FRAME_HEADER_SIZE + payload_len;
    if (avail < total) {
        return 0; /* 半包 */
    }
    out->frame = frame;
    out->frame_len = (uint16_t)total;
    out->payload = frame + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = payload_len;
    p->pos += total;
    return 1;
}

static int test_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    test_link_t *tl = (test_link_t *)link->user;
    pipe_push(tl->tx, frame, len);
    if (tl->sent_count < 16) {
        memcpy(tl->sent[tl->sent_count], frame, len);
        tl->sent_len[tl->sent_count] = len;
    }
    tl->sent_count++;
    return MRPC_OK;
}

/*
 * 链路取帧（**不是** vtable 成员）。
 *
 * poll 被删掉后，收帧责任回到移植方/测试：
 * 链路自己把帧准备好，测试显式取出来交给 mrpc_endpoint_on_frame()。
 */
static int test_link_take_frame(mrpc_link *link, mrpc_frame_view *out)
{
    test_link_t *tl = (test_link_t *)link->user;
    memset(out, 0, sizeof(*out));
    if (!pipe_pop_frame(tl->rx, out)) {
        return MRPC_ERR_TIMEOUT;
    }
    return MRPC_OK;
}

static const mrpc_link_ops TEST_OPS = {
    test_send_frame,
    NULL, /* on_view_consumed：内存链路无槽位归还 */
    NULL  /* flush_tx：内存链路没有内部待发缓冲 */
};

/* ------------------------------------------------------------ 手动模式 OSAL */

/*
 * OSAL v2 的手动模式实现：
 *   - lock/unlock：空实现（单线程测试，本就没有并发）
 *   - spawn_workers：NULL → 框架进入手动模式，元素只入队，
 *     由测试代码调 mrpc_async_step() 逐个取出执行
 *   - notify_post：计数（用于观察「入队了几次」）
 *   - notify_wait：手动模式不会被调用，返回超时即可
 */
typedef struct {
    int post_count;
    int wait_count;
} manual_osal;

/*
 * OSAL 上下文必须是**静态**的：全局池是单例，它会一直持有 osal_user 指针。
 * 若把指针指向某个用例的栈对象，用例返回后就是悬垂指针（UAF）。
 */
static manual_osal g_manual_osal;

static void manual_lock(void *user)
{
    (void)user;
}

static void manual_unlock(void *user)
{
    (void)user;
}

static int manual_post(void *user)
{
    manual_osal *m = (manual_osal *)user;
    m->post_count++;
    return MRPC_OK;
}

static int manual_wait(void *user, uint32_t timeout_ms)
{
    manual_osal *m = (manual_osal *)user;
    (void)timeout_ms;
    m->wait_count++;
    return MRPC_ERR_TIMEOUT;
}

static const mrpc_osal_ops MANUAL_OSAL = {
    manual_lock,
    manual_unlock,
    NULL, /* spawn_workers == NULL → 手动模式 */
    manual_post,
    manual_wait
};

/* ------------------------------------------------------------ 测试脚手架 */

#define FIX_MAX_EP 8

typedef struct {
    mrpc_endpoint ep;
    mrpc_link link;
    test_link_t side;
    pipe_t rx; /* 对端 → 本端 */
    pipe_t tx; /* 本端 → 对端 */
} test_ep;

typedef struct {
    test_ep e[FIX_MAX_EP];
    int n;
} fixture;

static void fixture_setup(fixture *f, int n_ep)
{
    static const char *names[FIX_MAX_EP] = { "ep0", "ep1", "ep2", "ep3",
                                             "ep4", "ep5", "ep6", "ep7" };
    int i;

    memset(f, 0, sizeof(*f));
    f->n = (n_ep > FIX_MAX_EP) ? FIX_MAX_EP : n_ep;

    for (i = 0; i < f->n; ++i) {
        f->e[i].side.tx = &f->e[i].tx;
        f->e[i].side.rx = &f->e[i].rx;
        f->e[i].link.user = &f->e[i].side;
        mrpc_endpoint_init(&f->e[i].ep, names[i], &f->e[i].link, &TEST_OPS);
    }
}

/*
 * 池生命周期。
 *
 * 全局池是**单例**：每个用例必须自己 reset，
 * 否则上一个用例留下的 ready 状态会污染下一个用例。
 *
 * 注意手动模式的 OSAL 上下文是**静态**的（g_manual_osal）：
 * 全局池会一直持有 osal_user 指针，指向栈对象就是 UAF。
 */
static void pool_reset(void)
{
    mrpc_async_pool_shutdown(); /* ready = 0，清空队列 */
}

static void pool_enter_manual(void)
{
    pool_reset();
    memset(&g_manual_osal, 0, sizeof(g_manual_osal));
    CHECK(mrpc_async_pool_init(&MANUAL_OSAL, &g_manual_osal) == MRPC_OK, "手动模式池应初始化成功");
    CHECK(mrpc_async_pool_ready() == 1, "池应就绪");
}

/* 造一个请求帧塞进端点的收件箱 */
static void push_request(fixture *f, int ep_idx, uint16_t method_id, uint16_t req_id, uint32_t value,
                         mrpc_msg_type type)
{
    uint8_t payload[4];
    uint8_t frame[MRPC_MAX_FRAME_SIZE];

    payload[0] = (uint8_t)(value & 0xFFu);
    payload[1] = (uint8_t)((value >> 8) & 0xFFu);
    payload[2] = (uint8_t)((value >> 16) & 0xFFu);
    payload[3] = (uint8_t)((value >> 24) & 0xFFu);

    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), method_id, req_id, type, 0u, payload,
                                   (type == MRPC_MSG_REQUEST) ? 4u : 0u);
    pipe_push(&f->e[ep_idx].rx, frame, n);
}

/* 解析端点发出的第 idx 帧 */
typedef struct {
    uint16_t method_id;
    uint16_t req_id;
    uint8_t type;
    uint8_t flags;
    uint16_t payload_len;
    uint8_t payload[MRPC_MAX_FRAME_SIZE];
} frame_info;

static int sent_frame(const fixture *f, int ep_idx, int idx, frame_info *out)
{
    const test_link_t *tl = &f->e[ep_idx].side;

    if (idx < 0 || idx >= tl->sent_count || idx >= 16) {
        return 0;
    }
    const uint8_t *frame = tl->sent[idx];
    uint16_t frame_len = tl->sent_len[idx];
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;
    uint8_t flags = 0;

    memset(out, 0, sizeof(*out));
    if (!mrpc_frame_parse_header_ex(frame, &type, &method_id, &req_id, &payload_len, &flags)) {
        return 0;
    }
    out->method_id = method_id;
    out->req_id = req_id;
    out->type = (uint8_t)(type & MRPC_FRAME_TYPE_MASK);
    out->flags = flags;
    out->payload_len = payload_len;
    if (payload_len > 0u && frame_len >= (uint16_t)(MRPC_FRAME_HEADER_SIZE + payload_len)) {
        memcpy(out->payload, frame + MRPC_FRAME_HEADER_SIZE, payload_len);
    }
    return 1;
}

/* 错误帧的载荷是 int16 小端（与 mrpc_send_error 写出的一致） */
static int error_code_of(const frame_info *info)
{
    if (info->payload_len < 2u) {
        return 0;
    }
    uint16_t raw = (uint16_t)((uint16_t)info->payload[0] | ((uint16_t)info->payload[1] << 8));
    return (int)(int16_t)raw;
}

/* 响应载荷里的 uint32 */
static uint32_t payload_u32(const frame_info *info)
{
    if (info->payload_len < 4u) {
        return 0u;
    }
    return (uint32_t)info->payload[0] | ((uint32_t)info->payload[1] << 8) |
           ((uint32_t)info->payload[2] << 16) | ((uint32_t)info->payload[3] << 24);
}

/* 端点在途表里处于某状态的槽位数 */
static int flight_count_state(const fixture *f, int ep_idx, uint8_t state)
{
    int n = 0;
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        if (f->e[ep_idx].ep.async.flights[i].state == state) {
            n++;
        }
    }
    return n;
}

/* ------------------------------------------------------------ 泵帧 */

/*
 * 一轮「收帧 → 分发 → 推进时间」。
 *
 * poll 被拆掉后，两条路径各自显式：
 *   - 数据路径：链路取一帧 → mrpc_endpoint_on_frame()
 *   - 时间路径：mrpc_endpoint_tick()
 *
 * tick 传的 now_ms 就是端点当前时钟（测试用 mrpc_endpoint_set_time 显式拨），
 * 因此 tick 不会改变测试设定的时间点。
 */
static void pump(fixture *f, int ep_idx, mrpc_forward_table *fwd)
{
    test_ep *e = &f->e[ep_idx];
    mrpc_frame_view view;

    memset(&view, 0, sizeof(view));
    if (test_link_take_frame(&e->link, &view) == MRPC_OK) {
        (void)mrpc_endpoint_on_frame(&e->ep, fwd, &view);
    }
    mrpc_endpoint_tick(&e->ep, e->ep.now_ms);
}

/* ------------------------------------------------------------ T1：同步 / 异步等价 */

/*
 * T1：同一输入字节流序列，同步版与异步版产生的**响应帧序列逐字节相同**。
 */
static void test_t1_equivalence(void)
{
    printf("\n=== T1 同步 / 异步响应帧逐字节相同 ===\n");

    /* 同步版：全局池未就绪 → async 方法同步执行 */
    pool_reset();
    fixture s;
    fixture_setup(&s, 1);
    impl_log_reset();
    push_request(&s, 0, MID_ASYNC, 7u, 0x11223344u, MRPC_MSG_REQUEST);
    pump(&s, 0, NULL);
    CHECK(s.e[0].side.sent_count == 1, "同步版应回一帧，得到 %d", s.e[0].side.sent_count);
    CHECK(g_impl_log_count == 1, "同步版 impl 应被调用一次，得到 %d", g_impl_log_count);

    /* 异步版：全局池就绪（手动模式）→ async 方法异步执行 */
    fixture a;
    fixture_setup(&a, 1);
    pool_enter_manual();
    impl_log_reset();
    push_request(&a, 0, MID_ASYNC, 7u, 0x11223344u, MRPC_MSG_REQUEST);
    pump(&a, 0, NULL);
    CHECK(a.e[0].side.sent_count == 0, "异步版本轮**不应**回帧，得到 %d", a.e[0].side.sent_count);
    CHECK(g_impl_log_count == 0, "异步版本轮 impl 不该被执行，得到 %d", g_impl_log_count);
    CHECK(mrpc_async_queue_depth() == 1u, "队列里应有一个元素，得到 %u",
          (unsigned)mrpc_async_queue_depth());

    CHECK(mrpc_async_step() == 1, "step 应执行一个元素");
    CHECK(g_impl_log_count == 1, "step 后 impl 应被调用一次，得到 %d", g_impl_log_count);
    CHECK(a.e[0].side.sent_count == 1, "异步版应回一帧，得到 %d", a.e[0].side.sent_count);

    /* 逐字节比较两个版本的响应帧 */
    CHECK(s.e[0].side.sent_len[0] == a.e[0].side.sent_len[0], "响应帧长度应相同：%u vs %u",
          (unsigned)s.e[0].side.sent_len[0], (unsigned)a.e[0].side.sent_len[0]);
    if (s.e[0].side.sent_len[0] == a.e[0].side.sent_len[0] && s.e[0].side.sent_count == 1 &&
        a.e[0].side.sent_count == 1) {
        CHECK(memcmp(s.e[0].side.sent[0], a.e[0].side.sent[0], s.e[0].side.sent_len[0]) == 0,
              "同步版与异步版的响应帧应逐字节相同");
    }
    pool_reset();
}

/* ------------------------------------------------------------ T2：异步正常路径 */

static void test_t2_async_normal(void)
{
    printf("\n=== T2 异步正常路径 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    impl_log_reset();

    push_request(&f, 0, MID_ASYNC, 11u, 0x01020304u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);

    CHECK(g_manual_osal.post_count == 1, "入队应通知一次，得到 %d", g_manual_osal.post_count);
    CHECK(f.e[0].side.sent_count == 0, "投递当轮不应回帧，得到 %d", f.e[0].side.sent_count);
    CHECK(mrpc_async_queue_depth() == 1u, "队列深度应为 1，得到 %u",
          (unsigned)mrpc_async_queue_depth());
    CHECK(flight_count_state(&f, 0, MRPC_FLIGHT_QUEUED) == 1, "在途表应有一条 QUEUED");
    CHECK(mrpc_async_endpoint_pending(&f.e[0].ep) == 1u, "端点未收敛数应为 1，得到 %u",
          (unsigned)mrpc_async_endpoint_pending(&f.e[0].ep));

    /* 异步请求不进 pending 表（flights[] 是唯一事实源） */
    CHECK(mrpc_endpoint_is_tracked(&f.e[0].ep, 11u) == 0, "异步请求不应登记在 pending 表");

    CHECK(mrpc_async_step() == 1, "step 应执行一个元素");
    CHECK(mrpc_async_queue_depth() == 0u, "队列应已空，得到 %u",
          (unsigned)mrpc_async_queue_depth());
    CHECK(f.e[0].side.sent_count == 1, "应回一帧响应，得到 %d", f.e[0].side.sent_count);

    frame_info info;
    CHECK(sent_frame(&f, 0, 0, &info) == 1, "应能解析响应帧");
    CHECK(info.method_id == MID_ASYNC, "响应 method_id 应为 %u，得到 %u", (unsigned)MID_ASYNC,
          (unsigned)info.method_id);
    CHECK(info.req_id == 11u, "响应 req_id 应原样回传，得到 %u", (unsigned)info.req_id);
    CHECK(info.type == (uint8_t)MRPC_MSG_RESPONSE, "响应类型应为 RESPONSE，得到 %u",
          (unsigned)info.type);
    CHECK(payload_u32(&info) == 0x01020305u, "响应载荷应为 value+1，得到 %u",
          (unsigned)payload_u32(&info));

    /* 收敛：槽位进入终态，端点未收敛数归零 */
    CHECK(flight_count_state(&f, 0, MRPC_FLIGHT_DONE) == 1, "在途表应有一条 DONE");
    CHECK(mrpc_async_endpoint_pending(&f.e[0].ep) == 0u, "端点应已收敛，得到 %u",
          (unsigned)mrpc_async_endpoint_pending(&f.e[0].ep));
    pool_reset();
}

/* ------------------------------------------------------------ T3：非 async 方法不受影响 */

static void test_t3_non_async_method(void)
{
    printf("\n=== T3 非 async 方法仍走同步路径 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    impl_log_reset();

    push_request(&f, 0, MID_SYNC, 3u, 0x11223344u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);

    CHECK(g_manual_osal.post_count == 0, "未标记方法不该入队，得到 %d", g_manual_osal.post_count);
    CHECK(f.e[0].side.sent_count == 1, "未标记方法应同轮回帧，得到 %d", f.e[0].side.sent_count);
    CHECK(g_impl_log_count == 1, "impl 应在 poll 内同步执行，得到 %d", g_impl_log_count);
    CHECK(mrpc_async_queue_depth() == 0u, "队列应为空");

    frame_info info;
    CHECK(sent_frame(&f, 0, 0, &info) == 1, "应能解析响应帧");
    CHECK(info.req_id == 3u, "req_id 应一致，得到 %u", (unsigned)info.req_id);
    CHECK(payload_u32(&info) == 0x11223345u, "载荷应为 value+1，得到 %u",
          (unsigned)payload_u32(&info));
    pool_reset();
}

/* ------------------------------------------------------------ T4：降级路径（池未就绪） */

static void test_t4_degrade_without_pool(void)
{
    printf("\n=== T4 全局池未就绪时 async 方法同步执行 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_reset(); /* 不初始化池 → ready == 0 */
    impl_log_reset();

    push_request(&f, 0, MID_ASYNC, 5u, 0x0A0B0C0Du, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);

    CHECK(f.e[0].side.sent_count == 1, "降级路径应同轮回帧，得到 %d", f.e[0].side.sent_count);
    CHECK(g_impl_log_count == 1, "降级路径 impl 应同步执行，得到 %d", g_impl_log_count);

    frame_info info;
    CHECK(sent_frame(&f, 0, 0, &info) == 1, "应能解析响应帧");
    CHECK(info.req_id == 5u, "req_id 应一致");
    CHECK(payload_u32(&info) == 0x0A0B0C0Eu, "载荷应为 value+1，得到 %u",
          (unsigned)payload_u32(&info));
    pool_reset();
}

/* ------------------------------------------------------------ T5：端点配额背压 */

/*
 * T5：每端点在途配额 q = MRPC_ASYNC_MAX_INFLIGHT。
 * 超过配额的请求必须回 NO_SPACE，且**不静默丢弃**。
 */
static void test_t5_endpoint_quota(void)
{
    printf("\n=== T5 端点在途配额超限 → NO_SPACE 背压 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();

    /* 填满本端点的在途配额 */
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        push_request(&f, 0, MID_ASYNC, (uint16_t)(100u + i), 0x1000u + i, MRPC_MSG_REQUEST);
        pump(&f, 0, NULL);
    }
    CHECK(f.e[0].side.sent_count == 0, "配额未满前不应有回帧，得到 %d", f.e[0].side.sent_count);
    CHECK(mrpc_async_queue_depth() == (uint32_t)MRPC_ASYNC_MAX_INFLIGHT, "队列深度应为 q，得到 %u",
          (unsigned)mrpc_async_queue_depth());

    /* 再来一个 → 端点配额已满 */
    push_request(&f, 0, MID_ASYNC, 200u, 0x2000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);

    CHECK(f.e[0].side.sent_count == 1, "配额超限应回一帧错误，得到 %d", f.e[0].side.sent_count);
    frame_info info;
    CHECK(sent_frame(&f, 0, 0, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_NO_SPACE, "错误码应为 NO_SPACE，得到 %d",
          error_code_of(&info));
    CHECK(info.req_id == 200u, "错误帧的 req_id 应一致，得到 %u", (unsigned)info.req_id);

    /* 背压不应占用新槽位，也不应进队列 */
    CHECK(flight_count_state(&f, 0, MRPC_FLIGHT_QUEUED) == (int)MRPC_ASYNC_MAX_INFLIGHT,
          "在途条数应仍是 q，得到 %d", flight_count_state(&f, 0, MRPC_FLIGHT_QUEUED));
    CHECK(mrpc_async_queue_depth() == (uint32_t)MRPC_ASYNC_MAX_INFLIGHT,
          "队列深度不应增加，得到 %u", (unsigned)mrpc_async_queue_depth());
    pool_reset();
}

/* ------------------------------------------------------------ T6：全局队列背压 */

/*
 * T6：全局 MQ 深度 D。队列满 → NO_SPACE。
 * 注意 D 与 M 解耦：D 可以大于 worker 数，也大于单端点配额 q，
 * 所以要填满全局队列需要多个端点。
 */
static void test_t6_global_queue_full(void)
{
    printf("\n=== T6 全局 MQ 满 → NO_SPACE 背压 ===\n");

    /* 每个端点最多 q 条 → 需要 ceil(D/q) 个端点才能填满全局队列 */
    int ep_per_q = (int)MRPC_ASYNC_MAX_INFLIGHT;
    int n_ep = ((int)MRPC_ASYNC_MQ_DEPTH + ep_per_q - 1) / ep_per_q;
    if (n_ep > FIX_MAX_EP) {
        n_ep = FIX_MAX_EP;
    }

    fixture f;
    fixture_setup(&f, n_ep);
    pool_enter_manual();

    /* 填满全局队列 */
    uint16_t rid = 1000;
    for (int e = 0; e < n_ep; ++e) {
        for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
            push_request(&f, e, MID_ASYNC, rid++, 0x3000u, MRPC_MSG_REQUEST);
            pump(&f, e, NULL);
        }
    }
    CHECK(mrpc_async_queue_depth() == (uint32_t)MRPC_ASYNC_MQ_DEPTH, "全局队列应被填满，得到 %u",
          (unsigned)mrpc_async_queue_depth());
    CHECK(mrpc_async_queue_capacity() == (uint32_t)MRPC_ASYNC_MQ_DEPTH, "队列容量应为 D");

    /* 再来一个（换一个端点，避开端点配额）→ 全局队列满 */
    int last = n_ep - 1;
    int before = f.e[last].side.sent_count;
    push_request(&f, last, MID_ASYNC, rid++, 0x4000u, MRPC_MSG_REQUEST);
    pump(&f, last, NULL);

    CHECK(f.e[last].side.sent_count == before + 1, "全局队列满应回一帧错误，得到 %d",
          f.e[last].side.sent_count);
    frame_info info;
    CHECK(sent_frame(&f, last, before, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_NO_SPACE, "错误码应为 NO_SPACE，得到 %d",
          error_code_of(&info));
    CHECK(mrpc_async_queue_depth() == (uint32_t)MRPC_ASYNC_MQ_DEPTH, "队列深度不应增加，得到 %u",
          (unsigned)mrpc_async_queue_depth());
    pool_reset();
}

/* ------------------------------------------------------------ T7：端点间隔离（公平性） */

/*
 * T7：端点 A 打满配额，**不影响**端点 B。
 * 这是 q 存在的全部意义（全局 FIFO 没有隔离能力）。
 */
static void test_t7_endpoint_isolation(void)
{
    printf("\n=== T7 端点之间的在途隔离 ===\n");

    fixture f;
    fixture_setup(&f, 2);
    pool_enter_manual();

    /* 端点 0 打满配额 */
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        push_request(&f, 0, MID_ASYNC, (uint16_t)(300u + i), 0x5000u, MRPC_MSG_REQUEST);
        pump(&f, 0, NULL);
    }
    /* 端点 0 再来一个 → 被拒 */
    push_request(&f, 0, MID_ASYNC, 399u, 0x5000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(f.e[0].side.sent_count == 1, "端点 0 应回一帧 NO_SPACE，得到 %d", f.e[0].side.sent_count);

    /* 端点 1 完全不受影响 */
    push_request(&f, 1, MID_ASYNC, 400u, 0x6000u, MRPC_MSG_REQUEST);
    pump(&f, 1, NULL);
    CHECK(f.e[1].side.sent_count == 0, "端点 1 不该被端点 0 拖累，得到 %d", f.e[1].side.sent_count);
    CHECK(mrpc_async_queue_depth() == (uint32_t)(MRPC_ASYNC_MAX_INFLIGHT + 1u),
          "端点 1 的请求应已入队，队列深度 %u",
          (unsigned)mrpc_async_queue_depth());
    pool_reset();
}

/* ------------------------------------------------------------ T8：超时回错误帧 */

/*
 * T8：超过 deadline 回 MRPC_ERR_TIMEOUT（不是静默不回）。
 */
static void test_t8_timeout_error_frame(void)
{
    printf("\n=== T8 超时回 MRPC_ERR_TIMEOUT 错误帧 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    mrpc_endpoint_set_async_timeout(&f.e[0].ep, 100u);

    push_request(&f, 0, MID_ASYNC, 41u, 0x4000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(f.e[0].side.sent_count == 0, "未超时前不应回帧，得到 %d", f.e[0].side.sent_count);

    /* 时钟推进过截止时刻（worker 仍未执行） */
    mrpc_endpoint_set_time(&f.e[0].ep, 1000u);
    pump(&f, 0, NULL);

    CHECK(f.e[0].side.sent_count == 1, "超时必须回一帧错误，得到 %d", f.e[0].side.sent_count);
    frame_info info;
    CHECK(sent_frame(&f, 0, 0, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_TIMEOUT, "错误码应为 TIMEOUT，得到 %d",
          error_code_of(&info));
    CHECK(info.req_id == 41u, "错误帧的 req_id 应一致，得到 %u", (unsigned)info.req_id);
    CHECK(info.method_id == MID_ASYNC, "错误帧的 method_id 应一致，得到 %u",
          (unsigned)info.method_id);
    pool_reset();
}

/* ------------------------------------------------------------ T9：超时从入队起算 */

/*
 * T9：超时预算从**入队时刻**起算（2026-12-07 拍板）。
 *
 * 判定方法：入队时把端点时钟拨到 t0，deadline = t0 + timeout。
 * 然后**不执行 worker**，只把时钟拨到 t0 + timeout + 1 → 立刻判超时。
 *
 * 如果超时是「从执行开始起算」，这个用例就抓不到（worker 还没跑过）。
 */
static void test_t9_timeout_from_enqueue(void)
{
    printf("\n=== T9 超时从入队时刻起算 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    mrpc_endpoint_set_async_timeout(&f.e[0].ep, 100u);

    /* 入队时刻 t0 = 1000 */
    mrpc_endpoint_set_time(&f.e[0].ep, 1000u);
    push_request(&f, 0, MID_ASYNC, 51u, 0x6000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(mrpc_async_queue_depth() == 1u, "请求应已入队");

    /* t0 + 99：还没到期 */
    mrpc_endpoint_set_time(&f.e[0].ep, 1099u);
    pump(&f, 0, NULL);
    CHECK(f.e[0].side.sent_count == 0, "未到期不应回帧，得到 %d", f.e[0].side.sent_count);

    /* t0 + 100：到期 —— 排队等待时间计入超时预算 */
    mrpc_endpoint_set_time(&f.e[0].ep, 1100u);
    pump(&f, 0, NULL);
    CHECK(f.e[0].side.sent_count == 1, "到期必须回一帧错误，得到 %d", f.e[0].side.sent_count);

    frame_info info;
    CHECK(sent_frame(&f, 0, 0, &info) == 1, "应能解析错误帧");
    CHECK(error_code_of(&info) == MRPC_ERR_TIMEOUT, "错误码应为 TIMEOUT，得到 %d",
          error_code_of(&info));
    pool_reset();
}

/* ------------------------------------------------------------ T10：超时判权后不补发 */

/*
 * T10（INV-1）：超时判权成功后，迟到的 worker **不得**再回一帧。
 * 同时验证：被超时回收的元素在 worker 取件时会被安全丢弃（不执行 impl）。
 */
static void test_t10_no_double_reply(void)
{
    printf("\n=== T10 超时判权后 worker 不补发 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    mrpc_endpoint_set_async_timeout(&f.e[0].ep, 100u);
    impl_log_reset();

    push_request(&f, 0, MID_ASYNC, 61u, 0x7000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);

    /* 判超时 */
    mrpc_endpoint_set_time(&f.e[0].ep, 1000u);
    pump(&f, 0, NULL);
    CHECK(f.e[0].side.sent_count == 1, "超时回一帧错误，得到 %d", f.e[0].side.sent_count);

    /* worker 迟到：取件执行 */
    CHECK(mrpc_async_step() == 1, "step 应取到那个元素");
    CHECK(g_impl_log_count == 0, "已超时的元素不该再执行 impl，得到 %d", g_impl_log_count);
    CHECK(f.e[0].side.sent_count == 1, "不应补发第二帧，得到 %d", f.e[0].side.sent_count);

    /* 端点已收敛（引用已释放） */
    CHECK(mrpc_async_endpoint_pending(&f.e[0].ep) == 0u, "端点应已收敛，得到 %u",
          (unsigned)mrpc_async_endpoint_pending(&f.e[0].ep));
    pool_reset();
}

/* ------------------------------------------------------------ T11：req_id 唯一 */

static void test_t11_req_id_unique(void)
{
    printf("\n=== T11 异步在途期间 req_id 不撞号 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();

    push_request(&f, 0, MID_ASYNC, 71u, 0x7000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(flight_count_state(&f, 0, MRPC_FLIGHT_QUEUED) == 1, "在途表应有一条 QUEUED");

    /* 把分配游标拨到该 req_id 上：分配器必须跳过它 */
    f.e[0].ep.next_req_id = 71u;
    uint16_t rid = mrpc_endpoint_alloc_req_id(&f.e[0].ep);
    CHECK(rid != 0u, "应能分配出 req_id");
    CHECK(rid != 71u, "分配器必须避开在途异步请求的 req_id 71，得到 %u", (unsigned)rid);

    f.e[0].ep.next_req_id = 71u;
    rid = mrpc_endpoint_alloc_req_id(&f.e[0].ep);
    CHECK(rid != 71u, "分配器必须持续避开 req_id 71，得到 %u", (unsigned)rid);

    /* 请求完成后 req_id 应可复用 */
    mrpc_async_step();
    f.e[0].ep.next_req_id = 71u;
    rid = mrpc_endpoint_alloc_req_id(&f.e[0].ep);
    CHECK(rid == 71u, "请求完成后 req_id 应可复用，得到 %u", (unsigned)rid);
    pool_reset();
}

/* ------------------------------------------------------------ T12：响应按 req_id 配对 */

/*
 * T12：多个请求的响应必须按各自的 req_id 与载荷配对（与完成顺序无关）。
 */
static void test_t12_req_id_pairing(void)
{
    printf("\n=== T12 响应按 req_id 正确配对 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    impl_log_reset();

    push_request(&f, 0, MID_ASYNC, 81u, 0x11110000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    push_request(&f, 0, MID_ASYNC, 82u, 0x22220000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(mrpc_async_queue_depth() == 2u, "两个请求都应入队");

    CHECK(mrpc_async_step() == 1, "step 应执行一个");
    CHECK(mrpc_async_step() == 1, "step 应再执行一个");
    CHECK(g_impl_log_count == 2, "两个 impl 都应执行，得到 %d", g_impl_log_count);
    CHECK(f.e[0].side.sent_count == 2, "应回两帧响应，得到 %d", f.e[0].side.sent_count);

    frame_info info0;
    frame_info info1;
    CHECK(sent_frame(&f, 0, 0, &info0) == 1, "应能解析第 0 帧");
    CHECK(sent_frame(&f, 0, 1, &info1) == 1, "应能解析第 1 帧");
    CHECK(info0.req_id != info1.req_id, "两个响应的 req_id 不应相同");

    /* 每个响应的载荷必须与自己 req_id 对应的请求一致 */
    for (int i = 0; i < 2; ++i) {
        frame_info *info = (i == 0) ? &info0 : &info1;
        uint32_t expect = (info->req_id == 81u) ? 0x11110001u : 0x22220001u;
        CHECK(info->req_id == 81u || info->req_id == 82u, "第 %d 帧 req_id 应属于两个请求之一，得到 %u",
              i, (unsigned)info->req_id);
        CHECK(payload_u32(info) == expect, "第 %d 帧载荷应与 req_id 匹配，得到 %u", i,
              (unsigned)payload_u32(info));
    }
    pool_reset();
}

/* ------------------------------------------------------------ T13：ONEWAY 不异步 */

static void test_t13_oneway_not_async(void)
{
    printf("\n=== T13 ONEWAY 请求不参与异步化 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    impl_log_reset();

    push_request(&f, 0, MID_ONEWAY, 91u, 0x9000u, MRPC_MSG_ONEWAY);
    pump(&f, 0, NULL);

    CHECK(g_manual_osal.post_count == 0, "ONEWAY 不该入队，得到 %d", g_manual_osal.post_count);
    CHECK(g_impl_log_count == 1, "ONEWAY 的 impl 应同步执行，得到 %d", g_impl_log_count);
    CHECK(f.e[0].side.sent_count == 0, "ONEWAY 不回响应，得到 %d", f.e[0].side.sent_count);
    pool_reset();
}

/* ------------------------------------------------------------ T14：impl 错误码透传 */

static void test_t14_impl_error_code(void)
{
    printf("\n=== T14 impl 错误码原样透传 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();

    push_request(&f, 0, MID_AFAIL, 101u, 0xA000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(mrpc_async_queue_depth() == 1u, "请求应已入队");

    mrpc_async_step();
    CHECK(f.e[0].side.sent_count == 1, "应回一帧错误，得到 %d", f.e[0].side.sent_count);

    frame_info info;
    CHECK(sent_frame(&f, 0, 0, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_IMPL, "错误码应为 IMPL(-6)，得到 %d",
          error_code_of(&info));
    CHECK(info.req_id == 101u, "错误帧的 req_id 应一致，得到 %u", (unsigned)info.req_id);

    /* 错误响应后端点也应收敛 */
    CHECK(mrpc_async_endpoint_pending(&f.e[0].ep) == 0u, "端点应已收敛，得到 %u",
          (unsigned)mrpc_async_endpoint_pending(&f.e[0].ep));
    pool_reset();
}

/* ------------------------------------------------------------ T15：转发路径不变 */

/* 转发目标端点（全局：路由回调要用） */
static mrpc_endpoint *g_fwd_target = NULL;

static int route_to_target(uint16_t method_id, mrpc_forward_route *out_route)
{
    if (method_id != MID_FWD || g_fwd_target == NULL) {
        return MRPC_ERR_UNKNOWN_METHOD;
    }
    out_route->target = g_fwd_target;
    out_route->target_method_id = MID_FWD;
    return MRPC_OK;
}

static void test_t15_forward_unchanged(void)
{
    printf("\n=== T15 命中转发的请求不走异步路径 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();

    /* 转发目标端点 */
    test_ep target;
    memset(&target, 0, sizeof(target));
    target.side.tx = &target.tx;
    target.side.rx = &target.rx;
    target.link.user = &target.side;
    mrpc_endpoint_init(&target.ep, "target", &target.link, &TEST_OPS);

    g_fwd_target = &target.ep;
    f.e[0].ep.route = route_to_target;

    mrpc_forward_table fwd;
    mrpc_forward_init(&fwd);

    impl_log_reset();
    push_request(&f, 0, MID_FWD, 111u, 0xB000u, MRPC_MSG_REQUEST);
    pump(&f, 0, &fwd);

    /* 转发路径与异步无关：不应入队，也不应本地执行 */
    CHECK(g_manual_osal.post_count == 0, "转发请求不该入队，得到 %d", g_manual_osal.post_count);
    CHECK(g_impl_log_count == 0, "转发请求不该本地执行，得到 %d", g_impl_log_count);
    CHECK(f.e[0].side.sent_count == 0, "转发请求不该就地回帧，得到 %d", f.e[0].side.sent_count);

    /* 目标端点应收到转发的请求帧 */
    mrpc_frame_view view;
    memset(&view, 0, sizeof(view));
    CHECK(pipe_pop_frame(&target.tx, &view) == 1, "目标端点应收到转发帧");
    if (view.frame != NULL) {
        mrpc_msg_type type;
        uint16_t mid = 0;
        uint16_t rid = 0;
        uint16_t plen = 0;
        CHECK(mrpc_frame_parse_header_ex(view.frame, &type, &mid, &rid, &plen, NULL) == 1,
              "转发帧头应可解析");
        CHECK(type == MRPC_MSG_REQUEST, "转发的是请求帧，得到 %u", (unsigned)type);
        CHECK(mid == MID_FWD, "转发帧的 method_id 应一致，得到 %u", (unsigned)mid);
    }

    g_fwd_target = NULL;
    pool_reset();
}

/* ------------------------------------------------------------ T16：端点关闭 */

/*
 * T16：端点关闭后，队列里指向它的元素必须被丢弃（不回包），
 * 且端点引用计数必须归零 —— 否则调用方永远不敢释放端点内存（UAF）。
 */
static void test_t16_endpoint_close(void)
{
    printf("\n=== T16 端点关闭 → 队列元素丢弃且引用归零 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();
    impl_log_reset();

    push_request(&f, 0, MID_ASYNC, 121u, 0xC000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(mrpc_async_endpoint_pending(&f.e[0].ep) == 1u, "端点应有一条未收敛");

    mrpc_async_endpoint_close(&f.e[0].ep);

    /* 已关闭的端点不再接受新提交 */
    push_request(&f, 0, MID_ASYNC, 122u, 0xC001u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(mrpc_async_queue_depth() == 1u, "已关闭端点的请求不该再入队，得到 %u",
          (unsigned)mrpc_async_queue_depth());

    /* 队列里那个元素被 worker 取出后丢弃 */
    CHECK(mrpc_async_step() == 1, "step 应取到那个元素");
    CHECK(f.e[0].side.sent_count == 0, "已关闭端点不该回帧，得到 %d", f.e[0].side.sent_count);
    CHECK(g_impl_log_count == 0, "已关闭端点的元素不该执行 impl，得到 %d", g_impl_log_count);

    /* 引用必须归零：端点内存可以安全释放 */
    CHECK(mrpc_async_endpoint_pending(&f.e[0].ep) == 0u, "端点引用应归零，得到 %u",
          (unsigned)mrpc_async_endpoint_pending(&f.e[0].ep));
    pool_reset();
}

/* ------------------------------------------------------------ T17：args 超长拒绝 */

/*
 * T17：args 超长必须**直接拒绝**（MRPC_ERR_NO_SPACE），不得静默截断。
 * 静默截断会让对端拿到残缺的参数却收到成功响应 —— 静默的数据损坏。
 */
static void test_t17_args_too_long(void)
{
    printf("\n=== T17 args 超长 → 拒绝而非截断 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();

    uint8_t big[MRPC_MAX_STRUCT_SIZE + 16u];
    memset(big, 0xAB, sizeof(big));

    const mrpc_method_entry *m = mrpc_method_find(MID_ASYNC);
    CHECK(m != NULL, "应能查到方法");

    int rc = mrpc_async_submit(&f.e[0].ep, m, MID_ASYNC, 131u, big, (uint16_t)sizeof(big));
    CHECK(rc == MRPC_ERR_NO_SPACE, "args 超长应返回 NO_SPACE，得到 %d", rc);
    CHECK(mrpc_async_queue_depth() == 0u, "被拒绝的请求不该入队，得到 %u",
          (unsigned)mrpc_async_queue_depth());
    CHECK(flight_count_state(&f, 0, MRPC_FLIGHT_QUEUED) == 0, "被拒绝的请求不该占槽位");
    CHECK(mrpc_async_endpoint_pending(&f.e[0].ep) == 0u, "被拒绝的请求不该留下引用");
    pool_reset();
}

/* ------------------------------------------------------------ T18：整帧有序写出 */

/*
 * T18：同一端点的多帧响应必须**整帧**写出（不会出现字节交织）。
 * 帧头是自描述的：能解析出正确的 type/req_id/载荷，才算整帧完整。
 *
 * 注意每端点在途配额是 q = MRPC_ASYNC_MAX_INFLIGHT，
 * 所以同一端点最多只能有 q 个请求同时在途 —— 分两批验证。
 */
static void test_t18_frame_integrity(void)
{
    printf("\n=== T18 同端点多帧响应整帧有序 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();

    /* 第一批：填满本端点的在途配额 */
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        push_request(&f, 0, MID_ASYNC, (uint16_t)(140u + i), 0xD000u + i, MRPC_MSG_REQUEST);
        pump(&f, 0, NULL);
    }
    CHECK(mrpc_async_queue_depth() == (uint32_t)MRPC_ASYNC_MAX_INFLIGHT, "第一批应全部入队，得到 %u",
          (unsigned)mrpc_async_queue_depth());

    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        CHECK(mrpc_async_step() == 1, "第 %u 次 step 应执行一个元素", (unsigned)i);
    }

    /* 第二批：槽位已回收，可以再投 */
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        push_request(&f, 0, MID_ASYNC, (uint16_t)(150u + i), 0xE000u + i, MRPC_MSG_REQUEST);
        pump(&f, 0, NULL);
    }
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        CHECK(mrpc_async_step() == 1, "第 %u 次 step 应执行一个元素", (unsigned)i);
    }

    int total = (int)MRPC_ASYNC_MAX_INFLIGHT * 2;
    CHECK(f.e[0].side.sent_count == total, "应回 %d 帧，得到 %d", total, f.e[0].side.sent_count);

    /* 每帧都能独立解析，且载荷与自己的 req_id 对应 */
    for (int i = 0; i < total; ++i) {
        frame_info info;
        CHECK(sent_frame(&f, 0, i, &info) == 1, "第 %d 帧应能解析", i);
        CHECK(info.type == (uint8_t)MRPC_MSG_RESPONSE, "第 %d 帧应是 RESPONSE，得到 %u", i,
              (unsigned)info.type);
        uint32_t expect = 0u;
        if (info.req_id >= 140u && info.req_id < 150u) {
            expect = 0xD000u + (info.req_id - 140u) + 1u;
        } else if (info.req_id >= 150u && info.req_id < 160u) {
            expect = 0xE000u + (info.req_id - 150u) + 1u;
        } else {
            CHECK(0, "第 %d 帧 req_id 越界：%u", i, (unsigned)info.req_id);
            continue;
        }
        CHECK(payload_u32(&info) == expect, "第 %d 帧载荷应与 req_id 匹配，得到 %u", i,
              (unsigned)payload_u32(&info));
    }
    pool_reset();
}

/* ------------------------------------------------------------ T19：槽位回收 */

/*
 * T19：端点在途槽位必须能被回收 —— 否则跑满 q 个请求后配额永久耗尽。
 */
static void test_t19_slot_recycle(void)
{
    printf("\n=== T19 在途槽位回收（配额不被永久吃掉） ===\n");

    fixture f;
    fixture_setup(&f, 1);
    pool_enter_manual();

    /* 连续跑 3 倍配额个请求，全部成功 */
    int total = (int)MRPC_ASYNC_MAX_INFLIGHT * 3;
    uint16_t rid = 200;
    for (int i = 0; i < total; ++i) {
        push_request(&f, 0, MID_ASYNC, rid++, 0xE000u, MRPC_MSG_REQUEST);
        pump(&f, 0, NULL);
        CHECK(mrpc_async_step() == 1, "第 %d 次 step 应执行一个元素", i);
    }
    CHECK(f.e[0].side.sent_count == total, "应回 %d 帧响应，得到 %d", total, f.e[0].side.sent_count);

    /* 槽位必须能被复用：再投一个仍要被接受 */
    push_request(&f, 0, MID_ASYNC, rid, 0xE000u, MRPC_MSG_REQUEST);
    pump(&f, 0, NULL);
    CHECK(f.e[0].side.sent_count == total, "新请求不该被背压，得到 %d", f.e[0].side.sent_count);
    CHECK(mrpc_async_queue_depth() == 1u, "新请求应已入队，得到 %u",
          (unsigned)mrpc_async_queue_depth());
    pool_reset();
}

/* ------------------------------------------------------------ 主流程 */

int main(void)
{
    printf("minirpc 异步 job 池回归测试（全局 MQ + 固定 worker 池）\n");
    printf("=====================================================\n");
    printf("MRPC_ENABLE_ASYNC=%d  M(workers)=%u  D(MQ)=%u  q(inflight/端点)=%u  "
           "tx_depth=%u\n",
           (int)MRPC_ENABLE_ASYNC, (unsigned)MRPC_ASYNC_WORKERS, (unsigned)MRPC_ASYNC_MQ_DEPTH,
           (unsigned)MRPC_ASYNC_MAX_INFLIGHT, (unsigned)MRPC_ASYNC_TX_DEPTH);
    printf("sizeof(mrpc_endpoint)=%u  sizeof(mrpc_endpoint_async)=%u  sizeof(mrpc_mq_item)=%u  "
           "sizeof(mrpc_flight_ent)=%u  offsetof(async)=%u\n",
           (unsigned)sizeof(mrpc_endpoint), (unsigned)sizeof(mrpc_endpoint_async),
           (unsigned)sizeof(mrpc_mq_item), (unsigned)sizeof(mrpc_flight_ent),
           (unsigned)offsetof(mrpc_endpoint, async));

    test_t1_equivalence();
    test_t2_async_normal();
    test_t3_non_async_method();
    test_t4_degrade_without_pool();
    test_t5_endpoint_quota();
    test_t6_global_queue_full();
    test_t7_endpoint_isolation();
    test_t8_timeout_error_frame();
    test_t9_timeout_from_enqueue();
    test_t10_no_double_reply();
    test_t11_req_id_unique();
    test_t12_req_id_pairing();
    test_t13_oneway_not_async();
    test_t14_impl_error_code();
    test_t15_forward_unchanged();
    test_t16_endpoint_close();
    test_t17_args_too_long();
    test_t18_frame_integrity();
    test_t19_slot_recycle();

    printf("\n=====================================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
