/*
 * minirpc - 并行调用异步化回归测试
 *
 * 覆盖设计契约（docs/并行调用异步化设计.md）§9.2 的 T1–T15 全部用例。
 *
 * 测试模型
 * ------------------------------------------------------------------
 * 全部用例在**单线程**下跑：
 *
 *     框架 poll → 手动 drain 假 OSAL → 再 poll
 *
 * **不创建真线程、不用 sleep、不依赖竞态检测**。
 * 异步路径的绝大多数逻辑（job 分配、状态机、回包时机、超时、背压）
 * 都能在无线程环境下被完整验证 —— 这正是 OSAL 选 vtable 注入的主要收益。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -DMRPC_ENABLE_ASYNC=1 -Iinclude \
 *       tests/test_async.c src/minirpc.c src/minirpc_async.c \
 *       src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       -o build/test_async
 */

#include "minirpc.h"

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
 * impl 调用记录：用来观察「哪个方法先被执行」「是否被并发投递」。
 */
#define IMPL_LOG_MAX 16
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
    uint8_t sent[8][MRPC_MAX_FRAME_SIZE];
    uint16_t sent_len[8];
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
    if (tl->sent_count < 8) {
        memcpy(tl->sent[tl->sent_count], frame, len);
        tl->sent_len[tl->sent_count] = len;
    }
    tl->sent_count++;
    return MRPC_OK;
}

static int test_recv_frame_view(mrpc_link *link, mrpc_frame_view *out)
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
    test_recv_frame_view,
    NULL
};

/* ------------------------------------------------------------ 假 OSAL */

/*
 * 假 OSAL（设计契约 §9.1）。
 *
 * post 把任务塞进一个 FIFO，测试代码手动 drain ——
 * 于是异步路径的测试是**单线程、确定性、可复现**的。
 */
typedef struct {
    void (*fns[16])(void *);
    void *args[16];
    int head, tail; /* FIFO */
    int post_count;
    int post_fail; /* 置 1 让 post 失败，测背压 */

    /* 扩展字段：逆序 drain（模拟多个 job 乱序完成） */
    int reverse;
    int drain_count;
} fake_osal;

static int fake_post(void *user, void (*fn)(void *), void *arg)
{
    fake_osal *fo = (fake_osal *)user;

    if (fo->post_fail) {
        return MRPC_ERR_NO_SPACE;
    }
    if (fo->tail - fo->head >= (int)(sizeof(fo->fns) / sizeof(fo->fns[0]))) {
        return MRPC_ERR_NO_SPACE;
    }
    fo->fns[fo->tail] = fn;
    fo->args[fo->tail] = arg;
    fo->tail++;
    fo->post_count++;
    return MRPC_OK;
}

static void fake_lock(void *user)
{
    (void)user;
}

static void fake_unlock(void *user)
{
    (void)user;
}

static const mrpc_osal_ops FAKE_OSAL = {
    fake_post,
    fake_lock,
    fake_unlock
};

/* 手动 drain：按 FIFO（或逆序）把排队的任务跑掉，返回执行了几个 */
static int fake_osal_drain(fake_osal *fo)
{
    int n = 0;

    if (fo->reverse) {
        while (fo->tail > fo->head) {
            fo->tail--;
            fo->fns[fo->tail](fo->args[fo->tail]);
            n++;
        }
    } else {
        while (fo->head < fo->tail) {
            fo->fns[fo->head](fo->args[fo->head]);
            fo->head++;
            n++;
        }
    }
    fo->drain_count += n;
    return n;
}

/* ------------------------------------------------------------ 测试脚手架 */

typedef struct {
    mrpc_endpoint server;
    mrpc_link server_link;
    test_link_t server_side;
    pipe_t client_to_server;
    pipe_t server_to_client;
    fake_osal fo;
} fixture;

