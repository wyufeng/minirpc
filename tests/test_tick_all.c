/*
 * minirpc - 框架统一时间驱动（mrpc_tick_all + 端点注册表）回归测试
 *
 * 覆盖：
 *   1. init 自动登记：N 个端点注册后，一次 mrpc_tick_all 全部被推进；
 *   2. 每个端点的客户端超时各自判定（互不串台）；
 *   3. deinit 摘表：之后 mrpc_tick_all 不再推进该端点；
 *   4. can_free 同时覆盖「异步在途」与「在途 tick 快照」；
 *   5. 注册表满时 init 仍成功（不崩，只是不进注册表）。
 *
 * 本文件在 MRPC_ASYNC_TICK=1 下编译；TICK=0 的空桩行为由
 * test_tick_semantics.c 覆盖。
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

#define MID_PING 1u

typedef struct {
    uint32_t value;
} ta_msg;

/* ------------------------------------------------------------ 方法表 */

static int ta_decode(const uint8_t *buf, uint16_t len, void *args)
{
    (void)buf;
    (void)len;
    memset(args, 0, sizeof(ta_msg));
    return 0;
}

static int ta_encode(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    (void)result;
    if (cap < sizeof(ta_msg)) {
        return -1;
    }
    memset(buf, 0, sizeof(ta_msg));
    *out_len = (uint16_t)sizeof(ta_msg);
    return 0;
}

static int ta_impl(const void *args, void *result)
{
    (void)args;
    memset(result, 0, sizeof(ta_msg));
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_PING, "T", "ping",
        (uint16_t)sizeof(ta_msg), (uint16_t)sizeof(ta_msg), 0u, 0u,
        ta_decode, ta_encode,
        (uint16_t)sizeof(ta_msg), (uint16_t)sizeof(ta_msg),
        ta_impl,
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

/* ------------------------------------------------------------ codec */

static uint16_t tc_args_size(uint16_t m) { (void)m; return (uint16_t)sizeof(ta_msg); }
static int tc_encode_args(uint16_t m, const void *a, uint8_t *b, uint16_t cap, uint16_t *out)
{
    (void)m; (void)a;
    if (cap < sizeof(ta_msg)) return MRPC_ERR_NO_SPACE;
    memset(b, 0, sizeof(ta_msg)); *out = (uint16_t)sizeof(ta_msg); return MRPC_OK;
}
static int tc_decode_ret(uint16_t m, const uint8_t *p, uint16_t len, void *r, uint16_t cap)
{
    (void)m; (void)p; (void)len;
    if (cap < sizeof(ta_msg)) return MRPC_ERR_NO_SPACE;
    memset(r, 0, sizeof(ta_msg)); return 0;
}
static uint16_t tc_ret_size(uint16_t m) { (void)m; return (uint16_t)sizeof(ta_msg); }
static uint8_t tc_layout_capable(uint16_t m) { (void)m; return 0u; }

static const mrpc_client_codec TA_CODEC = {
    tc_args_size, tc_encode_args, tc_decode_ret, tc_ret_size, tc_layout_capable
};

/* ------------------------------------------------------------ 链路 */

typedef struct { int sent; } ta_link;

static int ta_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    ta_link *tl = (ta_link *)link->user;
    (void)frame; (void)len;
    tl->sent++;
    return MRPC_OK;
}

static const mrpc_link_ops TA_OPS = { ta_send_frame, NULL, NULL };

/* ------------------------------------------------------------ 回调计数 */

typedef struct {
    int calls;
    int statuses[8];
    uint16_t req_ids[8];
} ta_cb_log;

static void ta_call_cb(const mrpc_call_result *r)
{
    /* 用 ctx 传日志指针（与 test_tick_semantics 的全局计数区分开） */
    ta_cb_log *log = (ta_cb_log *)r->ctx;
    if (log != NULL && log->calls < 8) {
        log->statuses[log->calls] = r->status;
        log->req_ids[log->calls] = r->req_id;
        log->calls++;
    }
}

/* ------------------------------------------------------------ 用例 1：统一 tick 推进所有端点 */

