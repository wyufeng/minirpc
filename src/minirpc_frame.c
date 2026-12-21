/*
 * minirpc - 帧格式层实现
 */

#include "minirpc_frame.h"

#include <string.h>

/*
 * 单帧上限至少要能容纳一个帧头。
 *
 * 注意：缓冲容量（MRPC_FRAME_BUF_SIZE）与单帧上限是两个独立的量，
 * 「帧超长」的判定按**单帧上限**算，不是按缓冲容量 ——
 * 缓冲比单帧大是常态（大缓冲是为了容下粘包），不能因此放宽帧长限制。
 */
MRPC_STATIC_ASSERT(MRPC_MAX_FRAME_SIZE >= (MRPC_FRAME_HEADER_SIZE + 1u),
                   "MRPC_MAX_FRAME_SIZE 至少要能容纳一个帧头");

/* 缓冲容量至少要能容纳一整帧，否则连单帧都装不下 */
MRPC_STATIC_ASSERT(MRPC_FRAME_BUF_SIZE >= MRPC_MAX_FRAME_SIZE,
                   "缓冲容量不能小于单帧上限");

/*
 * 帧头字段偏移必须首尾相接，正好铺满 12 字节帧头。
 *
 * 这些断言不是同义反复：帧头布局在 minirpc_frame.h 里是**六个独立的偏移常量**，
 * 而 MRPC_FRAME_HEADER_SIZE 是另一个独立常量。任何人加字段时只改偏移忘了改
 * 帧头大小（或反之），这里就会在编译期失败，而不是等到线上解析出乱帧。
 */
MRPC_STATIC_ASSERT((MRPC_OFF_MAGIC + 2u) == MRPC_OFF_VERSION, "帧头字段偏移必须首尾相接");
MRPC_STATIC_ASSERT((MRPC_OFF_VERSION + 1u) == MRPC_OFF_TYPE, "帧头字段偏移必须首尾相接");
MRPC_STATIC_ASSERT((MRPC_OFF_TYPE + 1u) == MRPC_OFF_METHOD_ID, "帧头字段偏移必须首尾相接");
MRPC_STATIC_ASSERT((MRPC_OFF_METHOD_ID + 2u) == MRPC_OFF_REQ_ID, "帧头字段偏移必须首尾相接");
MRPC_STATIC_ASSERT((MRPC_OFF_REQ_ID + 2u) == MRPC_OFF_LENGTH, "帧头字段偏移必须首尾相接");
MRPC_STATIC_ASSERT((MRPC_OFF_LENGTH + 2u) == MRPC_OFF_HDR_CRC, "帧头字段偏移必须首尾相接");
MRPC_STATIC_ASSERT((MRPC_OFF_HDR_CRC + 2u) == MRPC_FRAME_HEADER_SIZE, "帧头字段必须正好铺满帧头");

/*
 * payload 长度字段是 uint16：单帧 payload 上限必须装得进 16 位。
 *
 * 这条不是废话：长度字段写的是 uint16，MRPC_MAX_FRAME_SIZE 却是可以随意覆盖的
 * 编译期旋钮。调到 70000 时 length 字段会静默回绕，接收端按回绕后的长度解析，
 * 结果是彻底错位的帧——而且不会有任何编译错误。
 */
MRPC_STATIC_ASSERT((MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE) <= 0xFFFFu,
                   "payload 长度必须装得进帧头的 uint16 长度字段");

/*
 * 帧头的两个标志位（type 字节 bit7 = 编码标志、bit6 = 方向位）
 * 必须与帧类型掩码（低 6 位）互不重叠。
 *
 * 三者共用 type 字节：一旦重叠，要么 LAYOUT 帧的类型被解析成别的类型，
 * 要么方向位被吃掉（推送帧会被当成普通单向请求执行本地 impl）。
 * 编译期钉死。
 */
MRPC_STATIC_ASSERT((MRPC_FRAME_FLAG_LAYOUT & MRPC_FRAME_TYPE_MASK) == 0u,
                   "编码标志与帧类型掩码不得重叠");
MRPC_STATIC_ASSERT((MRPC_FRAME_FLAG_PUSH & MRPC_FRAME_TYPE_MASK) == 0u,
                   "方向位与帧类型掩码不得重叠");
MRPC_STATIC_ASSERT((MRPC_FRAME_FLAG_PUSH & MRPC_FRAME_FLAG_LAYOUT) == 0u,
                   "方向位与编码标志不得重叠");

