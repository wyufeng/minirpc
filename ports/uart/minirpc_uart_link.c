/*
 * minirpc - UART 链路实现（串口移植层）
 * 见 minirpc_uart_link.h 的设计说明。本文件不依赖任何 MCU 头文件。
 */
#include "minirpc_uart_link.h"

#include <string.h>

#include "minirpc_err.h"

/* ------------------------------------------------------------ 发送侧 */

static int uart_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    minirpc_uart_link *l = (minirpc_uart_link *)link->user;

    if (l == NULL || l->tx == NULL || frame == NULL || len == 0u) {
        return MRPC_ERR_DISPATCH;
    }
    /*
     * 整帧一次性交出。UART 没有「部分写」的概念（TXE 阻塞等即可），
     * 因此 flush_tx 无事可做，返回 OK。
     */
    l->tx(frame, len);
    l->stat_tx_frames++;
    return MRPC_OK;
}

/*
 * 字节流残留推送钩子：UART 发送是阻塞式全量写出，
 * 链路内部不存在待发缓冲，故为空实现。
 * 返回 MRPC_OK 让框架的 tick 流程照常推进。
 */
static int uart_flush_tx(mrpc_link *link)
{
    (void)link;
    return MRPC_OK;
}

static const mrpc_link_ops g_uart_ops = {
    uart_send_frame,
    NULL, /* on_view_consumed：帧已拷到 frame_buf，链路无需回收 */
    uart_flush_tx,
};

const mrpc_link_ops *minirpc_uart_link_ops(void)
{
    return &g_uart_ops;
}

/* ------------------------------------------------------------ 收帧侧 */

void minirpc_uart_link_init(minirpc_uart_link *l, minirpc_uart_tx_fn tx)
{
    if (l == NULL) {
        return;
    }
    memset(l, 0, sizeof(*l));
    l->link.user = l; /* 回指自身：send_frame 从 link->user 取上下文 */
    l->tx = tx;
    mrpc_frame_parser_init(&l->parser);
}

/*
 * 把解析器已交付的帧拷进 frame_buf。
 *
 * 必须在拿到 MRPC_PARSE_OK 的当轮立刻调用：解析器的交付区会在下一次
 * feed 入口被丢弃。
 */
static int uart_latch_delivered(minirpc_uart_link *l)
{
    size_t n = l->parser.delivered_len;

    if (n == 0u || n > MRPC_MAX_FRAME_SIZE) {
        return 0;
    }
    l->frame_len = (uint16_t)n;
    memcpy(l->frame_buf, l->parser.buf, n);
    l->has_frame = 1u;
    l->stat_rx_frames++;
    return 1;
}

int minirpc_uart_link_push(minirpc_uart_link *l, uint8_t byte)
{
    mrpc_parse_result pr;

    if (l == NULL) {
        return 0;
    }
    /* 上一帧还没被取走：拒绝喂入，避免覆盖视图（调用方应保证先取） */
    if (l->has_frame) {
        return 0;
    }

    pr = mrpc_frame_feed(&l->parser, &byte, 1u);
    if (pr == MRPC_PARSE_OK) {
        return uart_latch_delivered(l);
    }
    if (pr == MRPC_PARSE_CORRUPT) {
        l->stat_rx_corrupt++;
    }
    return 0;
}

int minirpc_uart_link_pull(minirpc_uart_link *l)
{
    mrpc_parse_result pr;

    if (l == NULL || l->has_frame) {
        return 0;
    }
    /*
     * feed(NULL, 0)：丢弃上一次已交付区，从缓冲区现有字节里再找一帧。
     * 上一帧已被 uart_latch_delivered 拷走，丢掉交付区是安全的。
     */
    pr = mrpc_frame_feed(&l->parser, NULL, 0u);
    if (pr == MRPC_PARSE_OK) {
        return uart_latch_delivered(l);
    }
    if (pr == MRPC_PARSE_CORRUPT) {
        l->stat_rx_corrupt++;
    }
    return 0;
}

int minirpc_uart_link_take_view(minirpc_uart_link *l, mrpc_frame_view *out)
{
    if (l == NULL || out == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    memset(out, 0, sizeof(*out));
    if (!l->has_frame) {
        return MRPC_ERR_TIMEOUT;
    }

    out->frame = l->frame_buf;
    out->frame_len = l->frame_len;
    out->payload = l->frame_buf + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = (uint16_t)(l->frame_len > MRPC_FRAME_HEADER_SIZE
                                      ? l->frame_len - MRPC_FRAME_HEADER_SIZE
                                      : 0u);
    /* 视图交出后允许继续喂入新字节：帧已存于 frame_buf，
     * 下一次 push 不会覆盖它（只有下一帧成帧才会）。
     * 为绝对安全，约定调用方在 dispatch 完成后才继续 push。 */
    l->has_frame = 0u;
    return MRPC_OK;
}