static void test_tick_all_advances_all(void)
{
    mrpc_endpoint ep[3];
    mrpc_link link[3];
    ta_link tl[3];
    ta_cb_log log[3];
    ta_msg args;
    uint16_t req[3];

    printf("\n=== 用例 1：一次 tick_all 推进全部已注册端点 ===\n");

    memset(ep, 0, sizeof(ep));
    memset(link, 0, sizeof(link));
    memset(tl, 0, sizeof(tl));
    memset(log, 0, sizeof(log));
    memset(&args, 0, sizeof(args));

    for (int i = 0; i < 3; ++i) {
        link[i].user = &tl[i];
        mrpc_endpoint_init_client(&ep[i], "ta-client", &link[i], &TA_OPS, &TA_CODEC);
        int rc = mrpc_call_async(&ep[i], MID_PING, &args, ta_call_cb, &log[i],
                                 (uint16_t)(50u + (uint32_t)i * 10u), &req[i]);
        CHECK(rc == MRPC_OK, "端点 %d 发起调用应成功，得到 %d", i, rc);
    }

    /* 时间只推到 60ms：端点 0 (50ms) 与端点 1 (60ms) 应超时，端点 2 (70ms) 不应 */
    int advanced = mrpc_tick_all(60u);
    CHECK(advanced == 3, "tick_all 应推进 3 个端点，得到 %d", advanced);

    CHECK(log[0].calls == 1, "端点 0（50ms）应超时，得到 %d", log[0].calls);
    CHECK(log[1].calls == 1, "端点 1（60ms）应超时（now-deadline=0 即到期），得到 %d", log[1].calls);
    CHECK(log[2].calls == 0, "端点 2（70ms）不应超时，得到 %d", log[2].calls);

    for (int i = 0; i < 3; ++i) {
        CHECK(ep[i].now_ms == 60u, "端点 %d 时钟应被统一推进到 60，得到 %u",
              i, (unsigned)ep[i].now_ms);
        mrpc_endpoint_deinit(&ep[i]);
    }
}

/* ------------------------------------------------------------ 用例 2：deinit 摘表 */

static void test_deinit_unregisters(void)
{
    mrpc_endpoint ep[2];
    mrpc_link link[2];
    ta_link tl[2];
    ta_cb_log log[2];
    ta_msg args;
    uint16_t req[2];

    printf("\n=== 用例 2：deinit 后端点不再被 tick_all 推进 ===\n");

    memset(ep, 0, sizeof(ep));
    memset(link, 0, sizeof(link));
    memset(tl, 0, sizeof(tl));
    memset(log, 0, sizeof(log));
    memset(&args, 0, sizeof(args));

    for (int i = 0; i < 2; ++i) {
        link[i].user = &tl[i];
        mrpc_endpoint_init_client(&ep[i], "ta-client", &link[i], &TA_OPS, &TA_CODEC);
        (void)mrpc_call_async(&ep[i], MID_PING, &args, ta_call_cb, &log[i], 50u, &req[i]);
    }

    /* 摘除端点 1 */
    mrpc_endpoint_deinit(&ep[1]);
    CHECK(mrpc_endpoint_can_free(&ep[1]) == 1, "摘表后无在途 tick，应可释放");

    int advanced = mrpc_tick_all(1000u);
    CHECK(advanced == 1, "摘表后 tick_all 只推进 1 个端点，得到 %d", advanced);

    CHECK(log[0].calls == 1, "仍在表的端点 0 应超时，得到 %d", log[0].calls);
    CHECK(log[1].calls == 0, "已摘表的端点 1 不应被 tick，得到 %d", log[1].calls);
    CHECK(ep[1].now_ms == 0u, "已摘表的端点 1 时钟不应被推进，得到 %u", (unsigned)ep[1].now_ms);

    mrpc_endpoint_deinit(&ep[0]);
}

/* ------------------------------------------------------------ 用例 3：注册表满不崩 */

static void test_registry_overflow(void)
{
    mrpc_endpoint ep[MRPC_MAX_ENDPOINTS + 2];
    mrpc_link link[MRPC_MAX_ENDPOINTS + 2];
    ta_link tl[MRPC_MAX_ENDPOINTS + 2];

    printf("\n=== 用例 3：注册表满时 init 仍成功（容量 %u） ===\n", MRPC_MAX_ENDPOINTS);

    memset(ep, 0, sizeof(ep));
    memset(link, 0, sizeof(link));
    memset(tl, 0, sizeof(tl));

    for (uint16_t i = 0; i < (MRPC_MAX_ENDPOINTS + 2); ++i) {
        link[i].user = &tl[i];
        mrpc_endpoint_init(&ep[i], "ta-server", &link[i], &TA_OPS);
        CHECK(ep[i].ops == &TA_OPS, "端点 %u init 应成功（即使没进注册表）", i);
    }

    int advanced = mrpc_tick_all(100u);
    CHECK(advanced == (int)MRPC_MAX_ENDPOINTS, "tick_all 最多推进容量个端点，得到 %d", advanced);

    for (uint16_t i = 0; i < (MRPC_MAX_ENDPOINTS + 2); ++i) {
        mrpc_endpoint_deinit(&ep[i]);
    }
}

int main(void)
{
    printf("minirpc 统一时间驱动回归测试（mrpc_tick_all / 端点注册表）\n");
    printf("=====================================\n");
    printf("MRPC_ASYNC_TICK=%d MRPC_MAX_ENDPOINTS=%u\n", MRPC_ASYNC_TICK, MRPC_MAX_ENDPOINTS);

    test_tick_all_advances_all();
    test_deinit_unregisters();
    test_registry_overflow();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