static void fixture_setup(fixture *f, int inject_osal)
{
    memset(f, 0, sizeof(*f));

    f->server_side.tx = &f->server_to_client;
    f->server_side.rx = &f->client_to_server;
    f->server_link.user = &f->server_side;

    mrpc_endpoint_init(&f->server, "server", &f->server_link, &TEST_OPS);

    if (inject_osal) {
        mrpc_endpoint_set_osal(&f->server, &FAKE_OSAL);
        mrpc_endpoint_set_osal_user(&f->server, &f->fo);
    }
}

/* 造一个请求帧塞进服务端的收件箱 */
static void push_request(fixture *f, uint16_t method_id, uint16_t req_id, uint32_t value,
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
    pipe_push(&f->client_to_server, frame, n);
}

/* 解析服务端发出的第 idx 帧 */
typedef struct {
    uint16_t method_id;
    uint16_t req_id;
    uint8_t type;
    uint8_t flags;
    uint16_t payload_len;
    uint8_t payload[MRPC_MAX_FRAME_SIZE];
} frame_info;

static int sent_frame(const fixture *f, int idx, frame_info *out)
{
    if (idx < 0 || idx >= f->server_side.sent_count || idx >= 8) {
        return 0;
    }
    const uint8_t *frame = f->server_side.sent[idx];
    uint16_t frame_len = f->server_side.sent_len[idx];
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

/* 统计 job 池里各状态的槽位数 */
static void job_pool_stats(const fixture *f, int *free_cnt, int *busy_cnt, uint8_t *first_state)
{
    int fc = 0;
    int bc = 0;
    uint8_t st = MRPC_ASYNC_FREE;

    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        if (f->server.jobs[i].state == MRPC_ASYNC_FREE) {
            fc++;
        } else {
            bc++;
            if (st == MRPC_ASYNC_FREE) {
                st = f->server.jobs[i].state;
            }
        }
    }
    if (free_cnt != NULL) {
        *free_cnt = fc;
    }
    if (busy_cnt != NULL) {
        *busy_cnt = bc;
    }
    if (first_state != NULL) {
        *first_state = st;
    }
}

/* ------------------------------------------------------------ T1：同步 / 异步等价 */

/*
 * T1：同一输入字节流序列，同步版与异步版产生的**响应帧序列逐字节相同**。
 */
static void test_t1_equivalence(void)
{
    printf("\n=== T1 同步 / 异步响应帧逐字节相同 ===\n");

    /* 同步版：端点不注入 OSAL → async 方法同步执行 */
    fixture s;
    fixture_setup(&s, 0);
    impl_log_reset();
    push_request(&s, MID_ASYNC, 7u, 0x11223344u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&s.server, NULL);
    CHECK(s.server_side.sent_count == 1, "同步版应回一帧，得到 %d", s.server_side.sent_count);
    CHECK(s.fo.post_count == 0, "同步版不该投递任务，得到 %d", s.fo.post_count);
    CHECK(g_impl_log_count == 1, "同步版 impl 应被调用一次，得到 %d", g_impl_log_count);

    /* 异步版：端点注入 OSAL → async 方法异步执行 */
    fixture a;
    fixture_setup(&a, 1);
    impl_log_reset();
    push_request(&a, MID_ASYNC, 7u, 0x11223344u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&a.server, NULL);
    CHECK(a.server_side.sent_count == 0, "异步版本轮**不应**回帧，得到 %d", a.server_side.sent_count);
    CHECK(a.fo.post_count == 1, "异步版应投递一次任务，得到 %d", a.fo.post_count);
    CHECK(g_impl_log_count == 0, "异步版本轮 impl 不该被执行，得到 %d", g_impl_log_count);

    CHECK(fake_osal_drain(&a.fo) == 1, "drain 应执行一个任务");
    CHECK(g_impl_log_count == 1, "drain 后 impl 应被调用一次，得到 %d", g_impl_log_count);

    mrpc_endpoint_poll(&a.server, NULL);
    CHECK(a.server_side.sent_count == 1, "异步版应回一帧，得到 %d", a.server_side.sent_count);

    /* 逐字节比较两个版本的响应帧 */
    CHECK(s.server_side.sent_len[0] == a.server_side.sent_len[0],
          "响应帧长度应相同：%u vs %u", (unsigned)s.server_side.sent_len[0],
          (unsigned)a.server_side.sent_len[0]);
    if (s.server_side.sent_len[0] == a.server_side.sent_len[0] && s.server_side.sent_count == 1 &&
        a.server_side.sent_count == 1) {
        CHECK(memcmp(s.server_side.sent[0], a.server_side.sent[0], s.server_side.sent_len[0]) == 0,
              "同步版与异步版的响应帧应逐字节相同");
    }
}

