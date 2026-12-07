/*
 * minirpc - 核心运行时
 *
 * 职责：
 *   1. 端点（Endpoint）管理：每个物理链路一个端点，各自独立的 req_id 空间
 *   2. 请求分发：收到 REQUEST → 查方法表 → 本地执行 或 转发到目标端点
 *   3. req_id 配对：响应按 req_id 找回原请求
 *   4. 转发映射：主核作为网关时，主控端点的 req_id 与从控端点的 req_id 相互重映射
 *
 * 内存模型：
 *   - 全部静态分配，无动态内存，无 malloc
 *   - 单线程/单任务使用；跨线程使用时由上层加锁
 *   - 共享内存链路的 spinlock 与 IPI 由传输层实现负责，本层不感知
 */

#ifndef MINIRPC_H
#define MINIRPC_H

#include <stddef.h>
#include <stdint.h>

#include "minirpc_err.h"
#include "minirpc_frame.h"
#include "minirpc_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 错误码见 minirpc_err.h */

/* 转发表容量：一个端点最多同时挂多少个待转发请求 */
#ifndef MRPC_MAX_FORWARD
#define MRPC_MAX_FORWARD 16u
#endif

/* 同时在途请求上限 */
#ifndef MRPC_MAX_PENDING
#define MRPC_MAX_PENDING 16u
#endif

/* ------------------------------------------------------------ 传输层接口 */

/* 链路抽象与传输层接口见 minirpc_link.h（帧视图 / 编码协商 / 握手） */

/* ------------------------------------------------------------ 端点 */

typedef struct mrpc_endpoint mrpc_endpoint;

/* 转发目标描述：请求需要转发到哪个端点 */
typedef struct {
    mrpc_endpoint *target; /* 目标端点 */
    uint16_t target_method_id; /* 在目标端点上的方法 ID（可与本地不同） */
} mrpc_forward_route;

/* 路由回调：决定某个方法应该转发到哪里 */
typedef int (*mrpc_route_fn)(uint16_t method_id, mrpc_forward_route *out_route);

struct mrpc_endpoint {
    const char *name;
    mrpc_link *link;
    const mrpc_link_ops *ops;

    /* 链路级协商状态：能力位与布局哈希（LAYOUT 可用性由此决定） */
    mrpc_negotiation neg;

    /* 本端点的 req_id 空间（端点私有） */
    uint16_t next_req_id;

    /* 本端点作为「服务器端」时，待处理请求的 req_id */
    uint16_t pending_req_id[MRPC_MAX_PENDING];
    void *pending_ctx[MRPC_MAX_PENDING];
    uint8_t pending_used[MRPC_MAX_PENDING];

    /* 路由回调：为 NULL 表示本端点不做转发 */
    mrpc_route_fn route;
};

/*
 * 初始化端点。
 *
 * local_layout_hash 传本端的消息布局哈希（两侧一致才允许 LAYOUT 直投）。
 * **传 0 不等于「用生成器默认值」**——核心层不依赖生成代码，0 就是 0，
 * 会对端哈希必然不一致，协商结果 layout_ok=0，即只走 WIRE。
 * 想启用 LAYOUT 必须显式传 MRPC_LAYOUT_HASH：
 *     mrpc_endpoint_init_ex(ep, "ep", link, ops, MRPC_LAYOUT_HASH);
 */
void mrpc_endpoint_init(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                         const mrpc_link_ops *ops);
void mrpc_endpoint_init_ex(mrpc_endpoint *ep, const char *name, mrpc_link *link,
                           const mrpc_link_ops *ops, uint32_t local_layout_hash);

/* 分配本端点的一个 req_id（端点私有空间，自动跳过在途的） */
uint16_t mrpc_endpoint_alloc_req_id(mrpc_endpoint *ep);

/* 登记一个待处理请求的 req_id */
int mrpc_endpoint_track(mrpc_endpoint *ep, uint16_t req_id, void *ctx);

/* 注销 */
void mrpc_endpoint_untrack(mrpc_endpoint *ep, uint16_t req_id);

/* 查找待处理请求的上下文 */
void *mrpc_endpoint_find(mrpc_endpoint *ep, uint16_t req_id);

/* ------------------------------------------------------------ 转发映射表 */

/*
 * 转发映射：主控端点看到的 req_id ↔ 从控端点使用的 req_id。
 *
 * 因为主核做转发时，两条链路的 req_id 空间是独立的，
 * 必须显式维护映射，否则响应无法找回原请求。
 */
