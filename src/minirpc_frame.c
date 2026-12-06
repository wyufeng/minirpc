/*
 * minirpc - 帧格式层实现
 */

#include "minirpc_frame.h"

#include <string.h>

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
        p->pos = 0;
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

mrpc_parse_result mrpc_frame_feed(mrpc_frame_parser *p, const uint8_t *data, size_t len)
{
    if (p == NULL)
    {
        return MRPC_PARSE_BAD;
    }

    /* 追加新字节 */
    if (len > 0)
    {
        if (data == NULL)
        {
            return MRPC_PARSE_BAD;
        }
        if (p->len + len > sizeof(p->buf))
        {
            /*
             * 缓冲溢出：先把已消费的部分（buf[0 .. pos)）丢掉，
             * 给新数据腾地方；仍然不够才截断最旧的数据。
             */
            if (p->pos > 0)
            {
                memmove(p->buf, p->buf + p->pos, p->len - p->pos);
                p->len -= p->pos;
                p->pos = 0;
            }
            if (p->len + len > sizeof(p->buf))
            {
                size_t drop = p->len + len - sizeof(p->buf);
                memmove(p->buf, p->buf + drop, p->len - drop);
                p->len -= drop;
            }
        }
        memcpy(p->buf + p->len, data, len);
        p->len += len;
    }

    /* 从未处理的位置开始扫帧头 */
    for (;;)
    {
        size_t pos = p->pos;
        int found = 0;

        /* 在未处理的区间里找合法帧头 */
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
            size_t avail = p->len - p->pos;
            size_t keep = (avail >= (MRPC_FRAME_HEADER_SIZE - 1u)) ? (MRPC_FRAME_HEADER_SIZE - 1u)
                                                                    : avail;
            if (keep > 0)
            {
                memmove(p->buf, p->buf + p->len - keep, keep);
            }
            p->len = keep;
            p->pos = 0;
            return MRPC_PARSE_NEED_MORE;
        }

        {
            uint16_t payload_len = rd_u16(p->buf + pos + MRPC_OFF_LENGTH);
            size_t total = MRPC_FRAME_HEADER_SIZE + (size_t)payload_len;

            if (total > sizeof(p->buf))
            {
                /*
                 * 长度字段说帧超长：帧头 CRC 通过说明这确实是合法帧头，
                 * 但 payload_len 不可信（或是恶意数据）。丢弃这个帧头，
                 * 继续往后找。
                 */
                p->pos = pos + 1;
                continue;
            }

            if (pos + total > p->len)
            {
                /* 半包：帧头合法但数据没收全。保留从 pos 起的全部字节。 */
                if (pos > p->pos)
                {
                    memmove(p->buf + p->pos, p->buf + pos, p->len - pos);
                    p->len -= (pos - p->pos);
                }
                p->pos = 0;
                return MRPC_PARSE_NEED_MORE;
            }

            /* 完整帧：把它移到缓冲区头部 */
            if (pos > 0)
            {
                memmove(p->buf, p->buf + pos, total);
            }

            /*
             * 帧之后的剩余字节（下一帧的前缀）紧跟在当前帧后面保留，
             * pos 指向它们——下一次调用从这里继续扫，不会重复返回当前帧。
             */
            size_t rest = p->len - (pos + total);
            if (rest > 0)
            {
                memmove(p->buf + total, p->buf + pos + total, rest);
            }
            p->len = total + rest;
            p->pos = total;

            /*
             * payload CRC 校验。设计上前 10 字节已有 hdr_crc 保护，
             * payload 本身不再重复校验——若需要可由上层做。
             * 这里保持帧层轻量，损坏检测交给上层或链路层。
             */
            return MRPC_PARSE_OK;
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

    out[MRPC_OFF_MAGIC] = MRPC_MAGIC0;
    out[MRPC_OFF_MAGIC + 1] = MRPC_MAGIC1;
    out[MRPC_OFF_VERSION] = MRPC_VERSION;
    /* type 低 7 位是帧类型，bit7 是编码标志 */
    out[MRPC_OFF_TYPE] = (uint8_t)(((uint8_t)type & MRPC_FRAME_TYPE_MASK) |
                                   (flags & MRPC_FRAME_FLAG_LAYOUT));
    wr_u16(out + MRPC_OFF_METHOD_ID, method_id);
    wr_u16(out + MRPC_OFF_REQ_ID, req_id);
    wr_u16(out + MRPC_OFF_LENGTH, payload_len);
    wr_u16(out + MRPC_OFF_HDR_CRC, mrpc_crc16(out, MRPC_OFF_HDR_CRC));

    if (payload_len > 0 && payload != NULL)
    {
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
        *flags = (uint8_t)(frame[MRPC_OFF_TYPE] & MRPC_FRAME_FLAG_LAYOUT);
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
