/*
 * minirpc - 端点语义差分测试 harness（C 侧）
 *
 * 用途：把「同一组端点场景」分别跑在 C 侧与 Python 侧，
 * 打印出规范化的��件序列，供 Python 侧逐条比对。
 *
 * 与 tests/frame_diff_harness.c 同源（形态沿用 P0 沉淀的做法）：
 * 只比「最终结果」是不够的 —— 缓冲态、回收时机、req_id 配对过程都会分叉。
 * 因此这里比的是**逐条事件**：
 *   rx / tx —— 链路上收发的每一帧（方法号、req_id、类型、编码标志、载荷字节）
 *   cb      —— 客户端完成回调（状态码、载荷、解码后的值）
 *
 * 输入/输出协议
 *   无参数运行：跑完全部场景，事件序列打到 stdout
 *   server 模式：stdin 收帧 → 分发 → stdout 写响应（供 A3：Python 客户端调 C 服务端）
 *   client 模式：stdin 收命令 → stdout 发请求帧 → stderr 打结果（供 A2：C 客户端调 Python 服务端）
 *
 * 场景清单（两侧必须完全一致，见 tests/test_endpoint_diff.py）：
 *   basic / unknown_method / decode_fail / impl_fail / req_mismatch / timeout
 */

#include "minirpc.h"
#include "minirpc_async.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ 方法号 */

#define MID_ECHO 1u
#define MID_WIDE 2u
#define MID_DECODE_FAIL 3u
#define MID_IMPL_FAIL 4u
#define MID_ASYNC 5u
#define MID_UNKNOWN 99u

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

/* 解码必失败的回调 → 服务端回 MRPC_ERR_DECODE(-2) */
static int fail_decode(const uint8_t *buf, uint16_t len, void *args)
{
    (void)buf;
    (void)len;
    (void)args;
    return -1;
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

static int echo_impl(const void *args, void *result)
{
    const test_msg *a = (const test_msg *)args;
    test_msg *r = (test_msg *)result;
    r->value = a->value + 1u;
    r->echo = 0u;
    return MRPC_OK;
}

static int fail_impl(const void *args, void *result)
{
    (void)args;
    (void)result;
    return MRPC_ERR_IMPL; /* -6 */
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_ECHO, "T", "echo",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl, 0u
    },
    {
        MID_WIDE, "T", "wide",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 1u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl, 0u
    },
    {
        MID_DECODE_FAIL, "T", "decodefail",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        fail_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl, 0u
    },
    {
        MID_IMPL_FAIL, "T", "implfail",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        fail_impl, 0u
    },
    {
        /*
         * 允许异步执行的方法（async_capable = 1）：
         * 启用 MRPC_ENABLE_ASYNC 且端点注入了 OSAL 时走异步路径，
         * 否则同步执行 —— 两种路径的响应帧必须逐字节相同（设计契约 决策三）。
         */
        MID_ASYNC, "T", "async",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl, 1u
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

/* ------------------------------------------------------------ 注入式客户端 codec */

static uint16_t cc_args_size(uint16_t method_id)
{
    if (method_id == MID_UNKNOWN) {
        /* 未知方法：返回 0，且不得越界写（设计契约 §2.1） */
        return 0u;
    }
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
    return (method_id == MID_WIDE) ? 1u : 0u;
}

static const mrpc_client_codec CLIENT_CODEC = {
    cc_args_size,
    cc_encode_args,
    cc_decode_ret,
    cc_ret_size,
    cc_layout_capable
};

/* ------------------------------------------------------------ 事件日志 */

static void print_hex(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        printf("%02x", data[i]);
    }
}

/*
 * 打印一帧的事件行。
 *
 * 字段与 Python 侧必须逐字节一致：
 *   rx|tx method=<m> req=<r> type=<t> flags=<f> payload=<hex>
 */
static void log_frame(const char *kind, const uint8_t *frame, uint16_t frame_len)
{
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;
    uint8_t flags = 0;

    if (!mrpc_frame_parse_header_ex(frame, &type, &method_id, &req_id, &payload_len, &flags)) {
        printf("%s bad-frame len=%u\n", kind, (unsigned)frame_len);
        return;
    }
    printf("%s method=%u req=%u type=%u flags=%u payload=", kind, (unsigned)method_id,
           (unsigned)req_id, (unsigned)(type & MRPC_FRAME_TYPE_MASK), (unsigned)flags);
    if (payload_len > 0u && frame_len >= (uint16_t)(MRPC_FRAME_HEADER_SIZE + payload_len)) {
        print_hex(frame + MRPC_FRAME_HEADER_SIZE, payload_len);
    }
    printf("\n");
}

/* 客户端完成回调：打印 cb 事件行 */
static void harness_cb(const mrpc_call_result *r)
{
    char decoded[32];

    if (r->status == MRPC_OK && r->payload != NULL) {
        test_msg m;
        if (mrpc_client_decode_ret(r->ep, r->method_id, r->payload, r->payload_len, &m,
                                    (uint16_t)sizeof(m)) == MRPC_OK) {
            snprintf(decoded, sizeof(decoded), "%u", (unsigned)m.value);
        } else {
            snprintf(decoded, sizeof(decoded), "-");
        }
    } else {
        snprintf(decoded, sizeof(decoded), "-");
    }

    printf("cb method=%u req=%u status=%d payload=", (unsigned)r->method_id, (unsigned)r->req_id,
           r->status);
    if (r->status == MRPC_OK && r->payload != NULL) {
        print_hex(r->payload, r->payload_len);
    }
    printf(" decoded=%s\n", decoded);
}

/* ------------------------------------------------------------ 内存链路（一对管道） */

typedef struct {
    uint8_t buf[16384];
    size_t len;
    size_t pos;
} pipe_t;

typedef struct {
    pipe_t *tx;
    pipe_t *rx;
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
    for (;;) {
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
            continue;
        }
        size_t total = (size_t)MRPC_FRAME_HEADER_SIZE + payload_len;
        if (avail < total) {
            return 0;
        }
        out->frame = frame;
        out->frame_len = (uint16_t)total;
        out->payload = frame + MRPC_FRAME_HEADER_SIZE;
        out->payload_len = payload_len;
        p->pos += total;
        return 1;
    }
}

