/*
 * minirpc - 客户端方向回归测试（双向 RPC 能力补齐）
 *
 * 覆盖：
 *   A1  C 客户端调用 C 服务端成功
 *   A5  同进程同时做客户端与服务端，req_id 不碰撞
 *   A7  超时回收正确，无幽灵回调
 *   A8  LAYOUT 直投在客户端方向可用且与 WIRE 等价
 *   +   框架不信任注入式回调（容量校验）
 *   +   req_id 分配器同时避开「服务端 pending 表」与「客户端在途表」
 *       （设计契约决策四；服务端原有分配路径的行为必须不变）
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude tests/test_client_c.c \
 *       src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       -o build/test_client_c
 */

#include "minirpc.h"

#include <stdio.h>
#include <string.h>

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

#define MID_ECHO 1u  /* 参数 4 字节（value），返回 value+1 */
#define MID_WIDE 2u  /* 参数 8 字节结构体，可直投 */
#define MID_FAIL 3u  /* 实现返回错误 */

/* 测试用消息结构体：8 字节，无填充 */
typedef struct {
    uint32_t value;
    uint32_t echo;
} test_msg;

/* ------------------------------------------------------------ 服务端方法表 */

/*
 * WIRE 解码：只取第一个 uint32，结构体其余部分清零。
 *
 * 这样 WIRE 与 LAYOUT 的**线上字节不同**（4 字节 vs 8 字节），
 * 但解出来的值相同 —— 正好用来验证「LAYOUT 直投与 WIRE 等价」。
 */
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
    return MRPC_ERR_IMPL;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_ECHO, "T", "echo",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl
    },
    {
        MID_WIDE, "T", "wide",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 1u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl
    },
    {
        MID_FAIL, "T", "fail",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        fail_impl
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
    return (method_id == MID_WIDE) ? 1u : 0u;
}

static const mrpc_client_codec CLIENT_CODEC = {
    cc_args_size,
    cc_encode_args,
    cc_decode_ret,
    cc_ret_size,
    cc_layout_capable
};

/* ------------------------------------------------------------ 内存链路（一对管道） */

typedef struct {
    uint8_t buf[16384];
    size_t len;
    size_t pos;
} pipe_t;

typedef struct {
    pipe_t *tx; /* 本端发出的字节流向对端的 rx */
    pipe_t *rx; /* 本端收到的字节 */
    int sent_count;
} test_link_t;

static void pipe_push(pipe_t *p, const uint8_t *data, size_t len)
{
    if (p->len + len > sizeof(p->buf)) {
        /* 测试链路：满了就丢掉最旧的（够用即可） */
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

static int pipe_scan_at(pipe_t *p, size_t base, mrpc_frame_view *out)
{
    size_t avail = p->len - base;
    if (avail < MRPC_FRAME_HEADER_SIZE) {
        return 0;
    }
    const uint8_t *frame = p->buf + base;
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;
    if (!mrpc_frame_parse_header_ex(frame, &type, &method_id, &req_id, &payload_len, NULL)) {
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
    return 1;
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
            /* 帧头非法：跳一个字节重新同步 */
            p->pos++;
            continue;
        }
        if (!pipe_scan_at(p, p->pos, out)) {
            return 0; /* 半包 */
        }
        p->pos += out->frame_len;
        return 1;
    }
}

/* 只看不取（不推进读指针） */
static int pipe_peek_frame(pipe_t *p, mrpc_frame_view *out)
{
    return pipe_scan_at(p, p->pos, out);
}

static int test_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    test_link_t *tl = (test_link_t *)link->user;
    pipe_push(tl->tx, frame, len);
    tl->sent_count++;
    return MRPC_OK;
}

/*
 * 链路取帧（**不是** vtable 成员）。
 *
 * poll 被删掉后收帧责任回到移植方/测试：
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
    NULL  /* flush_tx：无内部待发缓冲 */
};

/* ------------------------------------------------------------ 测试脚手架 */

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

    mrpc_endpoint_init_client(&f->client, "client", &f->client_link, &TEST_OPS, &CLIENT_CODEC);
    mrpc_endpoint_init(&f->server, "server", &f->server_link, &TEST_OPS);
}

