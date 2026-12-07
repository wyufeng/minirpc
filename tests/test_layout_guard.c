/*
 * minirpc - 接收端 LAYOUT 帧协商校验回归测试（S-4）
 *
 * 缺陷 S-4：接收端无条件信任帧内 FLAG_LAYOUT，不校验协商状态。
 *
 * 早期实现的 decode_args：
 *     if ((flags & MRPC_FRAME_FLAG_LAYOUT) != 0u) {
 *         if (m->layout_args_size == 0 || payload_len != m->layout_args_size) {
 *             return MRPC_ERR_DECODE;
 *         }
 *         memcpy(args_buf, payload, m->layout_args_size);
 *         return MRPC_OK;
 *     }
 * flags 来自**收到的帧头**，是完全不可信的外部输入。发送侧是严谨的
 * （mrpc_codec_select 要求 negotiated ∧ layout_ok ∧ peer_caps），
 * 接收侧却完全不设防：从未握过手的对端、或双方布局已经不一致的对端，
 * 发来的 LAYOUT 帧仍被当作本机内存镜像解析，得到语义完全错误的参数。
 *
 * 修法：接收端用与发送侧**同一套判据**（mrpc_codec_select），
 *       不满足即拒绝（MRPC_ERR_DECODE）。
 *
 * 本测试覆盖：
 *   1. 未握手                → LAYOUT 帧必须被拒绝
 *   2. 已握手但布局不一致    → LAYOUT 帧必须被拒绝
 *   3. 已握手但对端无 LAYOUT 能力位 → LAYOUT 帧必须被拒绝
 *   4. 协商全部通过          → LAYOUT 帧必须被接受
 *   5. WIRE 帧不受影响（没握手也能正常处理普通请求）
 *   6. ONEWAY 的 LAYOUT 帧同样受检
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude tests/test_layout_guard.c \
 *       src/minirpc.c src/minirpc_frame.c src/minirpc_link.c -o test_layout_guard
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

#define MID_L 1u

typedef struct {
    uint32_t value;
} lay_msg;

static int g_impl_called = 0;

static int lay_decode(const uint8_t *buf, uint16_t len, void *args)
{
    memset(args, 0, sizeof(lay_msg));
    if (len >= sizeof(lay_msg)) {
        memcpy(args, buf, sizeof(lay_msg));
    }
    return 0;
}

static int lay_encode(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    if (cap < sizeof(lay_msg)) {
        return -1;
    }
    memcpy(buf, result, sizeof(lay_msg));
    *out_len = (uint16_t)sizeof(lay_msg);
    return 0;
}

static int lay_impl(const void *args, void *result)
{
    (void)args;
    g_impl_called++;
    if (result != NULL) {
        memset(result, 0, sizeof(lay_msg));
    }
    return MRPC_OK;
}

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_L, "T", "lay",
        (uint16_t)sizeof(lay_msg), (uint16_t)sizeof(lay_msg), 1u, 1u,
        lay_decode, lay_encode,
        (uint16_t)sizeof(lay_msg), (uint16_t)sizeof(lay_msg),
        lay_impl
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

/* ------------------------------------------------------------ 辅助 */

static int sent_error_code(const test_link *tl)
{
    mrpc_msg_type type;
    uint16_t mid = 0, rid = 0, plen = 0;
    if (!mrpc_frame_parse_header(tl->tx, &type, &mid, &rid, &plen)) {
        return 0x7FFF;
    }
    if (type != MRPC_MSG_ERROR || plen < 2) {
        return 0x7FFF;
    }
    return (int)(int16_t)((uint16_t)tl->tx[MRPC_FRAME_HEADER_SIZE] |
                           ((uint16_t)tl->tx[MRPC_FRAME_HEADER_SIZE + 1] << 8));
}

static void setup_ep(mrpc_endpoint *ep, mrpc_link *link)
{
    mrpc_endpoint_init(ep, "ep", link, &TEST_OPS);
}

/* ------------------------------------------------------------ 用例 */