static int harness_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    test_link_t *tl = (test_link_t *)link->user;
    log_frame("tx", frame, len);
    pipe_push(tl->tx, frame, len);
    return MRPC_OK;
}

/*
 * 链路取帧（**不是** vtable 成员）。
 *
 * poll 被删掉后收帧责任回到移植方/测试：
 * 链路自己把帧准备好，测试显式取出来交给 mrpc_endpoint_on_frame()。
 */
static int harness_take_frame(mrpc_link *link, mrpc_frame_view *out)
{
    test_link_t *tl = (test_link_t *)link->user;
    memset(out, 0, sizeof(*out));
    if (!pipe_pop_frame(tl->rx, out)) {
        return MRPC_ERR_TIMEOUT;
    }
    log_frame("rx", out->frame, out->frame_len);
    return MRPC_OK;
}

static const mrpc_link_ops HARNESS_OPS = {
    harness_send_frame,
    NULL, /* on_view_consumed：内存链路无槽位归还 */
    NULL  /* flush_tx：无内部待发缓冲 */
};

/* ------------------------------------------------------------ 手动模式 OSAL */

/*
 * OSAL v2（设计契约 §6-4）：全局 MQ + 固定 worker 池。
 *
 * 这里用**手动模式**：spawn_workers == NULL → 框架只往全局队列里塞元素，
 * 由本文件用 mrpc_async_step() 逐个取出执行。
 * 于是异步路径的测试是**单线程、确定性**的：不需要真线程、不需要 sleep。
 *
 * 注意：全局池是**单例**，因此 OSAL 的 user 上下文必须是**静态**的
 * ——不能指向某个用例的栈对象（用例返回后就是悬垂指针）。
 */
typedef struct {
    int post_count; /* 入队次数（= 旧实现的 post_count） */
    int wait_count;
} fake_osal;

static fake_osal g_fake_osal;

static void fake_lock(void *user)
{
    (void)user;
}

static void fake_unlock(void *user)
{
    (void)user;
}

static int fake_notify_post(void *user)
{
    fake_osal *fo = (fake_osal *)user;
    fo->post_count++;
    return MRPC_OK;
}