/*
 * 一轮「取帧 → 分发 → 推进时间」。
 *
 * poll 被拆掉后两条路径各自显式：
 *   - 数据路径：链路取一帧 → mrpc_endpoint_on_frame()
 *   - 时间路径：mrpc_endpoint_tick()
 *
 * tick 传入端点当前时钟（测试用 mrpc_endpoint_set_time 显式拨），
 * 因此 tick 不会改动测试设定的时间点。
 *
 * 返回值沿用旧 poll 的语义：有帧被处理 → MRPC_OK；本轮无数据 → MRPC_ERR_TIMEOUT。
 */
static int pump(mrpc_endpoint *ep)
{
    mrpc_frame_view view;
    int rc;

    memset(&view, 0, sizeof(view));
    rc = test_link_take_frame(ep->link, &view);
    if (rc == MRPC_OK) {
        rc = mrpc_endpoint_on_frame(ep, NULL, &view);
    }
    mrpc_endpoint_tick(ep, ep->now_ms);
    return rc;
}

/* ------------------------------------------------------------ 回调记录 */

typedef struct {
    int called;
    uint16_t req_id;
    uint16_t method_id;
    int status;
    uint8_t payload[MRPC_MAX_FRAME_SIZE];
    uint16_t payload_len;
    int payload_null;
    void *ctx;
    int decoded_ok;
    uint32_t decoded;
} call_record;

static call_record g_rec;

static void client_cb(const mrpc_call_result *r)
{
    g_rec.called++;
    g_rec.req_id = r->req_id;
    g_rec.method_id = r->method_id;
    g_rec.status = r->status;
    g_rec.ctx = r->ctx;
    g_rec.payload_len = r->payload_len;
    g_rec.payload_null = (r->payload == NULL) ? 1 : 0;
    if (r->payload != NULL && r->payload_len <= sizeof(g_rec.payload)) {
        memcpy(g_rec.payload, r->payload, r->payload_len);
    }
    if (r->status == MRPC_OK && r->payload != NULL) {
        test_msg m;
        if (mrpc_client_decode_ret(r->ep, r->method_id, r->payload, r->payload_len, &m,
                                    (uint16_t)sizeof(m)) == MRPC_OK) {
            g_rec.decoded_ok = 1;
            g_rec.decoded = m.value;
        }
    }
}

/* ------------------------------------------------------------ 用例 */

/*
 * A1：C 客户端调用 C 服务端成功。
 */
