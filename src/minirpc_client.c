/*
 * minirpc - 客户端方向（异步调用）实现
 *
 * 三部分：
 *   1. 在途表：登记 / 取出 / 回收（超时）
 *   2. mrpc_call_async：编码 → 组帧 → 发送 → 登记在途
 *   3. 响应投递：把 RESPONSE / ERROR 帧交给对应的完成回调
 *
 * 内存模型：与核心运行时一致 —— 全部静态分配，无动态内存。
 * 编码选择复用 mrpc_codec_select()，因此 LAYOUT 直投的判据
 * 与服务端方向**完全一致**（方法侧可直投 ∧ 链路已协商 ∧ 布局一致）。
 */

#include "minirpc.h"

/*
 * 异步执行运行时（框架内部接口）。
 * 这里只用它的「端点发送入口」，宏关闭时它退化为直发，行为不变。
 */
#include "minirpc_async.h"

#include <string.h>

/*
 * 编译期不变量：LAYOUT 直投时 payload 就是参数结构体的内存镜像，
 * 参数结构体必须装得进帧的载荷区，否则只能退回 WIRE 或直接拒绝。
 *
 * 这条断言把「编码选择」与「帧容量」绑在一起：
 * 帧上限 MRPC_MAX_FRAME_SIZE 是可覆盖的编译期旋钮，
 * 调到小于「帧头 + 一个最小参数结构体」时，编译在此处失败。
 */
MRPC_STATIC_ASSERT(MRPC_MAX_FRAME_SIZE > MRPC_FRAME_HEADER_SIZE,
                   "帧上限必须大于帧头大小（否则载荷区不存在）");

/* ------------------------------------------------------------ 错误码 */

/*
 * 从 ERROR 帧载荷里取错误码。
 *
 * 错误码是 **int16 有符号小端**（与 mrpc_send_error 写出的字节一致，
 * 与 Python 侧 struct.pack("<h", code) 一致）：-1 在线上是 ff ff。
 * 用无符号解析会把错误码变成正数。
 */
static int error_code_from_payload(const uint8_t *payload, uint16_t len)
{
    if (payload == NULL || len < 2u) {
        return 0;
    }
    uint16_t raw = (uint16_t)((uint16_t)payload[0] | ((uint16_t)payload[1] << 8));
    return (int)(int16_t)raw;
}

/* ------------------------------------------------------------ 在途表 */

/*
 * 在途表查找 + 摘除。
 *
 * 摘除与查找必须原子：回调里可能再次发起调用（占用刚腾出的槽位），
 * 因此先摘除再回调。
 *
 * 临界区只包住「查表 + 摘除」这一小段，**不跨回调**：
 * 回调里可能重入 RPC（mrpc_call_async → inflight_add → 再取锁），
 * 持锁回调 = 自死锁。
 */
int mrpc_client_inflight_take(mrpc_endpoint *ep, uint16_t req_id, mrpc_inflight_entry *out)
{
    int found = 0;

    if (ep == NULL || out == NULL) {
        return 0;
    }
    mrpc_async_lock();
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->inflight[i].used && ep->inflight[i].req_id == req_id) {
            *out = ep->inflight[i];
            ep->inflight[i].used = 0;
            ep->inflight[i].cb = NULL;
            ep->inflight[i].ctx = NULL;
            found = 1;
            break;
        }
    }
    mrpc_async_unlock();
    return found;
}

int mrpc_client_req_id_in_use(const mrpc_endpoint *ep, uint16_t req_id)
{
    int used = 0;

    if (ep == NULL) {
        return 0;
    }
    mrpc_async_lock();
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->inflight[i].used && ep->inflight[i].req_id == req_id) {
            used = 1;
            break;
        }
    }
    mrpc_async_unlock();
    return used;
}

int mrpc_client_inflight_count(const mrpc_endpoint *ep)
{
    int n = 0;

    if (ep == NULL) {
        return 0;
    }
    mrpc_async_lock();
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->inflight[i].used) {
            n++;
        }
    }
    mrpc_async_unlock();
    return n;
}