/* 送一个 LAYOUT 请求帧，断言：被拒绝 / 被接受 */
static void run_layout_case(const char *desc, int negotiated, int layout_ok, uint8_t peer_caps,
                            int expect_accept)
{
    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;

    memset(&tl, 0, sizeof(tl));
    link.user = &tl;
    setup_ep(&ep, &link);

    ep.neg.negotiated = (uint8_t)(negotiated ? 1 : 0);
    ep.neg.layout_ok = (uint8_t)(layout_ok ? 1 : 0);
    ep.neg.peer_caps = peer_caps;

    lay_msg value;
    value.value = 0x11223344u;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), MID_L, 5u, MRPC_MSG_REQUEST,
                                   MRPC_FRAME_FLAG_LAYOUT, (const uint8_t *)&value, (uint16_t)sizeof(value));
    CHECK(n > 0, "%s：应能组出 LAYOUT 请求帧", desc);

    g_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "%s：分发本身不应报错，得到 %d", desc, rc);

    if (expect_accept) {
        CHECK(g_impl_called == 1, "%s：实现应被执行一次，得到 %d", desc, g_impl_called);
        CHECK(tl.tx_count == 1, "%s：应回一帧响应，得到 %d", desc, tl.tx_count);
        if (tl.tx_count == 1) {
            mrpc_msg_type type;
            uint16_t mid = 0, rid = 0, plen = 0;
            CHECK(mrpc_frame_parse_header(tl.tx, &type, &mid, &rid, &plen) == 1, "%s：帧头应合法",
                  desc);
            CHECK(type == MRPC_MSG_RESPONSE, "%s：应回响应帧", desc);
        }
    } else {
        CHECK(g_impl_called == 0, "%s：实现绝不能被执行，得到 %d", desc, g_impl_called);
        CHECK(tl.tx_count == 1, "%s：应回一帧错误响应，得到 %d", desc, tl.tx_count);
        CHECK(sent_error_code(&tl) == MRPC_ERR_DECODE, "%s：错误码应为 MRPC_ERR_DECODE(%d)，得到 %d",
              desc, MRPC_ERR_DECODE, sent_error_code(&tl));
    }
}

static void test_layout_requires_negotiation(void)
{
    printf("\n=== 用例 1：未握手的对端发 LAYOUT 帧 → 必须拒绝（S-4） ===\n");
    run_layout_case("未协商", 0, 0, 0u, 0);
}

static void test_layout_requires_layout_ok(void)
{
    printf("\n=== 用例 2：布局哈希不一致时收到 LAYOUT 帧 → 必须拒绝 ===\n");
    run_layout_case("布局不一致", 1, 0, MRPC_CAP_LAYOUT, 0);
}

static void test_layout_requires_peer_cap(void)
{
    printf("\n=== 用例 3：对端没有 LAYOUT 能力位 → 必须拒绝 ===\n");
    run_layout_case("对端无能力位", 1, 1, 0u, 0);
}

static void test_layout_accepted_when_negotiated(void)
{
    printf("\n=== 用例 4：协商全部通过 → LAYOUT 帧正常处理 ===\n");
    run_layout_case("协商通过", 1, 1, MRPC_CAP_LAYOUT, 1);
}

static void test_wire_unaffected(void)
{
    printf("\n=== 用例 5：WIRE 帧不受协商状态影响 ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;

    memset(&tl, 0, sizeof(tl));
    link.user = &tl;
    setup_ep(&ep, &link);

    lay_msg value;
    value.value = 0x55667788u;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_L, 6u, MRPC_MSG_REQUEST, (const uint8_t *)&value,
                                (uint16_t)sizeof(value));
    CHECK(n > 0, "应能组出 WIRE 请求帧");

    g_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(g_impl_called == 1, "实现应被执行一次，得到 %d", g_impl_called);
    CHECK(tl.tx_count == 1, "应回一帧响应，得到 %d", tl.tx_count);
}

static void test_oneway_layout_guard(void)
{
    printf("\n=== 用例 6：ONEWAY 的 LAYOUT 帧同样受检 ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_endpoint ep;

    memset(&tl, 0, sizeof(tl));
    link.user = &tl;
    setup_ep(&ep, &link);

    lay_msg value;
    value.value = 0x99AABBCCu;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), MID_L, 7u, MRPC_MSG_ONEWAY,
                                   MRPC_FRAME_FLAG_LAYOUT, (const uint8_t *)&value, (uint16_t)sizeof(value));
    CHECK(n > 0, "应能组出 ONEWAY 帧");

    g_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_ERR_DECODE, "未协商时 ONEWAY LAYOUT 帧应被拒绝，得到 %d", rc);
    CHECK(g_impl_called == 0, "实现绝不能被执行，得到 %d", g_impl_called);
}

int main(void)
{
    printf("minirpc 接收端 LAYOUT 协商校验回归测试（S-4）\n");
    printf("=====================================\n");

    test_layout_requires_negotiation();
    test_layout_requires_layout_ok();
    test_layout_requires_peer_cap();
    test_layout_accepted_when_negotiated();
    test_wire_unaffected();
    test_oneway_layout_guard();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
