/*
 * minirpc - UART 链路实现（串口移植层）
 *
 * 与 bsd_socket 的分工完全一致，只换字节来源：
 *   TCP   → recv() 拉字节（非阻塞 + 超时）
 *   UART  → 由应用把收到的字节 push 进来（中断里存环形缓冲，或主循环轮询读 DR）
 *
 * 为什么这一层在 ports/ 下，且**不碰任何寄存器**
 * --------------------------------------------
 * 链路层只需要「把一段字节发出去」这一件事，寄存器细节属于板级支持。
 * 因此发送通过 tx 回调注入，本文件不含 stm32f4xx.h / 任何厂商头文件 ——
 * 同一份代码可以用在 STM32 / GD32 / LPC，也可以把回调接到 Linux 的
 * write(fd) 上做单元测试。
 *
 * 具体的寄存器操作发生在应用侧（见 bench 或示例工程）：配置波特率与引脚、
 * 轮询 TXE 写 DR、轮询 RXNE 读 DR，然后把字节 push 进本层。
 *
 * 视图生命周期（硬约束，沿用 TCP 链路的做法）
 * ------------------------------------------
 * mrpc_frame_feed() 的契约是「已交付帧在下一次 feed 之前必须取走」。
 * 本层在拿到 MRPC_PARSE_OK 的**同一时刻**把帧 memcpy 到链路自有的
 * frame_buf，视图指向它。这样：
 *   - 框架 dispatch 期间视图稳定，不受后续字节影响；
 *   - 下次 feed 丢弃已交付区时，帧已经在 frame_buf 里，不会丢。
 * 代价是一次 memcpy —— 在 256B 帧的尺度上远小于省掉它的复杂度。
 *
 * 粘包处理
 * --------
 * push() 每收到一个字节就喂一次解析器。一个字节触发成帧后，
 * 缓冲区里可能还有后续帧的字节没被取出（因为不再有新字节到来）。
 * 所以成帧取出后必须再调 pull() 空转解析器，把滞留帧也取出来。
 * 应用侧写成：
 *     while (minirpc_uart_link_push(l, byte)) { take view; dispatch; }  // 返回 1 表示成帧
 *     while (minirpc_uart_link_pull(l))       { take view; dispatch; }  // 榨干缓冲
 */

#ifndef MINIRPC_UART_LINK_H
#define MINIRPC_UART_LINK_H

#include <stddef.h>
#include <stdint.h>

#include "minirpc_frame.h"
#include "minirpc_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 发送一段字节。实现方负责把 data 全部写出（阻塞式等待 TXE 即可，UART 快于 CPU）。 */
typedef void (*minirpc_uart_tx_fn)(const uint8_t *data, uint16_t len);

typedef struct {
    mrpc_link link; /* 必须是第一个成员：框架只持有 mrpc_link* */
    mrpc_frame_parser parser;
    uint8_t frame_buf[MRPC_MAX_FRAME_SIZE];
    uint16_t frame_len;
    minirpc_uart_tx_fn tx;
    uint8_t has_frame; /* frame_buf 里有一帧待取 */
    uint32_t stat_tx_frames;
    uint32_t stat_rx_frames;
    uint32_t stat_rx_corrupt;
} minirpc_uart_link;

/* 初始化链路。tx 不可为 NULL。 */
void minirpc_uart_link_init(minirpc_uart_link *l, minirpc_uart_tx_fn tx);

/* 取链路 ops（send_frame + flush_tx），交给 mrpc_endpoint_init* 使用。 */
const mrpc_link_ops *minirpc_uart_link_ops(void);

/*
 * 喂入一个收到的字节。
 * 返回 1 表示缓冲里已有一帧可取（take_view 取走），0 表示还需更多字节。
 * 若上一帧尚未取走，返回 0 并丢弃该字节 —— 调用方必须先取再喂。
 */
int minirpc_uart_link_push(minirpc_uart_link *l, uint8_t byte);

/*
 * 不喂新字节，尝试从解析器缓冲里再取一帧（处理粘包滞留帧）。
 * 返回 1 表示取到。
 */
int minirpc_uart_link_pull(minirpc_uart_link *l);

/*
 * 取走当前帧，填充视图。视图指向链路内部 frame_buf，仅在下一次 push/pull 前有效。
 * 返回 MRPC_OK / MRPC_ERR_TIMEOUT（无帧可取）。
 */
int minirpc_uart_link_take_view(minirpc_uart_link *l, mrpc_frame_view *out);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_UART_LINK_H */
