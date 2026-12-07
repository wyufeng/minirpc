/*
 * minirpc - 响应投递路径回归测试（M-3）
 *
 * 缺陷 M-3：响应内容没有投递路径（框架级设计空洞）。
 *
 * 早期实现在收到 RESPONSE / ERROR 后：
 *     void *ctx = mrpc_endpoint_find(ep, req_id);
 *     if (ctx != NULL) {
 *         mrpc_endpoint_untrack(ep, req_id);
 *     }
 *     return MRPC_OK;
 * 框架把响应载荷**整个丢掉**了：ctx 只是被找到并注销，
 * 没有任何回调或队列把 payload 交给请求发起方。
 * 后果：框架本体的 C 侧无法完成一次完整的请求/响应闭环，
 *       mrpc_endpoint_track/untrack/find 这一套 pending 机制形同虚设。
 *
 * 修法：端点上增加可选的响应回调 on_response。收到属于本端点的响应时，
 *       框架按 req_id 找回原请求的 ctx，把载荷投递给回调。
 *       （载荷指针指向链路内部缓冲，仅在回调期间有效。）
 *
 * 附带修掉 M-5：早期版本用 find() != NULL 判断「是否在途」，
 * 而 ctx 允许为 NULL（调用方不需要上下文）——那种情况下永远不 untrack，
 * pending 槽位永久泄漏。现在用 mrpc_endpoint_is_tracked() 判断。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude tests/test_response_delivery.c \
 *       src/minirpc.c src/minirpc_frame.c src/minirpc_link.c -o test_response_delivery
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

/* ------------------------------------------------------------ 测试用方法表 */

#define MID_R 1u

typedef struct {
    uint32_t value;
} resp_msg;

static int resp_decode(const uint8_t *buf, uint16_t len, void *args)
{
    memset(args, 0, sizeof(resp_msg));
    if (len >= sizeof(resp_msg)) {
        memcpy(args, buf, sizeof(resp_msg));
    }
    return 0;
}

static int resp_encode(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    if (cap < sizeof(resp_msg)) {
        return -1;
    }
    memcpy(buf, result, sizeof(resp_msg));
    *out_len = (uint16_t)sizeof(resp_msg);
    return 0;
}

static int resp_impl(const void *args, void *result)
{
    (void)args;
    if (result != NULL) {
        memset(result, 0, sizeof(resp_msg));
    }
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_R, "T", "resp",
        (uint16_t)sizeof(resp_msg), (uint16_t)sizeof(resp_msg), 1u, 1u,
        resp_decode, resp_encode,
        (uint16_t)sizeof(resp_msg), (uint16_t)sizeof(resp_msg),
        resp_impl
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

/* ------------------------------------------------------------ 测试用链路 */

typedef struct {
    uint8_t tx[MRPC_MAX_FRAME_SIZE];
    uint16_t tx_len;
    int tx_count;
} test_link;

static int test_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    test_link *tl = (test_link *)link->user;
    if (len > sizeof(tl->tx)) {
        return MRPC_ERR_DISPATCH;
    }
    memcpy(tl->tx, frame, len);
    tl->tx_len = len;
    tl->tx_count++;
    return MRPC_OK;
}

static int test_recv_frame_view(mrpc_link *link, mrpc_frame_view *out)
{
    (void)link;
    memset(out, 0, sizeof(*out));
    return MRPC_ERR_TIMEOUT;
}

static const mrpc_link_ops TEST_OPS = {
    test_send_frame,
    test_recv_frame_view,
    NULL,
    NULL
};

/* ------------------------------------------------------------ 回调记录 */

typedef struct {
    int called;
    mrpc_endpoint *ep;
    void *ctx;
    uint16_t method_id;
    uint16_t req_id;
    mrpc_msg_type type;
    uint8_t payload[MRPC_MAX_FRAME_SIZE];
    uint16_t payload_len;
} delivery_record;