typedef struct {
    uint8_t used;
    uint16_t client_req_id; /* 主控端点侧 */
    uint16_t target_req_id; /* 目标端点侧 */
    uint16_t method_id;
    uint32_t deadline_ms; /* 超时时刻 */
} mrpc_forward_entry;

typedef struct {
    mrpc_forward_entry entries[MRPC_MAX_FORWARD];
    uint8_t count;
} mrpc_forward_table;

void mrpc_forward_init(mrpc_forward_table *t);

/* 登记一条映射；表满返回 MRPC_ERR_NO_SPACE */
int mrpc_forward_add(mrpc_forward_table *t, uint16_t client_req_id, uint16_t target_req_id,
                     uint16_t method_id, uint32_t now_ms, uint32_t timeout_ms);

/* 由目标端点的 req_id 反查主控端点的 req_id；找不到返回 0 */
uint16_t mrpc_forward_lookup(mrpc_forward_table *t, uint16_t target_req_id);

/* 由主控端点的 req_id 取目标端点的 req_id；找不到返回 0 */
uint16_t mrpc_forward_target(mrpc_forward_table *t, uint16_t client_req_id);

/* 摘除一条映射 */
void mrpc_forward_remove(mrpc_forward_table *t, uint16_t client_req_id);

/* 清理超时映射，返回清理条数 */
int mrpc_forward_expire(mrpc_forward_table *t, uint32_t now_ms);

/* ------------------------------------------------------------ 服务端 */

/*
 * 方法处理表。由代码生成器产出（见 bench/esp32-c5/gen/mrpc_service.h）。
 * 本层通过函数指针间接调用，避免核心层依赖生成代码。
 */
typedef struct {
    uint16_t method_id;
    const char *service;
    const char *name;
    uint16_t args_size;
    uint16_t ret_size;
    uint8_t remote; /* 1 = 该方法在远端实现 */

    /*
     * LAYOUT 可行性（编译期属性，生成器给出）：
     *   1 = 该方法的请求/响应消息字段全部有界，可按内存镜像直投
     *   0 = 存在无界字段（含回调指针），只能用 WIRE 编解码
     */
    uint8_t layout_capable;

    /* WIRE 编解码（跨架构安全，永远可用） */
    int (*decode)(const uint8_t *buf, uint16_t len, void *args);
    int (*encode)(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len);

    /*
     * LAYOUT 直投：payload 即结构体内存镜像。
     * 请求 payload 长度必须等于 layout_args_size，响应等于 layout_ret_size。
     */
    uint16_t layout_args_size;
    uint16_t layout_ret_size;

    int (*impl)(const void *args, void *result);
} mrpc_method_entry;

extern const mrpc_method_entry mrpc_methods[];
extern const uint16_t mrpc_method_count;

const mrpc_method_entry *mrpc_method_find(uint16_t method_id);

/*
 * 处理一帧收到的请求/响应。
 *
 * - HANDSHAKE：更新协商状态（能力位 / 布局哈希），必要时回应
 * - REQUEST：本地方法直接执行并回响应；remote 方法或路由命中则转发
 * - RESPONSE / ERROR：按 req_id 找回原请求
 *
 * frame 指向一整帧（帧头 + payload），视图内有效。
 * 返回 MRPC_OK 表示已处理。
 */
int mrpc_dispatch(mrpc_endpoint *ep, mrpc_forward_table *fwd, const uint8_t *frame,
                  uint16_t len);

/*
 * 处理一帧收到的请求/响应（视图形式）。
 *
 * payload 指针直接指向链路内部缓冲（共享内存槽位 / 串口解析缓冲），
 * 因此 WIRE 路径可以原地 decode，省掉一次 memcpy（L1）。
 *
 * 视图仅在本次调用内有效：调用方不得持有 payload 指针跨调用使用。
 */
int mrpc_dispatch_view(mrpc_endpoint *ep, mrpc_forward_table *fwd, const mrpc_frame_view *view);

/*
 * 从链路取一帧并分发（视图路径的标准入口）。
 *
 * 取到帧 → dispatch → 归还视图（调用链路的 on_view_consumed）。
 * 返回 MRPC_OK 表示已处理；MRPC_ERR_TIMEOUT 表示本轮没有数据。
 */
int mrpc_endpoint_poll(mrpc_endpoint *ep, mrpc_forward_table *fwd);

/* 构造并发送一个响应帧（编码由端点协商状态与方法的 layout_capable 决定） */
int mrpc_send_response(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id,
                       const void *result, const mrpc_method_entry *m);

/* 构造并发送一个错误响应帧 */
int mrpc_send_error(mrpc_endpoint *ep, uint16_t method_id, uint16_t req_id, int code);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_H */