/* 登记一个在途条目；表满返回 0 */
static int inflight_add(mrpc_endpoint *ep, uint16_t req_id, uint16_t method_id, mrpc_call_cb cb,
                        void *ctx, uint32_t deadline_ms)
{
    int added = 0;

    mrpc_async_lock();
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (!ep->inflight[i].used) {
            ep->inflight[i].used = 1;
            ep->inflight[i].req_id = req_id;
            ep->inflight[i].method_id = method_id;
            ep->inflight[i].deadline_ms = deadline_ms;
            ep->inflight[i].ctx = ctx;
            ep->inflight[i].cb = cb;
            added = 1;
            break;
        }
    }
    mrpc_async_unlock();
    return added;
}

static void inflight_remove(mrpc_endpoint *ep, uint16_t req_id)
{
    mrpc_async_lock();
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->inflight[i].used && ep->inflight[i].req_id == req_id) {
            ep->inflight[i].used = 0;
            ep->inflight[i].cb = NULL;
            ep->inflight[i].ctx = NULL;
            break;
        }
    }
    mrpc_async_unlock();
}

/*
 * 超时回收。
 *
 * 时间基准沿用 mrpc_forward_expire 的风格：uint32 毫秒计数器的差值比较，
 * (int32_t)(now - deadline) >= 0 即已到期。
 *
 * 端点时钟由上层用 mrpc_endpoint_set_time() 推进；时钟没推进时
 * (now - deadline) 恒为负，不会误回收。
 *
 * 线程安全：tick 路径与数据路径可能并发（tick 判超时 vs 数据路径收响应），
 * 因此「查表 + 摘除」在临界区内完成，而**回调在临界区外**执行：
 * 回调里可能重入 RPC（再取锁），持锁回调 = 自死锁。
 *
 * 逐条处理（而不是一次性摘掉全部）：每摘一条就放锁回调一次，
 * 这样回调里新发的调用能立刻占用刚腾出的槽位，语义与单线程时代一致。
 */
int mrpc_client_expire(mrpc_endpoint *ep)
{
    int n = 0;

    if (ep == NULL) {
        return 0;
    }
    for (;;) {
        mrpc_inflight_entry entry;
        int found = 0;

        mrpc_async_lock();
        for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
            if (!ep->inflight[i].used) {
                continue;
            }
            if ((int32_t)(ep->now_ms - ep->inflight[i].deadline_ms) < 0) {
                continue;
            }
            /*
             * 先摘除再回调：回调里可能再次发起调用，
             * 那会占用刚腾出的槽位；先摘除才不会把它一起回收掉。
             */
            entry = ep->inflight[i];
            ep->inflight[i].used = 0;
            ep->inflight[i].cb = NULL;
            ep->inflight[i].ctx = NULL;
            found = 1;
            break;
        }
        mrpc_async_unlock();

        if (!found) {
            break;
        }
        n++;

        if (entry.cb != NULL) {
            mrpc_call_result r;
            r.ep = ep;
            r.req_id = entry.req_id;
            r.method_id = entry.method_id;
            r.status = MRPC_ERR_TIMEOUT;
            r.payload = NULL;
            r.payload_len = 0;
            r.ctx = entry.ctx;
            entry.cb(&r);
        }
    }
    return n;
}

/* ------------------------------------------------------------ 响应投递 */

/*
 * 把 RESPONSE / ERROR 帧交给客户端在途表里对应的调用。
 *
 * 返回 1 = 已由某个完成回调消费；0 = 没有匹配的在途条目
 * （调用方应继续按服务端 pending 表的逻辑处理）。
 *
 * payload 指向帧内载荷，**仅在回调执行期间有效** —— 这里不提前拷贝。
 */