static void test_c_client_calls_c_server(void)
{
    printf("\n=== 用例 1：C 客户端调用 C 服务端（A1） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_rec, 0, sizeof(g_rec));

    test_msg args;
    args.value = 0x11223344u;
    args.echo = 0u;

    int ctx = 7;
    uint16_t req_id = 0;
    int rc = mrpc_call_async(&f.client, MID_ECHO, &args, client_cb, &ctx, 1000u, &req_id);
    CHECK(rc == MRPC_OK, "发起调用应成功，得到 %d", rc);
    CHECK(req_id != 0, "应分配出 req_id，得到 %u", (unsigned)req_id);
    CHECK(f.client_side.sent_count == 1, "应发出一帧请求，得到 %d", f.client_side.sent_count);

    /* 服务端处理请求 → 回响应 */
    rc = pump(&f.server);
    CHECK(rc == MRPC_OK, "服务端 poll 应成功，得到 %d", rc);
    CHECK(f.server_side.sent_count == 1, "服务端应回一帧响应，得到 %d", f.server_side.sent_count);

    /* 客户端收响应 → 触发回调 */
    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端 poll 应成功，得到 %d", rc);
    CHECK(g_rec.called == 1, "回调应被调用一次，得到 %d", g_rec.called);
    CHECK(g_rec.status == MRPC_OK, "回调 status 应为 MRPC_OK，得到 %d", g_rec.status);
    CHECK(g_rec.req_id == req_id, "回调 req_id 应与发起时一致，得到 %u", (unsigned)g_rec.req_id);
    CHECK(g_rec.method_id == MID_ECHO, "回调 method_id 应为 %u，得到 %u", (unsigned)MID_ECHO,
          (unsigned)g_rec.method_id);
    CHECK(g_rec.ctx == &ctx, "回调应带回原 ctx");
    CHECK(g_rec.payload_len == 4u, "响应载荷应为 4 字节，得到 %u", (unsigned)g_rec.payload_len);
    CHECK(g_rec.decoded_ok == 1, "回调里应能解码返回值");
    CHECK(g_rec.decoded == 0x11223345u, "返回值应为 value+1，得到 %u", (unsigned)g_rec.decoded);
    CHECK(mrpc_client_inflight_count(&f.client) == 0, "响应后客户端在途表应清空");
}

/*
 * A5 + 决策四：req_id 在端点内唯一。
 *
 * 三件事：
 *   1) 服务端 pending 表占用的 req_id 不能被分配出去（既有行为）
 *   2) 客户端在途表占用的 req_id 不能被分配出去（本次新增）
 *   3) 服务端原有的分配路径行为不变（新端点从 1 开始顺序分配）
 */
static void test_req_id_uniqueness(void)
{
    printf("\n=== 用例 2：req_id 在端点内唯一（A5 / 决策四） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_rec, 0, sizeof(g_rec));

    /* 1) 服务端 pending 表占用 1 → 分配器必须避开 */
    int ctx = 0;
    CHECK(mrpc_endpoint_track(&f.client, 1u, &ctx) == MRPC_OK, "登记服务端待处理请求应成功");

    test_msg args;
    args.value = 1u;
    args.echo = 0u;

    uint16_t rid1 = 0;
    int rc = mrpc_call_async(&f.client, MID_ECHO, &args, client_cb, NULL, 1000u, &rid1);
    CHECK(rc == MRPC_OK, "发起调用应成功，得到 %d", rc);
    CHECK(rid1 == 2u, "客户端 req_id 必须避开服务端 pending 表的 1，得到 %u", (unsigned)rid1);

    /* 2) 客户端在途表占用 2 → 下一次分配必须避开 */
    uint16_t rid2 = 0;
    rc = mrpc_call_async(&f.client, MID_ECHO, &args, client_cb, NULL, 1000u, &rid2);
    CHECK(rc == MRPC_OK, "第二次发起调用应成功，得到 %d", rc);
    CHECK(rid2 == 3u, "客户端 req_id 必须避开自己已发出的 2，得到 %u", (unsigned)rid2);

    /* 3) 两张表的内容互不干扰 */
    CHECK(mrpc_endpoint_is_tracked(&f.client, 1u) == 1, "服务端 pending 表里的 1 仍在");
    CHECK(mrpc_client_req_id_in_use(&f.client, 2u) == 1, "客户端在途表里的 2 仍在");
    CHECK(mrpc_client_req_id_in_use(&f.client, 1u) == 0, "客户端在途表不应含 1");
    CHECK(mrpc_endpoint_is_tracked(&f.client, 2u) == 0, "服务端 pending 表不应含 2");

    /*
     * 4) 把分配游标拨回**已被在途表占用**的 req_id → 分配器必须再次避开它。
     *
     * 这一步是让「分配器是否避开在途表」真正可观测的关键：
     * 分配游标单调递增，正常情况下不会撞上已发出的 req_id，
     * 于是「不检查在途表」这个缺陷在普通流程里根本看不出来。
     * 把游标拨回去，缺陷立刻暴露（同一个 req_id 被分配两次）。
     */
    f.client.next_req_id = rid1;
    uint16_t rid3 = 0;
    rc = mrpc_call_async(&f.client, MID_ECHO, &args, client_cb, NULL, 1000u, &rid3);
    CHECK(rc == MRPC_OK, "第三次发起调用应成功，得到 %d", rc);
    CHECK(rid3 != rid1, "分配器必须避开客户端在途表里已占用的 req_id %u，得到 %u",
          (unsigned)rid1, (unsigned)rid3);
    CHECK(rid3 != rid2, "分配器必须避开客户端在途表里已占用的 req_id %u，得到 %u",
          (unsigned)rid2, (unsigned)rid3);
    CHECK(mrpc_client_inflight_count(&f.client) == 3, "在途表应有三项，得到 %d",
          mrpc_client_inflight_count(&f.client));

    /* 4) 服务端原有的分配路径行为不变：新端点从 1 开始顺序分配 */
    fixture g;
    fixture_setup(&g);
    CHECK(mrpc_endpoint_alloc_req_id(&g.server) == 1u, "新端点应先分配 1");
    CHECK(mrpc_endpoint_alloc_req_id(&g.server) == 2u, "新端点应再分配 2");
    CHECK(mrpc_endpoint_alloc_req_id(&g.server) == 3u, "新端点应再分配 3");
}

/*
 * A7：超时回收正确，无幽灵回调。
 */
static void test_timeout_reclaim(void)
{
    printf("\n=== 用例 3：超时回收 + 无幽灵回调（A7） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_rec, 0, sizeof(g_rec));

    test_msg args;
    args.value = 0x55667788u;
    args.echo = 0u;

    uint16_t req_id = 0;
    int rc = mrpc_call_async(&f.client, MID_ECHO, &args, client_cb, NULL, 50u, &req_id);
    CHECK(rc == MRPC_OK, "发起调用应成功，得到 %d", rc);
    CHECK(mrpc_client_inflight_count(&f.client) == 1, "调用应在途");

    /* 时钟推进过截止时刻 → 本轮 poll（无数据）应回收并回调 */
    mrpc_endpoint_set_time(&f.client, 1000u);
    rc = pump(&f.client);
    CHECK(rc == MRPC_ERR_TIMEOUT, "本轮没有数据，poll 应返回超时，得到 %d", rc);
    CHECK(g_rec.called == 1, "超时应触发一次回调，得到 %d", g_rec.called);
    CHECK(g_rec.status == MRPC_ERR_TIMEOUT, "超时回调 status 应为 MRPC_ERR_TIMEOUT，得到 %d",
          g_rec.status);
    CHECK(g_rec.req_id == req_id, "超时回调 req_id 应一致");
    CHECK(g_rec.payload_null == 1, "超时回调不应带载荷");
    CHECK(mrpc_client_inflight_count(&f.client) == 0, "超时后在途表应清空");

    /* 迟到的响应：不许再触发回调（幽灵回调） */
    uint8_t payload[4];
    payload[0] = 0x99u;
    payload[1] = 0x77u;
    payload[2] = 0x66u;
    payload[3] = 0x55u;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_ECHO, req_id, MRPC_MSG_RESPONSE, payload, 4u);
    CHECK(n > 0, "应能组出迟到响应帧");
    pipe_push(&f.server_to_client, frame, n);

    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端应能取到迟到响应，得到 %d", rc);
    CHECK(g_rec.called == 1, "迟到响应不许产生幽灵回调，回调次数得到 %d", g_rec.called);
}

/*
 * A8：LAYOUT 直投在客户端方向可用，且与 WIRE 等价。
 */
static void test_layout_direct(void)
{
    printf("\n=== 用例 4：LAYOUT 直投与 WIRE 等价（A8） ===\n");

    fixture f;
    fixture_setup(&f);

    /* 造出「链路已协商、布局一致」的协商状态 */
    f.client.neg.negotiated = 1u;
    f.client.neg.layout_ok = 1u;
    f.client.neg.peer_caps = MRPC_CAP_LAYOUT;
    f.client.neg.local_layout_hash = 0xAABBCCDDu;
    f.client.neg.peer_layout_hash = 0xAABBCCDDu;
    f.server.neg.negotiated = 1u;
    f.server.neg.layout_ok = 1u;
    f.server.neg.peer_caps = MRPC_CAP_LAYOUT;
    f.server.neg.local_layout_hash = 0xAABBCCDDu;
    f.server.neg.peer_layout_hash = 0xAABBCCDDu;

    memset(&g_rec, 0, sizeof(g_rec));

    test_msg args;
    args.value = 0x0A0B0C0Du;
    args.echo = 0u;

    uint16_t req_id = 0;
    int rc = mrpc_call_async(&f.client, MID_WIDE, &args, client_cb, NULL, 1000u, &req_id);
    CHECK(rc == MRPC_OK, "LAYOUT 直投发起调用应成功，得到 %d", rc);

    /* 请求帧必须带 LAYOUT 标志，且载荷是 8 字节内存镜像 */
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), MID_WIDE, req_id, MRPC_MSG_REQUEST,
                                   MRPC_CODEC_FLAG(MRPC_CODEC_LAYOUT), (const uint8_t *)&args,
                                   (uint16_t)sizeof(args));
    CHECK(n > 0, "应能组出请求帧");
    /* 直接检查服务端收到的那一帧 */
    mrpc_frame_view view;
    CHECK(pipe_peek_frame(&f.client_to_server, &view) == 1, "服务端应能取到请求帧");
    uint8_t flags = 0;
    mrpc_msg_type type;
    uint16_t mid = 0;
    uint16_t rid = 0;
    uint16_t plen = 0;
    CHECK(mrpc_frame_parse_header_ex(view.frame, &type, &mid, &rid, &plen, &flags) == 1,
          "请求帧头应可解析");
    CHECK((flags & MRPC_FRAME_FLAG_LAYOUT) != 0u, "请求帧应带 LAYOUT 标志");
    CHECK(plen == (uint16_t)sizeof(test_msg), "LAYOUT 载荷长度应等于 args_size，得到 %u",
          (unsigned)plen);
    CHECK(memcmp(view.payload, &args, sizeof(args)) == 0, "LAYOUT 载荷应是参数结构体内存镜像");

    /* 服务端处理 → LAYOUT 响应 */
    rc = pump(&f.server);
    CHECK(rc == MRPC_OK, "服务端 poll 应成功，得到 %d", rc);
    CHECK(pipe_peek_frame(&f.server_to_client, &view) == 1, "服务端应回一帧");
    CHECK(mrpc_frame_parse_header_ex(view.frame, &type, &mid, &rid, &plen, &flags) == 1,
          "响应帧头应可解析");
    CHECK((flags & MRPC_FRAME_FLAG_LAYOUT) != 0u, "响应帧应带 LAYOUT 标志");
    CHECK(plen == (uint16_t)sizeof(test_msg), "LAYOUT 响应载荷应为 8 字节，得到 %u", (unsigned)plen);

    /* 客户端收到 → 解出来的值必须与 WIRE 路径一致 */
    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端 poll 应成功，得到 %d", rc);
    CHECK(g_rec.called == 1, "回调应被调用一次，得到 %d", g_rec.called);
    CHECK(g_rec.status == MRPC_OK, "回调 status 应为 MRPC_OK，得到 %d", g_rec.status);
    CHECK(g_rec.decoded_ok == 1, "LAYOUT 响应应能解码");
    CHECK(g_rec.decoded == 0x0A0B0C0Eu, "LAYOUT 解出的值应为 value+1，得到 %u",
          (unsigned)g_rec.decoded);

    /* 同样的调用走 WIRE：解码结果必须完全相同 */
    fixture w;
    fixture_setup(&w);
    memset(&g_rec, 0, sizeof(g_rec));
    uint16_t wire_rid = 0;
    rc = mrpc_call_async(&w.client, MID_WIDE, &args, client_cb, NULL, 1000u, &wire_rid);
    CHECK(rc == MRPC_OK, "WIRE 发起调用应成功，得到 %d", rc);
    CHECK(pipe_peek_frame(&w.client_to_server, &view) == 1, "服务端应能取到请求帧");
    CHECK(mrpc_frame_parse_header_ex(view.frame, &type, &mid, &rid, &plen, &flags) == 1,
          "请求帧头应可解析");
    CHECK((flags & MRPC_FRAME_FLAG_LAYOUT) == 0u, "未协商时请求帧不该带 LAYOUT 标志");
    CHECK(plen == 4u, "WIRE 载荷应为 4 字节，得到 %u", (unsigned)plen);

    pump(&w.server);
    pump(&w.client);
    CHECK(g_rec.called == 1, "WIRE 回调应被调用一次，得到 %d", g_rec.called);
    CHECK(g_rec.decoded_ok == 1, "WIRE 响应应能解码");
    CHECK(g_rec.decoded == 0x0A0B0C0Eu, "WIRE 与 LAYOUT 解出的值必须相同，得到 %u",
          (unsigned)g_rec.decoded);
}