/* ------------------------------------------------------------ T2：异步正常路径 */

static void test_t2_async_normal(void)
{
    printf("\n=== T2 异步正常路径 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    impl_log_reset();

    push_request(&f, MID_ASYNC, 11u, 0x01020304u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.fo.post_count == 1, "async 方法应被投递，得到 %d", f.fo.post_count);
    CHECK(f.server_side.sent_count == 0, "投递当轮不应回帧，得到 %d", f.server_side.sent_count);
    CHECK(mrpc_endpoint_is_tracked(&f.server, 11u) == 1, "job 期间 req_id 应登记在 pending 表");
    {
        int busy = 0;
        job_pool_stats(&f, NULL, &busy, NULL);
        CHECK(busy == 1, "job 池应占用一个槽位，得到 %d", busy);
    }

    CHECK(fake_osal_drain(&f.fo) == 1, "drain 应执行一个任务");
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.server_side.sent_count == 1, "应回一帧响应，得到 %d", f.server_side.sent_count);

    frame_info info;
    CHECK(sent_frame(&f, 0, &info) == 1, "应能解析响应帧");
    CHECK(info.method_id == MID_ASYNC, "响应 method_id 应为 %u，得到 %u", (unsigned)MID_ASYNC,
          (unsigned)info.method_id);
    CHECK(info.req_id == 11u, "响应 req_id 应原样回传，得到 %u", (unsigned)info.req_id);
    CHECK(info.type == (uint8_t)MRPC_MSG_RESPONSE, "响应类型应为 RESPONSE，得到 %u",
          (unsigned)info.type);
    CHECK(payload_u32(&info) == 0x01020305u, "响应载荷应为 value+1，得到 %u",
          (unsigned)payload_u32(&info));

    /* 回包后必须 untrack（否则 pending 槽位泄漏） */
    CHECK(mrpc_endpoint_is_tracked(&f.server, 11u) == 0, "回包后 req_id 应从 pending 表注销");
    {
        int busy = 0;
        job_pool_stats(&f, NULL, &busy, NULL);
        CHECK(busy == 0, "回包后槽位应释放，得到 %d", busy);
    }
}

/* ------------------------------------------------------------ T3：非 async 方法不受影响 */

