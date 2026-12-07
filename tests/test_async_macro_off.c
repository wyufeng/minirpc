/*
 * minirpc - 异步能力关闭时（MRPC_ENABLE_ASYNC=0）的行为与尺寸自检
 *
 * 对应设计契约 §9.2 的 T15「宏=0 产物等价」与验收标准 A2。
 *
 * 本用例在**宏关闭**下编译：
 *   - 异步代码完全不编入（src/minirpc_async.c 里没有任何符号）；
 *   - 端点上**没有** job 池字段（零内存成本）；
 *   - 但 mrpc_endpoint_set_osal() 仍然存在且安全（只存指针，不生效），
 *     因此上层代码不需要条件编译；
 *   - 标记了 async_capable 的方法**同步执行**，行为与异步版完全等价。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -DMRPC_ENABLE_ASYNC=0 -Iinclude \
 *       tests/test_async_macro_off.c src/minirpc.c src/minirpc_async.c \
 *       src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       -o build/test_async_macro_off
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

#if MRPC_ENABLE_ASYNC
#error "本用例必须在 MRPC_ENABLE_ASYNC=0 下编译"
#endif

/* ------------------------------------------------------------ 方法号 */

#define MID_ASYNC 1u /* 标记了 async_capable 的方法 */

typedef struct {
    uint32_t value;
    uint32_t echo;
} test_msg;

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

static int g_impl_called = 0;

static int echo_impl(const void *args, void *result)
{
    const test_msg *a = (const test_msg *)args;
    test_msg *r = (test_msg *)result;
    g_impl_called++;
    r->value = (a != NULL) ? (a->value + 1u) : 0u;
    r->echo = 0u;
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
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

/* ------------------------------------------------------------ 内存链路 */

typedef struct {
    uint8_t buf[1024];
    size_t len;
    size_t pos;
} pipe_t;

typedef struct {
    pipe_t *tx;
    pipe_t *rx;
    int sent_count;
    uint8_t sent[4][MRPC_MAX_FRAME_SIZE];
    uint16_t sent_len[4];
} test_link_t;

static int test_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    test_link_t *tl = (test_link_t *)link->user;
    if (tl->tx != NULL) {
        if (tl->tx->len + len <= sizeof(tl->tx->buf)) {
            memcpy(tl->tx->buf + tl->tx->len, frame, len);
            tl->tx->len += len;
        }
    }
    if (tl->sent_count < 4) {
        memcpy(tl->sent[tl->sent_count], frame, len);
        tl->sent_len[tl->sent_count] = len;
    }
    tl->sent_count++;
    return MRPC_OK;
}

static int test_recv_frame_view(mrpc_link *link, mrpc_frame_view *out)
{
    test_link_t *tl = (test_link_t *)link->user;
    pipe_t *p = tl->rx;

    memset(out, 0, sizeof(*out));
    if (p == NULL) {
        return MRPC_ERR_TIMEOUT;
    }
    size_t avail = p->len - p->pos;
    if (avail < MRPC_FRAME_HEADER_SIZE) {
        return MRPC_ERR_TIMEOUT;
    }
    const uint8_t *frame = p->buf + p->pos;
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;
    if (!mrpc_frame_parse_header_ex(frame, &type, &method_id, &req_id, &payload_len, NULL)) {
        return MRPC_ERR_TIMEOUT;
    }
    size_t total = (size_t)MRPC_FRAME_HEADER_SIZE + payload_len;
    if (avail < total) {
        return MRPC_ERR_TIMEOUT;
    }
    out->frame = frame;
    out->frame_len = (uint16_t)total;
    out->payload = frame + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = payload_len;
    p->pos += total;
    return MRPC_OK;
}

static const mrpc_link_ops TEST_OPS = {
    test_send_frame,
    test_recv_frame_view,
    NULL
};

/* 假 OSAL：宏关闭时框架**不会**用它（post 根本不会被调用） */
static int fake_post(void *user, void (*fn)(void *), void *arg)
{
    (void)user;
    (void)fn;
    (void)arg;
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

/* ------------------------------------------------------------ T15 */

int main(void)
{
    printf("minirpc 异步能力关闭自检（T15 / A2）\n");
    printf("=====================================\n");
    printf("MRPC_ENABLE_ASYNC=%d  sizeof(mrpc_endpoint)=%u\n", (int)MRPC_ENABLE_ASYNC,
           (unsigned)sizeof(mrpc_endpoint));

    mrpc_endpoint ep;
    mrpc_link link;
    test_link_t side;
    pipe_t rx;
    pipe_t tx;

    memset(&side, 0, sizeof(side));
    memset(&rx, 0, sizeof(rx));
    memset(&tx, 0, sizeof(tx));
    side.rx = &rx;
    side.tx = &tx;
    link.user = &side;

    mrpc_endpoint_init(&ep, "server", &link, &TEST_OPS);

    /* set_osal 在宏关闭时仍然存在且安全（只存指针，不生效） */
    mrpc_endpoint_set_osal(&ep, &FAKE_OSAL);
    mrpc_endpoint_set_osal_user(&ep, &side);
    mrpc_endpoint_set_async_timeout(&ep, 1000u);
    CHECK(ep.osal == &FAKE_OSAL, "set_osal 应只是存下指针");
    CHECK(ep.osal_user == &side, "set_osal_user 应只是存下指针");

    /* 塞一个请求帧 */
    {
        uint8_t payload[4] = {0x44u, 0x33u, 0x22u, 0x11u};
        uint8_t frame[MRPC_MAX_FRAME_SIZE];
        size_t n = mrpc_frame_build_ex(frame, sizeof(frame), MID_ASYNC, 9u, MRPC_MSG_REQUEST, 0u,
                                       payload, 4u);
        memcpy(rx.buf, frame, n);
        rx.len = n;
    }

    g_impl_called = 0;
    int rc = mrpc_endpoint_poll(&ep, NULL);
    CHECK(rc == MRPC_OK, "poll 应处理掉请求，得到 %d", rc);
    CHECK(g_impl_called == 1, "宏关闭时 async 方法应同步执行，得到 %d", g_impl_called);
    CHECK(side.sent_count == 1, "宏关闭时应同轮回一帧，得到 %d", side.sent_count);

    /* 响应内容必须与异步版一致（value + 1） */
    if (side.sent_count == 1) {
        mrpc_msg_type type;
        uint16_t method_id = 0;
        uint16_t req_id = 0;
        uint16_t payload_len = 0;
        CHECK(mrpc_frame_parse_header_ex(side.sent[0], &type, &method_id, &req_id, &payload_len,
                                         NULL) == 1,
              "响应帧头应可解析");
        CHECK(req_id == 9u, "响应 req_id 应一致，得到 %u", (unsigned)req_id);
        CHECK(payload_len == 4u, "响应载荷应为 4 字节，得到 %u", (unsigned)payload_len);
        if (payload_len == 4u) {
            uint32_t v = (uint32_t)side.sent[0][MRPC_FRAME_HEADER_SIZE] |
                         ((uint32_t)side.sent[0][MRPC_FRAME_HEADER_SIZE + 1] << 8) |
                         ((uint32_t)side.sent[0][MRPC_FRAME_HEADER_SIZE + 2] << 16) |
                         ((uint32_t)side.sent[0][MRPC_FRAME_HEADER_SIZE + 3] << 24);
            CHECK(v == 0x11223345u, "响应值应为 value+1，得到 %u", (unsigned)v);
        }
    }

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