static int fake_notify_wait(void *user, uint32_t timeout_ms)
{
    fake_osal *fo = (fake_osal *)user;
    (void)timeout_ms;
    fo->wait_count++;
    return MRPC_ERR_TIMEOUT;
}

static const mrpc_osal_ops FAKE_OSAL = {
    fake_lock,
    fake_unlock,
    NULL, /* spawn_workers == NULL → 手动模式 */
    fake_notify_post,
    fake_notify_wait
};

/*
 * 排空全局队列：逐个取件执行（等价于旧实现的 fake_osal_drain）。
 */
static int fake_osal_drain(fake_osal *fo)
{
    int n = 0;

    while (mrpc_async_step()) {
        n++;
    }
    (void)fo;
    return n;
}

/* ------------------------------------------------------------ 场景脚手架 */

typedef struct {
    mrpc_endpoint client;
    mrpc_endpoint server;
    mrpc_link client_link;
    mrpc_link server_link;
    test_link_t client_side;
    test_link_t server_side;
    pipe_t client_to_server;
    pipe_t server_to_client;
} fixture;

static void fixture_setup(fixture *f)
{
    memset(f, 0, sizeof(*f));

    f->client_side.tx = &f->client_to_server;
    f->client_side.rx = &f->server_to_client;
    f->server_side.tx = &f->server_to_client;
    f->server_side.rx = &f->client_to_server;

    f->client_link.user = &f->client_side;
    f->server_link.user = &f->server_side;

    mrpc_endpoint_init_client(&f->client, "client", &f->client_link, &HARNESS_OPS, &CLIENT_CODEC);
    mrpc_endpoint_init(&f->server, "server", &f->server_link, &HARNESS_OPS);

    /*
     * 初始化**全局**异步池（OSAL v2 只有一个注入点）。
     *
     * 手动模式：spawn_workers == NULL，元素只入队，由 fake_osal_drain() 逐个执行。
     * 标记了 async_capable 的方法走异步路径，其余方法仍走同步路径。
     */
    memset(&g_fake_osal, 0, sizeof(g_fake_osal));
    mrpc_async_pool_init(&FAKE_OSAL, &g_fake_osal);
}

static test_msg make_args(uint32_t value)
{
    test_msg m;
    m.value = value;
    m.echo = 0u;
    return m;
}

/* ------------------------------------------------------------ 泵帧 */

/*
 * 一轮「取帧 → 分发 → 推进时间」。
 *
 * poll 被拆掉后两条路径各自显式：
 *   - 数据路径：链路取一帧 → mrpc_endpoint_on_frame()
 *   - 时间路径：mrpc_endpoint_tick()
 *
 * tick 传入端点当前时钟（测试用 mrpc_endpoint_set_time 显式拨），
 * 因此 tick 不会改动测试设定的时间点。
 */
static void pump(mrpc_endpoint *ep, mrpc_link *link)
{
    mrpc_frame_view view;

    memset(&view, 0, sizeof(view));
    if (harness_take_frame(link, &view) == MRPC_OK) {
        (void)mrpc_endpoint_on_frame(ep, NULL, &view);
    }
    mrpc_endpoint_tick(ep, ep->now_ms);
}

/* ------------------------------------------------------------ 场景 */

static void case_basic(void)
{
    fixture f;
    fixture_setup(&f);
    printf("case basic\n");

    test_msg args = make_args(0x11223344u);
    uint16_t rid = 0;
    mrpc_call_async(&f.client, MID_ECHO, &args, harness_cb, NULL, 1000u, &rid);

    pump(&f.server, &f.server_link); /* 服务端处理并回响应 */
    pump(&f.client, &f.client_link); /* 客户端收响应 → 回调 */

    printf("end\n");
}

static void case_unknown_method(void)
{
    fixture f;
    fixture_setup(&f);
    printf("case unknown_method\n");

    test_msg args = make_args(0u);
    uint16_t rid = 0;
    mrpc_call_async(&f.client, MID_UNKNOWN, &args, harness_cb, NULL, 1000u, &rid);

    pump(&f.server, &f.server_link);
    pump(&f.client, &f.client_link);

    printf("end\n");
}