/*
 * 框架不信任注入式回调：容量校验必须由框架自己做。
 */
static void test_capacity_guard(void)
{
    printf("\n=== 用例 5：框架不信任注入式回调（容量校验） ===\n");

    fixture f;
    fixture_setup(&f);

    uint8_t small[2];
    uint8_t payload[4] = {1u, 0u, 0u, 0u};

    /* 目标缓冲装不下 ret_size → 框架必须拒绝，不调用 decode_ret */
    int rc = mrpc_client_decode_ret(&f.client, MID_ECHO, payload, 4u, small, (uint16_t)sizeof(small));
    CHECK(rc == MRPC_ERR_NO_SPACE, "缓冲不足应返回 NO_SPACE，得到 %d", rc);

    /* 缓冲够 → 解码成功 */
    test_msg m;
    rc = mrpc_client_decode_ret(&f.client, MID_ECHO, payload, 4u, &m, (uint16_t)sizeof(m));
    CHECK(rc == MRPC_OK, "缓冲足够应解码成功，得到 %d", rc);
    CHECK(m.value == 1u, "解码值应为 1，得到 %u", (unsigned)m.value);

    /* 没有注入 codec 的端点不能做客户端 */
    fixture g;
    fixture_setup(&g);
    mrpc_endpoint_init(&g.client, "client", &g.client_link, &TEST_OPS);
    test_msg args;
    args.value = 0u;
    args.echo = 0u;
    uint16_t rid = 0;
    rc = mrpc_call_async(&g.client, MID_ECHO, &args, client_cb, NULL, 1000u, &rid);
    CHECK(rc == MRPC_ERR_DISPATCH, "未注入 codec 的端点应拒绝调用，得到 %d", rc);
}

