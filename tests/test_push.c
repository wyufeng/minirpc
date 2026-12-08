/*
 * minirpc - 服务端推送（server → client）回归测试
 *
 * 覆盖：
 *   P1  方向位编解码：帧字节级正确（type=ONEWAY、flags 含 PUSH、req_id=0）
 *   P2  客户端收到推送 → 触发 on_push 回调，载荷可解码
 *   P3  **绝不执行本地 impl**（推送帧不是"要执行的单向请求"）
 *   P4  客户端 → 服务端的 ONEWAY 行为不变（仍执行本地 impl）
 *   P5  req_id 恒为 0 → 与在途表 / pending 表都不冲突
 *   P6  没有注册 on_push 时收到推送帧 → 不崩、不误执行
 *   P7  空载荷推送（通知型）也能正确派发
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude tests/test_push.c \
 *       src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       -o build/test_push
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

#define MID_ECHO 1u   /* 参数 4 字节（value），返回 value+1 */
#define MID_PUSH 2u  /* 推送用方法：只有返回值方向 */

typedef struct {
    uint32_t value;
    uint32_t echo;
} test_msg;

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

static int g_echo_impl_called = 0;

/*
 * 注意：ONEWAY 分支调用 impl 时 result 为 NULL（没有返回值要填）。
 * 因此这里必须判空 —— 否则 P4 用例（客户端 → 服务端的 oneway）会空指针。
 */
static int echo_impl(const void *args, void *result)
{
    const test_msg *a = (const test_msg *)args;
    g_echo_impl_called++;
    if (result != NULL) {
        test_msg *r = (test_msg *)result;
        r->value = a->value + 1u;
        r->echo = 0u;
    }
    return MRPC_OK;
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
        MID_PUSH, "T", "push",
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg), 0u, 0u,
        test_decode, test_encode,
        (uint16_t)sizeof(test_msg), (uint16_t)sizeof(test_msg),
        echo_impl, 0u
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
    (void)method_id;
    return 0u;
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
    pipe_t *tx;
    pipe_t *rx;
    int sent_count;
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
        return 0;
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
            p->pos++;
            continue;
        }
        if (!pipe_scan_at(p, p->pos, out)) {
            return 0;
        }
        p->pos += out->frame_len;
        return 1;
    }
}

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
    NULL,
    NULL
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
    uint16_t method_id;
    uint16_t payload_len;
    uint8_t payload[MRPC_MAX_FRAME_SIZE];
    int decoded_ok;
    uint32_t decoded;
} push_record;

static push_record g_push;

static void on_push_cb(mrpc_endpoint *ep, uint16_t method_id, const uint8_t *payload,
                       uint16_t payload_len)
{
    g_push.called++;
    g_push.method_id = method_id;
    g_push.payload_len = payload_len;
    if (payload != NULL && payload_len <= sizeof(g_push.payload)) {
        memcpy(g_push.payload, payload, payload_len);
    }
    /* 载荷语义与响应帧一致：可以用 decode_ret 解码成结构体 */
    if (ep != NULL && payload != NULL) {
        test_msg m;
        if (mrpc_client_decode_ret(ep, method_id, payload, payload_len, &m,
                                   (uint16_t)sizeof(m)) == MRPC_OK) {
            g_push.decoded_ok = 1;
            g_push.decoded = m.value;
        }
    }
}

/* ------------------------------------------------------------ 用例 */

/*
 * P1：帧字节级正确。
 *
 * 推送帧必须是：type = ONEWAY、flags 含 PUSH、req_id = 0。
 * req_id 恒为 0 是「推送没有请求-响应配对」的线上的体现。
 */