static void case_decode_fail(void)
{
    fixture f;
    fixture_setup(&f);
    printf("case decode_fail\n");

    test_msg args = make_args(0x01020304u);
    uint16_t rid = 0;
    mrpc_call_async(&f.client, MID_DECODE_FAIL, &args, harness_cb, NULL, 1000u, &rid);

    pump(&f.server, &f.server_link);
    pump(&f.client, &f.client_link);

    printf("end\n");
}

static void case_impl_fail(void)
{
    fixture f;
    fixture_setup(&f);
    printf("case impl_fail\n");

    test_msg args = make_args(0x01020304u);
    uint16_t rid = 0;
    mrpc_call_async(&f.client, MID_IMPL_FAIL, &args, harness_cb, NULL, 1000u, &rid);

    pump(&f.server, &f.server_link);
    pump(&f.client, &f.client_link);

    printf("end\n");
}

/*
 * req_id 错配：先塞一帧 req_id 对不上的响应，再送真正的响应。
 * 不匹配的响应必须被忽略（不能错配成别的调用的结果）。
 */
static void case_req_mismatch(void)
{
    fixture f;
    fixture_setup(&f);
    printf("case req_mismatch\n");

    test_msg args = make_args(0x0A0B0C0Du);
    uint16_t rid = 0;
    mrpc_call_async(&f.client, MID_ECHO, &args, harness_cb, NULL, 1000u, &rid);

    /* 塞一帧 req_id 对不上的响应（req_id = 101） */
    uint8_t bogus_payload[4] = {0x11u, 0x22u, 0x33u, 0x44u};
    uint8_t bogus[MRPC_MAX_FRAME_SIZE];
    size_t bn = mrpc_frame_build(bogus, sizeof(bogus), MID_ECHO, 101u, MRPC_MSG_RESPONSE,
                                 bogus_payload, 4u);
    pipe_push(&f.server_to_client, bogus, bn);

    pump(&f.server, &f.server_link); /* 服务端回真正的响应 */
    pump(&f.client, &f.client_link); /* 客户端先取到错配的那帧（应被忽略） */
    pump(&f.client, &f.client_link); /* 再取到真正的响应 → 回调 */

    printf("end\n");
}

/*
 * 超时回收：服务端收下请求但不回响应；客户端超时后收到迟到的响应，
 * 不许再触发回调（幽灵回调）。
 */
static void case_timeout(void)
{
    fixture f;
    fixture_setup(&f);
    printf("case timeout\n");

    test_msg args = make_args(0x55667788u);
    uint16_t rid = 0;
    mrpc_call_async(&f.client, MID_ECHO, &args, harness_cb, NULL, 50u, &rid);

    /* 服务端取一帧但**不处理**（不回响应） */
    mrpc_frame_view view;
    memset(&view, 0, sizeof(view));
    harness_take_frame(&f.server_link, &view);

    /* 客户端时钟推进过截止时刻 → poll（无数据）触发超时回调 */
    mrpc_endpoint_set_time(&f.client, 1000u);
    pump(&f.client, &f.client_link);

    /* 迟到的响应：不许产生幽灵回调 */
    uint8_t late_payload[4] = {0x99u, 0x77u, 0x66u, 0x55u};
    uint8_t late[MRPC_MAX_FRAME_SIZE];
    size_t ln = mrpc_frame_build(late, sizeof(late), MID_ECHO, rid, MRPC_MSG_RESPONSE, late_payload,
                                 4u);
    pipe_push(&f.server_to_client, late, ln);
    pump(&f.client, &f.client_link);

    printf("end\n");
}

/*
 * 异步路径：服务端收到 async_capable 的方法后投递到 OSAL，
 * 响应在**后续**某轮 poll 才发出。
 *
 * 事件序列必须与 Python 侧（同步实现）逐条一致：
 * 唯一允许的差异是响应的**到达时刻**，不是内容与顺序。
 */