/*
 * 对端返回错误码：回调的 status 必须是那个错误码（int16 小端，有符号）。
 */
static void test_error_status(void)
{
    printf("\n=== 用例 6：对端错误码要原样带回回调 ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_rec, 0, sizeof(g_rec));

    test_msg args;
    args.value = 0u;
    args.echo = 0u;

    uint16_t req_id = 0;
    int rc = mrpc_call_async(&f.client, MID_FAIL, &args, client_cb, NULL, 1000u, &req_id);
    CHECK(rc == MRPC_OK, "发起调用应成功，得到 %d", rc);

    pump(&f.server); /* 服务端执行失败 → 回 ERROR(-6) */

    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端 poll 应成功，得到 %d", rc);
    CHECK(g_rec.called == 1, "回调应被调用一次，得到 %d", g_rec.called);
    CHECK(g_rec.status == MRPC_ERR_IMPL, "回调 status 应为 MRPC_ERR_IMPL(-6)，得到 %d", g_rec.status);
    CHECK(g_rec.payload_null == 1, "错误响应不应带载荷");
    CHECK(mrpc_client_inflight_count(&f.client) == 0, "错误响应后客户端在途表应清空");
}

/*
 * 在途表满 → 必须返回 NO_SPACE，而不是覆盖已有条目。
 */
static void test_inflight_full(void)
{
    printf("\n=== 用例 7：在途表满 → NO_SPACE ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_rec, 0, sizeof(g_rec));

    test_msg args;
    args.value = 0u;
    args.echo = 0u;

    uint16_t rid = 0;
    int rc = MRPC_OK;
    int count = 0;
    for (uint16_t i = 0; i < (uint16_t)(MRPC_MAX_PENDING + 2u); ++i) {
        rc = mrpc_call_async(&f.client, MID_ECHO, &args, client_cb, NULL, 1000u, &rid);
        if (rc != MRPC_OK) {
            break;
        }
        count++;
    }
    CHECK(count == (int)MRPC_MAX_PENDING, "应能填满在途表，得到 %d", count);
    CHECK(rc == MRPC_ERR_NO_SPACE, "表满后必须返回 NO_SPACE，得到 %d", rc);
    CHECK(mrpc_client_inflight_count(&f.client) == (int)MRPC_MAX_PENDING, "在途表计数应等于上限");
}

int main(void)
{
    printf("minirpc 客户端方向回归测试（双向 RPC 能力补齐）\n");
    printf("=====================================\n");

    test_c_client_calls_c_server();
    test_req_id_uniqueness();
    test_timeout_reclaim();
    test_layout_direct();
    test_capacity_guard();
    test_error_status();
    test_inflight_full();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
