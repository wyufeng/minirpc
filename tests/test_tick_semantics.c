/*
 * minirpc - tick 语义回归测试（poll 拆分成 on_frame / tick 之后）
 *
 * 覆盖任务书 §4.4「语义回归」三条：
 *
 *   1. MRPC_ASYNC_TICK=1：手动推进 now_ms 超过 deadline
 *      → 在途请求判超时、回 ERROR、槽位回收、完成回调被触发。
 *   2. MRPC_ASYNC_TICK=0：同样条件下**不**判超时（空桩生效）。
 *   3. mrpc_endpoint_on_frame() 调用后 on_view_consumed 被调用
 *      （SHM 链路槽位归还不回退）。
 *
 * 用例用**同一个源文件**在两种宏下编译，断言的方向随宏翻转：
 * 这正是「宏可关闭、关闭时行为可预期」的可核查证据。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude -DMRPC_ASYNC_TICK=1 \
 *       tests/test_tick_semantics.c src/minirpc.c src/minirpc_async.c \
 *       src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
 *       -o build/test_tick_semantics
 *   （把 -DMRPC_ASYNC_TICK=1 换成 0 得到空桩版本）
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

#define MID_PING 1u

typedef struct {
    uint32_t value;
} tick_msg;

/* ------------------------------------------------------------ 服务端方法表 */

static int ping_decode(const uint8_t *buf, uint16_t len, void *args)
{
    (void)buf;
    (void)len;
    memset(args, 0, sizeof(tick_msg));
    return 0;
}

static int ping_encode(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    (void)result;
    if (cap < sizeof(tick_msg)) {
        return -1;
    }
    memset(buf, 0, sizeof(tick_msg));
    *out_len = (uint16_t)sizeof(tick_msg);
    return 0;
}

static int ping_impl(const void *args, void *result)
{
    (void)args;
    memset(result, 0, sizeof(tick_msg));
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_PING, "T", "ping",
        (uint16_t)sizeof(tick_msg), (uint16_t)sizeof(tick_msg), 0u, 0u,
        ping_decode, ping_encode,
        (uint16_t)sizeof(tick_msg), (uint16_t)sizeof(tick_msg),
        ping_impl,
        0u /* async_capable */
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

static uint16_t tc_args_size(uint16_t method_id)
{
    (void)method_id;
    return (uint16_t)sizeof(tick_msg);
}

static int tc_encode_args(uint16_t method_id, const void *args, uint8_t *buf, uint16_t cap,
                          uint16_t *out_len)
{
    (void)method_id;
    (void)args;
    if (cap < sizeof(tick_msg)) {
        return MRPC_ERR_NO_SPACE;
    }
    memset(buf, 0, sizeof(tick_msg));
    *out_len = (uint16_t)sizeof(tick_msg);
    return MRPC_OK;
}

static int tc_decode_ret(uint16_t method_id, const uint8_t *payload, uint16_t len, void *ret,
                          uint16_t ret_cap)
{
    (void)method_id;
    (void)payload;
    (void)len;
    if (ret_cap < (uint16_t)sizeof(tick_msg)) {
        return MRPC_ERR_NO_SPACE;
    }
    memset(ret, 0, sizeof(tick_msg));
    return 0;
}

static uint16_t tc_ret_size(uint16_t method_id)
{
    (void)method_id;
    return (uint16_t)sizeof(tick_msg);
}

static uint8_t tc_layout_capable(uint16_t method_id)
{
    (void)method_id;
    return 0u;
}

static const mrpc_client_codec TICK_CODEC = {
    tc_args_size,
    tc_encode_args,
    tc_decode_ret,
    tc_ret_size,
    tc_layout_capable
};

/* ------------------------------------------------------------ 测试链路 */

typedef struct {
    int sent;
    int consumed; /* on_view_consumed 被调用次数 */
} tick_link;

static int tick_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    tick_link *tl = (tick_link *)link->user;
    (void)frame;
    (void)len;
    tl->sent++;
    return MRPC_OK;
}

static void tick_on_view_consumed(mrpc_link *link)
{
    tick_link *tl = (tick_link *)link->user;
    tl->consumed++;
}

static const mrpc_link_ops TICK_OPS = {
    tick_send_frame,
    tick_on_view_consumed,
    NULL /* flush_tx：无内部待发缓冲 */
};

/* ------------------------------------------------------------ 回调记录 */

static int g_cb_called = 0;
static int g_cb_status = 0;
static uint16_t g_cb_req_id = 0;

static void tick_call_cb(const mrpc_call_result *r)
{
    g_cb_called++;
    g_cb_status = r->status;
    g_cb_req_id = r->req_id;
}

/* ------------------------------------------------------------ 用例 1：超时语义 */

/*
 * MRPC_ASYNC_TICK=1：tick 推进时间 → 超过 deadline → 判超时 + 回收槽位。
 * MRPC_ASYNC_TICK=0：tick 是空桩 → 什么都不发生。
 */