uint16_t mrpc_crc16(const uint8_t *data, size_t length)
{
    uint32_t crc = MRPC_CRC16_INIT;
    size_t j;
    int i;

    if (data == NULL)
    {
        return (uint16_t)crc;
    }

    for (j = 0; j < length; ++j)
    {
        crc ^= (uint32_t)data[j] << 8;
        for (i = 0; i < 8; ++i)
        {
            uint32_t temp = crc << 1;
            if ((crc & 0x8000u) != 0u)
            {
                temp ^= 0x1021u;
            }
            crc = temp;
        }
    }
    return (uint16_t)crc;
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void wr_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

void mrpc_frame_parser_init(mrpc_frame_parser *p)
{
    if (p != NULL)
    {
        p->len = 0;
        p->delivered_len = 0;
    }
}

/* 检查 buf[pos..pos+12) 是否是一个合法帧头：magic 正确且 hdr_crc 匹配 */
static int header_valid(const uint8_t *buf, size_t pos)
{
    if (buf[pos] != MRPC_MAGIC0 || buf[pos + 1] != MRPC_MAGIC1)
    {
        return 0;
    }
    if (buf[pos + 2] != MRPC_VERSION)
    {
        return 0;
    }
    /* hdr_crc 覆盖帧头字节 [0, 10) */
    {
        uint16_t want = rd_u16(buf + pos + MRPC_OFF_HDR_CRC);
        uint16_t got = mrpc_crc16(buf + pos, MRPC_OFF_HDR_CRC);
        return (want == got) ? 1 : 0;
    }
}

/*
 * 把新字节追加进解析缓冲，必要时腾空间。
 *
 * 前提：调用方（mrpc_frame_feed）已经丢弃了「已交付区」，
 * 因此 buf[0 .. p->len) 就是**全部未处理字节**，与 Python 侧
 * FrameParser._buf 的内容逐字节相同。
 *
 * 溢出策略（与 Python 侧 FrameParser.feed 完全一致）：
 *   - 缓冲容量 = sizeof(buf) = MRPC_FRAME_BUF_SIZE。追加后若超容，
 *     **丢弃最旧的字节**，保留最新尾部。
 *   - 单次喂入本身就超过容量时，整段放不下，只保留该次数据的尾部。
 *
 * 关键不变式：任何分支都不得让 p->len 超过 sizeof(buf)，
 * 也不得让 memmove 的长度出现 size_t 下溢。
 */
static void parser_append(mrpc_frame_parser *p, const uint8_t *data, size_t len)
{
    const size_t cap = sizeof(p->buf);
    size_t drop;

    if (len > cap)
    {
        /*
         * 单次喂入超过整个缓冲：整段放不下，只保留尾部。
         * 与 Python 侧等价：Python 是「扩展后裁掉最旧字节、保留最新 max 字节」，
         * 当新数据本身就超过 max 时，结果就是新数据的尾部。
         */
        memcpy(p->buf, data + (len - cap), cap);
        p->len = cap;
        return;
    }

    if (p->len + len > cap)
    {
        /* 需要丢弃的字节数：保留最新的 cap 个字节 */
        drop = p->len + len - cap;

        /*
         * 不变式：drop <= p->len。
         * 因为 len <= cap，故 drop = p->len + len - cap <= p->len。
         * 这里仍然显式钳位一次：万一路径被改坏，也绝不允许 size_t 下溢
         * 变成一个巨大的 memmove 长度（这正是 S-2 的根因）。
         */
        if (drop > p->len)
        {
            drop = p->len;
        }

        memmove(p->buf, p->buf + drop, p->len - drop);
        p->len -= drop;
    }

    memcpy(p->buf + p->len, data, len);
    p->len += len;
}

mrpc_parse_result mrpc_frame_feed(mrpc_frame_parser *p, const uint8_t *data, size_t len)
{
    if (p == NULL)
    {
        return MRPC_PARSE_BAD;
    }
    if (len > 0 && data == NULL)
    {
        return MRPC_PARSE_BAD;
    }

    /*
     * 步骤 1：丢弃上一次已交付的帧。
     *
     * 契约：调用方必须在**下一次 feed 调用之前**把已交付的帧取走
     * （buf[0 .. delivered_len) 就是那一帧）。因此在下一次 feed 入口处，
     * 把这段已交付区丢掉、未处理区整体前移，让未处理区独占整个缓冲。
     *
     * 这样一来，「未处理区」的内容与容量语义就和 Python 侧的
     * FrameParser._buf 完全一致（Python 在吐出帧时就把帧从缓冲里删掉了），
     * 两端的溢出裁剪、粘包、半包行为才能逐字节对齐。
     */
    if (p->delivered_len > 0)
    {
        memmove(p->buf, p->buf + p->delivered_len, p->len - p->delivered_len);
        p->len -= p->delivered_len;
        p->delivered_len = 0;
    }

    /* 步骤 2：追加新字节（溢出裁剪策略见 parser_append） */
    if (len > 0)
    {
        parser_append(p, data, len);
    }

    /*
     * 步骤 3：扫描帧头。
     *
     * 下面的分支与 Python 侧 FrameParser.feed 逐条对应：
     *   - 找不到合法帧头 → 保留尾部至多 11 字节（可能是一半帧头）
     *   - 帧头合法但长度字段说帧超长 → 丢掉帧头及其之前的字节，重新扫描
     *   - 帧头合法但数据没收全（半包）→ 丢掉帧头之前的垃圾字节，保留半包
     *   - 数据收全 → 把整帧移到缓冲区头部交付，其余字节留待下次
     */
    for (;;)
    {
        size_t pos = 0;
        int found = 0;

        /* 在未处理区里逐字节找合法帧头（magic + version + hdr_crc 三重校验） */
        while (pos + MRPC_FRAME_HEADER_SIZE <= p->len)
        {
            if (header_valid(p->buf, pos))
            {
                found = 1;
                break;
            }
            pos++;
        }

        if (!found)
        {
            /*
             * 没有合法帧头：保留尾部可能是一半帧头的字节，其余丢弃。
             * 这样丢字节后能靠 magic+CRC 重新同步。
             */
            size_t keep = (p->len >= (MRPC_FRAME_HEADER_SIZE - 1u)) ? (MRPC_FRAME_HEADER_SIZE - 1u)
                                                                     : p->len;
            if (keep > 0)
            {
                memmove(p->buf, p->buf + p->len - keep, keep);
            }
            p->len = keep;
            return MRPC_PARSE_NEED_MORE;
        }

        {
            uint16_t payload_len = rd_u16(p->buf + pos + MRPC_OFF_LENGTH);
            size_t total = MRPC_FRAME_HEADER_SIZE + (size_t)payload_len;

            if (total > MRPC_MAX_FRAME_SIZE)
            {
                /*
                 * 长度字段说帧超长：帧头 CRC 通过说明这确实是合法帧头，
                 * 但 payload_len 不可信（或是恶意数据）。
                 *
                 * ⚠️ 判据是**单帧上限** MRPC_MAX_FRAME_SIZE，不是缓冲容量
                 * sizeof(p->buf)。缓冲比单帧大是常态（大缓冲是为了容下粘包），
                 * 若按缓冲容量判，一个 payload_len 略大于单帧上限的帧会被
                 * 误判为「合法但没收全」而永久卡在缓冲里 —— 帧永远吐不出来。
                 *
                 * 丢掉帧头**以及它之前的全部字节**，然后从新的缓冲区头部
                 * 重新扫描（与 Python 侧 `del self._buf[:pos + 1]` 一致）。
                 */
                memmove(p->buf, p->buf + pos + 1, p->len - (pos + 1));
                p->len -= (pos + 1);
                continue;
            }

            if (pos + total > p->len)
            {
                /*
                 * 半包：帧头合法但数据没收全。
                 * 丢掉帧头之前的垃圾字节，保留从帧头开始的半包。
                 */
                if (pos > 0)
                {
                    memmove(p->buf, p->buf + pos, p->len - pos);
                    p->len -= pos;
                }
                return MRPC_PARSE_NEED_MORE;
            }

            /* 完整帧：把它移到缓冲区头部交付 */
            {
                size_t rest = p->len - (pos + total);

                memmove(p->buf, p->buf + pos, total);
                if (rest > 0)
                {
                    memmove(p->buf + total, p->buf + pos + total, rest);
                }
                p->len = total + rest;
                p->delivered_len = total;
                return MRPC_PARSE_OK;
            }
        }
    }
}

size_t mrpc_frame_build(uint8_t *out, size_t out_cap, uint16_t method_id, uint16_t req_id,
                        mrpc_msg_type type, const uint8_t *payload, uint16_t payload_len)
{
    return mrpc_frame_build_ex(out, out_cap, method_id, req_id, type, 0u, payload, payload_len);
}

size_t mrpc_frame_build_ex(uint8_t *out, size_t out_cap, uint16_t method_id, uint16_t req_id,
                           mrpc_msg_type type, uint8_t flags, const uint8_t *payload,
                           uint16_t payload_len)
{
    if (out == NULL || out_cap < (size_t)MRPC_FRAME_HEADER_SIZE + payload_len)
    {
        return 0;
    }

    /*
     * payload 为 NULL 却声明了长度：载荷区无处可写。
     * 若继续组帧，调用方会把**未初始化的栈内存**当作载荷发上线，
     * 因此这里直接拒绝（返回 0）。
     */
    if (payload == NULL && payload_len > 0)
    {
        return 0;
    }

    out[MRPC_OFF_MAGIC] = MRPC_MAGIC0;
    out[MRPC_OFF_MAGIC + 1] = MRPC_MAGIC1;
    out[MRPC_OFF_VERSION] = MRPC_VERSION;
    /*
     * type 字节的位布局：bit7 = 编码标志，bit6 = 方向位，低 6 位 = 帧类型。
     * 两个标志位用同一个掩码透传（MRPC_FRAME_FLAGS_MASK），
     * 否则方向位会在组帧时被吃掉 —— 推送帧会退化成普通单向请求。
     */
    out[MRPC_OFF_TYPE] = (uint8_t)(((uint8_t)type & MRPC_FRAME_TYPE_MASK) |
                                   (flags & MRPC_FRAME_FLAGS_MASK));
    wr_u16(out + MRPC_OFF_METHOD_ID, method_id);
    wr_u16(out + MRPC_OFF_REQ_ID, req_id);
    wr_u16(out + MRPC_OFF_LENGTH, payload_len);
    wr_u16(out + MRPC_OFF_HDR_CRC, mrpc_crc16(out, MRPC_OFF_HDR_CRC));

    if (payload_len > 0)
    {
        /* payload 非空（上面已排除 NULL + 非零长度） */
        memcpy(out + MRPC_FRAME_HEADER_SIZE, payload, payload_len);
    }
    return (size_t)MRPC_FRAME_HEADER_SIZE + payload_len;
}

int mrpc_frame_parse_header(const uint8_t *frame, mrpc_msg_type *type, uint16_t *method_id,
                            uint16_t *req_id, uint16_t *payload_len)
{
    return mrpc_frame_parse_header_ex(frame, type, method_id, req_id, payload_len, NULL);
}

int mrpc_frame_parse_header_ex(const uint8_t *frame, mrpc_msg_type *type, uint16_t *method_id,
                               uint16_t *req_id, uint16_t *payload_len, uint8_t *flags)
{
    if (frame == NULL)
    {
        return 0;
    }
    if (frame[MRPC_OFF_MAGIC] != MRPC_MAGIC0 || frame[MRPC_OFF_MAGIC + 1] != MRPC_MAGIC1)
    {
        return 0;
    }
    if (frame[MRPC_OFF_VERSION] != MRPC_VERSION)
    {
        return 0;
    }
    if (mrpc_crc16(frame, MRPC_OFF_HDR_CRC) != rd_u16(frame + MRPC_OFF_HDR_CRC))
    {
        return 0;
    }
    if (type != NULL)
    {
        *type = (mrpc_msg_type)(frame[MRPC_OFF_TYPE] & MRPC_FRAME_TYPE_MASK);
    }
    if (flags != NULL)
    {
        /* 两个标志位（编码 + 方向）整字节透传，调用方按位判断 */
        *flags = (uint8_t)(frame[MRPC_OFF_TYPE] & MRPC_FRAME_FLAGS_MASK);
    }
    if (method_id != NULL)
    {
        *method_id = rd_u16(frame + MRPC_OFF_METHOD_ID);
    }
    if (req_id != NULL)
    {
        *req_id = rd_u16(frame + MRPC_OFF_REQ_ID);
    }
    if (payload_len != NULL)
    {
        *payload_len = rd_u16(frame + MRPC_OFF_LENGTH);
    }
    return 1;
}

const uint8_t *mrpc_frame_payload(const uint8_t *frame)
{
    if (frame == NULL)
    {
        return NULL;
    }
    return frame + MRPC_FRAME_HEADER_SIZE;
}