static void test_t3_non_async_method(void)
{
    printf("\n=== T3 非 async 方法仍走同步路径 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    impl_log_reset();

    push_request(&f, MID_SYNC, 3u, 0x11223344u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.fo.post_count == 0, "未标记方法不该被投递，得到 %d", f.fo.post_count);
    CHECK(f.server_side.sent_count == 1, "未标记方法应同轮回帧，得到 %d", f.server_side.sent_count);
    CHECK(g_impl_log_count == 1, "impl 应在 poll 内同步执行，得到 %d", g_impl_log_count);

    frame_info info;
    CHECK(sent_frame(&f, 0, &info) == 1, "应能解析响应帧");
    CHECK(info.req_id == 3u, "req_id 应一致，得到 %u", (unsigned)info.req_id);
    CHECK(payload_u32(&info) == 0x11223345u, "载荷应为 value+1，得到 %u",
          (unsigned)payload_u32(&info));
}

/* ------------------------------------------------------------ T4：降级路径（无 OSAL） */

static void test_t4_degrade_without_osal(void)
{
    printf("\n=== T4 未注入 OSAL 时 async 方法同步执行 ===\n");

    fixture f;
    fixture_setup(&f, 0); /* 不注入 OSAL */
    impl_log_reset();

    push_request(&f, MID_ASYNC, 5u, 0x0A0B0C0Du, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.server_side.sent_count == 1, "降级路径应同轮回帧，得到 %d", f.server_side.sent_count);
    CHECK(g_impl_log_count == 1, "降级路径 impl 应同步执行，得到 %d", g_impl_log_count);

    frame_info info;
    CHECK(sent_frame(&f, 0, &info) == 1, "应能解析响应帧");
    CHECK(info.req_id == 5u, "req_id 应一致");
    CHECK(payload_u32(&info) == 0x0A0B0C0Eu, "载荷应为 value+1，得到 %u",
          (unsigned)payload_u32(&info));

    /* 降级路径的响应必须与异步路径逐字节相同（T1 已对比，这里再确认形状） */
    fixture a;
    fixture_setup(&a, 1);
    push_request(&a, MID_ASYNC, 5u, 0x0A0B0C0Du, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&a.server, NULL);
    fake_osal_drain(&a.fo);
    mrpc_endpoint_poll(&a.server, NULL);
    frame_info info2;
    CHECK(sent_frame(&a, 0, &info2) == 1, "异步版应能解析响应帧");
    CHECK(info2.payload_len == info.payload_len, "两侧载荷长度应相同");
    if (info.payload_len == info2.payload_len) {
        CHECK(memcmp(info.payload, info2.payload, info.payload_len) == 0,
              "降级路径与异步路径的载荷应逐字节相同");
    }
}

/* ------------------------------------------------------------ T5：job 池满背压 */

static void test_t5_pool_full(void)
{
    printf("\n=== T5 job 池满 → NO_SPACE 背压 ===\n");

    fixture f;
    fixture_setup(&f, 1);

    /* 填满 job 池（一个都不 drain） */
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        push_request(&f, MID_ASYNC, (uint16_t)(100u + i), 0x1000u + i, MRPC_MSG_REQUEST);
        mrpc_endpoint_poll(&f.server, NULL);
    }
    CHECK(f.fo.post_count == (int)MRPC_MAX_ASYNC_JOBS, "应投递满池任务，得到 %d", f.fo.post_count);
    CHECK(f.server_side.sent_count == 0, "池满前不应有回帧，得到 %d", f.server_side.sent_count);

    /* 再来一个 → 必须回 NO_SPACE，不静默丢弃 */
    push_request(&f, MID_ASYNC, 200u, 0x2000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.server_side.sent_count == 1, "池满应回一帧错误，得到 %d", f.server_side.sent_count);
    frame_info info;
    CHECK(sent_frame(&f, 0, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_NO_SPACE, "错误码应为 NO_SPACE，得到 %d",
          error_code_of(&info));
    CHECK(info.req_id == 200u, "错误帧的 req_id 应一致，得到 %u", (unsigned)info.req_id);

    /* 背压不应占用新槽位 */
    int busy = 0;
    job_pool_stats(&f, NULL, &busy, NULL);
    CHECK(busy == (int)MRPC_MAX_ASYNC_JOBS, "槽位数应仍是池容量，得到 %d", busy);
}

/* ------------------------------------------------------------ T6：post 失败背压 */

static void test_t6_post_failure(void)
{
    printf("\n=== T6 OSAL post 失败 → NO_SPACE 且槽位 / req_id 正确回收 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    f.fo.post_fail = 1;

    push_request(&f, MID_ASYNC, 31u, 0x3000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.server_side.sent_count == 1, "post 失败应回一帧错误，得到 %d", f.server_side.sent_count);
    frame_info info;
    CHECK(sent_frame(&f, 0, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_NO_SPACE, "错误码应为 NO_SPACE，得到 %d",
          error_code_of(&info));
    CHECK(f.fo.post_count == 0, "失败的投递不算成功投递，得到 %d", f.fo.post_count);

    /* 槽位必须回收 */
    int free_cnt = 0;
    job_pool_stats(&f, &free_cnt, NULL, NULL);
    CHECK(free_cnt == (int)MRPC_MAX_ASYNC_JOBS, "槽位应全部回收，空闲 %d", free_cnt);

    /* req_id 必须回收（不能留在 pending 表里） */
    CHECK(mrpc_endpoint_is_tracked(&f.server, 31u) == 0, "失败后 req_id 不应留在 pending 表");

    /* 恢复正常后，同一个槽位应能再次使用 */
    f.fo.post_fail = 0;
    push_request(&f, MID_ASYNC, 32u, 0x3001u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.fo.post_count == 1, "恢复后应能投递，得到 %d", f.fo.post_count);
    CHECK(f.server_side.sent_count == 1, "恢复后本轮不应回帧，得到 %d", f.server_side.sent_count);
}

/* ------------------------------------------------------------ T7 / T8 / T9：超时 */

/*
 * T7：超过 deadline 回 MRPC_ERR_TIMEOUT（不是静默不回）。
 */
static void test_t7_timeout_error_frame(void)
{
    printf("\n=== T7 超时回 MRPC_ERR_TIMEOUT 错误帧 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    mrpc_endpoint_set_async_timeout(&f.server, 100u);

    push_request(&f, MID_ASYNC, 41u, 0x4000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.fo.post_count == 1, "应已投递，得到 %d", f.fo.post_count);
    CHECK(f.server_side.sent_count == 0, "未超时前不应回帧，得到 %d", f.server_side.sent_count);

    /* 时钟推进过截止时刻（worker 仍未执行） */
    mrpc_endpoint_set_time(&f.server, 1000u);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.server_side.sent_count == 1, "超时必须回一帧错误，得到 %d", f.server_side.sent_count);
    frame_info info;
    CHECK(sent_frame(&f, 0, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_TIMEOUT, "错误码应为 TIMEOUT，得到 %d",
          error_code_of(&info));
    CHECK(info.req_id == 41u, "错误帧的 req_id 应一致，得到 %u", (unsigned)info.req_id);
    CHECK(info.method_id == MID_ASYNC, "错误帧的 method_id 应一致，得到 %u",
          (unsigned)info.method_id);

    /* 超时后必须 untrack（req_id 释放） */
    CHECK(mrpc_endpoint_is_tracked(&f.server, 41u) == 0, "超时后 req_id 应从 pending 表注销");

    /* 槽位状态应为 TIMEOUT（不是 FREE） */
    uint8_t st = MRPC_ASYNC_FREE;
    job_pool_stats(&f, NULL, NULL, &st);
    CHECK(st == MRPC_ASYNC_TIMEOUT, "超时后槽位状态应为 TIMEOUT，得到 %u", (unsigned)st);
}

/*
 * T8：超时后 worker 未结束前，槽位**不能**被复用（防内存踩踏）。
 */
static void test_t8_slot_not_reused(void)
{
    printf("\n=== T8 超时后槽位不提前释放 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    mrpc_endpoint_set_async_timeout(&f.server, 100u);

    /* 先把 job 池填满（一个都不 drain） */
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        push_request(&f, MID_ASYNC, (uint16_t)(50u + i), 0x5000u + i, MRPC_MSG_REQUEST);
        mrpc_endpoint_poll(&f.server, NULL);
    }
    CHECK(f.fo.post_count == (int)MRPC_MAX_ASYNC_JOBS, "应投递满池任务，得到 %d", f.fo.post_count);

    /* 全部判超时（worker 都还没跑） */
    mrpc_endpoint_set_time(&f.server, 1000u);
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.server_side.sent_count == (int)MRPC_MAX_ASYNC_JOBS, "每个超时的 job 都应回一帧错误，得到 %d",
          f.server_side.sent_count);

    for (int i = 0; i < (int)MRPC_MAX_ASYNC_JOBS; ++i) {
        frame_info info;
        CHECK(sent_frame(&f, i, &info) == 1, "应能解析第 %d 帧", i);
        CHECK(error_code_of(&info) == MRPC_ERR_TIMEOUT, "第 %d 帧错误码应为 TIMEOUT，得到 %d", i,
              error_code_of(&info));
    }

    /* 槽位仍被占用 → 新请求必须背压 NO_SPACE */
    push_request(&f, MID_ASYNC, 59u, 0x5009u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.server_side.sent_count == (int)MRPC_MAX_ASYNC_JOBS + 1, "池满应再回一帧错误，得到 %d",
          f.server_side.sent_count);

    frame_info info;
    CHECK(sent_frame(&f, (int)MRPC_MAX_ASYNC_JOBS, &info) == 1, "应能解析最后一帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_NO_SPACE, "错误码应为 NO_SPACE，得到 %d",
          error_code_of(&info));

    /* 槽位确实还被占着（超时 ≠ 槽位可用） */
    int busy = 0;
    job_pool_stats(&f, NULL, &busy, NULL);
    CHECK(busy == (int)MRPC_MAX_ASYNC_JOBS, "超时的槽位仍应被占用，得到 %d", busy);

    /* 超时的槽位状态是 TIMEOUT，且 worker 还没收尾（worker_done == 0） */
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        CHECK(f.server.jobs[i].state == MRPC_ASYNC_TIMEOUT, "槽位 %u 状态应为 TIMEOUT，得到 %u",
              (unsigned)i, (unsigned)f.server.jobs[i].state);
        CHECK(f.server.jobs[i].worker_done == 0u, "槽位 %u 的 worker 还没收尾", (unsigned)i);
    }
}

/*
 * T9：worker 最终结束后槽位释放，且**不重复回包**。
 */
static void test_t9_release_after_worker_done(void)
{
    printf("\n=== T9 超时后 worker 收尾 → 释放槽位且不重复回包 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    mrpc_endpoint_set_async_timeout(&f.server, 100u);

    /* 填满 job 池 */
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        push_request(&f, MID_ASYNC, (uint16_t)(60u + i), 0x6000u + i, MRPC_MSG_REQUEST);
        mrpc_endpoint_poll(&f.server, NULL);
    }

    /* 全部判超时 */
    mrpc_endpoint_set_time(&f.server, 1000u);
    mrpc_endpoint_poll(&f.server, NULL);
    int frames_after_timeout = f.server_side.sent_count;
    CHECK(frames_after_timeout == (int)MRPC_MAX_ASYNC_JOBS, "超时各回一帧，得到 %d",
          frames_after_timeout);

    /* worker 收尾 */
    CHECK(fake_osal_drain(&f.fo) == (int)MRPC_MAX_ASYNC_JOBS, "drain 应执行全部任务");

    /* 这一轮：槽位释放，但**不再回包**（超时已回过） */
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.server_side.sent_count == frames_after_timeout, "worker 收尾后不应重复回包，得到 %d",
          f.server_side.sent_count);

    int free_cnt = 0;
    job_pool_stats(&f, &free_cnt, NULL, NULL);
    CHECK(free_cnt == (int)MRPC_MAX_ASYNC_JOBS, "worker 收尾后槽位应释放，空闲 %d", free_cnt);

    /* 槽位可用了：新请求应被接受 */
    push_request(&f, MID_ASYNC, 69u, 0x6009u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.fo.post_count == (int)MRPC_MAX_ASYNC_JOBS + 1, "新请求应被投递，得到 %d", f.fo.post_count);
    CHECK(f.server_side.sent_count == frames_after_timeout, "新请求当轮不应回帧，得到 %d",
          f.server_side.sent_count);
}

/* ------------------------------------------------------------ T10：req_id 唯一 */

static void test_t10_req_id_unique(void)
{
    printf("\n=== T10 异步 job 期间 req_id 不撞号 ===\n");

    fixture f;
    fixture_setup(&f, 1);

    push_request(&f, MID_ASYNC, 71u, 0x7000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);

    /* job 的 req_id 已登记在 pending 表 → 分配器必须避开它 */
    CHECK(mrpc_endpoint_is_tracked(&f.server, 71u) == 1, "job 的 req_id 应在 pending 表里");

    /* 把分配游标拨到该 req_id 上：分配器必须跳过它 */
    f.server.next_req_id = 71u;
    uint16_t rid = mrpc_endpoint_alloc_req_id(&f.server);
    CHECK(rid != 0u, "应能分配出 req_id");
    CHECK(rid != 71u, "分配器必须避开在途异步 job 的 req_id 71，得到 %u", (unsigned)rid);

    /* 再拨一次，仍不能撞号 */
    f.server.next_req_id = 71u;
    rid = mrpc_endpoint_alloc_req_id(&f.server);
    CHECK(rid != 71u, "分配器必须持续避开 req_id 71，得到 %u", (unsigned)rid);
}

/* ------------------------------------------------------------ T11：响应可乱序 */

static void test_t11_out_of_order(void)
{
    printf("\n=== T11 多个 job 乱序完成，响应仍按 req_id 正确配对 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    impl_log_reset();

    push_request(&f, MID_ASYNC, 81u, 0x11110000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);
    push_request(&f, MID_ASYNC, 82u, 0x22220000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.fo.post_count == 2, "应投递两个任务，得到 %d", f.fo.post_count);

    /* 逆序 drain：第二个 job 先完成 */
    f.fo.reverse = 1;
    CHECK(fake_osal_drain(&f.fo) == 2, "drain 应执行两个任务");
    CHECK(g_impl_log_count == 2, "两个 impl 都应执行，得到 %d", g_impl_log_count);

    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.server_side.sent_count == 2, "应回两帧响应，得到 %d", f.server_side.sent_count);

    /* 每个 req_id 的响应内容必须与自己的请求对应（与完成顺序无关） */
    frame_info info0;
    frame_info info1;
    CHECK(sent_frame(&f, 0, &info0) == 1, "应能解析第 0 帧");
    CHECK(sent_frame(&f, 1, &info1) == 1, "应能解析第 1 帧");

    uint32_t expected0 = (info0.req_id == 81u) ? 0x11110001u : 0x22220001u;
    uint32_t expected1 = (info1.req_id == 81u) ? 0x11110001u : 0x22220001u;
    CHECK((info0.req_id == 81u || info0.req_id == 82u), "第 0 帧的 req_id 应属于两个 job 之一，得到 %u",
          (unsigned)info0.req_id);
    CHECK((info1.req_id == 81u || info1.req_id == 82u), "第 1 帧的 req_id 应属于两个 job 之一，得到 %u",
          (unsigned)info1.req_id);
    CHECK(info0.req_id != info1.req_id, "两个响应的 req_id 不应相同");
    CHECK(payload_u32(&info0) == expected0, "第 0 帧载荷应与 req_id 匹配，得到 %u",
          (unsigned)payload_u32(&info0));
    CHECK(payload_u32(&info1) == expected1, "第 1 帧载荷应与 req_id 匹配，得到 %u",
          (unsigned)payload_u32(&info1));
}

/* ------------------------------------------------------------ T12：ONEWAY 不异步 */

static void test_t12_oneway_not_async(void)
{
    printf("\n=== T12 ONEWAY 请求不参与异步化 ===\n");

    fixture f;
    fixture_setup(&f, 1);
    impl_log_reset();

    push_request(&f, MID_ONEWAY, 91u, 0x9000u, MRPC_MSG_ONEWAY);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.fo.post_count == 0, "ONEWAY 不该被投递，得到 %d", f.fo.post_count);
    CHECK(g_impl_log_count == 1, "ONEWAY 的 impl 应同步执行，得到 %d", g_impl_log_count);
    CHECK(f.server_side.sent_count == 0, "ONEWAY 不回响应，得到 %d", f.server_side.sent_count);
}

