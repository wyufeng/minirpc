/*
 * minirpc - 编码协商回归测试（S-5）
 *
 * 缺陷 S-5：布局哈希 0 == 0 被判为「布局一致」。
 *
 * 根因（src/minirpc_link.c 的 mrpc_negotiation_on_hello）：
 *     neg->layout_ok = (neg->peer_layout_hash == neg->local_layout_hash) ? 1 : 0;
 * 布局哈希 0 的语义是「本端没有启用布局」（核心层不依赖生成代码，默认就是 0），
 * 两侧都是 0 说明**双方都没启用布局**，属于「不匹配」而不是「匹配」。
 * 早期版本把 0 == 0 判成一致，于是没接生成器的部署会意外走上 LAYOUT 字节直投，
 * 与 include/minirpc_link.h 的承诺（「传 0 就是 0 → 必然不一致 → 只走 WIRE」）完全相反。
 *
 * 复核实测（verification-report §2）：
 *     peer_hash=0 local_hash=0 -> layout_ok=1 negotiated=1
 *     codec_select(capable=1) = 1 (LAYOUT) => *** 走 LAYOUT（文档承诺应走 WIRE）***
 *
 * 本测试覆盖：
 *   1. 双方哈希都是 0          → 必须 WIRE（核心回归用例）
 *   2. 一方为 0、一方非 0      → 必须 WIRE
 *   3. 双方一致且非 0          → 必须 LAYOUT（防「一刀切降级」）
 *   4. 双方不一致              → 必须 WIRE
 *   5. 哈希一致但对端能力位没有 LAYOUT → 仍必须 WIRE（能力位是独立判据）
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude tests/test_negotiation.c \
 *       src/minirpc_link.c src/minirpc_frame.c -o test_negotiation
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

/* ------------------------------------------------------------ 握手载荷 */

static void build_hello_payload(uint8_t *payload, uint8_t caps, uint32_t hash)
{
    payload[0] = MRPC_VERSION;
    payload[1] = caps;
    payload[2] = (uint8_t)(hash & 0xFFu);
    payload[3] = (uint8_t)((hash >> 8) & 0xFFu);
    payload[4] = (uint8_t)((hash >> 16) & 0xFFu);
    payload[5] = (uint8_t)((hash >> 24) & 0xFFu);
}

/*
 * 走一次完整握手，检查协商结论与编码选择。
 *
 * expect_layout_ok：期望的 layout_ok
 * expect_codec：期望的编码选择
 */
static void check_handshake(uint32_t local_hash, uint32_t peer_hash, uint8_t peer_caps,
                            int expect_layout_ok, mrpc_codec expect_codec, const char *desc)
{
    mrpc_negotiation neg;
    test_link tl;
    mrpc_link link;

    memset(&tl, 0, sizeof(tl));
    link.user = &tl;

    mrpc_negotiation_init(&neg, local_hash);

    uint8_t payload[MRPC_HANDSHAKE_PAYLOAD_SIZE];
    build_hello_payload(payload, peer_caps, peer_hash);

    int rc = mrpc_negotiation_on_hello(&link, &TEST_OPS, &neg, payload, (uint16_t)sizeof(payload));
    CHECK(rc == MRPC_OK, "%s：握手处理应成功，得到 %d", desc, rc);
    CHECK(neg.negotiated == 1u, "%s：应标记为已协商", desc);
    CHECK(neg.peer_caps == peer_caps, "%s：对端能力位应被记录", desc);
    CHECK(neg.peer_layout_hash == peer_hash, "%s：对端布局哈希应被记录", desc);

    CHECK(neg.layout_ok == (uint8_t)(expect_layout_ok ? 1 : 0), "%s：layout_ok 应为 %d，得到 %u", desc,
          expect_layout_ok ? 1 : 0, (unsigned)neg.layout_ok);

    mrpc_codec codec = mrpc_codec_select(&neg, 1);
    CHECK(codec == expect_codec, "%s：编码应选 %s，得到 %s", desc,
          expect_codec == MRPC_CODEC_LAYOUT ? "LAYOUT" : "WIRE",
          codec == MRPC_CODEC_LAYOUT ? "LAYOUT" : "WIRE");

    /* 对称握手：本端必须回一帧 HELLO */
    CHECK(tl.tx_count == 1, "%s：应对称回一帧 HELLO，得到 %d", desc, tl.tx_count);
    if (tl.tx_count == 1) {
        mrpc_msg_type type;
        uint16_t mid = 0, rid = 0, plen = 0;
        CHECK(mrpc_frame_parse_header(tl.tx, &type, &mid, &rid, &plen) == 1, "%s：HELLO 帧头应合法",
              desc);
        CHECK(type == MRPC_MSG_HANDSHAKE, "%s：回的应是 HANDSHAKE 帧", desc);
        CHECK(plen == MRPC_HANDSHAKE_PAYLOAD_SIZE, "%s：握手载荷长度应为 %u，得到 %u", desc,
              (unsigned)MRPC_HANDSHAKE_PAYLOAD_SIZE, (unsigned)plen);
    }
}

