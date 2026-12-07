/*
 * minirpc - 异步执行运行时（框架内部接口，不对外暴露）
 *
 * 依据：docs/并行调用异步化设计.md §4 / §5。
 *
 * 本文件是 src/ 内部的私有头，只有 src/minirpc.c 引用它。
 * 对外 API 只有 minirpc.h 里的 mrpc_endpoint_set_osal* 三件套。
 */

#ifndef MINIRPC_ASYNC_H
#define MINIRPC_ASYNC_H

#include "minirpc.h"

#if MRPC_ENABLE_ASYNC

/*
 * 投递一个异步 job。
 *
 * 返回值：
 *   MRPC_OK        = 已投递。本帧**不回任何响应**，响应在后续某轮 poll 发出。
 *   其它错误码    = 投递失败（job 池满 / pending 表满 / OSAL post 失败）。
 *                   调用方据此回 MRPC_ERR_NO_SPACE 背压，不静默丢弃。
 *
 * 参数：
 *   ep       = 接收请求的端点
 *   m        = 方法表条目（提供 args_size / ret_size）
 *   method_id= 方法号
 *   req_id   = **收到请求里的 req_id**（对端分配的，原样回给对端）
 *   args     = 已解码的参数缓冲（栈上暂存区）
 *   args_len = 参数缓冲的有效字节数
 */
int mrpc_async_submit(mrpc_endpoint *ep, const mrpc_method_entry *m, uint16_t method_id,
                      uint16_t req_id, const void *args, uint16_t args_len);

/*
 * 扫描 job 池：处理「已完成」与「已超时」两类 job。
 *
 * poll 线程独占调用；每轮 poll 都要调（无论本轮有没有收到帧），
 * 否则链路安静时完成的响应会一直排队。
 */
void mrpc_async_scan(mrpc_endpoint *ep);

/*
 * ctx 是否是本端点某个异步 job 的指针。
 *
 * 用途：服务端 pending 表里登记了异步 job（ctx = job 指针），
 * 若有一帧响应恰好撞上同一个 req_id，不能把它当成普通响应处理
 * （那会误 untrack 掉 job、还会把 job 指针当成用户 ctx 回调出去）。
 */
int mrpc_async_ctx_is_job(const mrpc_endpoint *ep, const void *ctx);

#endif /* MRPC_ENABLE_ASYNC */

#endif /* MINIRPC_ASYNC_H */