int mrpc_client_deliver_response(mrpc_endpoint *ep, uint16_t req_id, mrpc_msg_type type,
                                  const uint8_t *payload, uint16_t payload_len)
{
    if (ep == NULL) {
        return 0;
    }

    mrpc_inflight_entry entry;
    if (!mrpc_client_inflight_take(ep, req_id, &entry)) {
        return 0;
    }

    mrpc_call_result r;
    r.ep = ep;
    r.req_id = req_id;
    r.method_id = entry.method_id;
    r.ctx = entry.ctx;
    if (type == MRPC_MSG_RESPONSE) {
        r.status = MRPC_OK;
        r.payload = payload;
        r.payload_len = payload_len;
    } else {
        /* 对端返回的错误码：载荷是 2 字节小端 int16 */
        r.status = error_code_from_payload(payload, payload_len);
        r.payload = NULL;
        r.payload_len = 0;
    }

    if (entry.cb != NULL) {
        entry.cb(&r);
    }
    return 1;
}

/* ------------------------------------------------------------ 推送投递 */

/*
 * 把服务端推送帧交给端点的 on_push 回调。
 *
 * 返回 1 = 已由 on_push 消费；0 = 该端点没有注册推送回调（或参数非法）。
 *
 * 与响应投递的差别：
 *   - 推送**没有**在途表配对（req_id 恒为 0，不查表）；
 *   - 回调是 on_push(mrpc_endpoint*, method_id, payload, payload_len)，
 *     不是 mrpc_call_cb —— 推送没有"状态码"概念，也不会超时。
 *
 * payload 指向帧内缓冲，**仅在回调执行期间有效** —— 这里不提前拷贝。
 */
int mrpc_client_deliver_push(mrpc_endpoint *ep, uint16_t method_id, const uint8_t *payload,
                             uint16_t payload_len)
{
    if (ep == NULL || ep->on_push == NULL) {
        return 0;
    }
    ep->on_push(ep, method_id, payload, payload_len);
    return 1;
}

/* ------------------------------------------------------------ 发起调用 */

/*
 * 编码选择：方法侧可直投 ∧ 链路侧许可 → LAYOUT，否则 WIRE。
 * 与服务端方向用同一个 mrpc_codec_select()，判据完全一致。
 */
static mrpc_codec pick_client_codec(const mrpc_endpoint *ep, const mrpc_client_codec *cc,
                                     uint16_t method_id)
{
    int capable = 0;
    if (cc->layout_capable != NULL) {
        capable = (cc->layout_capable(method_id) != 0u) ? 1 : 0;
    }
    return mrpc_codec_select(&ep->neg, capable);
}