/* ------------------------------------------------------------ 用例 */

static void test_hash_zero_both_sides(void)
{
    printf("\n=== 用例 1：双方布局哈希都是 0 → 必须走 WIRE（S-5 核心） ===\n");
    check_handshake(0u, 0u, MRPC_CAP_LAYOUT, 0, MRPC_CODEC_WIRE, "双方哈希为 0");
}

static void test_hash_zero_one_side(void)
{
    printf("\n=== 用例 2：只有一方哈希为 0 → 必须走 WIRE ===\n");
    check_handshake(0u, 0x1234u, MRPC_CAP_LAYOUT, 0, MRPC_CODEC_WIRE, "本地为 0");
    check_handshake(0x1234u, 0u, MRPC_CAP_LAYOUT, 0, MRPC_CODEC_WIRE, "对端为 0");
}

static void test_hash_equal(void)
{
    printf("\n=== 用例 3：双方哈希一致且非 0 → 允许 LAYOUT ===\n");
    check_handshake(0x1234u, 0x1234u, MRPC_CAP_LAYOUT, 1, MRPC_CODEC_LAYOUT, "哈希一致");
}

static void test_hash_mismatch(void)
{
    printf("\n=== 用例 4：双方哈希不一致 → 必须走 WIRE ===\n");
    check_handshake(0x1234u, 0x5678u, MRPC_CAP_LAYOUT, 0, MRPC_CODEC_WIRE, "哈希不一致");
}

static void test_peer_caps_missing(void)
{
    printf("\n=== 用例 5：哈希一致但对端没有 LAYOUT 能力位 → 仍走 WIRE ===\n");
    /* layout_ok 只反映哈希结论；能力位是独立判据，由 mrpc_codec_select 把关 */
    check_handshake(0x1234u, 0x1234u, 0u, 1, MRPC_CODEC_WIRE, "对端无 LAYOUT 能力");
}

static void test_default_endpoint_handshake(void)
{
    printf("\n=== 用例 6：默认端点（未显式给布局哈希）握手 → 走 WIRE ===\n");

    test_link tl;
    mrpc_link link;
    mrpc_negotiation neg;

    memset(&tl, 0, sizeof(tl));
    link.user = &tl;

    /* mrpc_endpoint_init() 内部就是 mrpc_negotiation_init(neg, 0) */
    mrpc_negotiation_init(&neg, 0u);
    CHECK(neg.local_layout_hash == 0u, "默认端点的本地布局哈希应为 0");

    uint8_t payload[MRPC_HANDSHAKE_PAYLOAD_SIZE];
    build_hello_payload(payload, MRPC_CAP_LAYOUT, 0u);

    int rc = mrpc_negotiation_on_hello(&link, &TEST_OPS, &neg, payload, (uint16_t)sizeof(payload));
    CHECK(rc == MRPC_OK, "握手处理应成功，得到 %d", rc);
    CHECK(neg.layout_ok == 0u, "默认端点握手后 layout_ok 应为 0，得到 %u",
          (unsigned)neg.layout_ok);
    CHECK(mrpc_codec_select(&neg, 1) == MRPC_CODEC_WIRE, "默认端点必须走 WIRE");
}

int main(void)
{
    printf("minirpc 编码协商回归测试（S-5）\n");
    printf("=====================================\n");

    test_hash_zero_both_sides();
    test_hash_zero_one_side();
    test_hash_equal();
    test_hash_mismatch();
    test_peer_caps_missing();
    test_default_endpoint_handshake();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
