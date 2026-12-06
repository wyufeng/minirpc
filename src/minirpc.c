/*
 * minirpc - 核心运行时实现
 *
 * 纯 C99，无动态内存，可在 RTOS 上编译。
 */

#include "minirpc.h"

#include <string.h>

/*
 * 解码/编码用的暂存缓冲区。
 *
 * 不能用裸 uint8_t 数组：解码函数会把缓冲区 cast 成结构体指针访问，
 * uint8_t 数组只有 1 字节对齐，float / uint32 成员可能落在未对齐地址上，
 * 在 RISC-V 上会直接触发 trap。用 union 强制 8 字节对齐。
 */
typedef union {
    uint64_t align_;
    uint8_t bytes_[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
} mrpc_scratch;

/* ------------------------------------------------------------ 端点 */

void mrpc_endpoint_init_ex(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                           const mrpc_link_ops *ops, uint32_t local_layout_hash)
{
    if (ep == NULL) {
        return;
    }
    memset(ep, 0, sizeof(*ep));
    ep->name = name;
    ep->link = link;
    ep->ops = ops;
    ep->next_req_id = 1;
    mrpc_negotiation_init(&ep->neg, local_layout_hash);
}

void mrpc_endpoint_init(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                         const mrpc_link_ops *ops)
{
    mrpc_endpoint_init_ex(ep, name, link, ops, 0u);
}

uint16_t mrpc_endpoint_alloc_req_id(mrpc_endpoint *ep)
{
    if (ep == NULL) {
        return 0;
    }
    /* 跳过在途的 req_id，最多尝试 MRPC_MAX_PENDING 次 */
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        uint16_t rid = ep->next_req_id;
        ep->next_req_id = (uint16_t)(ep->next_req_id + 1);
        if (ep->next_req_id == 0) {
            ep->next_req_id = 1;
        }
        if (mrpc_endpoint_find(ep, rid) == NULL) {
            return rid;
        }
    }
    return 0; /* 空间耗尽 */
}

int mrpc_endpoint_track(mrpc_endpoint *ep, uint16_t req_id, void *ctx)
{
    if (ep == NULL) {
        return MRPC_ERR_NO_SPACE;
    }
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (!ep->pending_used[i]) {
            ep->pending_used[i] = 1;
            ep->pending_req_id[i] = req_id;
            ep->pending_ctx[i] = ctx;
            return MRPC_OK;
        }
    }
    return MRPC_ERR_NO_SPACE;
}

void mrpc_endpoint_untrack(mrpc_endpoint *ep, uint16_t req_id)
{
    if (ep == NULL) {
        return;
    }
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->pending_used[i] && ep->pending_req_id[i] == req_id) {
            ep->pending_used[i] = 0;
            ep->pending_ctx[i] = NULL;
            return;
        }
    }
}

