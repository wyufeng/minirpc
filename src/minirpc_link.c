/*
 * minirpc - 传输层与编码协商实现
 *
 * 三部分：
 *   1. 握手（HELLO）：对称，双方都主动发一次，交换能力位与布局哈希。
 *   2. 协商结果：布局哈希一致 → 该链路允许 LAYOUT；否则降级 WIRE。
 *   3. 编码选择：方法侧可行性 × 链路侧许可，合取。
 */

#include "minirpc_link.h"

#include "minirpc_err.h"

#include <string.h>

/*
 * 握手载荷必须装得进一个标准帧。
 *
 * send_hello 组的是「帧头 + 6 字节握手载荷」；如果 MRPC_MAX_FRAME_SIZE 小到
 * 装不下，对端按协议解析就会把它当成非法帧 —— 而本端却以为握手发出去了。
 * 这里在编译期钉死。
 */
MRPC_STATIC_ASSERT((MRPC_HANDSHAKE_PAYLOAD_SIZE + MRPC_FRAME_HEADER_SIZE) <= MRPC_MAX_FRAME_SIZE,
                   "握手载荷必须装得进一个标准帧");

/* ------------------------------------------------------------ 协商状态 */

void mrpc_negotiation_init(mrpc_negotiation *neg, uint32_t local_layout_hash)
{
    if (neg == NULL)
    {
        return;
    }
    memset(neg, 0, sizeof(*neg));
    neg->local_layout_hash = local_layout_hash;
}

/* ------------------------------------------------------------ 握手 */

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/*
 * 发一帧 HELLO。method_id 固定 0（握手不指向任何方法）。
 * flags 恒为 0：握手帧本身恒为 WIRE 语义，没有歧义。
 */
static int send_hello(mrpc_link *link, const mrpc_link_ops *ops, mrpc_negotiation *neg)
{
    uint8_t payload[MRPC_HANDSHAKE_PAYLOAD_SIZE];
    uint8_t frame[MRPC_FRAME_HEADER_SIZE + MRPC_HANDSHAKE_PAYLOAD_SIZE];

    if (ops == NULL || ops->send_frame == NULL)
    {
        return MRPC_ERR_DISPATCH;
    }

    payload[0] = MRPC_VERSION;
    payload[1] = (uint8_t)(MRPC_CAP_LAYOUT | 0x00u);
    wr_u32(payload + 2, neg->local_layout_hash);

    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), 0u, 0u, MRPC_MSG_HANDSHAKE, 0u, payload,
                                   (uint16_t)sizeof(payload));
    if (n == 0)
    {
        return MRPC_ERR_ENCODE;
    }
    /*
     * 优先走端点注入的发送旁路（异步开启时 = 端点发送队列）。
     * 没有旁路时用 ops->send_frame（同步框架的默认行为）。
     */
    if (neg->tx_send != NULL)
    {
        return neg->tx_send(neg, frame, (uint16_t)n);
    }
    return ops->send_frame(link, frame, (uint16_t)n);
}

int mrpc_negotiation_send_hello(mrpc_link *link, const mrpc_link_ops *ops, mrpc_negotiation *neg)
{
    if (neg == NULL)
    {
        return MRPC_ERR_DISPATCH;
    }
    if (neg->hello_sent)
    {
        return MRPC_OK; /* 幂等 */
    }
    int rc = send_hello(link, ops, neg);
    if (rc == MRPC_OK)
    {
        neg->hello_sent = 1;
    }
    return rc;
}

int mrpc_negotiation_on_hello(mrpc_link *link, const mrpc_link_ops *ops, mrpc_negotiation *neg,
                              const uint8_t *payload, uint16_t len)
{
    if (neg == NULL || payload == NULL)
    {
        return MRPC_ERR_DISPATCH;
    }
    if (len < MRPC_HANDSHAKE_PAYLOAD_SIZE)
    {
        return MRPC_ERR_BAD_FRAME;
    }

    neg->peer_caps = payload[1];
    neg->peer_layout_hash = rd_u32(payload + 2);
    neg->negotiated = 1;

    /*
     * 布局哈希一致 → 允许 LAYOUT。
     * 不一致 → layout_ok = 0，降级 WIRE。
     *
     * 关键：这里**不拒服务**。布局不一致只是"优化不可用"，不是"功能不可用"；
     * WIRE 路径永远可用。若这里选择拒服务，一端固件升级就会瘫痪整条链路。
     *
     * 哈希 0 = 「本端没有启用布局」（核心层不依赖生成代码，默认就是 0）。
     * 因此 **0 必须显式判为不一致**：两侧都是 0 说明双方都没启用布局，
     * 属于"不匹配"而不是"匹配"。早先只比较相等，把 0 == 0 判成一致，
     * 于是没接生成器的部署会意外走上 LAYOUT 字节直投（与文档承诺相反，见 S-5）。
     */
    neg->layout_ok = (neg->peer_layout_hash != 0u && neg->local_layout_hash != 0u &&
                      neg->peer_layout_hash == neg->local_layout_hash)
                         ? 1u
                         : 0u;

    /* 对称握手：尚未回应过则回一个 HELLO */
    if (!neg->hello_acked)
    {
        neg->hello_acked = 1;
        if (!neg->hello_sent)
        {
            neg->hello_sent = 1;
        }
        return send_hello(link, ops, neg);
    }
    return MRPC_OK;
}

/* ------------------------------------------------------------ 编码选择 */

mrpc_codec mrpc_codec_select(const mrpc_negotiation *neg, int method_layout_capable)
{
    if (neg == NULL || !method_layout_capable)
    {
        return MRPC_CODEC_WIRE;
    }
    if (!neg->negotiated || !neg->layout_ok)
    {
        return MRPC_CODEC_WIRE;
    }
    if ((neg->peer_caps & MRPC_CAP_LAYOUT) == 0u)
    {
        return MRPC_CODEC_WIRE;
    }
    return MRPC_CODEC_LAYOUT;
}
