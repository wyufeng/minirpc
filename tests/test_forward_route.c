/*
 * minirpc - 转发响应原路返回回归测试（S-6）
 *
 * 缺陷 S-6：转发响应发回**错误的链路**。
 *
 * 架构设计（决策五）：
 *     上位机 → 端点A 收到请求(req_id=A)
 *       → 不是本地方法？ → 端点B 发出(req_id=B)，登记映射 A↔B
 *       → 端点B 响应(req_id=B) → 查映射表 → 还原为 A → **端点A 发回上位机**
 *
 * 早期实现的转发表只有 client_req_id / target_req_id / method_id / deadline_ms，
 * **没有宿主端点字段**；响应路径直接用「收到响应的那一端」的链路发出去
 * （src/minirpc.c 的 mrpc_dispatch_view）：
 *     return ep->ops->send_frame(ep->link, out, (uint16_t)n);
 * 而响应是从从核侧回来的，ep 就是从核端点 —— 于是响应被原路退回从核，
 * 上位机永远收不到。
 *
 * 复核实测（verification-report §2）：
 *     dispatch(RESPONSE, ep=slave_ep)
 *     host_link 发出 = 0 字节, slave_link 发出 = 14 字节
 *
 * 本测试按架构决策五的完整流程走一遍：
 *   1. 宿主端点 A 收到上位机的请求 → 转发到从核端点 B（帧出现在从核链路）
 *   2. 从核的响应回到 B → 断言响应出现在**宿主链路**，且没有退回从核链路
 *   3. 断言 req_id 被还原成上位机侧的那个
 *   4. 断言映射在响应后被摘除
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude tests/test_forward_route.c \
 *       src/minirpc.c src/minirpc_frame.c src/minirpc_link.c -o test_forward_route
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

#define MID_FWD 1u

typedef struct {
    uint32_t value;
} fwd_msg;

static int g_impl_called = 0;

static int fwd_decode(const uint8_t *buf, uint16_t len, void *args)
{
    memset(args, 0, sizeof(fwd_msg));
    if (len >= sizeof(fwd_msg)) {
        memcpy(args, buf, sizeof(fwd_msg));
    }
    return 0;
}

static int fwd_encode(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    if (cap < sizeof(fwd_msg)) {
        return -1;
    }
    memcpy(buf, result, sizeof(fwd_msg));
    *out_len = (uint16_t)sizeof(fwd_msg);
    return 0;
}

static int fwd_impl(const void *args, void *result)
{
    (void)args;
    g_impl_called++;
    if (result != NULL) {
        memset(result, 0, sizeof(fwd_msg));
    }
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_FWD, "T", "fwd",
        (uint16_t)sizeof(fwd_msg), (uint16_t)sizeof(fwd_msg), 1u, 1u,
        fwd_decode, fwd_encode,
        (uint16_t)sizeof(fwd_msg), (uint16_t)sizeof(fwd_msg),
        fwd_impl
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

/* ------------------------------------------------------------ 路由 */

/* 转发目标：从核端点 */
static mrpc_endpoint *g_route_target = NULL;