/* ------------------------------------------------------------ T13：impl 错误码透传 */

static void test_t13_impl_error_code(void)
{
    printf("\n=== T13 impl 错误码原样透传 ===\n");

    fixture f;
    fixture_setup(&f, 1);

    push_request(&f, MID_AFAIL, 101u, 0xA000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, NULL);
    CHECK(f.fo.post_count == 1, "应已投递，得到 %d", f.fo.post_count);

    fake_osal_drain(&f.fo);
    mrpc_endpoint_poll(&f.server, NULL);

    CHECK(f.server_side.sent_count == 1, "应回一帧错误，得到 %d", f.server_side.sent_count);
    frame_info info;
    CHECK(sent_frame(&f, 0, &info) == 1, "应能解析错误帧");
    CHECK(info.type == (uint8_t)MRPC_MSG_ERROR, "应是 ERROR 帧，得到 %u", (unsigned)info.type);
    CHECK(error_code_of(&info) == MRPC_ERR_IMPL, "错误码应为 IMPL(-6)，得到 %d",
          error_code_of(&info));
    CHECK(info.req_id == 101u, "错误帧的 req_id 应一致，得到 %u", (unsigned)info.req_id);

    /* 错误响应后槽位同样要释放 */
    int free_cnt = 0;
    job_pool_stats(&f, &free_cnt, NULL, NULL);
    CHECK(free_cnt == (int)MRPC_MAX_ASYNC_JOBS, "错误响应后槽位应释放，空闲 %d", free_cnt);
}