static void case_async(void)
{
    fixture f;
    fixture_setup(&f);
    printf("case async\n");

    test_msg args = make_args(0x0A0B0C0D);
    uint16_t rid = 0;
    mrpc_call_async(&f.client, MID_ASYNC, &args, harness_cb, NULL, 1000u, &rid);

    pump(&f.server, &f.server_link); /* 服务端收下请求 → 投递异步 job，本轮不回响应 */
    fake_osal_drain(&g_fake_osal);       /* 取件执行（单线程手动模式） */
    pump(&f.server, &f.server_link); /* 扫 job 池 → 回响应 */
    pump(&f.client, &f.client_link); /* 客户端收响应 → 回调 */

#if MRPC_ENABLE_ASYNC
    /*
     * 自检：这一场景必须**真的**走异步路径。
     * 否则「C 侧异步 vs Python 侧同步」的对拍就退化成了同步对同步，
     * 什么也没验证（差分测试的退出码非 0 → 门禁失败）。
     */
    if (g_fake_osal.post_count != 1) {
        fprintf(stderr, "harness: async 场景没有走异步路径（post_count=%d）\n",
                g_fake_osal.post_count);
        exit(3);
    }
#endif

    printf("end\n");
}

/* ------------------------------------------------------------ 差分场景入口 */

static void run_diff_cases(void)
{
    case_basic();
    case_unknown_method();
    case_decode_fail();
    case_impl_fail();
    case_req_mismatch();
    case_timeout();
    case_async();
}

/* ------------------------------------------------------------ 管道模式 */

/*
 * server 模式：stdin 收帧 → 分发 → stdout 写响应。
 * 供 A3 用例：Python 客户端调用 C 服务端。
 */
typedef struct {
    FILE *in;
    FILE *out;
    uint8_t frame_buf[MRPC_MAX_FRAME_SIZE];
} stdio_link_t;

static int stdio_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    stdio_link_t *sl = (stdio_link_t *)link->user;
    if (fwrite(frame, 1, len, sl->out) != len) {
        return MRPC_ERR_DISPATCH;
    }
    fflush(sl->out);
    return MRPC_OK;
}

/*
 * stdio 取帧（**不是** vtable 成员）：poll 被删掉后收帧责任回到移植方。
 */
static int stdio_take_frame(mrpc_link *link, mrpc_frame_view *out)
{
    stdio_link_t *sl = (stdio_link_t *)link->user;
    uint8_t header[MRPC_FRAME_HEADER_SIZE];
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;

    memset(out, 0, sizeof(*out));
    if (fread(header, 1, sizeof(header), sl->in) != sizeof(header)) {
        return MRPC_ERR_TIMEOUT;
    }
    if (!mrpc_frame_parse_header_ex(header, &type, &method_id, &req_id, &payload_len, NULL)) {
        return MRPC_ERR_BAD_FRAME;
    }
    if ((size_t)payload_len + MRPC_FRAME_HEADER_SIZE > sizeof(sl->frame_buf)) {
        return MRPC_ERR_BAD_FRAME;
    }
    memcpy(sl->frame_buf, header, sizeof(header));
    if (payload_len > 0u) {
        if (fread(sl->frame_buf + MRPC_FRAME_HEADER_SIZE, 1, payload_len, sl->in) != payload_len) {
            return MRPC_ERR_TIMEOUT;
        }
    }
    out->frame = sl->frame_buf;
    out->frame_len = (uint16_t)(MRPC_FRAME_HEADER_SIZE + payload_len);
    out->payload = sl->frame_buf + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = payload_len;
    return MRPC_OK;
}

static const mrpc_link_ops STDIO_OPS = {
    stdio_send_frame,
    NULL, /* on_view_consumed：stdio 无槽位归还 */
    NULL  /* flush_tx：无内部待发缓冲 */
};

static int run_server_mode(void)
{
    stdio_link_t sl;
    mrpc_link link;
    mrpc_endpoint ep;

    memset(&sl, 0, sizeof(sl));
    sl.in = stdin;
    sl.out = stdout;
    link.user = &sl;
    mrpc_endpoint_init(&ep, "c-server", &link, &STDIO_OPS);

    /* 循环：读到帧 → 分发 → 回响应，直到 stdin 关闭 */
    for (;;) {
        mrpc_frame_view view;
        int rc = stdio_take_frame(&link, &view);
        if (rc != MRPC_OK) {
            break; /* stdin 读完 */
        }
        (void)mrpc_endpoint_on_frame(&ep, NULL, &view);
        mrpc_endpoint_tick(&ep, ep.now_ms);
    }
    return 0;
}