void *mrpc_endpoint_find(mrpc_endpoint *ep, uint16_t req_id)
{
    if (ep == NULL) {
        return NULL;
    }
    for (uint16_t i = 0; i < MRPC_MAX_PENDING; ++i) {
        if (ep->pending_used[i] && ep->pending_req_id[i] == req_id) {
            return ep->pending_ctx[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ 转发映射表 */

void mrpc_forward_init(mrpc_forward_table *t)
{
    if (t == NULL) {
        return;
    }
    memset(t, 0, sizeof(*t));
}

int mrpc_forward_add(mrpc_forward_table *t, uint16_t client_req_id, uint16_t target_req_id,
                     uint16_t method_id, uint32_t now_ms, uint32_t timeout_ms)
{
    if (t == NULL) {
        return MRPC_ERR_NO_SPACE;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (!t->entries[i].used) {
            t->entries[i].used = 1;
            t->entries[i].client_req_id = client_req_id;
            t->entries[i].target_req_id = target_req_id;
            t->entries[i].method_id = method_id;
            t->entries[i].deadline_ms = now_ms + timeout_ms;
            t->count++;
            return MRPC_OK;
        }
    }
    return MRPC_ERR_NO_SPACE;
}

uint16_t mrpc_forward_lookup(mrpc_forward_table *t, uint16_t target_req_id)
{
    if (t == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && t->entries[i].target_req_id == target_req_id) {
            return t->entries[i].client_req_id;
        }
    }
    return 0;
}

uint16_t mrpc_forward_target(mrpc_forward_table *t, uint16_t client_req_id)
{
    if (t == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && t->entries[i].client_req_id == client_req_id) {
            return t->entries[i].target_req_id;
        }
    }
    return 0;
}

void mrpc_forward_remove(mrpc_forward_table *t, uint16_t client_req_id)
{
    if (t == NULL) {
        return;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && t->entries[i].client_req_id == client_req_id) {
            t->entries[i].used = 0;
            if (t->count > 0) {
                t->count--;
            }
            return;
        }
    }
}

int mrpc_forward_expire(mrpc_forward_table *t, uint32_t now_ms)
{
    int n = 0;
    if (t == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < MRPC_MAX_FORWARD; ++i) {
        if (t->entries[i].used && (int32_t)(now_ms - t->entries[i].deadline_ms) >= 0) {
            t->entries[i].used = 0;
            if (t->count > 0) {
                t->count--;
            }
            n++;
        }
    }
    return n;
}

/* ------------------------------------------------------------ 响应发送 */

/*
 * 编码选择：方法侧可直投 ∧ 链路侧许可 → LAYOUT，否则 WIRE。
 * WIRE 永远可用，因此这里永不失败。
 */
static mrpc_codec pick_codec(const mrpc_endpoint *ep, const mrpc_method_entry *m)
{
    int capable = (m != NULL && m->layout_capable) ? 1 : 0;
    return mrpc_codec_select(&ep->neg, capable);
}

/*
 * 按选定编码把返回值编码进 payload。
 *
 * WIRE：调 m->encode（线格式，跨架构安全）
 * LAYOUT：payload 就是返回值结构体的内存镜像，一次 memcpy，无编解码
 */
static int encode_result(const mrpc_method_entry *m, mrpc_codec codec, const void *result,
                          uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    if (m == NULL || result == NULL) {
        *out_len = 0;
        return MRPC_OK;
    }

    if (codec == MRPC_CODEC_LAYOUT && m->layout_ret_size > 0) {
        if (cap < m->layout_ret_size) {
            return MRPC_ERR_NO_SPACE;
        }
        memcpy(buf, result, m->layout_ret_size);
        *out_len = m->layout_ret_size;
        return MRPC_OK;
    }

    if (m->encode == NULL) {
        *out_len = 0;
        return MRPC_OK;
    }
    if (m->encode(result, buf, cap, out_len) != 0) {
        return MRPC_ERR_ENCODE;
    }
    return MRPC_OK;
}

/*
 * 按请求帧携带的编码标志解码请求参数到 args_buf。
 *
 * WIRE：调 m->decode
 * LAYOUT：payload 即参数结构体内存镜像，直接 memcpy（长度必须严格相等）
 *
 * 返回 MRPC_OK / 错误码。
 */
static int decode_args(const mrpc_method_entry *m, uint8_t flags, const uint8_t *payload,
                       uint16_t payload_len, void *args_buf)
{
    if (m == NULL || m->args_size == 0) {
        return MRPC_OK;
    }

    if ((flags & MRPC_FRAME_FLAG_LAYOUT) != 0u) {
        if (m->layout_args_size == 0 || payload_len != m->layout_args_size) {
            return MRPC_ERR_DECODE;
        }
        memcpy(args_buf, payload, m->layout_args_size);
        return MRPC_OK;
    }

    if (m->decode == NULL) {
        return MRPC_ERR_DECODE;
    }
    if (m->decode(payload, payload_len, args_buf) != 0) {
        return MRPC_ERR_DECODE;
    }
    return MRPC_OK;
}

int mrpc_send_response(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id, const void *result,
                       const mrpc_method_entry *m)
{
    uint8_t payload[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
    uint16_t payload_len = 0;

    if (ep == NULL || ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    mrpc_codec codec = pick_codec(ep, m);
    int rc = encode_result(m, codec, result, payload, (uint16_t)sizeof(payload), &payload_len);
    if (rc != MRPC_OK) {
        return rc;
    }

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), method_id, req_id, MRPC_MSG_RESPONSE,
                                   MRPC_CODEC_FLAG(codec), payload, payload_len);
    if (n == 0) {
        return MRPC_ERR_ENCODE;
    }
    return ep->ops->send_frame(ep->link, frame, (uint16_t)n);
}

int mrpc_send_error(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id, int code)
{
    uint8_t payload[2];
    uint16_t payload_len = 0;

    if (ep == NULL || ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    payload[0] = (uint8_t)(code & 0xFF);
    payload[1] = (uint8_t)((code >> 8) & 0xFF);
    payload_len = 2;

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), method_id, req_id, MRPC_MSG_ERROR, payload,
                                payload_len);
    if (n == 0) {
        return MRPC_ERR_ENCODE;
    }
    return ep->ops->send_frame(ep->link, frame, (uint16_t)n);
}