static void test_push_frame_bytes(void)
{
    printf("\n=== 用例 1：推送帧字节级正确（P1） ===\n");

    fixture f;
    fixture_setup(&f);

    test_msg r;
    r.value = 0xAABBCCDDu;
    r.echo = 0u;

    int rc = mrpc_send_push(&f.server, MID_PUSH, &r, &mrpc_methods[1]);
    CHECK(rc == MRPC_OK, "发送推送应成功，得到 %d", rc);
    CHECK(f.server_side.sent_count == 1, "应发出一帧，得到 %d", f.server_side.sent_count);

    mrpc_frame_view view;
    CHECK(pipe_peek_frame(&f.server_to_client, &view) == 1, "应能取到推送帧");

    mrpc_msg_type type;
    uint16_t mid = 0;
    uint16_t rid = 0;
    uint16_t plen = 0;
    uint8_t flags = 0;
    CHECK(mrpc_frame_parse_header_ex(view.frame, &type, &mid, &rid, &plen, &flags) == 1,
          "推送帧头应可解析");
    CHECK(type == MRPC_MSG_ONEWAY, "推送帧类型应为 ONEWAY，得到 %d", (int)type);
    CHECK((flags & MRPC_FRAME_FLAG_PUSH) != 0u, "推送帧必须带方向位");
    CHECK(rid == 0u, "推送帧 req_id 必须为 0，得到 %u", (unsigned)rid);
    CHECK(mid == MID_PUSH, "推送帧 method_id 应为 %u，得到 %u", (unsigned)MID_PUSH, (unsigned)mid);
    CHECK(plen == 4u, "推送载荷应为 4 字节，得到 %u", (unsigned)plen);
    CHECK(view.payload[0] == 0xDDu && view.payload[3] == 0xAAu,
          "推送载荷应是结果结构体的编码字节");
}

/*
 * P2 + P3：客户端收到推送 → 触发 on_push，**不执行本地 impl**。
 */
