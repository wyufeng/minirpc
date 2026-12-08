/*
 * minirpc - 异步执行运行时（框架内部接口，不对外暴露）
 *
 * 依据：docs/异步job池设计契约v1.md。
 *
 * 本文件是 src/ 内部的私有头，被 src/minirpc.c 引用。
 * 对外 API 在 minirpc.h 里：mrpc_async_pool_init / mrpc_async_step /
 * mrpc_async_endpoint_close 等。
 *
 * 架构要点（MQ+Lock 路线）：
 *   - 框架持有**唯一一份全局 MQ**（深度 D），所有端点共享；
 *   - 固定 M 个全局 worker 常驻，worker 从全局 MQ 取件；
 *   - 队列元素内嵌 args（不内嵌 ret），因此 D 可以大于 M；
 *   - 每个端点一张在途表（q 条），poll 线程据此判超时；
 *   - 判权用 responded 标志（在端点锁内做 check-and-set，等价于 CAS），
 *     保证一个 req_id 只回一帧。
 */

#ifndef MINIRPC_ASYNC_H
#define MINIRPC_ASYNC_H

#include "minirpc.h"

#if MRPC_ENABLE_ASYNC

/*
 * 投递一个异步请求。
 *
 * 返回值：
 *   MRPC_OK        = 已入队。本帧**不回任何响应**，响应由 worker 在
 *                    执行完成后自行发出。
 *   MRPC_ERR_NO_SPACE = 背压（本端点在途达 q / 全局队列满）。
 *   MRPC_ERR_DISPATCH  = 端点已关闭 / 参数非法。
 *
 * 超时从**入队时刻**起算：deadline = ep->now_ms + timeout_ms。
 */
int mrpc_async_submit(mrpc_endpoint *ep, const mrpc_method_entry *m, uint16_t method_id,
                      uint16_t req_id, const void *args, uint16_t args_len);

/*
 * 扫描本端点的在途表：处理已超时（判权成功 → 回 ERROR 帧）。
 *
 * poll 线程独占调用；每轮 poll 都要调（无论本轮有没有收到帧），
 * 否则链路安静时超时的请求永远不会收到错误帧。
 */
void mrpc_async_scan(mrpc_endpoint *ep);

/*
 * 端点发送：把一整帧交给本端点的发送队列并尝试写出。
 *
 * 这是**唯一**允许框架往 socket 写帧的入口（异步开启时）。
 * 作用有三个：
 *   1. 同一端点的帧整帧有序地写出（不会出现字节交织）；
 *   2. 实际 socket 写发生在**端点锁之外**（INV-3）；
 *   3. 发送权（tx_busy）保证同一端点同时只有一个写者。
 *
 * 宏关闭或全局池未就绪时退化为直发（与旧框架行为一致）。
 */
int mrpc_async_tx_send(mrpc_endpoint *ep, const uint8_t *frame, uint16_t len);

/* 排空本端点的发送队列（poll 线程每轮调用，处理上一轮没写完的帧）。 */

#endif /* MRPC_ENABLE_ASYNC */

/*
 * 端点发送入口。
 *
 * 声明放在宏开关**外面**：宏关闭时它退化为「直发」，
 * 这样 minirpc.c 的发送路径不需要条件编译，行为与同步框架完全一致。
 */
int mrpc_async_tx_send(mrpc_endpoint *ep, const uint8_t *frame, uint16_t len);
void mrpc_async_tx_flush(mrpc_endpoint *ep);

/*
 * 该 req_id 是否被本端点的异步在途表占用。
 *
 * 宏关闭时永远返回 0（没有异步在途表这回事）。
 */
int mrpc_async_req_id_in_use(const mrpc_endpoint *ep, uint16_t req_id);

/*
 * ------------------------------------------------------------ 临界区
 *
 * 框架内部的**全局临界区**（客户端在途表与异步在途表共用同一把锁）。
 *
 * 存在的理由：tick 路径与数据路径现在可以并发跑
 * （tick 任务判超时，数据路径收帧派发），两者都要动端点上的共享表。
 * 单任务时代这两条路径是串行的，没有锁也安全；
 * 拆成两个 API 之后必须有锁，否则会出现
 * 「tick 正在摘除条目，数据路径同时把响应配对给同一条目」这类撕裂。
 *
 * 语义：
 *   - 临界区**不得**跨越用户回调（回调里可能重入 RPC）；
 *   - 临界区**不得**做阻塞式 socket 写。
 *
 * 宏关闭时（MRPC_ENABLE_ASYNC=0）：**空操作**。
 * 此时框架整体是单线程用法（见 minirpc.h 的内存模型约定），
 * 且异步池根本没有注入 OSAL —— 没有任何锁原语可用。
 */
void mrpc_async_lock(void);
void mrpc_async_unlock(void);

#endif /* MINIRPC_ASYNC_H */