/* ------------------------------------------------------------ 分发 */

static int mrpc_dispatch_request(mrpc_endpoint *ep, mrpc_forward_table *fwd, uint16_t method_id,
                                  uint16_t req_id, uint8_t flags, const uint8_t *payload,
                                  uint16_t payload_len)
{
    const mrpc_method_entry *m = mrpc_method_find(method_id);

    /*
     * 转发判定以**端点**为准，而不是方法表的全局 remote 标记。
     *
     * 原因：同一个方法在主核上要转发、在从核上要本地执行，
     * 这是端点属性，不是方法属性（方法注册表全局共享，见架构设计决策四）。
     * 方法表的 remote 标记只用于生成 stub 形态（本地实现骨架 vs 转发代理），
     * 不参与运行时判定。
     *
     * 因此：路由回调命中即转发；不命中即本地执行。
     */
    mrpc_forward_route route;
    int have_route = 0;
    if (ep->route != NULL && ep->route(method_id, &route) == MRPC_OK && route.target != NULL) {
        have_route = 1;
    }

    /* 1) 方法不存在 → 错误响应 */
    if (m == NULL) {
        mrpc_send_error(ep, method_id, req_id, MRPC_ERR_UNKNOWN_METHOD);
        return MRPC_OK;
    }

    /* 3) 路由命中 → 转发 */
    if (have_route) {        /* 目标端点分配自己的 req_id，与本端点空间独立 */
        uint16_t target_rid = mrpc_endpoint_alloc_req_id(route.target);
        if (target_rid == 0) {
            mrpc_send_error(ep, method_id, req_id, MRPC_ERR_NO_SPACE);
            return MRPC_OK;
        }

        /* 登记映射：目标 req_id ↔ 本端点 req_id */
        if (fwd != NULL) {
            int rc = mrpc_forward_add(fwd, req_id, target_rid, method_id, 0, 0);
            if (rc != MRPC_OK) {
                mrpc_send_error(ep, method_id, req_id, MRPC_ERR_NO_SPACE);
                return MRPC_OK;
            }
        }

        /*
         * 改写 method_id 后转发。
         *
         * 编码标志原样带过去：本端不解码、不重编码，payload 字节原样转发。
         * 因此上游用什么编码，下游就按什么编码解释——这正是"主核盲转"能成立的前提。
         */
        uint8_t frame[MRPC_MAX_FRAME_SIZE];
        size_t n = mrpc_frame_build_ex(frame, sizeof(frame), route.target_method_id, target_rid,
                                       MRPC_MSG_REQUEST, flags, payload, payload_len);
        if (n == 0) {
            if (fwd != NULL) {
                mrpc_forward_remove(fwd, req_id);
            }
            mrpc_send_error(ep, method_id, req_id, MRPC_ERR_ENCODE);
            return MRPC_OK;
        }
        return route.target->ops->send_frame(route.target->link, frame, (uint16_t)n);
    }

    /* 4) 本地实现 */
    mrpc_scratch args_scratch;
    mrpc_scratch ret_scratch;
    void *args_buf = args_scratch.bytes_;
    void *ret_buf = ret_scratch.bytes_;

    if (m->args_size > 0 || m->layout_args_size > 0) {
        int rc = decode_args(m, flags, payload, payload_len, args_buf);
        if (rc != MRPC_OK) {
            mrpc_send_error(ep, method_id, req_id, rc);
            return MRPC_OK;
        }
    }

    /*
     * 返回缓冲区先清零：实现函数只填自己关心的字段，
     * 未填的字段必须是确定的默认值，否则 nanopb 会把栈上的垃圾编码上线。
     */
    if (m->ret_size > 0) {
        memset(ret_buf, 0, m->ret_size);
    }

    int rc = m->impl((m->args_size > 0) ? args_buf : NULL, (m->ret_size > 0) ? ret_buf : NULL);
    if (rc != MRPC_OK) {
        mrpc_send_error(ep, method_id, req_id, rc);
        return MRPC_OK;
    }
    return mrpc_send_response(ep, method_id, req_id, (m->ret_size > 0) ? ret_buf : NULL, m);
}