static int route_fn(uint16_t method_id, mrpc_forward_route *out_route)
{
    if (method_id != MID_FWD || g_route_target == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    out_route->target = g_route_target;
    out_route->target_method_id = method_id;
    return MRPC_OK;
}

/* ------------------------------------------------------------ 用例 */

/*
 * 完整转发流程：宿主端点收请求 → 转发 → 从核响应 → 响应原路回到宿主链路。
 */
static void test_forward_response_returns_to_host(void)
{
    printf("\n=== 用例 1：转发响应必须回到发起方链路（S-6） ===\n");

    test_link host_tl;
    test_link slave_tl;
    mrpc_link host_link;
    mrpc_link slave_link;
    mrpc_endpoint host_ep;
    mrpc_endpoint slave_ep;
    mrpc_forward_table fwd;

    memset(&host_tl, 0, sizeof(host_tl));
    memset(&slave_tl, 0, sizeof(slave_tl));
    host_link.user = &host_tl;
    slave_link.user = &slave_tl;

    mrpc_endpoint_init(&host_ep, "host", &host_link, &TEST_OPS);
    mrpc_endpoint_init(&slave_ep, "slave", &slave_link, &TEST_OPS);

    /* 宿主端点负责转发到从核端点 */
    g_route_target = &slave_ep;
    host_ep.route = route_fn;

    mrpc_forward_init(&fwd);

    /* 1) 上位机的请求（req_id = 7）到达宿主端点 */
    fwd_msg req_value;
    req_value.value = 0xA5A5A5A5u;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_FWD, 7u, MRPC_MSG_REQUEST, (const uint8_t *)&req_value,
                                (uint16_t)sizeof(req_value));
    CHECK(n > 0, "应能组出请求帧");

    int rc = mrpc_dispatch(&host_ep, &fwd, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "宿主端点分发应成功，得到 %d", rc);
    CHECK(slave_tl.tx_count == 1, "请求应被转发到从核链路，得到 %d", slave_tl.tx_count);
    CHECK(host_tl.tx_count == 0, "转发阶段宿主链路不应发出帧，得到 %d", host_tl.tx_count);

    /* 转发帧用的是**目标端点自己分配的 req_id**（与本端点空间独立） */
    mrpc_msg_type type;
    uint16_t mid = 0, rid = 0, plen = 0;
    CHECK(mrpc_frame_parse_header(slave_tl.tx, &type, &mid, &rid, &plen) == 1, "转发帧头应合法");
    CHECK(type == MRPC_MSG_REQUEST, "转发的应是请求帧");
    CHECK(rid != 7u, "转发帧的 req_id 应是目标端点自己分配的，得到 %u", (unsigned)rid);
    CHECK(mrpc_forward_lookup(&fwd, rid) == 7u, "转发表应登记了映射，得到 %u",
          (unsigned)mrpc_forward_lookup(&fwd, rid));
    CHECK(mrpc_forward_host(&fwd, rid) == &host_ep, "转发表应记录宿主端点");

    /* 2) 从核的响应（req_id = 目标端点的那个）到达从核端点 */
    fwd_msg resp_value;
    resp_value.value = 0x5A5A5A5Au;
    uint8_t resp_frame[MRPC_MAX_FRAME_SIZE];
    size_t rn = mrpc_frame_build(resp_frame, sizeof(resp_frame), MID_FWD, rid, MRPC_MSG_RESPONSE,
                                 (const uint8_t *)&resp_value, (uint16_t)sizeof(resp_value));
    CHECK(rn > 0, "应能组出响应帧");

    rc = mrpc_dispatch(&slave_ep, &fwd, resp_frame, (uint16_t)rn);
    CHECK(rc == MRPC_OK, "从核端点分发应成功，得到 %d", rc);

    /* 3) 断言：响应回到宿主链路（上位机侧），且没有原路退回从核链路 */
    CHECK(host_tl.tx_count == 1, "响应必须回到宿主链路，得到 %d", host_tl.tx_count);
    CHECK(slave_tl.tx_count == 1, "响应不得原路退回从核链路，得到 %d", slave_tl.tx_count);

    if (host_tl.tx_count == 1) {
        uint16_t hmid = 0, hrid = 0, hplen = 0;
        mrpc_msg_type htype;
        CHECK(mrpc_frame_parse_header(host_tl.tx, &htype, &hmid, &hrid, &hplen) == 1,
              "宿主链路上的帧头应合法");
        CHECK(htype == MRPC_MSG_RESPONSE, "应是响应帧");
        CHECK(hrid == 7u, "req_id 应被还原成上位机侧的 7，得到 %u", (unsigned)hrid);
        CHECK(hplen == sizeof(fwd_msg), "载荷长度应保持不变，得到 %u", (unsigned)hplen);
    }

    /* 4) 映射在响应后应被摘除 */
    CHECK(mrpc_forward_lookup(&fwd, rid) == 0u, "响应后映射应被摘除");

    g_route_target = NULL;
}

/*
 * 没有宿主信息的条目（老接口 mrpc_forward_add 登记的）→ 退回旧行为：
 * 从收到响应的那一端发出，至少不能崩、不能丢帧。
 */
static void test_forward_without_host_info(void)
{
    printf("\n=== 用例 2：没有宿主信息的映射条目 → 退回旧行为，不丢帧 ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;
    mrpc_forward_table fwd;

    memset(&tl, 0, sizeof(tl));
    link.user = &tl;
    mrpc_endpoint_init(&ep, "ep", &link, &TEST_OPS);
    mrpc_forward_init(&fwd);

    int rc = mrpc_forward_add(&fwd, 11u, 22u, MID_FWD, 0u, 1000u);
    CHECK(rc == MRPC_OK, "登记映射应成功，得到 %d", rc);
    CHECK(mrpc_forward_host(&fwd, 22u) == NULL, "老接口登记的条目没有宿主端点");

    fwd_msg value;
    value.value = 1u;
    uint8_t resp_frame[MRPC_MAX_FRAME_SIZE];
    size_t rn = mrpc_frame_build(resp_frame, sizeof(resp_frame), MID_FWD, 22u, MRPC_MSG_RESPONSE,
                                 (const uint8_t *)&value, (uint16_t)sizeof(value));
    rc = mrpc_dispatch(&ep, &fwd, resp_frame, (uint16_t)rn);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(tl.tx_count == 1, "没有宿主信息时仍应把响应发出去，得到 %d", tl.tx_count);
    if (tl.tx_count == 1) {
        uint16_t mid = 0, rid = 0, plen = 0;
        mrpc_msg_type type;
        CHECK(mrpc_frame_parse_header(tl.tx, &type, &mid, &rid, &plen) == 1, "帧头应合法");
        CHECK(rid == 11u, "req_id 应被还原，得到 %u", (unsigned)rid);
    }
}

int main(void)
{
    printf("minirpc 转发响应原路返回回归测试（S-6）\n");
    printf("=====================================\n");

    test_forward_response_returns_to_host();
    test_forward_without_host_info();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