static void test_tick_timeout_semantics(void)
{
    mrpc_endpoint ep;
    mrpc_link link;
    tick_link tl;
    tick_msg args;
    uint16_t req_id = 0;

    printf("\n=== 用例 1：tick 的超时语义（MRPC_ASYNC_TICK=%d） ===\n", MRPC_ASYNC_TICK);

    memset(&tl, 0, sizeof(tl));
    memset(&args, 0, sizeof(args));
    memset(&link, 0, sizeof(link));
    memset(&ep, 0, sizeof(ep));

    link.user = &tl;
    mrpc_endpoint_init_client(&ep, "tick-client", &link, &TICK_OPS, &TICK_CODEC);

    g_cb_called = 0;
    g_cb_status = 0;
    g_cb_req_id = 0;

    /* 发起一次 50ms 超时的调用（截止时刻 = ep->now_ms(0) + 50） */
    int rc = mrpc_call_async(&ep, MID_PING, &args, tick_call_cb, NULL, 50u, &req_id);
    CHECK(rc == MRPC_OK, "发起调用应成功，得到 %d", rc);
    CHECK(req_id != 0, "应分配出 req_id，得到 %u", (unsigned)req_id);
    CHECK(mrpc_client_inflight_count(&ep) == 1, "调用应在途，得到 %d",
          mrpc_client_inflight_count(&ep));

    /* 手动把时间推过 deadline（1000 > 50） */
    mrpc_endpoint_tick(&ep, 1000u);

#if MRPC_ASYNC_TICK
    CHECK(g_cb_called == 1, "TICK=1：超时应触发一次完成回调，得到 %d", g_cb_called);
    CHECK(g_cb_status == MRPC_ERR_TIMEOUT, "TICK=1：回调 status 应为 MRPC_ERR_TIMEOUT，得到 %d",
          g_cb_status);
    CHECK(g_cb_req_id == req_id, "TICK=1：回调 req_id 应一致，得到 %u", (unsigned)g_cb_req_id);
    CHECK(mrpc_client_inflight_count(&ep) == 0, "TICK=1：超时后在途表应清空，得到 %d",
          mrpc_client_inflight_count(&ep));
    CHECK(ep.now_ms == 1000u, "TICK=1：tick 应推进端点时钟，得到 %u", (unsigned)ep.now_ms);
#else
    CHECK(g_cb_called == 0, "TICK=0：空桩不得触发完成回调，得到 %d", g_cb_called);
    CHECK(mrpc_client_inflight_count(&ep) == 1, "TICK=0：在途表应保持不变，得到 %d",
          mrpc_client_inflight_count(&ep));
    CHECK(ep.now_ms == 0u, "TICK=0：空桩不得刷新端点时钟，得到 %u", (unsigned)ep.now_ms);
#endif
}

/* ------------------------------------------------------------ 用例 2：on_view_consumed */

/*
 * on_frame 之后视图必须归还：SHM 链路靠这个钩子释放槽位，
 * 漏调 = 槽位永久泄漏。
 */
static void test_on_frame_consumes_view(void)
{
    mrpc_endpoint ep;
    mrpc_link link;
    tick_link tl;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];

    printf("\n=== 用例 2：on_frame 必须调用 on_view_consumed ===\n");

    memset(&tl, 0, sizeof(tl));
    memset(&link, 0, sizeof(link));
    memset(&ep, 0, sizeof(ep));

    link.user = &tl;
    mrpc_endpoint_init(&ep, "tick-server", &link, &TICK_OPS);

    tick_msg args;
    memset(&args, 0, sizeof(args));
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_PING, 1u, MRPC_MSG_REQUEST,
                                (const uint8_t *)&args, (uint16_t)sizeof(args));
    CHECK(n > 0, "应能组出请求帧");

    mrpc_frame_view view;
    memset(&view, 0, sizeof(view));
    view.frame = frame;
    view.frame_len = (uint16_t)n;
    view.payload = mrpc_frame_payload(frame);
    view.payload_len = (uint16_t)sizeof(args);

    int rc = mrpc_endpoint_on_frame(&ep, NULL, &view);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(tl.consumed == 1, "on_view_consumed 应被调用一次，得到 %d", tl.consumed);
    CHECK(tl.sent == 1, "服务端应回一帧响应，得到 %d", tl.sent);
}

/* ------------------------------------------------------------ 用例 3：tick 不碰数据路径 */

/*
 * tick 只做时间驱动的事：它**不能**去取帧、也不能分发帧。
 * 这条用例确认「数据路径只由 on_frame 触发」这条分层边界。
 */
static void test_tick_does_not_dispatch(void)
{
    mrpc_endpoint ep;
    mrpc_link link;
    tick_link tl;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    tick_msg args;

    printf("\n=== 用例 3：tick 不得触发数据路径 ===\n");

    memset(&tl, 0, sizeof(tl));
    memset(&link, 0, sizeof(link));
    memset(&ep, 0, sizeof(ep));
    memset(&args, 0, sizeof(args));

    link.user = &tl;
    mrpc_endpoint_init(&ep, "tick-server", &link, &TICK_OPS);

    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_PING, 1u, MRPC_MSG_REQUEST,
                                (const uint8_t *)&args, (uint16_t)sizeof(args));
    CHECK(n > 0, "应能组出请求帧");
    (void)n;

    mrpc_endpoint_tick(&ep, 5000u);
    CHECK(tl.sent == 0, "tick 不应产生任何发送，得到 %d", tl.sent);
    CHECK(tl.consumed == 0, "tick 不应调用 on_view_consumed，得到 %d", tl.consumed);
}

int main(void)
{
    printf("minirpc tick 语义回归测试（on_frame / tick 分层）\n");
    printf("=====================================\n");
    printf("MRPC_ASYNC_TICK=%d\n", MRPC_ASYNC_TICK);

    test_tick_timeout_semantics();
    test_on_frame_consumes_view();
    test_tick_does_not_dispatch();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