static void test_client_receives_push(void)
{
    printf("\n=== 用例 2：客户端收到推送 → on_push 回调（P2 / P3） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_push, 0, sizeof(g_push));
    g_echo_impl_called = 0;

    f.client.on_push = on_push_cb;

    test_msg r;
    r.value = 0x11223344u;
    r.echo = 0u;

    int rc = mrpc_send_push(&f.server, MID_PUSH, &r, &mrpc_methods[1]);
    CHECK(rc == MRPC_OK, "发送推送应成功，得到 %d", rc);

    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端应能取到推送帧，得到 %d", rc);
    CHECK(g_push.called == 1, "on_push 应被调用一次，得到 %d", g_push.called);
    CHECK(g_push.method_id == MID_PUSH, "回调 method_id 应为 %u，得到 %u", (unsigned)MID_PUSH,
          (unsigned)g_push.method_id);
    CHECK(g_push.payload_len == 4u, "回调载荷应为 4 字节，得到 %u", (unsigned)g_push.payload_len);
    CHECK(g_push.decoded_ok == 1, "推送载荷应能用 decode_ret 解码");
    CHECK(g_push.decoded == 0x11223344u, "解码值应一致，得到 %u", (unsigned)g_push.decoded);

    /* 关键：推送帧**不得**触发本地 impl */
    CHECK(g_echo_impl_called == 0, "推送帧绝不能执行本地 impl，执行次数得到 %d",
          g_echo_impl_called);
}

/*
 * P4：客户端 → 服务端的 ONEWAY 行为不变（仍执行本地 impl）。
 *
 * 这是方向位最关键的反例：没有方向位时，客户端无法区分
 * 「服务端推来的数据」与「客户端发出去的单向请求」，
 * 于是会在客户端上跑起不该跑的实现。
 */
static void test_client_oneway_unchanged(void)
{
    printf("\n=== 用例 3：客户端 → 服务端的 ONEWAY 行为不变（P4） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_push, 0, sizeof(g_push));
    g_echo_impl_called = 0;

    /* 客户端 → 服务端的单向请求（不带方向位） */
    uint8_t payload[4];
    payload[0] = 7u;
    payload[1] = 0u;
    payload[2] = 0u;
    payload[3] = 0u;

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_ECHO, 0, MRPC_MSG_ONEWAY, payload, 4u);
    CHECK(n > 0, "应能组出 oneway 帧");
    pipe_push(&f.client_to_server, frame, n);

    int rc = pump(&f.server);
    CHECK(rc == MRPC_OK, "服务端应能取到 oneway 帧，得到 %d", rc);
    CHECK(g_echo_impl_called == 1, "客户端发来的 oneway 必须执行本地 impl，执行次数得到 %d",
          g_echo_impl_called);
    CHECK(f.server_side.sent_count == 0, "oneway 不应回任何帧，发出 %d", f.server_side.sent_count);
    CHECK(g_push.called == 0, "oneway 不该触发推送回调，得到 %d", g_push.called);
}

/*
 * P5：req_id 恒为 0 → 与在途表 / pending 表都不冲突。
 */
static void test_push_req_id_no_conflict(void)
{
    printf("\n=== 用例 4：推送 req_id 与在途表 / pending 表不冲突（P5） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_push, 0, sizeof(g_push));
    f.client.on_push = on_push_cb;

    /* 客户端正在途一个请求（req_id = 1） */
    test_msg args;
    args.value = 1u;
    args.echo = 0u;
    uint16_t rid = 0;
    int rc = mrpc_call_async(&f.client, MID_ECHO, &args, NULL, NULL, 1000u, &rid);
    CHECK(rc == MRPC_OK, "发起调用应成功，得到 %d", rc);
    CHECK(rid == 1u, "req_id 应为 1，得到 %u", (unsigned)rid);
    CHECK(mrpc_client_inflight_count(&f.client) == 1, "调用应在途");

    /* 服务端推一帧（req_id = 0） */
    test_msg r;
    r.value = 0x5A5A5A5Au;
    r.echo = 0u;
    rc = mrpc_send_push(&f.server, MID_PUSH, &r, &mrpc_methods[1]);
    CHECK(rc == MRPC_OK, "发送推送应成功，得到 %d", rc);

    /* 客户端收到推送：在途表不受影响（req_id=0 不能误配对到 req_id=1 的调用） */
    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端应能取到推送帧，得到 %d", rc);
    CHECK(g_push.called == 1, "on_push 应被调用一次，得到 %d", g_push.called);
    CHECK(mrpc_client_inflight_count(&f.client) == 1, "在途表条目必须仍在，得到 %d",
          mrpc_client_inflight_count(&f.client));
}

/*
 * P6：没有注册 on_push 时收到推送帧 → 不崩、不误执行。
 */
static void test_push_without_handler(void)
{
    printf("\n=== 用例 5：未注册 on_push 时收到推送帧（P6） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_push, 0, sizeof(g_push));
    g_echo_impl_called = 0;
    /* 不设置 f.client.on_push */

    test_msg r;
    r.value = 42u;
    r.echo = 0u;

    int rc = mrpc_send_push(&f.server, MID_PUSH, &r, &mrpc_methods[1]);
    CHECK(rc == MRPC_OK, "发送推送应成功，得到 %d", rc);

    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端处理推送帧不应出错，得到 %d", rc);
    CHECK(g_echo_impl_called == 0, "推送帧绝不能执行本地 impl，执行次数得到 %d",
          g_echo_impl_called);
}

/*
 * P7：空载荷推送（通知型）也能正确派发。
 */
static void test_push_empty_payload(void)
{
    printf("\n=== 用例 6：空载荷推送（P7） ===\n");

    fixture f;
    fixture_setup(&f);
    memset(&g_push, 0, sizeof(g_push));
    f.client.on_push = on_push_cb;

    /* result 与方法表项都传 NULL → 空载荷 */
    int rc = mrpc_send_push(&f.server, MID_PUSH, NULL, NULL);
    CHECK(rc == MRPC_OK, "发送空载荷推送应成功，得到 %d", rc);

    mrpc_frame_view view;
    CHECK(pipe_peek_frame(&f.server_to_client, &view) == 1, "应能取到推送帧");
    uint16_t plen = 0;
    mrpc_msg_type type;
    uint16_t mid = 0;
    uint16_t rid = 0;
    uint8_t flags = 0;
    CHECK(mrpc_frame_parse_header_ex(view.frame, &type, &mid, &rid, &plen, &flags) == 1,
          "帧头应可解析");
    CHECK(plen == 0u, "空载荷推送长度应为 0，得到 %u", (unsigned)plen);
    CHECK((flags & MRPC_FRAME_FLAG_PUSH) != 0u, "空载荷推送也必须带方向位");

    rc = pump(&f.client);
    CHECK(rc == MRPC_OK, "客户端应能取到推送帧，得到 %d", rc);
    CHECK(g_push.called == 1, "on_push 应被调用一次，得到 %d", g_push.called);
    CHECK(g_push.payload_len == 0u, "载荷长度应为 0，得到 %u", (unsigned)g_push.payload_len);
}

int main(void)
{
    printf("minirpc 服务端推送回归测试（server → client）\n");
    printf("=====================================\n");

    test_push_frame_bytes();
    test_client_receives_push();
    test_client_oneway_unchanged();
    test_push_req_id_no_conflict();
    test_push_without_handler();
    test_push_empty_payload();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
