/*
 * minirpc - 异步能力关闭时（MRPC_ENABLE_ASYNC=0）的行为与尺寸自检
 *
 * 对应设计契约 §9.2 的 T15「宏=0 产物等价」与验收标准 A2。
 *
 * 本用例在**宏关闭**下编译：
 *   - 异步运行时**完全不编入**（src/minirpc_async.c 里没有异步实现的符号，
 *     只有 3 个「直发等价」桩函数，见下）；
 *   - 端点上**没有**在途表 / 发送队列 / 引用计数字段（零内存成本）；
 *   - 但 mrpc_async_pool_init() / mrpc_async_pool_shutdown() 等 API **仍然存在**
 *     且安全（只存指针，不生效），因此上层代码不需要条件编译；
 *   - 标记了 async_capable 的方法**同步执行**，行为与异步版完全等价。
 *
 * 关于「产物等价」的可核查证据：
 *   - 端点尺寸：宏开启比宏关闭多出 flights[] + txq[] + 引用计数字段；
 *     门禁（tools/compile.sh）会对比两个数字，确认异步字段**只在宏开启时存在**。
 *   - 符号：宏关闭的产物里**没有**异步实现的符号
 *     （mrpc_async_submit / mrpc_async_process / mrpc_async_pool_init ...）。
 *     注意 mrpc_async_tx_send / mrpc_async_tx_flush / mrpc_async_req_id_in_use
 *     这三个是「宏关闭时的直发等价桩」，必须存在 —— minirpc.c 的发送路径
 *     无条件调用它们（不这么做就要在发送路径上写一堆 #if）。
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

/*
 * 链路取帧（**不是** vtable 成员）：poll 被删掉后收帧责任回到测试。
 */
static int test_link_take_frame(mrpc_link *link, mrpc_frame_view *out)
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
    NULL, /* on_view_consumed：内存链路无槽位归还 */
    NULL  /* flush_tx：无内部待发缓冲 */
};

/* ------------------------------------------------------------ 假 OSAL */

/*
 * 宏关闭时框架**不会**用这个 OSAL（异步路径整段不编入）。
 * 这里保留一份只为验证「mrpc_async_pool_init() 在宏关闭时仍然安全」。
 */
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
    (void)user;
    return MRPC_OK;
}

static int fake_notify_wait(void *user, uint32_t timeout_ms)
{
    (void)user;
    (void)timeout_ms;
    return MRPC_ERR_TIMEOUT;
}

static const mrpc_osal_ops FAKE_OSAL = {
    fake_lock,
    fake_unlock,
    NULL,
    fake_notify_post,
    fake_notify_wait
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

    /*
     * 全局池 API 在宏关闭时仍然存在且安全：
     * 只存指针，不生效（不会真的起 worker，也不会真的入队）。
     */
    CHECK(mrpc_async_pool_init(&FAKE_OSAL, &side) == MRPC_OK, "宏关闭时 pool_init 应安全返回");
    CHECK(mrpc_async_pool_ready() == 0, "宏关闭时池永远不应就绪");
    mrpc_async_pool_shutdown();

    mrpc_endpoint_set_async_timeout(&ep, 1000u);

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
    mrpc_frame_view view;
    memset(&view, 0, sizeof(view));
    int rc = test_link_take_frame(&link, &view);
    CHECK(rc == MRPC_OK, "取帧应成功，得到 %d", rc);
    if (rc == MRPC_OK) {
        rc = mrpc_endpoint_on_frame(&ep, NULL, &view);
    }
    CHECK(rc == MRPC_OK, "on_frame 应处理掉请求，得到 %d", rc);
    mrpc_endpoint_tick(&ep, ep.now_ms);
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