int mrpc_call_async(mrpc_endpoint *ep, uint16_t method_id, const void *args, mrpc_call_cb cb,
                    void *ctx, uint32_t timeout_ms, uint16_t *out_req_id)
{
    if (ep == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    if (ep->client_codec == NULL) {
        /* 本端点没有注入客户端编解码适配层 → 不能做客户端 */
        return MRPC_ERR_DISPATCH;
    }
    if (ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    const mrpc_client_codec *cc = ep->client_codec;

    /* 1) 参数结构体大小：框架不信任回调，但必须用它做容量校验 */
    uint16_t args_size = 0;
    if (cc->args_size != NULL) {
        args_size = cc->args_size(method_id);
    }
    if (args_size > 0u && args == NULL) {
        /* 声明有参数却没给结构体指针 → 拒绝，不去猜 */
        return MRPC_ERR_ENCODE;
    }

    /* 2) 编码选择 */
    mrpc_codec codec = pick_client_codec(ep, cc, method_id);

    uint8_t payload[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
    uint16_t payload_len = 0;

    if (codec == MRPC_CODEC_LAYOUT) {
        /*
         * LAYOUT 直投：payload 就是参数结构体的内存镜像。
         * 长度必须严格等于 args_size —— 这里天然成立，
         * 但仍要硬校验它装得进载荷区（帧上限是可覆盖的编译期旋钮）。
         */
        if ((size_t)args_size > sizeof(payload)) {
            return MRPC_ERR_NO_SPACE;
        }
        if (args_size > 0u) {
            memcpy(payload, args, args_size);
        }
        payload_len = args_size;
    } else {
        if (args_size > 0u) {
            if (cc->encode_args == NULL) {
                return MRPC_ERR_ENCODE;
            }
            int rc = cc->encode_args(method_id, args, payload, (uint16_t)sizeof(payload),
                                     &payload_len);
            if (rc != MRPC_OK) {
                return MRPC_ERR_ENCODE;
            }
            /* 框架不信任回调：它写出的长度必须装得进载荷区 */
            if ((size_t)payload_len > sizeof(payload)) {
                return MRPC_ERR_NO_SPACE;
            }
        } else {
            payload_len = 0;
        }
    }

    /* 3) req_id：端点内唯一（分配器同时避开服务端 pending 表与本在途表） */
    uint16_t req_id = mrpc_endpoint_alloc_req_id(ep);
    if (req_id == 0) {
        return MRPC_ERR_NO_SPACE;
    }

    /* 4) 组帧 */
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), method_id, req_id, MRPC_MSG_REQUEST,
                                   MRPC_CODEC_FLAG(codec), payload, payload_len);
    if (n == 0) {
        return MRPC_ERR_ENCODE;
    }

    /* 5) 登记在途（先登记再发送：发送成功时响应可能立刻到达） */
    uint32_t timeout = timeout_ms;
    if (timeout == 0u) {
        timeout = ep->call_timeout_ms;
    }
    if (timeout == 0u) {
        timeout = MRPC_DEFAULT_CALL_TIMEOUT_MS;
    }
    if (!inflight_add(ep, req_id, method_id, cb, ctx, ep->now_ms + timeout)) {
        return MRPC_ERR_NO_SPACE;
    }

    /* 6) 发送 */
    /*
     * 走统一的端点发送入口：异步开启时进端点发送队列，
     * 保证客户端请求与 worker 发的响应不会字节交织。
     */
    int rc = mrpc_async_tx_send(ep, frame, (uint16_t)n);
    if (rc != MRPC_OK) {
        /* 发送失败 → 不能留在在途表里，否则这个 req_id 永远等不到响应 */
        inflight_remove(ep, req_id);
        return rc;
    }

    if (out_req_id != NULL) {
        *out_req_id = req_id;
    }
    return MRPC_OK;
}

int mrpc_client_decode_ret(const mrpc_endpoint *ep, uint16_t method_id, const uint8_t *payload,
                            uint16_t len, void *ret, uint16_t ret_cap)
{
    if (ep == NULL || ep->client_codec == NULL) {
        return MRPC_ERR_DECODE;
    }
    const mrpc_client_codec *cc = ep->client_codec;
    if (cc->decode_ret == NULL) {
        return MRPC_ERR_DECODE;
    }

    /* 框架先按 ret_size 校验目标缓冲容量（框架不信任回调） */
    uint16_t need = 0;
    if (cc->ret_size != NULL) {
        need = cc->ret_size(method_id);
    }
    if ((size_t)need > (size_t)ret_cap) {
        return MRPC_ERR_NO_SPACE;
    }
    if (need == 0u) {
        /* 无返回值的方法：没有东西要解码 */
        return MRPC_OK;
    }
    if (ret == NULL) {
        return MRPC_ERR_NO_SPACE;
    }
    if (cc->decode_ret(method_id, payload, len, ret, ret_cap) != 0) {
        return MRPC_ERR_DECODE;
    }
    return MRPC_OK;
}

void mrpc_endpoint_set_time(mrpc_endpoint *ep, uint32_t now_ms)
{
    if (ep == NULL) {
        return;
    }
    /*
     * 端点时钟与在途表共用同一把锁（见 mrpc_endpoint_tick 的线程约束）：
     * 异步 flight 的 deadline 由数据路径在锁内读 now_ms 算出，
     * tick 路径在锁内读 now_ms 判超时。时钟无锁会让「判早/判晚」不可预测。
     */
    mrpc_async_lock();
    ep->now_ms = now_ms;
    mrpc_async_unlock();
}