/*
 * client 模式：stdin 收命令 → stdout 发请求帧 → stdin 收响应 → stderr 打结果。
 * 供 A2 用例：C 客户端调用 Python 服务端。
 *
 * 命令格式：call <method_id> <args_hex> <timeout_ms>
 */
static int run_client_mode(void)
{
    stdio_link_t sl;
    mrpc_link link;
    mrpc_endpoint ep;
    char line[512];

    memset(&sl, 0, sizeof(sl));
    sl.in = stdin;
    sl.out = stdout;
    link.user = &sl;
    mrpc_endpoint_init_client(&ep, "c-client", &link, &STDIO_OPS, &CLIENT_CODEC);

    if (fgets(line, sizeof(line), stdin) == NULL) {
        return 2;
    }
    unsigned long method_id = 0;
    unsigned long timeout_ms = 1000;
    char hex[256];
    hex[0] = '\0';
    if (sscanf(line, "call %lu %255s %lu", &method_id, hex, &timeout_ms) < 2) {
        fprintf(stderr, "harness: 命令格式错误\n");
        return 2;
    }

    /* 十六进制 → 参数结构体 */
    test_msg args;
    memset(&args, 0, sizeof(args));
    {
        size_t n = strlen(hex) / 2;
        if (n > sizeof(args)) {
            n = sizeof(args);
        }
        for (size_t i = 0; i < n; ++i) {
            unsigned v = 0;
            if (sscanf(hex + 2 * i, "%2x", &v) != 1) {
                break;
            }
            ((uint8_t *)&args)[i] = (uint8_t)v;
        }
    }

    uint16_t rid = 0;
    int rc = mrpc_call_async(&ep, (uint16_t)method_id, &args, NULL, NULL, (uint32_t)timeout_ms,
                             &rid);
    if (rc != MRPC_OK) {
        fprintf(stderr, "harness: 发起调用失败 %d\n", rc);
        return 3;
    }

    /* 等响应 */
    for (int i = 0; i < 200; ++i) {
        mrpc_frame_view view;
        int prc = stdio_take_frame(&link, &view);
        if (prc != MRPC_OK) {
            break;
        }
        mrpc_msg_type type;
        uint16_t mid = 0;
        uint16_t got_rid = 0;
        uint16_t plen = 0;
        if (!mrpc_frame_parse_header_ex(view.frame, &type, &mid, &got_rid, &plen, NULL)) {
            continue;
        }
        if (got_rid != rid) {
            continue;
        }
        if (type == MRPC_MSG_ERROR) {
            int code = 0;
            if (plen >= 2u) {
                uint16_t raw = (uint16_t)((uint16_t)view.payload[0] | ((uint16_t)view.payload[1] << 8));
                code = (int)(int16_t)raw;
            }
            fprintf(stderr, "cb method=%u req=%u status=%d payload=- decoded=-\n", (unsigned)mid,
                    (unsigned)got_rid, code);
            fflush(stderr);
            return 0;
        }
        char decoded[32];
        snprintf(decoded, sizeof(decoded), "-");
        test_msg m;
        if (mrpc_client_decode_ret(&ep, mid, view.payload, plen, &m, (uint16_t)sizeof(m)) ==
            MRPC_OK) {
            snprintf(decoded, sizeof(decoded), "%u", (unsigned)m.value);
        }
        fprintf(stderr, "cb method=%u req=%u status=0 payload=", (unsigned)mid, (unsigned)got_rid);
        {
            char hexbuf[512];
            size_t n = 0;
            for (uint16_t k = 0; k < plen && n + 2 < sizeof(hexbuf); ++k) {
                snprintf(hexbuf + n, sizeof(hexbuf) - n, "%02x", view.payload[k]);
                n += 2;
            }
            hexbuf[n] = '\0';
            fprintf(stderr, "%s", hexbuf);
        }
        fprintf(stderr, " decoded=%s\n", decoded);
        fflush(stderr);
        return 0;
    }

    fprintf(stderr, "harness: 等待响应超时\n");
    return 4;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "server") == 0) {
        return run_server_mode();
    }
    if (argc >= 2 && strcmp(argv[1], "client") == 0) {
        return run_client_mode();
    }
    run_diff_cases();
    return 0;
}