int mrpc_dispatch_view(mrpc_endpoint *ep, mrpc_forward_table *fwd, const mrpc_frame_view *view)
{
    mrpc_msg_type type;
    uint16_t method_id = 0;
    uint16_t req_id = 0;
    uint16_t payload_len = 0;
    uint8_t flags = 0;

    if (ep == NULL || view == NULL || view->frame == NULL) {
        return MRPC_ERR_BAD_FRAME;
    }
    if (!mrpc_frame_parse_header_ex(view->frame, &type, &method_id, &req_id, &payload_len, &flags)) {
        return MRPC_ERR_BAD_FRAME;
    }
    if (view->frame_len < (uint16_t)(MRPC_FRAME_HEADER_SIZE + payload_len)) {
        return MRPC_ERR_BAD_FRAME;
    }

    const uint8_t *payload = view->payload;

    switch (type) {
    case MRPC_MSG_HANDSHAKE:
        /* 握手：更新协商状态，必要时回应 */
        return mrpc_negotiation_on_hello(ep->link, ep->ops, &ep->neg, payload, payload_len);

    case MRPC_MSG_REQUEST:
        return mrpc_dispatch_request(ep, fwd, method_id, req_id, flags, payload, payload_len);

    case MRPC_MSG_ONEWAY: {
        /* 单向通知：执行但不回响应 */
        const mrpc_method_entry *m = mrpc_method_find(method_id);
        if (m == NULL) {
            return MRPC_OK;
        }
        if (m->impl == NULL) {
            return MRPC_OK;
        }
        mrpc_scratch args_scratch;
        void *args_buf = args_scratch.bytes_;
        if (m->args_size > 0 || m->layout_args_size > 0) {
            int rc = decode_args(m, flags, payload, payload_len, args_buf);
            if (rc != MRPC_OK) {
                return rc;
            }
        }
        (void)m->impl((m->args_size > 0) ? args_buf : NULL, NULL);
        return MRPC_OK;
    }

    case MRPC_MSG_RESPONSE:
    case MRPC_MSG_ERROR: {
        /* 响应：先查转发映射（从核回给主核的响应走这条路） */
        if (fwd != NULL) {
            uint16_t client_rid = mrpc_forward_lookup(fwd, req_id);
            if (client_rid != 0) {
                /* 重映射回主控端点的 req_id，转发给主控端点 */
                mrpc_forward_remove(fwd, client_rid);
                uint8_t out[MRPC_MAX_FRAME_SIZE];
                size_t n = mrpc_frame_build_ex(out, sizeof(out), method_id, client_rid, type, flags,
                                               payload, payload_len);
                if (n == 0) {
                    return MRPC_ERR_ENCODE;
                }
                return ep->ops->send_frame(ep->link, out, (uint16_t)n);
            }
        }
        /* 本端点直接收到的响应：按 req_id 找回原请求 */
        void *ctx = mrpc_endpoint_find(ep, req_id);
        if (ctx != NULL) {
            mrpc_endpoint_untrack(ep, req_id);
        }
        return MRPC_OK;
    }

    default:
        return MRPC_ERR_BAD_FRAME;
    }
}

int mrpc_dispatch(mrpc_endpoint *ep, mrpc_forward_table *fwd, const uint8_t *frame, uint16_t len)
{
    mrpc_frame_view view;

    if (frame == NULL) {
        return MRPC_ERR_BAD_FRAME;
    }
    view.frame = frame;
    view.frame_len = len;
    view.payload = mrpc_frame_payload(frame);
    view.payload_len = 0;
    return mrpc_dispatch_view(ep, fwd, &view);
}

int mrpc_endpoint_poll(mrpc_endpoint *ep, mrpc_forward_table *fwd)
{
    mrpc_frame_view view;

    if (ep == NULL || ep->ops == NULL || ep->ops->recv_frame_view == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    memset(&view, 0, sizeof(view));
    int rc = ep->ops->recv_frame_view(ep->link, &view);
    if (rc != MRPC_OK) {
        return rc;
    }
    if (view.frame == NULL || view.frame_len == 0) {
        return MRPC_ERR_TIMEOUT;
    }

    rc = mrpc_dispatch_view(ep, fwd, &view);

    /* 视图用完，归还链路资源（共享内存链路在此释放槽位） */
    if (ep->ops->on_view_consumed != NULL) {
        ep->ops->on_view_consumed(ep->link);
    }
    return rc;
}