/* 回调收到的 ctx 是「原请求登记的上下文」，不是记录本身；记录用全局指针带进来 */
static delivery_record *g_rec = NULL;

static void on_response(mrpc_endpoint *ep, void *ctx, uint16_t method_id, uint16_t req_id,
                        mrpc_msg_type type, const uint8_t *payload, uint16_t payload_len)
{
    delivery_record *rec = g_rec;
    if (rec == NULL) {
        return;
    }
    rec->called++;
    rec->ep = ep;
    rec->ctx = ctx;
    rec->method_id = method_id;
    rec->req_id = req_id;
    rec->type = type;
    rec->payload_len = payload_len;
    if (payload != NULL && payload_len <= sizeof(rec->payload)) {
        memcpy(rec->payload, payload, payload_len);
    }
}

/* ------------------------------------------------------------ 用例 */

/* 响应必须被投递给回调，且带上原请求的 ctx */
static void test_response_delivered(void)
{
    printf("\n=== 用例 1：响应载荷必须投递给回调（M-3） ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;
    delivery_record rec;
    int request_ctx = 0;

    memset(&tl, 0, sizeof(tl));
    memset(&rec, 0, sizeof(rec));
    g_rec = &rec;
    link.user = &tl;
    mrpc_endpoint_init(&ep, "ep", &link, &TEST_OPS);
    ep.on_response = on_response;

    int rc = mrpc_endpoint_track(&ep, 42u, &request_ctx);
    CHECK(rc == MRPC_OK, "登记待处理请求应成功，得到 %d", rc);
    CHECK(mrpc_endpoint_is_tracked(&ep, 42u) == 1, "req_id 应处于在途状态");

    resp_msg value;
    value.value = 0xDEADBEEFu;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_R, 42u, MRPC_MSG_RESPONSE, (const uint8_t *)&value,
                                (uint16_t)sizeof(value));
    CHECK(n > 0, "应能组出响应帧");

    rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(rec.called == 1, "回调应被调用一次，得到 %d", rec.called);
    CHECK(rec.ep == &ep, "回调应拿到端点指针");
    CHECK(rec.ctx == &request_ctx, "回调应拿到原请求登记的 ctx");
    CHECK(rec.method_id == MID_R, "回调应拿到 method_id，得到 %u", (unsigned)rec.method_id);
    CHECK(rec.req_id == 42u, "回调应拿到 req_id，得到 %u", (unsigned)rec.req_id);
    CHECK(rec.type == MRPC_MSG_RESPONSE, "回调应拿到帧类型");
    CHECK(rec.payload_len == sizeof(resp_msg), "回调应拿到载荷长度，得到 %u",
          (unsigned)rec.payload_len);
    CHECK(memcmp(rec.payload, &value, sizeof(value)) == 0, "回调应拿到载荷内容");
    CHECK(mrpc_endpoint_is_tracked(&ep, 42u) == 0, "响应后 req_id 应被注销");
}

/* ERROR 帧同样要投递 */
static void test_error_delivered(void)
{
    printf("\n=== 用例 2：ERROR 帧同样要投递给回调 ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;
    delivery_record rec;
    int request_ctx = 0;

    memset(&tl, 0, sizeof(tl));
    memset(&rec, 0, sizeof(rec));
    g_rec = &rec;
    link.user = &tl;
    mrpc_endpoint_init(&ep, "ep", &link, &TEST_OPS);
    ep.on_response = on_response;

    mrpc_endpoint_track(&ep, 43u, &request_ctx);

    uint8_t payload[2];
    payload[0] = 0xFFu; /* -1 的小端表示 */
    payload[1] = 0xFFu;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_R, 43u, MRPC_MSG_ERROR, payload, 2u);
    CHECK(n > 0, "应能组出错误帧");

    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(rec.called == 1, "回调应被调用一次，得到 %d", rec.called);
    CHECK(rec.type == MRPC_MSG_ERROR, "回调应拿到 ERROR 类型");
    CHECK(rec.payload_len == 2u, "载荷长度应为 2，得到 %u", (unsigned)rec.payload_len);
    CHECK(rec.payload[0] == 0xFFu && rec.payload[1] == 0xFFu, "载荷内容应为 ff ff");
    CHECK(mrpc_endpoint_is_tracked(&ep, 43u) == 0, "响应后 req_id 应被注销");
}