/* ------------------------------------------------------------ T14：转发路径不变 */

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

static void test_t14_forward_unchanged(void)
{
    printf("\n=== T14 命中转发的请求不走异步路径 ===\n");

    fixture f;
    fixture_setup(&f, 1);

    /* 转发目标端点 */
    mrpc_endpoint target;
    mrpc_link target_link;
    test_link_t target_side;
    pipe_t target_rx;
    pipe_t target_tx;
    memset(&target_side, 0, sizeof(target_side));
    memset(&target_rx, 0, sizeof(target_rx));
    memset(&target_tx, 0, sizeof(target_tx));
    target_side.rx = &target_rx;
    target_side.tx = &target_tx;
    target_link.user = &target_side;
    mrpc_endpoint_init(&target, "target", &target_link, &TEST_OPS);

    g_fwd_target = &target;
    f.server.route = route_to_target;

    mrpc_forward_table fwd;
    mrpc_forward_init(&fwd);

    impl_log_reset();
    push_request(&f, MID_FWD, 111u, 0xB000u, MRPC_MSG_REQUEST);
    mrpc_endpoint_poll(&f.server, &fwd);

    /* 转发路径与异步无关：不应投递任务，也不应本地执行 */
    CHECK(f.fo.post_count == 0, "转发请求不该被投递，得到 %d", f.fo.post_count);
    CHECK(g_impl_log_count == 0, "转发请求不该本地执行，得到 %d", g_impl_log_count);
    CHECK(f.server_side.sent_count == 0, "转发请求不该就地回帧，得到 %d", f.server_side.sent_count);

    /* 目标端点应收到转发的请求帧（转发帧写进目标端点的发送管道） */
    mrpc_frame_view view;
    memset(&view, 0, sizeof(view));
    CHECK(pipe_pop_frame(&target_tx, &view) == 1, "目标端点应收到转发帧");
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
}

/* ------------------------------------------------------------ 主流程 */

int main(void)
{
    printf("minirpc 并行调用异步化回归测试（设计契约 §9.2 T1–T15）\n");
    printf("=====================================================\n");
    printf("MRPC_ENABLE_ASYNC=%d  MRPC_MAX_ASYNC_JOBS=%u  sizeof(mrpc_endpoint)=%u  "
           "sizeof(mrpc_async_job)=%u\n",
           (int)MRPC_ENABLE_ASYNC, (unsigned)MRPC_MAX_ASYNC_JOBS,
           (unsigned)sizeof(mrpc_endpoint), (unsigned)sizeof(mrpc_async_job));

    test_t1_equivalence();
    test_t2_async_normal();
    test_t3_non_async_method();
    test_t4_degrade_without_osal();
    test_t5_pool_full();
    test_t6_post_failure();
    test_t7_timeout_error_frame();
    test_t8_slot_not_reused();
    test_t9_release_after_worker_done();
    test_t10_req_id_unique();
    test_t11_out_of_order();
    test_t12_oneway_not_async();
    test_t13_impl_error_code();
    test_t14_forward_unchanged();

    printf("\n=====================================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