/*
 * ctx 为 NULL 的登记：响应照样要投递、照样要注销。
 * 早期版本用 find() != NULL 判断在途，这种情况下不会 untrack → 槽位永久泄漏（M-5）。
 */
static void test_null_ctx_still_untracked(void)
{
    printf("\n=== 用例 3：ctx 为 NULL 的登记 → 响应后必须注销（配套修 M-5） ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;
    delivery_record rec;

    memset(&tl, 0, sizeof(tl));
    memset(&rec, 0, sizeof(rec));
    g_rec = &rec;
    link.user = &tl;
    mrpc_endpoint_init(&ep, "ep", &link, &TEST_OPS);
    ep.on_response = on_response;

    int rc = mrpc_endpoint_track(&ep, 44u, NULL);
    CHECK(rc == MRPC_OK, "登记应成功，得到 %d", rc);
    CHECK(mrpc_endpoint_is_tracked(&ep, 44u) == 1, "req_id 应处于在途状态");
    CHECK(mrpc_endpoint_find(&ep, 44u) == NULL, "ctx 为 NULL 时 find 返回 NULL");

    resp_msg value;
    value.value = 7u;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_R, 44u, MRPC_MSG_RESPONSE, (const uint8_t *)&value,
                                (uint16_t)sizeof(value));
    rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(rec.called == 1, "回调应被调用一次，得到 %d", rec.called);
    CHECK(mrpc_endpoint_is_tracked(&ep, 44u) == 0, "响应后 req_id 必须被注销（否则槽位泄漏）");
}

/* 未登记的 req_id：不该投递，也不该崩 */
static void test_untracked_response_ignored(void)
{
    printf("\n=== 用例 4：未登记的 req_id → 不投递、不崩溃 ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;
    delivery_record rec;

    memset(&tl, 0, sizeof(tl));
    memset(&rec, 0, sizeof(rec));
    g_rec = &rec;
    link.user = &tl;
    mrpc_endpoint_init(&ep, "ep", &link, &TEST_OPS);
    ep.on_response = on_response;

    resp_msg value;
    value.value = 1u;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_R, 999u, MRPC_MSG_RESPONSE, (const uint8_t *)&value,
                                (uint16_t)sizeof(value));
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(rec.called == 0, "未登记的响应不应投递，得到 %d", rec.called);
}

/* 没有装回调的端点：照样正常处理，不崩 */
static void test_no_handler(void)
{
    printf("\n=== 用例 5：没有装回调的端点 → 正常处理，不崩溃 ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;

    memset(&tl, 0, sizeof(tl));
    link.user = &tl;
    mrpc_endpoint_init(&ep, "ep", &link, &TEST_OPS);
    CHECK(ep.on_response == NULL, "默认不应有回调");

    mrpc_endpoint_track(&ep, 45u, NULL);
    resp_msg value;
    value.value = 3u;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_R, 45u, MRPC_MSG_RESPONSE, (const uint8_t *)&value,
                                (uint16_t)sizeof(value));
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(mrpc_endpoint_is_tracked(&ep, 45u) == 0, "响应后 req_id 应被注销");
}

int main(void)
{
    printf("minirpc 响应投递路径回归测试（M-3）\n");
    printf("=====================================\n");

    test_response_delivered();
    test_error_delivered();
    test_null_ctx_still_untracked();
    test_untracked_response_ignored();
    test_no_handler();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
